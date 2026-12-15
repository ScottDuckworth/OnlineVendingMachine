#include "hall_sensor.h"

#include <stdbool.h>
#include <stdint.h>
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "sdkconfig.h"

#define HALL_VCC_GPIO           GPIO_NUM_22 /* D4 on XIAO ESP32-C6 */
#define HALL_OUT_GPIO           GPIO_NUM_23 /* D5 on XIAO ESP32-C6 */

#define HALL_POLL_PERIOD_MS     10U
#define HALL_STABILIZE_MS       10U
#define HALL_LEAVE_DEBOUNCE_MS  100U
#define HALL_DETECT_DEBOUNCE_MS 30U

typedef enum {
    HALL_STATE_IDLE = 0,
    HALL_STATE_STABILIZE,
    HALL_STATE_WAIT_LEAVE,
    HALL_STATE_ARMED,
} hall_state_t;

static const char *TAG = "hall_sensor";

static esp_timer_handle_t s_poll_timer = NULL;
static hall_state_t s_state = HALL_STATE_IDLE;
static uint32_t s_elapsed_ms = 0;
static hall_rotation_cb_t s_cb = NULL;
static void *s_cb_ctx = NULL;

static inline bool is_magnet_present(void)
{
    /* Active LOW when magnet is detected */
    return gpio_get_level(HALL_OUT_GPIO) == 0;
}

static void hall_poll_cb(void *arg)
{
    (void)arg;
    bool magnet = is_magnet_present();

    switch (s_state) {
    case HALL_STATE_STABILIZE:
        s_elapsed_ms += HALL_POLL_PERIOD_MS;
        if (s_elapsed_ms >= HALL_STABILIZE_MS) {
            s_elapsed_ms = 0;
#if CONFIG_VENDING_HALL_MODE_LEAVE_THEN_RETURN
            if (magnet) {
                s_state = HALL_STATE_WAIT_LEAVE;
                ESP_LOGI(TAG, "Magnet at home — waiting for leave (>= 100 ms)");
            } else {
                s_state = HALL_STATE_ARMED;
                ESP_LOGI(TAG, "No magnet at start — armed immediately");
            }
#else
            s_state = HALL_STATE_ARMED;
            ESP_LOGI(TAG, "END_OF_TURN_TRIGGER mode — armed");
#endif
        }
        break;

    case HALL_STATE_WAIT_LEAVE:
        if (!magnet) {
            s_elapsed_ms += HALL_POLL_PERIOD_MS;
            if (s_elapsed_ms >= HALL_LEAVE_DEBOUNCE_MS) {
                s_elapsed_ms = 0;
                s_state = HALL_STATE_ARMED;
                ESP_LOGI(TAG, "Magnet left home — armed for return");
            }
        } else {
            s_elapsed_ms = 0;
        }
        break;

    case HALL_STATE_ARMED:
        if (magnet) {
            s_elapsed_ms += HALL_POLL_PERIOD_MS;
            if (s_elapsed_ms >= HALL_DETECT_DEBOUNCE_MS) {
                hall_rotation_cb_t cb = s_cb;
                void *ctx = s_cb_ctx;
                ESP_LOGI(TAG, "Handle rotation confirmed — powering off Hall sensor");
                hall_sensor_stop();
                if (cb != NULL) {
                    cb(ctx);
                }
            }
        } else {
            s_elapsed_ms = 0;
        }
        break;

    case HALL_STATE_IDLE:
    default:
        hall_sensor_stop();
        break;
    }
}

esp_err_t hall_sensor_init(void)
{
    gpio_config_t vcc_cfg = {
        .pin_bit_mask = (1ULL << HALL_VCC_GPIO),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    esp_err_t err = gpio_config(&vcc_cfg);
    if (err != ESP_OK) {
        return err;
    }
    gpio_set_level(HALL_VCC_GPIO, 0);

    gpio_config_t out_cfg = {
        .pin_bit_mask = (1ULL << HALL_OUT_GPIO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    err = gpio_config(&out_cfg);
    if (err != ESP_OK) {
        return err;
    }

    esp_timer_create_args_t timer_args = {
        .callback = hall_poll_cb,
        .arg = NULL,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "hall_poll",
        .skip_unhandled_events = true,
    };
    err = esp_timer_create(&timer_args, &s_poll_timer);
    if (err != ESP_OK) {
        return err;
    }

    s_state = HALL_STATE_IDLE;
    ESP_LOGI(TAG, "Hall sensor initialized (VCC=GPIO%d LOW, OUT=GPIO%d pull-up)",
             HALL_VCC_GPIO, HALL_OUT_GPIO);
    return ESP_OK;
}

esp_err_t hall_sensor_start(hall_rotation_cb_t on_rotation, void *user_ctx)
{
    if (s_poll_timer == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    esp_timer_stop(s_poll_timer);
    s_cb = on_rotation;
    s_cb_ctx = user_ctx;
    s_elapsed_ms = 0;
    s_state = HALL_STATE_STABILIZE;

    /* Power on Hall sensor VCC */
    gpio_set_level(HALL_VCC_GPIO, 1);

    esp_err_t err = esp_timer_start_periodic(s_poll_timer, (uint64_t)HALL_POLL_PERIOD_MS * 1000ULL);
    if (err != ESP_OK) {
        hall_sensor_stop();
        return err;
    }

    return ESP_OK;
}

void hall_sensor_stop(void)
{
    if (s_poll_timer != NULL) {
        esp_timer_stop(s_poll_timer);
    }
    gpio_set_level(HALL_VCC_GPIO, 0);
    s_state = HALL_STATE_IDLE;
    s_elapsed_ms = 0;
    s_cb = NULL;
    s_cb_ctx = NULL;
}
