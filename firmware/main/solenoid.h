#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*solenoid_timeout_cb_t)(void *user_ctx);

/**
 * Initialize GPIO21 (D3 on XIAO ESP32-C6) LEDC PWM driver at 1.5 kHz, 10-bit resolution,
 * guaranteed LOW on boot.
 */
esp_err_t solenoid_init(void);

/**
 * Energize the solenoid with hit-and-hold PWM:
 * - 100% duty cycle for 200 ms (pull-in)
 * - 30% duty cycle (hold)
 * - Hardware one-shot safety timer for timeout_ms (default 60,000 ms, capped at 65,000 ms).
 */
esp_err_t solenoid_unlock(uint32_t timeout_ms, solenoid_timeout_cb_t on_timeout, void *user_ctx);

/**
 * Immediately de-energize the solenoid, stop PWM and safety timers, and drive GPIO5 LOW.
 */
void solenoid_lock(void);

/**
 * Returns true if the solenoid is currently energized.
 */
bool solenoid_is_active(void);

/**
 * Returns milliseconds elapsed since the solenoid was last de-energized.
 * Returns UINT64_MAX if the solenoid has never been energized since boot.
 */
uint64_t solenoid_time_since_off_ms(void);

#ifdef __cplusplus
}
#endif
