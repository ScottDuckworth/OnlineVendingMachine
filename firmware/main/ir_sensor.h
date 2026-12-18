#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*ir_drop_cb_t)(void *user_ctx);

/**
 * Initialize shared sensor power-gate and IR break-beam sensor GPIOs (XIAO ESP32-C6):
 * - GPIO23 (D5): 2N2222 (Q1) base power-gate for Hall + IR RX/TX GND (LOW during sleep = 0 uA)
 * - GPIO19 (D8): IR NPN collector output with internal pull-up
 */
esp_err_t ir_sensor_init(void);

/**
 * Enable or disable the shared 2N2222 (Q1) low-side power-gate on GPIO23 (D5)
 * that powers the Hall effect sensor and IR break-beam emitter/receiver.
 */
void sensor_power_set(bool enable);

/**
 * Power on the IR break-beam sensor via 2N2222 (GPIO23 HIGH), wait 20 ms for
 * stabilization, then arm GPIO interrupt detection on GPIO19.
 *
 * When a beam break >= 2 ms is detected, latches broken=true and invokes
 * on_drop(user_ctx) once (if non-NULL).
 */
esp_err_t ir_sensor_start(ir_drop_cb_t on_drop, void *user_ctx);

/**
 * Returns true if a valid beam break was latched during the current/last
 * active session since ir_sensor_start().
 */
bool ir_sensor_was_broken(void);

/**
 * Disable interrupts, stop timers, and immediately power off the 2N2222
 * power-gate (GPIO1 LOW). Does NOT clear the latched broken state until the
 * next ir_sensor_start().
 */
void ir_sensor_stop(void);

#ifdef __cplusplus
}
#endif
