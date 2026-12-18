#include "local_setup.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "battery_adc.h"
#include "device_config.h"
#include "driver/gpio.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "http_utils.h"
#include "mdns.h"

#define LOCAL_SETUP_TIMEOUT_US   (15ULL * 60ULL * 1000ULL * 1000ULL) /* 15 minutes */
#define LOCAL_SETUP_REBOOT_US    (1500ULL * 1000ULL)                 /* 1.5 seconds */
#define MAX_POST_BODY_LEN        1536
#define XIAO_USER_LED_GPIO       GPIO_NUM_15 /* Built-in yellow user LED (active LOW) */

static const char *TAG = "local_setup";

static httpd_handle_t s_server = NULL;
static esp_timer_handle_t s_timeout_timer = NULL;
static esp_timer_handle_t s_reboot_timer = NULL;

#define LOCAL_SETUP_MDNS_HOST    "vending"
static char s_ip_str[20] = "unknown";

static void reset_timeout_timer(void)
{
    if (s_timeout_timer != NULL) {
        esp_timer_stop(s_timeout_timer);
        esp_timer_start_once(s_timeout_timer, LOCAL_SETUP_TIMEOUT_US);
    }
}

static void timeout_cb(void *arg)
{
    (void)arg;
    ESP_LOGW(TAG, "Local setup timed out after 15 minutes — entering deep sleep to save battery");
    gpio_set_level(XIAO_USER_LED_GPIO, 1); /* LED OFF (active LOW) */
    if (s_server != NULL) {
        httpd_stop(s_server);
        s_server = NULL;
    }
    mdns_free();
    esp_wifi_stop();
    esp_deep_sleep_start();
}

static void reboot_cb(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "Restarting into normal low-power mode...");
    gpio_set_level(XIAO_USER_LED_GPIO, 1); /* LED OFF (active LOW) */
    mdns_free();
    esp_restart();
}

static esp_err_t send_setup_page(httpd_req_t *req, const char *error_msg)
{
    const device_config_t *cur = device_config_get();

    const char *prefill_url =
        (strstr(cur->wss_url, ".example.workers.dev") != NULL) ? "" : cur->wss_url;
    const char *prefill_id = (cur->device_id[0] != '\0') ? cur->device_id : "box1";
    bool has_token = (cur->auth_token[0] != '\0' && strcmp(cur->auth_token, "change-me") != 0);

    char esc_ssid[DEVICE_CFG_SSID_MAX * 2];
    char esc_url[DEVICE_CFG_WSS_URL_MAX * 2];
    char esc_id[DEVICE_CFG_DEVICE_ID_MAX * 2];
    char esc_err[256];

    http_html_escape(cur->wifi_ssid, esc_ssid, sizeof(esc_ssid));
    http_html_escape(prefill_url, esc_url, sizeof(esc_url));
    http_html_escape(prefill_id, esc_id, sizeof(esc_id));
    http_html_escape(error_msg != NULL ? error_msg : "", esc_err, sizeof(esc_err));

    char banner[320] = "";
    if (esc_err[0] != '\0') {
        snprintf(banner, sizeof(banner), "<div class='err'>%s</div>", esc_err);
    }

    char vbat_str[24] = "N/A";
    float vbat = 0.0f;
    if (battery_adc_read_volts(&vbat) == ESP_OK) {
        snprintf(vbat_str, sizeof(vbat_str), "%.2f V", (double)vbat);
    }

    const char *token_req = has_token ? "" : "required";
    const char *token_placeholder = has_token
        ? "Saved (leave blank to keep current token)"
        : "Matches DEVICE_AUTH_TOKEN in Cloudflare";

    char *html = malloc(5120);
    if (html == NULL) {
        httpd_resp_send_500(req);
        return ESP_ERR_NO_MEM;
    }

    int len = snprintf(
        html, 5120,
        "<!doctype html><html><head><meta charset='utf-8'>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<title>Vending Controller Setup</title>"
        "<style>"
        "body{font-family:-apple-system,system-ui,sans-serif;background:#f4f6fb;margin:0;padding:18px;color:#14171f;}"
        ".card{max-width:480px;margin:0 auto;background:#fff;border-radius:16px;padding:22px;"
        "box-shadow:0 8px 24px rgba(0,0,0,.07);}"
        "h1{font-size:20px;margin:0 0 6px;}p{font-size:14px;color:#5a6475;margin:0 0 14px;}"
        ".status{background:#f8fafc;border:1px solid #e2e8f0;border-radius:10px;padding:10px 12px;"
        "font-size:12px;color:#475569;margin-bottom:16px;line-height:1.5;}"
        ".err{background:#fef2f2;border:1px solid #fecaca;color:#b91c1c;border-radius:10px;"
        "padding:10px 12px;font-size:13px;margin-bottom:14px;}"
        "label{display:block;font-size:13px;font-weight:600;margin:12px 0 5px;}"
        "input{width:100%%;box-sizing:border-box;padding:11px 12px;border:1px solid #d5dbe6;"
        "border-radius:10px;font-size:15px;}"
        "button{width:100%%;margin-top:18px;padding:13px;border:none;border-radius:12px;"
        "background:#15803d;color:#fff;font-size:16px;font-weight:600;cursor:pointer;}"
        ".hint{font-size:12px;color:#6b7280;margin-top:4px;}"
        "details{margin-top:20px;border-top:1px solid #e5e7eb;padding-top:14px;}"
        "summary{font-size:14px;font-weight:600;color:#334155;cursor:pointer;}"
        ".sec-btn{background:#334155;}"
        "</style></head><body><div class='card'>"
        "<h1>Cloudflare Setup</h1>"
        "<p>Paste your Cloudflare Worker details below, then save to start normal low-power operation.</p>"
        "<div class='status'><strong>Device:</strong> %s.local (%s)<br>"
        "<strong>Wi-Fi:</strong> %s &bull; <strong>Battery:</strong> %s</div>"
        "%s"
        "<form method='POST' action='/save'>"
        "<label>Cloudflare Worker URL</label>"
        "<input name='url' required maxlength='190' value='%s' "
        "placeholder='https://qr-vending-controller.your-name.workers.dev'>"
        "<div class='hint'>https:// or wss:// both work</div>"
        "<label>Device ID</label>"
        "<input name='device_id' required maxlength='47' value='%s' placeholder='box1'>"
        "<label>Device Auth Token</label>"
        "<input name='token' type='password' %s maxlength='127' placeholder='%s'>"
        "<button type='submit'>Save &amp; Reboot</button>"
        "</form>"
        "<details><summary>Change Wi-Fi Network</summary>"
        "<form method='POST' action='/save-wifi'>"
        "<label>Wi-Fi Network Name (2.4 GHz)</label>"
        "<input name='ssid' required maxlength='32' value='%s'>"
        "<label>Wi-Fi Password</label>"
        "<input name='pass' type='password' maxlength='64' placeholder='Wi-Fi password (blank if open)'>"
        "<button class='sec-btn' type='submit'>Save Wi-Fi &amp; Reboot</button>"
        "</form></details>"
        "</div></body></html>",
        LOCAL_SETUP_MDNS_HOST, s_ip_str, esc_ssid, vbat_str, banner,
        esc_url, esc_id, token_req, token_placeholder, esc_ssid);

    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_send(req, html, len > 0 ? len : HTTPD_RESP_USE_STRLEN);
    free(html);
    return err;
}

