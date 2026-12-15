#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DEVICE_CFG_SSID_MAX      33
#define DEVICE_CFG_PASS_MAX      65
#define DEVICE_CFG_WSS_URL_MAX   192
#define DEVICE_CFG_DEVICE_ID_MAX 48
#define DEVICE_CFG_TOKEN_MAX     128

typedef struct {
    char wifi_ssid[DEVICE_CFG_SSID_MAX];
    char wifi_pass[DEVICE_CFG_PASS_MAX];
    char wss_url[DEVICE_CFG_WSS_URL_MAX];
    char device_id[DEVICE_CFG_DEVICE_ID_MAX];
    char auth_token[DEVICE_CFG_TOKEN_MAX];
} device_config_t;

/**
 * Load runtime configuration from NVS (falling back to customized Kconfig
 * defaults if NVS is empty).
 *
 * Returns true if a valid configuration is ready to connect, or false if the
 * device is unconfigured and should launch the Wi-Fi captive portal.
 */
bool device_config_load(void);

/**
 * Save configuration to NVS flash and update the active in-memory config.
 */
esp_err_t device_config_save(const device_config_t *cfg);

/**
 * Access the currently loaded runtime configuration.
 */
const device_config_t *device_config_get(void);

#ifdef __cplusplus
}
#endif
