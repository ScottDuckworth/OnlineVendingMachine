#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "battery_adc.h"
#include "captive_portal.h"
#include "device_config.h"
#include "driver/gpio.h"
#include "driver/usb_serial_jtag.h"
#include "esp_attr.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_pm.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_wifi.h"
#if CONFIG_SOC_WIFI_HE_SUPPORT
#include "esp_wifi_he.h"
#endif
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "hall_sensor.h"
#include "ir_sensor.h"
#include "local_setup.h"
#include "nvs_flash.h"
#include "sdkconfig.h"
#include "solenoid.h"
#include "ws_client.h"

#define WIFI_CONNECTED_BIT           BIT0
#define SETUP_BUTTON_GPIO            GPIO_NUM_9  /* On-board BOOT button on XIAO ESP32-C6 (active LOW) */
#define XIAO_USER_LED_GPIO           GPIO_NUM_15 /* Built-in yellow user LED (active LOW) */
#define SETUP_LOCAL_HOLD_MS          2000        /* 2s hold -> Stage 2 Local Setup Mode */
#define SETUP_PORTAL_HOLD_MS         6000        /* 6s hold -> Stage 1 Captive Portal */
#define SETUP_WIFI_CONNECT_TIMEOUT_MS 30000      /* 30s fallback to Captive Portal in setup mode */
#define USB_DETECT_WINDOW_MS         1500        /* Wait up to 1.5s for USB host enumeration on boot */
#define USB_POLL_INTERVAL_MS         2000        /* Check every 2s while USB is connected */
#define RF_SWITCH_EN_GPIO            GPIO_NUM_3  /* XIAO ESP32-C6 RF switch power enable (LOW = enabled) */
#define RF_ANT_SELECT_GPIO           GPIO_NUM_14 /* XIAO ESP32-C6 antenna select (LOW = internal, HIGH = U.FL) */
#define RTC_FORCE_PORTAL_MAGIC       0x56454E44U /* "VEND" -> Stage 1 Captive Portal */
#define RTC_FORCE_LOCAL_SETUP_MAGIC  0x56454E4CU /* "VENL" -> Stage 2 Local Setup */

static const char *TAG = "vending_main";

static EventGroupHandle_t s_wifi_event_group = NULL;
static SemaphoreHandle_t s_boot_btn_sem = NULL;
#if CONFIG_PM_ENABLE
static esp_pm_lock_handle_t s_usb_pm_lock = NULL;
#endif
static bool s_enable_itwt_on_ip = false;

/* Survives esp_restart() so runtime BOOT holds or Wi-Fi timeouts cleanly enter setup mode */
static RTC_NOINIT_ATTR uint32_t s_rtc_boot_action_magic;

typedef enum {
    BOOT_ACTION_NONE = 0,
    BOOT_ACTION_LOCAL_SETUP,    /* Held 2s–6s */
    BOOT_ACTION_CAPTIVE_PORTAL, /* Held >= 6s */
} boot_action_t;

#if CONFIG_SOC_WIFI_HE_SUPPORT && CONFIG_VENDING_ITWT_ENABLE
static bool s_itwt_active = false;
static uint8_t s_itwt_flow_id = 0;

static void start_itwt_negotiation(void)
{
    wifi_itwt_setup_config_t twt_cfg = {
        .setup_cmd = TWT_REQUEST,
        .trigger = 1,
        .flow_type = 0, /* 0: Announced iTWT */
        .flow_id = 0,
        .wake_invl_expn = CONFIG_VENDING_ITWT_WAKE_INVL_EXPN,
        .wake_duration_unit = 0, /* 0: units of 256 us */
        .min_wake_dura = CONFIG_VENDING_ITWT_MIN_WAKE_DURA,
        .wake_invl_mant = CONFIG_VENDING_ITWT_WAKE_INVL_MANT,
        .twt_id = 1,
        .timeout_time_ms = 5000,
    };

    esp_err_t err = esp_wifi_sta_itwt_setup(&twt_cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Wi-Fi 6 iTWT setup request unavailable (%s); using WIFI_PS_MIN_MODEM fallback",
                 esp_err_to_name(err));
    } else {
        uint64_t interval_us = (uint64_t)twt_cfg.wake_invl_mant << twt_cfg.wake_invl_expn;
        ESP_LOGI(TAG, "Requested Wi-Fi 6 iTWT (interval=%" PRIu64 " ms, min_wake=%u ms)",
                 interval_us / 1000ULL, (unsigned)((twt_cfg.min_wake_dura * 256U) / 1000U));
    }
}
#endif