static esp_err_t send_saved_page(httpd_req_t *req, const char *title, const char *message)
{
    char html[1024];
    int len = snprintf(
        html, sizeof(html),
        "<!doctype html><html><head><meta charset='utf-8'>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<title>%s</title>"
        "<style>body{font-family:-apple-system,system-ui,sans-serif;background:#f4f6fb;"
        "display:flex;align-items:center;justify-content:center;min-height:100vh;margin:0;padding:20px;}"
        ".card{max-width:420px;background:#fff;border-radius:16px;padding:26px;text-align:center;"
        "box-shadow:0 8px 24px rgba(0,0,0,.07);}h1{color:#15803d;margin:0 0 10px;font-size:22px;}"
        "p{color:#5a6475;font-size:15px;margin:0;line-height:1.45;}</style></head><body><div class='card'>"
        "<h1>%s</h1><p>%s</p></div></body></html>",
        title, title, message);

    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, html, len > 0 ? len : HTTPD_RESP_USE_STRLEN);
}

static esp_err_t handle_get_root(httpd_req_t *req)
{
    reset_timeout_timer();
    return send_setup_page(req, NULL);
}

static esp_err_t handle_post_save(httpd_req_t *req)
{
    reset_timeout_timer();

    char *body = http_read_post_body(req, MAX_POST_BODY_LEN);
    if (body == NULL) {
        return ESP_FAIL;
    }

    char wss_url[DEVICE_CFG_WSS_URL_MAX];
    char device_id[DEVICE_CFG_DEVICE_ID_MAX];
    char auth_token[DEVICE_CFG_TOKEN_MAX];

    http_extract_form_field(body, "url", wss_url, sizeof(wss_url));
    http_extract_form_field(body, "device_id", device_id, sizeof(device_id));
    http_extract_form_field(body, "token", auth_token, sizeof(auth_token));
    free(body);

    http_normalize_wss_url(wss_url, sizeof(wss_url));

    esp_err_t err = device_config_save_cloud(wss_url, device_id, auth_token);
    memset(auth_token, 0, sizeof(auth_token));
    if (err != ESP_OK) {
        return send_setup_page(req, "Please fill in Worker URL, Device ID, and Device Auth Token.");
    }

    send_saved_page(
        req,
        "Configuration Saved!",
        "The vending controller is rebooting into normal low-power mode and connecting to "
        "your Cloudflare Worker. This setup page will now shut off to save battery.");

    if (s_timeout_timer != NULL) {
        esp_timer_stop(s_timeout_timer);
    }
    esp_timer_start_once(s_reboot_timer, LOCAL_SETUP_REBOOT_US);
    return ESP_OK;
}

