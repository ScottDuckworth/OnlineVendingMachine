#include "captive_portal.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "device_config.h"
#include "driver/gpio.h"
#include "esp_event.h"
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
#include "lwip/sockets.h"

#define PORTAL_TIMEOUT_US    (5ULL * 60ULL * 1000ULL * 1000ULL) /* 5 minutes */
#define PORTAL_REBOOT_US     (5000ULL * 1000ULL)                /* 5 seconds */
#define DNS_PORT             53
#define MAX_POST_BODY_LEN    1024
#define XIAO_USER_LED_GPIO   GPIO_NUM_15 /* Built-in yellow user LED (active LOW) */
#define PORTAL_BLINK_MS      500

static const char *TAG = "captive_portal";

static esp_timer_handle_t s_timeout_timer = NULL;
static esp_timer_handle_t s_reboot_timer = NULL;

static void reset_timeout_timer(void)
{
    if (s_timeout_timer != NULL) {
        esp_timer_stop(s_timeout_timer);
        esp_timer_start_once(s_timeout_timer, PORTAL_TIMEOUT_US);
    }
}

static void timeout_cb(void *arg)
{
    (void)arg;
    ESP_LOGW(TAG, "Captive portal timed out after 5 minutes — entering deep sleep to save battery");
    gpio_set_level(XIAO_USER_LED_GPIO, 1); /* LED OFF (active LOW) */
    esp_wifi_stop();
    esp_deep_sleep_start();
}

static void reboot_cb(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "Restarting with saved Wi-Fi credentials...");
    gpio_set_level(XIAO_USER_LED_GPIO, 1); /* LED OFF (active LOW) */
    esp_restart();
}

static esp_err_t send_portal_form(httpd_req_t *req, const char *prefill_ssid, const char *error_msg)
{
    char esc_ssid[DEVICE_CFG_SSID_MAX * 2];
    char esc_err[256];
    http_html_escape(prefill_ssid != NULL ? prefill_ssid : "", esc_ssid, sizeof(esc_ssid));
    http_html_escape(error_msg != NULL ? error_msg : "", esc_err, sizeof(esc_err));

    char err_banner[320] = "";
    if (esc_err[0] != '\0') {
        snprintf(err_banner, sizeof(err_banner), "<div class='err'>%s</div>", esc_err);
    }

    char *html = malloc(3072);
    if (html == NULL) {
        httpd_resp_send_500(req);
        return ESP_ERR_NO_MEM;
    }

    int len = snprintf(
        html, 3072,
        "<!doctype html><html><head><meta charset='utf-8'>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<title>Vending Controller Wi-Fi Setup</title>"
        "<style>"
        "body{font-family:-apple-system,system-ui,sans-serif;background:#f4f6fb;margin:0;padding:18px;color:#14171f;}"
        ".card{max-width:440px;margin:0 auto;background:#fff;border-radius:16px;padding:22px;"
        "box-shadow:0 8px 24px rgba(0,0,0,.07);}"
        "h1{font-size:20px;margin:0 0 6px;}p{font-size:14px;color:#5a6475;margin:0 0 16px;}"
        ".err{background:#fef2f2;border:1px solid #fecaca;color:#b91c1c;border-radius:10px;"
        "padding:10px 12px;font-size:13px;margin-bottom:14px;}"
        "label{display:block;font-size:13px;font-weight:600;margin:12px 0 5px;}"
        "input{width:100%%;box-sizing:border-box;padding:11px 12px;border:1px solid #d5dbe6;"
        "border-radius:10px;font-size:15px;}"
        "button{width:100%%;margin-top:18px;padding:13px;border:none;border-radius:12px;"
        "background:#15803d;color:#fff;font-size:16px;font-weight:600;cursor:pointer;}"
        "</style></head><body><div class='card'>"
        "<h1>Step 1: Connect to Wi-Fi</h1>"
        "<p>Enter your 2.4 GHz Wi-Fi details. After saving, open <strong>http://vending.local</strong> "
        "from your computer on that Wi-Fi network to enter your Cloudflare settings.</p>"
        "%s"
        "<form method='POST' action='/save'>"
        "<label>Wi-Fi Network Name (2.4 GHz)</label>"
        "<input name='ssid' required maxlength='32' value='%s' placeholder='MyWiFi'>"
        "<label>Wi-Fi Password</label>"
        "<input name='pass' type='password' maxlength='64' placeholder='Wi-Fi password (blank if open)'>"
        "<button type='submit'>Save &amp; Connect</button>"
        "</form></div></body></html>",
        err_banner, esc_ssid);

    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_send(req, html, len > 0 ? len : HTTPD_RESP_USE_STRLEN);
    free(html);
    return err;
}