void vending_itwt_suspend(uint32_t duration_ms)
{
#if CONFIG_SOC_WIFI_HE_SUPPORT && CONFIG_VENDING_ITWT_ENABLE
    if (!s_itwt_active) {
        return;
    }
    esp_err_t err = esp_wifi_sta_itwt_suspend(s_itwt_flow_id, (int)duration_ms);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_sta_itwt_suspend(%" PRIu32 " ms) failed: %s",
                 duration_ms, esp_err_to_name(err));
    }
#else
    (void)duration_ms;
#endif
}

static void init_xiao_c6_rf_switch(void)
{
    gpio_config_t rf_cfg = {
        .pin_bit_mask = (1ULL << RF_SWITCH_EN_GPIO) | (1ULL << RF_ANT_SELECT_GPIO),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&rf_cfg));
    gpio_set_level(RF_SWITCH_EN_GPIO, 0); /* Enable RF switch */
#if CONFIG_VENDING_USE_EXTERNAL_ANTENNA
    gpio_set_level(RF_ANT_SELECT_GPIO, 1); /* External U.FL antenna */
    ESP_LOGI(TAG, "XIAO ESP32-C6 RF switch enabled (external U.FL antenna)");
#else
    gpio_set_level(RF_ANT_SELECT_GPIO, 0); /* Internal ceramic antenna */
    ESP_LOGI(TAG, "XIAO ESP32-C6 RF switch enabled (internal ceramic antenna)");
#endif
}

static boot_action_t measure_boot_button_hold(void)
{
    if (gpio_get_level(SETUP_BUTTON_GPIO) != 0) {
        return BOOT_ACTION_NONE;
    }

    gpio_config_t led_cfg = {
        .pin_bit_mask = (1ULL << XIAO_USER_LED_GPIO),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&led_cfg);
    gpio_set_level(XIAO_USER_LED_GPIO, 1); /* OFF (active LOW) */

    ESP_LOGI(TAG, "BOOT button held — 2s for Local Setup, 6s for Wi-Fi Captive Portal...");
    bool reached_local = false;
    for (int elapsed = 0; elapsed < SETUP_PORTAL_HOLD_MS; elapsed += 50) {
        vTaskDelay(pdMS_TO_TICKS(50));
        if (gpio_get_level(SETUP_BUTTON_GPIO) != 0) {
            gpio_set_level(XIAO_USER_LED_GPIO, 1);
            return reached_local ? BOOT_ACTION_LOCAL_SETUP : BOOT_ACTION_NONE;
        }
        if (!reached_local && elapsed + 50 >= SETUP_LOCAL_HOLD_MS) {
            reached_local = true;
            gpio_set_level(XIAO_USER_LED_GPIO, 0); /* Solid ON: release now for Local Setup */
            ESP_LOGI(TAG, "2s reached (release for Local Setup, or keep holding to 6s for Captive Portal)");
        }
    }

    /* Fast blink 3 times to confirm Captive Portal trigger */
    for (int i = 0; i < 3; i++) {
        gpio_set_level(XIAO_USER_LED_GPIO, 1);
        vTaskDelay(pdMS_TO_TICKS(80));
        gpio_set_level(XIAO_USER_LED_GPIO, 0);
        vTaskDelay(pdMS_TO_TICKS(80));
    }
    gpio_set_level(XIAO_USER_LED_GPIO, 1);
    return BOOT_ACTION_CAPTIVE_PORTAL;
}

static void IRAM_ATTR boot_button_isr(void *arg)
{
    (void)arg;
    BaseType_t higher_prio_woken = pdFALSE;
    if (s_boot_btn_sem != NULL) {
        xSemaphoreGiveFromISR(s_boot_btn_sem, &higher_prio_woken);
    }
    if (higher_prio_woken) {
        portYIELD_FROM_ISR();
    }
}

