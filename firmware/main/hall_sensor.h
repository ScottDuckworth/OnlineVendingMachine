#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*hall_rotation_cb_t)(void *user_ctx);

/**
 * Initialize Hall effect sensor GPIO (XIAO ESP32-C6):
 * - GPIO20 (D9): Hall OUT input with internal pull-up (active LOW when magnet present)
 *
 * Sensor GND is low-side switched via Q1 (2N2222 on GPIO23 / D5) shared with the IR sensor.
 */
esp_err_t hall_sensor_init(void);

/**
 * Wait 20 ms for sensor stabilization after Q1 powers on, then run the rotation
 * detection state machine. Stops polling once rotation is detected and invokes on_rotation.
 */
esp_err_t hall_sensor_start(hall_rotation_cb_t on_rotation, void *user_ctx);

/**
 * Stop Hall rotation polling.
 */
void hall_sensor_stop(void);

#ifdef __cplusplus
}
#endif