static esp_err_t handle_get_root(httpd_req_t *req)
{
    reset_timeout_timer();
    const device_config_t *cur = device_config_get();
    const char *prefill_ssid = (strcmp(cur->wifi_ssid, "MyWiFi") == 0) ? "" : cur->wifi_ssid;
    return send_portal_form(req, prefill_ssid, NULL);
}

static esp_err_t handle_post_save(httpd_req_t *req)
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
        return send_portal_form(req, ssid, "Please enter a 2.4 GHz Wi-Fi network name.");
    }

    esp_err_t err = device_config_save_wifi(ssid, pass);
    memset(pass, 0, sizeof(pass));
    if (err != ESP_OK) {
        return send_portal_form(req, ssid, "Failed to save Wi-Fi credentials to flash. Please try again.");
    }

    char esc_ssid[DEVICE_CFG_SSID_MAX * 2];
    http_html_escape(ssid, esc_ssid, sizeof(esc_ssid));

    char *resp = malloc(1536);
    if (resp == NULL) {
        httpd_resp_send_500(req);
        return ESP_ERR_NO_MEM;
    }

    int len = snprintf(
        resp, 1536,
        "<!doctype html><html><head><meta charset='utf-8'>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<title>Wi-Fi Saved</title>"
        "<style>body{font-family:-apple-system,system-ui,sans-serif;background:#f4f6fb;"
        "display:flex;align-items:center;justify-content:center;min-height:100vh;margin:0;padding:20px;}"
        ".card{max-width:420px;background:#fff;border-radius:16px;padding:26px;text-align:center;"
        "box-shadow:0 8px 24px rgba(0,0,0,.07);}h1{color:#15803d;margin:0 0 10px;font-size:22px;}"
        "p{color:#5a6475;font-size:15px;margin:0 0 12px;line-height:1.45;}"
        ".url{display:inline-block;background:#f0fdf4;border:1px solid #bbf7d0;color:#166534;"
        "font-family:ui-monospace,monospace;font-size:15px;padding:8px 12px;border-radius:10px;"
        "margin:4px 0 14px;}</style></head><body><div class='card'>"
        "<h1>Wi-Fi Saved!</h1>"
        "<p>The controller is rebooting in a few seconds and connecting to <strong>%s</strong>.</p>"
        "<p>Once the yellow LED starts double-blinking, open this address from your computer "
        "on the same Wi-Fi network to finish setup:</p>"
        "<div class='url'>http://vending.local</div>"
        "<p style='font-size:13px'>You can close this page now.</p>"
        "</div></body></html>",
        esc_ssid);

    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_send(req, resp, len > 0 ? len : HTTPD_RESP_USE_STRLEN);
    free(resp);

    if (s_timeout_timer != NULL) {
        esp_timer_stop(s_timeout_timer);
    }
    esp_timer_start_once(s_reboot_timer, PORTAL_REBOOT_US);
    return ESP_OK;
}

