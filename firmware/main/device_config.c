#include "device_config.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_mac.h"
#include "nvs.h"
#include "sdkconfig.h"

#define NVS_NAMESPACE "vending_cfg"

static const char *TAG = "device_config";

static device_config_t s_cfg;

static void read_nvs_str(nvs_handle_t h, const char *key, char *out, size_t out_size)
{
    size_t len = out_size;
    if (nvs_get_str(h, key, out, &len) != ESP_OK) {
        out[0] = '\0';
    }
}

static bool has_wifi_fields(const device_config_t *cfg)
{
    return cfg->wifi_ssid[0] != '\0';
}

static bool has_cloud_fields(const device_config_t *cfg)
{
    return cfg->wss_url[0] != '\0' &&
           cfg->device_id[0] != '\0' &&
           cfg->auth_token[0] != '\0';
}

device_config_state_t device_config_load(void)
{
    memset(&s_cfg, 0, sizeof(s_cfg));

    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        read_nvs_str(h, "wifi_ssid", s_cfg.wifi_ssid, sizeof(s_cfg.wifi_ssid));
        read_nvs_str(h, "wifi_pass", s_cfg.wifi_pass, sizeof(s_cfg.wifi_pass));
        read_nvs_str(h, "wss_url", s_cfg.wss_url, sizeof(s_cfg.wss_url));
        read_nvs_str(h, "device_id", s_cfg.device_id, sizeof(s_cfg.device_id));
        read_nvs_str(h, "auth_token", s_cfg.auth_token, sizeof(s_cfg.auth_token));
        nvs_close(h);

        if (has_wifi_fields(&s_cfg) && has_cloud_fields(&s_cfg)) {
            ESP_LOGI(TAG, "Loaded complete configuration from NVS (device=%s)", s_cfg.device_id);
            return DEVICE_CFG_STATE_COMPLETE;
        }
        if (has_wifi_fields(&s_cfg)) {
            ESP_LOGI(TAG, "Loaded Wi-Fi credentials from NVS (SSID=%s); cloud setup pending",
                     s_cfg.wifi_ssid);
            return DEVICE_CFG_STATE_WIFI_ONLY;
        }
    }

    /* Fall back to Kconfig values if the user customized them away from placeholders */
    device_config_t kcfg = { 0 };
    snprintf(kcfg.wifi_ssid, sizeof(kcfg.wifi_ssid), "%s", CONFIG_VENDING_WIFI_SSID);
    snprintf(kcfg.wifi_pass, sizeof(kcfg.wifi_pass), "%s", CONFIG_VENDING_WIFI_PASSWORD);
    snprintf(kcfg.wss_url, sizeof(kcfg.wss_url), "%s", CONFIG_VENDING_WSS_URL);
    snprintf(kcfg.device_id, sizeof(kcfg.device_id), "%s", CONFIG_VENDING_DEVICE_ID);
    snprintf(kcfg.auth_token, sizeof(kcfg.auth_token), "%s", CONFIG_VENDING_AUTH_TOKEN);

    bool is_placeholder =
        strcmp(kcfg.wifi_ssid, "MyWiFi") == 0 ||
        strcmp(kcfg.auth_token, "change-me") == 0;

    if (!is_placeholder && has_wifi_fields(&kcfg) && has_cloud_fields(&kcfg)) {
        s_cfg = kcfg;
        ESP_LOGI(TAG, "Using compiled Kconfig configuration (device=%s)", s_cfg.device_id);
        return DEVICE_CFG_STATE_COMPLETE;
    }

    ESP_LOGW(TAG, "No usable configuration in NVS — captive portal setup required");
    return DEVICE_CFG_STATE_UNCONFIGURED;
}

esp_err_t device_config_save_wifi(const char *ssid, const char *pass)
{
    if (ssid == NULL || ssid[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    if (pass == NULL) {
        pass = "";
    }

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }

    err = nvs_set_str(h, "wifi_ssid", ssid);
    if (err == ESP_OK) err = nvs_set_str(h, "wifi_pass", pass);
    if (err == ESP_OK) err = nvs_set_u8(h, "configured", 1);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);

    if (err == ESP_OK) {
        snprintf(s_cfg.wifi_ssid, sizeof(s_cfg.wifi_ssid), "%s", ssid);
        snprintf(s_cfg.wifi_pass, sizeof(s_cfg.wifi_pass), "%s", pass);
        ESP_LOGI(TAG, "Saved Wi-Fi credentials to NVS (SSID=%s)", s_cfg.wifi_ssid);
    }
    return err;
}

esp_err_t device_config_save_cloud(const char *wss_url, const char *device_id,
                                   const char *auth_token)
{
    if (wss_url == NULL || wss_url[0] == '\0' ||
        device_id == NULL || device_id[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }

    const char *effective_token =
        (auth_token != NULL && auth_token[0] != '\0') ? auth_token : s_cfg.auth_token;
    if (effective_token[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }

    err = nvs_set_str(h, "wss_url", wss_url);
    if (err == ESP_OK) err = nvs_set_str(h, "device_id", device_id);
    if (err == ESP_OK) err = nvs_set_str(h, "auth_token", effective_token);
    if (err == ESP_OK) err = nvs_set_u8(h, "configured", 1);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);

    if (err == ESP_OK) {
        snprintf(s_cfg.wss_url, sizeof(s_cfg.wss_url), "%s", wss_url);
        snprintf(s_cfg.device_id, sizeof(s_cfg.device_id), "%s", device_id);
        if (effective_token != s_cfg.auth_token) {
            snprintf(s_cfg.auth_token, sizeof(s_cfg.auth_token), "%s", effective_token);
        }
        ESP_LOGI(TAG, "Saved cloud configuration to NVS (device=%s)", s_cfg.device_id);
    }
    return err;
}

void device_config_get_id_suffix(char out[5], bool uppercase)
{
    uint8_t mac[6] = { 0 };
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(out, 5, uppercase ? "%02X%02X" : "%02x%02x", mac[4], mac[5]);
}

const device_config_t *device_config_get(void)
{
    return &s_cfg;
}
