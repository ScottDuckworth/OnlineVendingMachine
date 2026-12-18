#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DEVICE_CFG_SSID_MAX       33
#define DEVICE_CFG_PASS_MAX       65
#define DEVICE_CFG_WSS_URL_MAX    192
#define DEVICE_CFG_DEVICE_ID_MAX  48
#define DEVICE_CFG_TOKEN_MAX      128

typedef struct {
    char wifi_ssid[DEVICE_CFG_SSID_MAX];
    char wifi_pass[DEVICE_CFG_PASS_MAX];
    char wss_url[DEVICE_CFG_WSS_URL_MAX];
    char device_id[DEVICE_CFG_DEVICE_ID_MAX];
    char auth_token[DEVICE_CFG_TOKEN_MAX];
} device_config_t;

typedef enum {
    DEVICE_CFG_STATE_UNCONFIGURED = 0, /* Needs Captive Portal (missing Wi-Fi) */
    DEVICE_CFG_STATE_WIFI_ONLY,        /* Has Wi-Fi; needs Cloud config via LAN setup */
    DEVICE_CFG_STATE_COMPLETE,         /* Ready for normal low-power operation */
} device_config_state_t;

/**
 * Load runtime configuration from NVS (falling back to customized Kconfig
 * defaults if NVS is empty) and return the current provisioning state.
 */
device_config_state_t device_config_load(void);

/**
 * Save Wi-Fi credentials to NVS, preserving any existing cloud settings
 * (wss_url, device_id, auth_token).
 */
esp_err_t device_config_save_wifi(const char *ssid, const char *pass);

/**
 * Save Cloudflare Worker settings to NVS, preserving existing Wi-Fi credentials.
 *
 * If auth_token is NULL or empty, an existing saved auth_token is kept;
 * if none exists yet, ESP_ERR_INVALID_ARG is returned.
 */
esp_err_t device_config_save_cloud(const char *wss_url, const char *device_id,
                                   const char *auth_token);

/**
 * Format the 4-hex-character MAC suffix (derived from STA MAC) used for
 * "VendingSetup-XXXX".
 */
void device_config_get_id_suffix(char out[5], bool uppercase);

/**
 * Access the currently loaded runtime configuration.
 */
const device_config_t *device_config_get(void);

#ifdef __cplusplus
}
#endif