/* Redirect any unknown path (Apple/Android/Windows captive portal probes) to http://192.168.4.1/ */
static esp_err_t handle_404_redirect(httpd_req_t *req, httpd_err_code_t err)
{
    (void)err;
    httpd_resp_set_status(req, "302 Temporary Redirect");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    httpd_resp_send(req, "Redirecting to setup portal...", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

/* Minimal UDP DNS server replying 192.168.4.1 to all queries to trigger OS captive portal UI */
static void dns_server_task(void *arg)
{
    (void)arg;
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (sock < 0) {
        ESP_LOGE(TAG, "Failed to create DNS socket");
        vTaskDelete(NULL);
        return;
    }

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(DNS_PORT),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        ESP_LOGE(TAG, "Failed to bind DNS socket on port 53");
        close(sock);
        vTaskDelete(NULL);
        return;
    }

    uint8_t rx[256];
    uint8_t tx[300];
    while (true) {
        struct sockaddr_in src;
        socklen_t src_len = sizeof(src);
        int len = recvfrom(sock, rx, sizeof(rx), 0, (struct sockaddr *)&src, &src_len);
        if (len < 12 || len > (int)sizeof(tx) - 16) {
            continue;
        }

        memcpy(tx, rx, (size_t)len);
        /* Set QR=1 (response), AA=1 (authoritative), RCODE=0 */
        tx[2] = 0x84;
        tx[3] = 0x00;
        /* ANCOUNT = 1, NSCOUNT = 0, ARCOUNT = 0 */
        tx[6] = 0x00;
        tx[7] = 0x01;
        tx[8] = 0x00;
        tx[9] = 0x00;
        tx[10] = 0x00;
        tx[11] = 0x00;

        /* Append A-record answer pointing to 192.168.4.1 */
        static const uint8_t answer[16] = {
            0xC0, 0x0C,             /* Name pointer to offset 12 */
            0x00, 0x01,             /* Type A */
            0x00, 0x01,             /* Class IN */
            0x00, 0x00, 0x00, 0x3C, /* TTL 60s */
            0x00, 0x04,             /* RDLENGTH 4 */
            192, 168, 4, 1          /* 192.168.4.1 */
        };
        memcpy(tx + len, answer, sizeof(answer));
        sendto(sock, tx, (size_t)len + sizeof(answer), 0, (struct sockaddr *)&src, src_len);
    }
}

void captive_portal_run(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_ap();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    char suffix_upper[5];
    device_config_get_id_suffix(suffix_upper, true);

    wifi_config_t ap_cfg = { 0 };
    snprintf((char *)ap_cfg.ap.ssid, sizeof(ap_cfg.ap.ssid),
             "VendingSetup-%s", suffix_upper);
    ap_cfg.ap.ssid_len = (uint8_t)strlen((const char *)ap_cfg.ap.ssid);
    ap_cfg.ap.channel = 1;
    ap_cfg.ap.max_connection = 4;
    ap_cfg.ap.authmode = WIFI_AUTH_OPEN;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "Captive portal AP started: SSID='%s' (http://192.168.4.1)",
             (const char *)ap_cfg.ap.ssid);

    /* Create timers for 5-min battery safety timeout and post-save reboot */
    esp_timer_create_args_t timeout_args = {
        .callback = timeout_cb,
        .name = "portal_timeout",
        .dispatch_method = ESP_TIMER_TASK,
    };
    ESP_ERROR_CHECK(esp_timer_create(&timeout_args, &s_timeout_timer));
    ESP_ERROR_CHECK(esp_timer_start_once(s_timeout_timer, PORTAL_TIMEOUT_US));

    esp_timer_create_args_t reboot_args = {
        .callback = reboot_cb,
        .name = "portal_reboot",
        .dispatch_method = ESP_TIMER_TASK,
    };
    ESP_ERROR_CHECK(esp_timer_create(&reboot_args, &s_reboot_timer));

    /* Start DNS responder for OS captive-portal auto-popup */
    xTaskCreate(dns_server_task, "dns_portal", 3072, NULL, 4, NULL);

    /* Start HTTP setup server */
    httpd_config_t http_cfg = HTTPD_DEFAULT_CONFIG();
    http_cfg.lru_purge_enable = true;
    httpd_handle_t server = NULL;
    ESP_ERROR_CHECK(httpd_start(&server, &http_cfg));

    httpd_uri_t root_uri = {
        .uri = "/",
        .method = HTTP_GET,
        .handler = handle_get_root,
    };
    httpd_uri_t save_uri = {
        .uri = "/save",
        .method = HTTP_POST,
        .handler = handle_post_save,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &root_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &save_uri));
    ESP_ERROR_CHECK(httpd_register_err_handler(server, HTTPD_404_NOT_FOUND, handle_404_redirect));

    /* Configure built-in XIAO ESP32-C6 user LED (GPIO15, active LOW) to blink while portal is active */
    gpio_config_t led_cfg = {
        .pin_bit_mask = (1ULL << XIAO_USER_LED_GPIO),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&led_cfg);

    /* Blink LED at 1 Hz until user saves (reboots) or 5-min timeout enters deep sleep */
    bool led_on = true;
    while (true) {
        gpio_set_level(XIAO_USER_LED_GPIO, led_on ? 0 : 1);
        led_on = !led_on;
        vTaskDelay(pdMS_TO_TICKS(PORTAL_BLINK_MS));
    }
}