static void boot_button_monitor_task(void *arg)
{
    (void)arg;
    while (true) {
        if (xSemaphoreTake(s_boot_btn_sem, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        boot_action_t action = measure_boot_button_hold();
        if (action == BOOT_ACTION_LOCAL_SETUP) {
            ESP_LOGI(TAG, "Rebooting into Stage 2 Local Setup (http://vending.local)...");
            s_rtc_boot_action_magic = RTC_FORCE_LOCAL_SETUP_MAGIC;
            esp_restart();
        } else if (action == BOOT_ACTION_CAPTIVE_PORTAL) {
            ESP_LOGI(TAG, "Rebooting into Stage 1 Wi-Fi Captive Portal...");
            s_rtc_boot_action_magic = RTC_FORCE_PORTAL_MAGIC;
            esp_restart();
        }
    }
}

static void start_boot_button_monitor(void)
{
    s_boot_btn_sem = xSemaphoreCreateBinary();
    if (s_boot_btn_sem == NULL) {
        return;
    }

    gpio_config_t btn_cfg = {
        .pin_bit_mask = (1ULL << SETUP_BUTTON_GPIO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_NEGEDGE,
    };
    ESP_ERROR_CHECK(gpio_config(&btn_cfg));

    /* Allow pressing BOOT (GPIO9 LOW) to wake the ESP32-C6 from Automatic Light Sleep */
    esp_err_t wake_err = gpio_wakeup_enable(SETUP_BUTTON_GPIO, GPIO_INTR_LOW_LEVEL);
    if (wake_err == ESP_OK) {
        esp_sleep_enable_gpio_wakeup();
    }

    esp_err_t isr_err = gpio_install_isr_service(0);
    if (isr_err != ESP_OK && isr_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "gpio_install_isr_service failed: %s", esp_err_to_name(isr_err));
        return;
    }
    ESP_ERROR_CHECK(gpio_isr_handler_add(SETUP_BUTTON_GPIO, boot_button_isr, NULL));

    xTaskCreate(boot_button_monitor_task, "boot_btn_mon", 2560, NULL, 3, NULL);
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    (void)arg;
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGW(TAG, "Wi-Fi disconnected — reconnecting");
#if CONFIG_SOC_WIFI_HE_SUPPORT && CONFIG_VENDING_ITWT_ENABLE
        s_itwt_active = false;
#endif
        xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
        esp_wifi_connect();
#if CONFIG_SOC_WIFI_HE_SUPPORT && CONFIG_VENDING_ITWT_ENABLE
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_ITWT_SETUP) {
        wifi_event_sta_itwt_setup_t *setup = (wifi_event_sta_itwt_setup_t *)event_data;
        if (setup->status == 1) {
            s_itwt_active = true;
            s_itwt_flow_id = setup->config.flow_id;
            uint64_t interval_us = (uint64_t)setup->config.wake_invl_mant << setup->config.wake_invl_expn;
            ESP_LOGI(TAG, "Wi-Fi 6 iTWT active (flow_id=%u, interval=%" PRIu64 " ms)",
                     s_itwt_flow_id, interval_us / 1000ULL);
        } else {
            s_itwt_active = false;
            ESP_LOGW(TAG, "Wi-Fi 6 iTWT rejected/unsupported (status=%d, reason=%u); falling back to WIFI_PS_MIN_MODEM",
                     (int)setup->status, (unsigned)setup->reason);
        }
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_ITWT_TEARDOWN) {
        wifi_event_sta_itwt_teardown_t *td = (wifi_event_sta_itwt_teardown_t *)event_data;
        s_itwt_active = false;
        ESP_LOGW(TAG, "Wi-Fi 6 iTWT torn down (flow_id=%u, status=%d)", td->flow_id, (int)td->status);
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_ITWT_SUSPEND) {
        wifi_event_sta_itwt_suspend_t *susp = (wifi_event_sta_itwt_suspend_t *)event_data;
        ESP_LOGD(TAG, "Wi-Fi 6 iTWT suspend event (status=%d, bitmap=0x%02x)",
                 (int)susp->status, susp->flow_id_bitmap);
#endif
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        ESP_LOGI(TAG, "Got IP: " IPSTR, IP2STR(&event->ip_info.ip));
        xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
        ws_client_on_wifi_connected();
#if CONFIG_SOC_WIFI_HE_SUPPORT && CONFIG_VENDING_ITWT_ENABLE
        if (s_enable_itwt_on_ip) {
            start_itwt_negotiation();
        }
#endif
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

#if CONFIG_PM_ENABLE
static void usb_sleep_guard_task(void *arg)
{
    (void)arg;
    bool usb_seen = false;
    for (int elapsed = 0; elapsed < USB_DETECT_WINDOW_MS; elapsed += 100) {
        if (usb_serial_jtag_is_connected()) {
            usb_seen = true;
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }

    if (usb_seen) {
        ESP_LOGI(TAG, "USB Serial/JTAG host detected — Automatic Light Sleep paused until USB disconnects");
        while (usb_serial_jtag_is_connected()) {
            vTaskDelay(pdMS_TO_TICKS(USB_POLL_INTERVAL_MS));
        }
        ESP_LOGI(TAG, "USB host disconnected — Automatic Light Sleep enabled");
    }

    if (s_usb_pm_lock != NULL) {
        esp_pm_lock_release(s_usb_pm_lock);
    }
    vTaskDelete(NULL);
}

static void start_usb_sleep_guard(void)
{
    if (esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "usb_host", &s_usb_pm_lock) != ESP_OK) {
        s_usb_pm_lock = NULL;
        return;
    }
    if (esp_pm_lock_acquire(s_usb_pm_lock) != ESP_OK) {
        return;
    }
    if (xTaskCreate(usb_sleep_guard_task, "usb_pm_guard", 2560, NULL, 2, NULL) != pdPASS) {
        esp_pm_lock_release(s_usb_pm_lock);
    }
}
#endif

static void init_wifi_sta(const device_config_t *dev_cfg, bool enable_itwt)
{
    s_enable_itwt_on_ip = enable_itwt;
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

    if (enable_itwt) {
        /* Enable minimum modem power save for automatic light sleep between DTIM beacons */
        ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_MIN_MODEM));
    } else {
        /* Keep radio responsive while operator interacts with Stage 2 local setup page */
        ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    }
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
    /* 1. Initialize hardware outputs LOW immediately on boot + XIAO ESP32-C6 RF switch */
    init_xiao_c6_rf_switch();
    ESP_ERROR_CHECK(solenoid_init());
    ESP_ERROR_CHECK(hall_sensor_init());
    ESP_ERROR_CHECK(ir_sensor_init());
    ESP_ERROR_CHECK(battery_adc_init());

    /* 2. Initialize NVS */
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    /* 3. Check one-shot RTC boot action (from runtime BOOT button hold or Wi-Fi setup fallback) */
    boot_action_t boot_action = BOOT_ACTION_NONE;
    if (esp_reset_reason() == ESP_RST_SW) {
        if (s_rtc_boot_action_magic == RTC_FORCE_PORTAL_MAGIC) {
            boot_action = BOOT_ACTION_CAPTIVE_PORTAL;
        } else if (s_rtc_boot_action_magic == RTC_FORCE_LOCAL_SETUP_MAGIC) {
            boot_action = BOOT_ACTION_LOCAL_SETUP;
        }
    }
    s_rtc_boot_action_magic = 0;

    /* 4. Load runtime config state */
    device_config_state_t cfg_state = device_config_load();

    /* Stage 1: Wi-Fi Captive Portal */
    if (cfg_state == DEVICE_CFG_STATE_UNCONFIGURED ||
        boot_action == BOOT_ACTION_CAPTIVE_PORTAL) {
        ESP_LOGI(TAG, "Entering Stage 1: Wi-Fi Captive Portal setup mode");
        captive_portal_run();
        return;
    }

    const device_config_t *dev_cfg = device_config_get();

    /* Stage 2: Local Setup Page on LAN */
    if (cfg_state == DEVICE_CFG_STATE_WIFI_ONLY || boot_action == BOOT_ACTION_LOCAL_SETUP) {
        ESP_LOGI(TAG, "Entering Stage 2: Connecting to Wi-Fi (SSID=%s) for local setup...",
                 dev_cfg->wifi_ssid);
        init_wifi_sta(dev_cfg, false);

        EventBits_t bits = xEventGroupWaitBits(
            s_wifi_event_group,
            WIFI_CONNECTED_BIT,
            pdFALSE,
            pdTRUE,
            pdMS_TO_TICKS(SETUP_WIFI_CONNECT_TIMEOUT_MS));

        if ((bits & WIFI_CONNECTED_BIT) == 0) {
            ESP_LOGW(TAG, "Wi-Fi connection timed out after %d s — falling back to Captive Portal",
                     SETUP_WIFI_CONNECT_TIMEOUT_MS / 1000);
            s_rtc_boot_action_magic = RTC_FORCE_PORTAL_MAGIC;
            esp_restart();
            return;
        }

        local_setup_run();
        return;
    }

    /* Normal Low-Power Mode (Stage 2 HTTP server & mDNS are completely off) */
    start_boot_button_monitor();
#if CONFIG_PM_ENABLE
    /* Hold NO_LIGHT_SLEEP while checking for a USB host (runs in parallel with Wi-Fi connect) */
    start_usb_sleep_guard();
#endif
    init_power_management();
    init_wifi_sta(dev_cfg, true);
    ESP_LOGI(TAG, "Waiting for Wi-Fi connection (SSID=%s)...", dev_cfg->wifi_ssid);
    xEventGroupWaitBits(s_wifi_event_group, WIFI_CONNECTED_BIT, pdFALSE, pdTRUE, portMAX_DELAY);

    /* Sync wall-clock time via SNTP for TLS cert validation */
    init_sntp();

    /* Start secure WebSocket client (event-driven; app_main returns to idle cleanly) */
    ESP_ERROR_CHECK(ws_client_start());
    ESP_LOGI(TAG, "QR Vending Controller ready (device=%s)", dev_cfg->device_id);
}
