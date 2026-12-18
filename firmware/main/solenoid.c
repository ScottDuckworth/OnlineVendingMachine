#include "solenoid.h"

#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_log.h"
#include "esp_pm.h"
#include "esp_timer.h"
#include "sdkconfig.h"

#define SOLENOID_GPIO               GPIO_NUM_17 /* D7 on XIAO ESP32-C6 */
#define SOLENOID_LEDC_MODE          LEDC_LOW_SPEED_MODE
#define SOLENOID_LEDC_TIMER         LEDC_TIMER_0
#define SOLENOID_LEDC_CHANNEL       LEDC_CHANNEL_0
#define SOLENOID_PWM_FREQ_HZ        CONFIG_VENDING_SOLENOID_PWM_FREQ_HZ
#define SOLENOID_PWM_RES            LEDC_TIMER_10_BIT
#define SOLENOID_DUTY_MAX           ((1U << 10) - 1U) /* 1023 (~100%) */
#define SOLENOID_DUTY_HOLD          ((SOLENOID_DUTY_MAX * (uint32_t)CONFIG_VENDING_SOLENOID_HOLD_DUTY_PCT) / 100U)

#define SOLENOID_PULLIN_MS          200U
#define SOLENOID_DEFAULT_TIMEOUT_MS 60000U
#define SOLENOID_MAX_TIMEOUT_MS     65000U

static const char *TAG = "solenoid";

static esp_timer_handle_t s_pullin_timer = NULL;
static esp_timer_handle_t s_safety_timer = NULL;
#if CONFIG_PM_ENABLE
static esp_pm_lock_handle_t s_pm_lock = NULL;
static bool s_pm_lock_held = false;
#endif
static volatile bool s_active = false;
static int64_t s_last_off_us = -1;
static solenoid_timeout_cb_t s_timeout_cb = NULL;
static void *s_timeout_ctx = NULL;

static void pullin_timer_cb(void *arg)
{
    (void)arg;
    if (!s_active) {
        return;
    }
    ledc_set_duty(SOLENOID_LEDC_MODE, SOLENOID_LEDC_CHANNEL, SOLENOID_DUTY_HOLD);
    ledc_update_duty(SOLENOID_LEDC_MODE, SOLENOID_LEDC_CHANNEL);
    ESP_LOGI(TAG, "Solenoid transitioned to %d%% hold PWM", CONFIG_VENDING_SOLENOID_HOLD_DUTY_PCT);
}

static void safety_timer_cb(void *arg)
{
    (void)arg;
    solenoid_timeout_cb_t cb = s_timeout_cb;
    void *ctx = s_timeout_ctx;

    ESP_LOGW(TAG, "Solenoid hardware safety timer expired — locking");
    solenoid_lock();

    if (cb != NULL) {
        cb(ctx);
    }
}

esp_err_t solenoid_init(void)
{
    /* Guarantee GPIO5 is driven LOW immediately on boot */
    gpio_config_t io_cfg = {
        .pin_bit_mask = (1ULL << SOLENOID_GPIO),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    esp_err_t err = gpio_config(&io_cfg);
    if (err != ESP_OK) {
        return err;
    }
    gpio_set_level(SOLENOID_GPIO, 0);

    ledc_timer_config_t timer_cfg = {
        .speed_mode = SOLENOID_LEDC_MODE,
        .duty_resolution = SOLENOID_PWM_RES,
        .timer_num = SOLENOID_LEDC_TIMER,
        .freq_hz = SOLENOID_PWM_FREQ_HZ,
        .clk_cfg = LEDC_USE_XTAL_CLK,
    };
    err = ledc_timer_config(&timer_cfg);
    if (err != ESP_OK) {
        return err;
    }

    ledc_channel_config_t ch_cfg = {
        .gpio_num = SOLENOID_GPIO,
        .speed_mode = SOLENOID_LEDC_MODE,
        .channel = SOLENOID_LEDC_CHANNEL,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = SOLENOID_LEDC_TIMER,
        .duty = 0,
        .hpoint = 0,
    };
    err = ledc_channel_config(&ch_cfg);
    if (err != ESP_OK) {
        return err;
    }
    ledc_stop(SOLENOID_LEDC_MODE, SOLENOID_LEDC_CHANNEL, 0);

    esp_timer_create_args_t pullin_args = {
        .callback = pullin_timer_cb,
        .arg = NULL,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "sol_pullin",
        .skip_unhandled_events = true,
    };
    err = esp_timer_create(&pullin_args, &s_pullin_timer);
    if (err != ESP_OK) {
        return err;
    }

    esp_timer_create_args_t safety_args = {
        .callback = safety_timer_cb,
        .arg = NULL,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "sol_safety",
        .skip_unhandled_events = false,
    };
    err = esp_timer_create(&safety_args, &s_safety_timer);
    if (err != ESP_OK) {
        return err;
    }

#if CONFIG_PM_ENABLE
    err = esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "solenoid_pwm", &s_pm_lock);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_pm_lock_create failed: %s", esp_err_to_name(err));
    }
