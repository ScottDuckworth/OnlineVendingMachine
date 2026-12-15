#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*hall_rotation_cb_t)(void *user_ctx);

/**
 * Initialize Hall effect sensor GPIOs (XIAO ESP32-C6):
 * - GPIO22 (D4): Switched VCC power gate (LOW during sleep for 0 uA draw)
 * - GPIO23 (D5): Hall OUT input with internal pull-up (active LOW when magnet present)
 */
esp_err_t hall_sensor_init(void);

/**
 * Power on the Hall sensor, wait 10 ms to stabilize, and start the rotation
 * detection state machine. Immediately powers off GPIO6 once rotation is
 * detected and invokes on_rotation.
 */
esp_err_t hall_sensor_start(hall_rotation_cb_t on_rotation, void *user_ctx);

/**
 * Stop detection and immediately power off GPIO6 (LOW).
 */
void hall_sensor_stop(void);

#ifdef __cplusplus
}
#endif
