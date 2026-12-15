#include "battery_adc.h"

#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_log.h"
#include "sdkconfig.h"
#include "solenoid.h"

#define BATTERY_ADC_UNIT        ADC_UNIT_1
#define BATTERY_ADC_CHANNEL     ADC_CHANNEL_2 /* GPIO2 (D0/A0) on XIAO ESP32-C3 */
#define BATTERY_ADC_ATTEN       ADC_ATTEN_DB_12
#define BATTERY_ADC_SAMPLES     16
#define BATTERY_REST_DELAY_MS   3000

static const char *TAG = "battery_adc";

static adc_oneshot_unit_handle_t s_adc_handle = NULL;
static adc_cali_handle_t s_cali_handle = NULL;
static bool s_calibrated = false;

esp_err_t battery_adc_init(void)
{
    if (s_adc_handle != NULL) {
        return ESP_OK;
    }

    adc_oneshot_unit_init_cfg_t unit_cfg = {
        .unit_id = BATTERY_ADC_UNIT,
        .clk_src = ADC_DIGI_CLK_SRC_DEFAULT,
        .ulp_mode = ADC_ULP_MODE_DISABLE,
    };
    esp_err_t err = adc_oneshot_new_unit(&unit_cfg, &s_adc_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "adc_oneshot_new_unit failed: %s", esp_err_to_name(err));
        return err;
    }

    adc_oneshot_chan_cfg_t chan_cfg = {
        .atten = BATTERY_ADC_ATTEN,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    err = adc_oneshot_config_channel(s_adc_handle, BATTERY_ADC_CHANNEL, &chan_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "adc_oneshot_config_channel failed: %s", esp_err_to_name(err));
        return err;
    }

#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
    adc_cali_curve_fitting_config_t cali_cfg = {
        .unit_id = BATTERY_ADC_UNIT,
        .chan = BATTERY_ADC_CHANNEL,
        .atten = BATTERY_ADC_ATTEN,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    err = adc_cali_create_scheme_curve_fitting(&cali_cfg, &s_cali_handle);
    if (err == ESP_OK) {
        s_calibrated = true;
        ESP_LOGI(TAG, "ADC curve-fitting calibration enabled");
    } else {
        ESP_LOGW(TAG, "ADC calibration unavailable (%s); falling back to raw scaling", esp_err_to_name(err));
    }
#else
    ESP_LOGW(TAG, "Curve-fitting calibration not supported on this target");
#endif

    return ESP_OK;
}

esp_err_t battery_adc_read_volts(float *out_volts)
{
    if (out_volts == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_adc_handle == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    /* Enforce rest-only rule: never sample while solenoid is energized or within 3s of turn-off */
    if (solenoid_is_active() || solenoid_time_since_off_ms() < BATTERY_REST_DELAY_MS) {
        ESP_LOGW(TAG, "Refusing ADC read: solenoid active or within 3s rest window");
        return ESP_ERR_INVALID_STATE;
    }

    int64_t sum_mv = 0;
    for (int i = 0; i < BATTERY_ADC_SAMPLES; i++) {
        int raw = 0;
        esp_err_t err = adc_oneshot_read(s_adc_handle, BATTERY_ADC_CHANNEL, &raw);
        if (err != ESP_OK) {
            return err;
        }

        int mv = 0;
        if (s_calibrated && s_cali_handle != NULL) {
            err = adc_cali_raw_to_voltage(s_cali_handle, raw, &mv);
            if (err != ESP_OK) {
                return err;
            }
        } else {
            /* Approximate 12-bit full-scale ~3100 mV at 12 dB attenuation */
            mv = (raw * 3100) / 4095;
        }
        sum_mv += mv;
    }

    float avg_pin_volts = ((float)sum_mv / (float)BATTERY_ADC_SAMPLES) / 1000.0f;
    float divider_ratio = (float)CONFIG_VENDING_ADC_DIVIDER_MILLI / 1000.0f;
    *out_volts = avg_pin_volts * divider_ratio;

    return ESP_OK;
}
