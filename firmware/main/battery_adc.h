#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Initialize calibrated ADC1 Channel 0 (GPIO0 / D0 / A0 on XIAO ESP32-C6) for 3S LiPo sensing.
 */
esp_err_t battery_adc_init(void);

/**
 * Read battery voltage in volts by averaging 16 samples and applying the
 * configured voltage divider ratio.
 *
 * Caller MUST ensure the solenoid has been de-energized for at least 3 seconds
 * (rest-only rule). Returns ESP_ERR_INVALID_STATE if called while solenoid is
 * active or within the 3-second recovery window.
 */
esp_err_t battery_adc_read_volts(float *out_volts);

#ifdef __cplusplus
}
#endif