#endif

    s_active = false;
    s_last_off_us = -1;
    ESP_LOGI(TAG, "Solenoid initialized on GPIO%d (%d Hz LEDC, %d%% hold, LOW)",
             SOLENOID_GPIO, SOLENOID_PWM_FREQ_HZ, CONFIG_VENDING_SOLENOID_HOLD_DUTY_PCT);
    return ESP_OK;
}

esp_err_t solenoid_unlock(uint32_t timeout_ms, solenoid_timeout_cb_t on_timeout, void *user_ctx)
{
    if (s_pullin_timer == NULL || s_safety_timer == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    if (timeout_ms == 0) {
        timeout_ms = SOLENOID_DEFAULT_TIMEOUT_MS;
    }
    if (timeout_ms > SOLENOID_MAX_TIMEOUT_MS) {
        timeout_ms = SOLENOID_MAX_TIMEOUT_MS;
    }

    esp_timer_stop(s_pullin_timer);
    esp_timer_stop(s_safety_timer);

    s_timeout_cb = on_timeout;
    s_timeout_ctx = user_ctx;
    s_active = true;

#if CONFIG_PM_ENABLE
    /* Keep XTAL/LEDC running cleanly throughout pull-in and hold PWM */
    if (s_pm_lock != NULL && !s_pm_lock_held) {
        if (esp_pm_lock_acquire(s_pm_lock) == ESP_OK) {
            s_pm_lock_held = true;
        }
    }
#endif

    /* 1. Pull-in at 100% duty for 200 ms */
    ledc_set_duty(SOLENOID_LEDC_MODE, SOLENOID_LEDC_CHANNEL, SOLENOID_DUTY_MAX);
    ledc_update_duty(SOLENOID_LEDC_MODE, SOLENOID_LEDC_CHANNEL);

    esp_err_t err = esp_timer_start_once(s_pullin_timer, (uint64_t)SOLENOID_PULLIN_MS * 1000ULL);
    if (err != ESP_OK) {
        solenoid_lock();
        return err;
    }

    /* 2. Start one-shot hardware safety timer */
    err = esp_timer_start_once(s_safety_timer, (uint64_t)timeout_ms * 1000ULL);
    if (err != ESP_OK) {
        solenoid_lock();
        return err;
    }

    ESP_LOGI(TAG, "Solenoid energized (100%% pull-in, timeout=%" PRIu32 " ms)", timeout_ms);
    return ESP_OK;
}

void solenoid_lock(void)
{
    if (s_pullin_timer != NULL) {
        esp_timer_stop(s_pullin_timer);
    }
    if (s_safety_timer != NULL) {
        esp_timer_stop(s_safety_timer);
    }

    ledc_set_duty(SOLENOID_LEDC_MODE, SOLENOID_LEDC_CHANNEL, 0);
    ledc_update_duty(SOLENOID_LEDC_MODE, SOLENOID_LEDC_CHANNEL);
    ledc_stop(SOLENOID_LEDC_MODE, SOLENOID_LEDC_CHANNEL, 0);
    gpio_set_level(SOLENOID_GPIO, 0);

    if (s_active) {
        s_last_off_us = esp_timer_get_time();
    }
    s_active = false;
    s_timeout_cb = NULL;
    s_timeout_ctx = NULL;

#if CONFIG_PM_ENABLE
    if (s_pm_lock != NULL && s_pm_lock_held) {
        esp_pm_lock_release(s_pm_lock);
        s_pm_lock_held = false;
    }
#endif
}

bool solenoid_is_active(void)
{
    return s_active;
}

uint64_t solenoid_time_since_off_ms(void)
{
    if (s_active) {
        return 0;
    }
    if (s_last_off_us < 0) {
        return UINT64_MAX;
    }
    int64_t elapsed_us = esp_timer_get_time() - s_last_off_us;
    return elapsed_us > 0 ? (uint64_t)(elapsed_us / 1000LL) : 0ULL;
}