static esp_err_t handle_post_save_wifi(httpd_req_t *req)
{
    reset_timeout_timer();

    char *body = http_read_post_body(req, MAX_POST_BODY_LEN);
    if (body == NULL) {
        return ESP_FAIL;
    }

    char ssid[DEVICE_CFG_SSID_MAX];
    char pass[DEVICE_CFG_PASS_MAX];
    http_extract_form_field(body, "ssid", ssid, sizeof(ssid));
    http_extract_form_field(body, "pass", pass, sizeof(pass));
    free(body);

    if (ssid[0] == '\0') {
        return send_setup_page(req, "Wi-Fi network name cannot be empty.");
    }

    esp_err_t err = device_config_save_wifi(ssid, pass);
    memset(pass, 0, sizeof(pass));
    if (err != ESP_OK) {
        return send_setup_page(req, "Failed to save Wi-Fi credentials.");
    }

    send_saved_page(
        req,
        "Wi-Fi Settings Saved!",
        "The vending controller is rebooting to connect to your updated Wi-Fi network.");

    if (s_timeout_timer != NULL) {
        esp_timer_stop(s_timeout_timer);
    }
    esp_timer_start_once(s_reboot_timer, LOCAL_SETUP_REBOOT_US);
    return ESP_OK;
}

static esp_err_t handle_404(httpd_req_t *req, httpd_err_code_t err)
{
    (void)err;
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "/");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, NULL, 0);
}

void local_setup_run(void)
{
    esp_netif_t *sta_netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (sta_netif != NULL) {
        esp_netif_ip_info_t ip_info;
        if (esp_netif_get_ip_info(sta_netif, &ip_info) == ESP_OK) {
            snprintf(s_ip_str, sizeof(s_ip_str), IPSTR, IP2STR(&ip_info.ip));
        }
    }

    /* Start mDNS so operators can open http://vending.local */
    esp_err_t mdns_err = mdns_init();
    if (mdns_err == ESP_OK) {
        mdns_hostname_set(LOCAL_SETUP_MDNS_HOST);
        mdns_instance_name_set("QR Vending Controller");
        mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0);
    } else {
        ESP_LOGW(TAG, "mDNS init failed (%s); use IP address directly", esp_err_to_name(mdns_err));
    }

    /* Create timers for 15-min battery safety timeout and post-save reboot */
    esp_timer_create_args_t timeout_args = {
        .callback = timeout_cb,
        .name = "local_setup_timeout",
        .dispatch_method = ESP_TIMER_TASK,
    };
    ESP_ERROR_CHECK(esp_timer_create(&timeout_args, &s_timeout_timer));
    ESP_ERROR_CHECK(esp_timer_start_once(s_timeout_timer, LOCAL_SETUP_TIMEOUT_US));

    esp_timer_create_args_t reboot_args = {
        .callback = reboot_cb,
        .name = "local_setup_reboot",
        .dispatch_method = ESP_TIMER_TASK,
    };
    ESP_ERROR_CHECK(esp_timer_create(&reboot_args, &s_reboot_timer));

    /* Start HTTP setup server */
    httpd_config_t http_cfg = HTTPD_DEFAULT_CONFIG();
    http_cfg.lru_purge_enable = true;
    http_cfg.stack_size = 6144;
    ESP_ERROR_CHECK(httpd_start(&s_server, &http_cfg));

    static const httpd_uri_t uris[] = {
        { .uri = "/",          .method = HTTP_GET,  .handler = handle_get_root },
        { .uri = "/save",      .method = HTTP_POST, .handler = handle_post_save },
        { .uri = "/save-wifi", .method = HTTP_POST, .handler = handle_post_save_wifi },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        ESP_ERROR_CHECK(httpd_register_uri_handler(s_server, &uris[i]));
    }
    ESP_ERROR_CHECK(httpd_register_err_handler(s_server, HTTPD_404_NOT_FOUND, handle_404));

    ESP_LOGI(TAG, "Local setup server ready: http://%s.local (or http://%s)",
             LOCAL_SETUP_MDNS_HOST, s_ip_str);

    /* Double-blink built-in yellow user LED (GPIO15, active LOW) every 2s to indicate Stage 2 */
    gpio_config_t led_cfg = {
        .pin_bit_mask = (1ULL << XIAO_USER_LED_GPIO),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&led_cfg);

    while (true) {
        gpio_set_level(XIAO_USER_LED_GPIO, 0); /* ON */
        vTaskDelay(pdMS_TO_TICKS(100));
        gpio_set_level(XIAO_USER_LED_GPIO, 1); /* OFF */
        vTaskDelay(pdMS_TO_TICKS(100));
        gpio_set_level(XIAO_USER_LED_GPIO, 0); /* ON */
        vTaskDelay(pdMS_TO_TICKS(100));
        gpio_set_level(XIAO_USER_LED_GPIO, 1); /* OFF */
        vTaskDelay(pdMS_TO_TICKS(1700));
    }
}
