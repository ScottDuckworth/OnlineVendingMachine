#include <stdbool.h>
#include <string.h>

#include "battery_adc.h"
#include "captive_portal.h"
#include "device_config.h"
#include "driver/gpio.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_pm.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "hall_sensor.h"
#include "nvs_flash.h"
#include "sdkconfig.h"
#include "solenoid.h"
#include "ws_client.h"

#define WIFI_CONNECTED_BIT   BIT0
#define SETUP_BUTTON_GPIO    GPIO_NUM_9 /* On-board BOOT button on XIAO ESP32-C3 (active LOW) */
#define SETUP_HOLD_MS        2000

static const char *TAG = "vending_main";

static EventGroupHandle_t s_wifi_event_group = NULL;

static bool boot_button_held_for_setup(void)
{
    gpio_config_t btn_cfg = {
        .pin_bit_mask = (1ULL << SETUP_BUTTON_GPIO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&btn_cfg);

    if (gpio_get_level(SETUP_BUTTON_GPIO) != 0) {
        return false;
    }

    ESP_LOGI(TAG, "BOOT button detected — hold 2s to enter Wi-Fi setup portal...");
    for (int elapsed = 0; elapsed < SETUP_HOLD_MS; elapsed += 50) {
        vTaskDelay(pdMS_TO_TICKS(50));
        if (gpio_get_level(SETUP_BUTTON_GPIO) != 0) {
            return false;
        }
    }
    return true;
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    (void)arg;
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGW(TAG, "Wi-Fi disconnected — reconnecting");
        xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
        esp_wifi_connect();
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        ESP_LOGI(TAG, "Got IP: " IPSTR, IP2STR(&event->ip_info.ip));
        xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
    }
}

static void init_power_management(void)
{
#if CONFIG_PM_ENABLE
    esp_pm_config_t pm_cfg = {
        .max_freq_mhz = 160,
        .min_freq_mhz = 40,
#if CONFIG_FREERTOS_USE_TICKLESS_IDLE
        .light_sleep_enable = true,
#else
        .light_sleep_enable = false,
#endif
    };
    esp_err_t err = esp_pm_configure(&pm_cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_pm_configure failed: %s", esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "Power management configured (160/40 MHz, automatic light sleep)");
    }
#endif
}

static void init_wifi_sta(const device_config_t *dev_cfg)
{
    s_wifi_event_group = xEventGroupCreate();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL));

    wifi_config_t wifi_cfg = { 0 };
    strncpy((char *)wifi_cfg.sta.ssid, dev_cfg->wifi_ssid, sizeof(wifi_cfg.sta.ssid) - 1);
    strncpy((char *)wifi_cfg.sta.password, dev_cfg->wifi_pass, sizeof(wifi_cfg.sta.password) - 1);
    wifi_cfg.sta.threshold.authmode =
        (dev_cfg->wifi_pass[0] != '\0') ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    wifi_cfg.sta.pmf_cfg.capable = true;
    wifi_cfg.sta.pmf_cfg.required = false;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());

    /* Enable minimum modem power save for automatic light sleep between DTIM beacons */
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_MIN_MODEM));
}

static void init_sntp(void)
{
    esp_sntp_config_t sntp_cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    esp_err_t err = esp_netif_sntp_init(&sntp_cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "SNTP init failed: %s", esp_err_to_name(err));
        return;
    }

    /* Wait briefly for time sync so TLS certificate validity checks succeed */
    if (esp_netif_sntp_sync_wait(pdMS_TO_TICKS(10000)) == ESP_OK) {
        ESP_LOGI(TAG, "SNTP time synchronized");
    } else {
        ESP_LOGW(TAG, "SNTP sync timed out; continuing");
    }
}

void app_main(void)
{
    /* 1. Initialize hardware outputs LOW immediately on boot */
    ESP_ERROR_CHECK(solenoid_init());
    ESP_ERROR_CHECK(hall_sensor_init());
    ESP_ERROR_CHECK(battery_adc_init());

    /* 2. Initialize NVS */
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    /* 3. Load runtime config from NVS, or launch Wi-Fi Captive Portal if unconfigured / BOOT held */
    bool has_config = device_config_load();
    if (!has_config || boot_button_held_for_setup()) {
        ESP_LOGI(TAG, "Entering Wi-Fi Captive Portal setup mode");
        captive_portal_run();
        return;
    }

    const device_config_t *dev_cfg = device_config_get();

    /* 4. Enable DFS + Automatic Light Sleep */
    init_power_management();

    /* 5. Connect to Wi-Fi */
    init_wifi_sta(dev_cfg);
    ESP_LOGI(TAG, "Waiting for Wi-Fi connection (SSID=%s)...", dev_cfg->wifi_ssid);
    xEventGroupWaitBits(s_wifi_event_group, WIFI_CONNECTED_BIT, pdFALSE, pdTRUE, portMAX_DELAY);

    /* 6. Sync wall-clock time via SNTP for TLS cert validation */
    init_sntp();

    /* 7. Start secure WebSocket client (event-driven; app_main returns to idle cleanly) */
    ESP_ERROR_CHECK(ws_client_start());
    ESP_LOGI(TAG, "QR Vending Controller ready (device=%s)", dev_cfg->device_id);
}
