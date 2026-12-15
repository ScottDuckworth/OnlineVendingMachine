#include "device_config.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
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

static bool has_required_fields(const device_config_t *cfg)
{
    return cfg->wifi_ssid[0] != '\0' &&
           cfg->wss_url[0] != '\0' &&
           cfg->device_id[0] != '\0' &&
           cfg->auth_token[0] != '\0';
}

bool device_config_load(void)
{
    memset(&s_cfg, 0, sizeof(s_cfg));

    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        uint8_t configured = 0;
        if (nvs_get_u8(h, "configured", &configured) == ESP_OK && configured == 1) {
            read_nvs_str(h, "wifi_ssid", s_cfg.wifi_ssid, sizeof(s_cfg.wifi_ssid));
            read_nvs_str(h, "wifi_pass", s_cfg.wifi_pass, sizeof(s_cfg.wifi_pass));
            read_nvs_str(h, "wss_url", s_cfg.wss_url, sizeof(s_cfg.wss_url));
            read_nvs_str(h, "device_id", s_cfg.device_id, sizeof(s_cfg.device_id));
            read_nvs_str(h, "auth_token", s_cfg.auth_token, sizeof(s_cfg.auth_token));
            nvs_close(h);

            if (has_required_fields(&s_cfg)) {
                ESP_LOGI(TAG, "Loaded runtime configuration from NVS (device=%s)", s_cfg.device_id);
                return true;
            }
        } else {
            nvs_close(h);
        }
    }

    /* Fall back to Kconfig values if the user customized them away from placeholders */
    snprintf(s_cfg.wifi_ssid, sizeof(s_cfg.wifi_ssid), "%s", CONFIG_VENDING_WIFI_SSID);
    snprintf(s_cfg.wifi_pass, sizeof(s_cfg.wifi_pass), "%s", CONFIG_VENDING_WIFI_PASSWORD);
    snprintf(s_cfg.wss_url, sizeof(s_cfg.wss_url), "%s", CONFIG_VENDING_WSS_URL);
    snprintf(s_cfg.device_id, sizeof(s_cfg.device_id), "%s", CONFIG_VENDING_DEVICE_ID);
    snprintf(s_cfg.auth_token, sizeof(s_cfg.auth_token), "%s", CONFIG_VENDING_AUTH_TOKEN);

    bool is_placeholder =
        strcmp(s_cfg.wifi_ssid, "MyWiFi") == 0 ||
        strcmp(s_cfg.auth_token, "change-me") == 0;

    if (!is_placeholder && has_required_fields(&s_cfg)) {
        ESP_LOGI(TAG, "Using compiled Kconfig configuration (device=%s)", s_cfg.device_id);
        return true;
    }

    ESP_LOGW(TAG, "No runtime configuration in NVS — captive portal setup required");
    return false;
}

esp_err_t device_config_save(const device_config_t *cfg)
{
    if (cfg == NULL || !has_required_fields(cfg)) {
        return ESP_ERR_INVALID_ARG;
    }

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }

    err = nvs_set_str(h, "wifi_ssid", cfg->wifi_ssid);
    if (err == ESP_OK) err = nvs_set_str(h, "wifi_pass", cfg->wifi_pass);
    if (err == ESP_OK) err = nvs_set_str(h, "wss_url", cfg->wss_url);
    if (err == ESP_OK) err = nvs_set_str(h, "device_id", cfg->device_id);
    if (err == ESP_OK) err = nvs_set_str(h, "auth_token", cfg->auth_token);
    if (err == ESP_OK) err = nvs_set_u8(h, "configured", 1);
    if (err == ESP_OK) err = nvs_commit(h);

    nvs_close(h);

    if (err == ESP_OK) {
        s_cfg = *cfg;
        ESP_LOGI(TAG, "Saved runtime configuration to NVS (device=%s)", s_cfg.device_id);
    }
    return err;
}

const device_config_t *device_config_get(void)
{
    return &s_cfg;
}
