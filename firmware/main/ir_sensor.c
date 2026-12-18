#include "ir_sensor.h"

#include <stdbool.h>
#include <stdint.h>

#include "driver/gpio.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "sdkconfig.h"

#define IR_PWR_GPIO             GPIO_NUM_23 /* D5 on XIAO ESP32-C6 (drives 2N2222 base) */
#define IR_OUT_GPIO             GPIO_NUM_19 /* D8 on XIAO ESP32-C6 (NPN collector + pull-up) */

#define IR_STABILIZE_US         (20ULL * 1000ULL) /* 20 ms power-on settle */
#define IR_CHECK_PERIOD_US      (20ULL * 1000ULL) /* 20 ms task-context check while active */
#define IR_GLITCH_FILTER_US     2000LL            /* 2 ms minimum beam break */

static const char *TAG = "ir_sensor";

static esp_timer_handle_t s_stabilize_timer = NULL;
static esp_timer_handle_t s_check_timer = NULL;

static volatile bool s_armed = false;
static volatile bool s_beam_broken = false;
static volatile int64_t s_break_start_us = 0;

static ir_drop_cb_t s_drop_cb = NULL;
static void *s_drop_ctx = NULL;

static inline bool IRAM_ATTR is_beam_broken_now(void)
{
    int level = gpio_get_level(IR_OUT_GPIO);
#if CONFIG_VENDING_IR_BROKEN_LOW
    return level == 0;
#else
    return level != 0;
#endif
}

/*
 * 100% ISR-safe edge handler: catches fast-falling items (as short as 2 ms)
 * using only esp_timer_get_time() and volatile flags.
 */
static void IRAM_ATTR ir_gpio_isr_handler(void *arg)
{
    (void)arg;
    if (!s_armed || s_beam_broken) {
        return;
    }

    int64_t now_us = esp_timer_get_time();
    if (is_beam_broken_now()) {
        if (s_break_start_us == 0) {
            s_break_start_us = now_us;
        }
    } else {
        if (s_break_start_us > 0 && (now_us - s_break_start_us) >= IR_GLITCH_FILTER_US) {
            s_beam_broken = true;
        }
        s_break_start_us = 0;
    }
}

static void check_timer_cb(void *arg)
{
    (void)arg;
    if (!s_armed) {
        return;
    }

    int64_t start_us = s_break_start_us;
    if (!s_beam_broken && start_us > 0 && is_beam_broken_now() &&
        (esp_timer_get_time() - start_us) >= IR_GLITCH_FILTER_US) {
        s_beam_broken = true;
    }

    if (s_beam_broken) {
        s_armed = false;
        gpio_intr_disable(IR_OUT_GPIO);
        esp_timer_stop(s_check_timer);

        ir_drop_cb_t cb = s_drop_cb;
        void *ctx = s_drop_ctx;
        ESP_LOGI(TAG, "IR beam break confirmed (item drop detected)");
        if (cb != NULL) {
            cb(ctx);
        }
    }
}

static void stabilize_timer_cb(void *arg)
{
    (void)arg;
    if (s_beam_broken) {
        return;
    }

    s_break_start_us = is_beam_broken_now() ? esp_timer_get_time() : 0;
    s_armed = true;
    gpio_intr_enable(IR_OUT_GPIO);
    esp_timer_start_periodic(s_check_timer, IR_CHECK_PERIOD_US);
    ESP_LOGI(TAG, "IR break-beam sensor armed on GPIO%d", IR_OUT_GPIO);
}

esp_err_t ir_sensor_init(void)
{
    /* Guarantee 2N2222 base is LOW immediately on boot (0 uA sleep draw) */
    gpio_config_t pwr_cfg = {
        .pin_bit_mask = (1ULL << IR_PWR_GPIO),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    esp_err_t err = gpio_config(&pwr_cfg);
    if (err != ESP_OK) {
        return err;
    }
    gpio_set_level(IR_PWR_GPIO, 0);

    gpio_config_t out_cfg = {
        .pin_bit_mask = (1ULL << IR_OUT_GPIO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_ANYEDGE,
    };
    err = gpio_config(&out_cfg);
    if (err != ESP_OK) {
        return err;
    }
    gpio_intr_disable(IR_OUT_GPIO);

    err = gpio_install_isr_service(0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }

    err = gpio_isr_handler_add(IR_OUT_GPIO, ir_gpio_isr_handler, NULL);
    if (err != ESP_OK) {
        return err;
    }

    esp_timer_create_args_t stab_args = {
        .callback = stabilize_timer_cb,
        .arg = NULL,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "ir_stab",
        .skip_unhandled_events = true,
    };
    err = esp_timer_create(&stab_args, &s_stabilize_timer);
    if (err != ESP_OK) {
        return err;
    }

    esp_timer_create_args_t check_args = {
        .callback = check_timer_cb,
        .arg = NULL,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "ir_check",
        .skip_unhandled_events = true,
    };
    err = esp_timer_create(&check_args, &s_check_timer);
    if (err != ESP_OK) {
        return err;
    }

    s_armed = false;
    s_beam_broken = false;
    s_break_start_us = 0;
    ESP_LOGI(TAG, "IR/Hall power-gate initialized (Q1=GPIO%d LOW, IR_OUT=GPIO%d pull-up)",
             IR_PWR_GPIO, IR_OUT_GPIO);
    return ESP_OK;
}

void sensor_power_set(bool enable)
{
    gpio_set_level(IR_PWR_GPIO, enable ? 1 : 0);
}

esp_err_t ir_sensor_start(ir_drop_cb_t on_drop, void *user_ctx)
{
    if (s_stabilize_timer == NULL || s_check_timer == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    gpio_intr_disable(IR_OUT_GPIO);
    esp_timer_stop(s_stabilize_timer);
    esp_timer_stop(s_check_timer);

    s_armed = false;
    s_beam_broken = false;
    s_break_start_us = 0;
    s_drop_cb = on_drop;
    s_drop_ctx = user_ctx;

    /* Power on shared Q1 (2N2222) low-side switch if not already on */
    sensor_power_set(true);

    esp_err_t err = esp_timer_start_once(s_stabilize_timer, IR_STABILIZE_US);
    if (err != ESP_OK) {
        ir_sensor_stop();
        return err;
    }

    return ESP_OK;
}

bool ir_sensor_was_broken(void)
{
    return s_beam_broken;
}

void ir_sensor_stop(void)
{
    gpio_intr_disable(IR_OUT_GPIO);
    if (s_stabilize_timer != NULL) {
        esp_timer_stop(s_stabilize_timer);
    }
    if (s_check_timer != NULL) {
        esp_timer_stop(s_check_timer);
    }
    s_armed = false;
    s_break_start_us = 0;
    s_drop_cb = NULL;
    s_drop_ctx = NULL;

    /* Note: caller turns off shared Q1 power-gate via sensor_power_set(false) once all sensors are done */
}
