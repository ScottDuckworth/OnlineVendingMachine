#include "captive_portal.h"

#include <ctype.h>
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
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

#define PORTAL_TIMEOUT_US    (5ULL * 60ULL * 1000ULL * 1000ULL) /* 5 minutes */
#define PORTAL_REBOOT_US     (1500ULL * 1000ULL)                /* 1.5 seconds */
#define DNS_PORT             53
#define MAX_POST_BODY_LEN    1024
#define XIAO_USER_LED_GPIO   GPIO_NUM_15 /* Built-in yellow user LED (active LOW) */
#define PORTAL_BLINK_MS      500

static const char *TAG = "captive_portal";

static esp_timer_handle_t s_timeout_timer = NULL;
static esp_timer_handle_t s_reboot_timer = NULL;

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
    ESP_LOGI(TAG, "Restarting into normal mode with saved configuration...");
    gpio_set_level(XIAO_USER_LED_GPIO, 1); /* LED OFF (active LOW) */
    esp_restart();
}

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void url_decode(const char *src, size_t src_len, char *dst, size_t dst_size)
{
    size_t di = 0;
    for (size_t si = 0; si < src_len && di + 1 < dst_size; si++) {
        if (src[si] == '+') {
            dst[di++] = ' ';
        } else if (src[si] == '%' && si + 2 < src_len) {
            int hi = hex_val(src[si + 1]);
            int lo = hex_val(src[si + 2]);
            if (hi >= 0 && lo >= 0) {
                dst[di++] = (char)((hi << 4) | lo);
                si += 2;
            } else {
                dst[di++] = src[si];
            }
        } else {
            dst[di++] = src[si];
        }
    }
    dst[di] = '\0';
}

static void html_escape(const char *src, char *dst, size_t dst_size)
{
    size_t di = 0;
    for (size_t si = 0; src[si] != '\0' && di + 1 < dst_size; si++) {
        const char *rep = NULL;
        switch (src[si]) {
        case '&':  rep = "&amp;";  break;
        case '<':  rep = "&lt;";   break;
        case '>':  rep = "&gt;";   break;
        case '"':  rep = "&quot;"; break;
        case '\'': rep = "&#39;";  break;
        default: break;
        }
        if (rep != NULL) {
            size_t rlen = strlen(rep);
            if (di + rlen >= dst_size) break;
            memcpy(dst + di, rep, rlen);
            di += rlen;
        } else {
            dst[di++] = src[si];
        }
    }
    dst[di] = '\0';
}

static void normalize_wss_url(char *url, size_t max_len)
{
    /* Trim leading/trailing whitespace */
    char *start = url;
    while (*start != '\0' && isspace((unsigned char)*start)) {
        start++;
    }
    if (start != url) {
        memmove(url, start, strlen(start) + 1);
    }
    size_t len = strlen(url);
    while (len > 0 && (isspace((unsigned char)url[len - 1]) || url[len - 1] == '/')) {
        url[--len] = '\0';
    }

    /* Convert https:// -> wss:// or http:// -> wss:// for operator convenience */
    if (strncmp(url, "https://", 8) == 0) {
        char tmp[DEVICE_CFG_WSS_URL_MAX];
        snprintf(tmp, sizeof(tmp), "wss://%s", url + 8);
        snprintf(url, max_len, "%s", tmp);
    } else if (strncmp(url, "http://", 7) == 0) {
        char tmp[DEVICE_CFG_WSS_URL_MAX];
        snprintf(tmp, sizeof(tmp), "wss://%s", url + 7);
        snprintf(url, max_len, "%s", tmp);
    }
}

static void extract_form_field(const char *body, const char *key, char *out, size_t out_size)
{
    out[0] = '\0';
    size_t key_len = strlen(key);
    const char *p = body;

    while (*p != '\0') {
        const char *amp = strchr(p, '&');
        size_t pair_len = amp ? (size_t)(amp - p) : strlen(p);

        if (pair_len > key_len && strncmp(p, key, key_len) == 0 && p[key_len] == '=') {
            const char *val = p + key_len + 1;
            size_t val_len = pair_len - (key_len + 1);
            url_decode(val, val_len, out, out_size);
            return;
        }

        if (!amp) break;
        p = amp + 1;
    }
}

static esp_err_t handle_get_root(httpd_req_t *req)
{
    const device_config_t *cur = device_config_get();

    char esc_ssid[DEVICE_CFG_SSID_MAX * 2];
    char esc_url[DEVICE_CFG_WSS_URL_MAX * 2];
    char esc_id[DEVICE_CFG_DEVICE_ID_MAX * 2];

    const char *prefill_ssid = (strcmp(cur->wifi_ssid, "MyWiFi") == 0) ? "" : cur->wifi_ssid;
    const char *prefill_url =
        (strstr(cur->wss_url, ".example.workers.dev") != NULL) ? "" : cur->wss_url;
    const char *prefill_id = (cur->device_id[0] != '\0') ? cur->device_id : "box1";

    html_escape(prefill_ssid, esc_ssid, sizeof(esc_ssid));
    html_escape(prefill_url, esc_url, sizeof(esc_url));
    html_escape(prefill_id, esc_id, sizeof(esc_id));

    char *html = malloc(3072);
    if (html == NULL) {
        httpd_resp_send_500(req);
        return ESP_ERR_NO_MEM;
    }

    int len = snprintf(
        html, 3072,
        "<!doctype html><html><head><meta charset='utf-8'>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<title>Vending Controller Setup</title>"
        "<style>"
        "body{font-family:-apple-system,system-ui,sans-serif;background:#f4f6fb;margin:0;padding:18px;color:#14171f;}"
        ".card{max-width:440px;margin:0 auto;background:#fff;border-radius:16px;padding:22px;"
        "box-shadow:0 8px 24px rgba(0,0,0,.07);}"
        "h1{font-size:20px;margin:0 0 6px;}p{font-size:14px;color:#5a6475;margin:0 0 18px;}"
        "label{display:block;font-size:13px;font-weight:600;margin:12px 0 5px;}"
        "input{width:100%%;box-sizing:border-box;padding:11px 12px;border:1px solid #d5dbe6;"
        "border-radius:10px;font-size:15px;}"
        "button{width:100%%;margin-top:18px;padding:13px;border:none;border-radius:12px;"
        "background:#15803d;color:#fff;font-size:16px;font-weight:600;cursor:pointer;}"
        ".hint{font-size:12px;color:#6b7280;margin-top:4px;}"
        "</style></head><body><div class='card'>"
        "<h1>Vending Machine Setup</h1>"
        "<p>Enter your 2.4 GHz Wi-Fi and Cloudflare Worker details. Settings are saved to flash.</p>"
        "<form method='POST' action='/save'>"
        "<label>Wi-Fi Network Name (2.4 GHz)</label>"
        "<input name='ssid' required maxlength='32' value='%s' placeholder='MyWiFi'>"
        "<label>Wi-Fi Password</label>"
        "<input name='pass' type='password' maxlength='64' placeholder='Wi-Fi password'>"
        "<label>Cloudflare Worker URL</label>"
        "<input name='url' required maxlength='190' value='%s' "
        "placeholder='https://qr-vending-controller.your-name.workers.dev'>"
        "<div class='hint'>https:// or wss:// both work</div>"
        "<label>Device ID</label>"
        "<input name='device_id' required maxlength='47' value='%s' placeholder='box1'>"
        "<label>Device Auth Token</label>"
        "<input name='token' type='password' required maxlength='127' placeholder='Matches DEVICE_AUTH_TOKEN in Cloudflare'>"
        "<button type='submit'>Save &amp; Reboot</button>"
        "</form></div></body></html>",
        esc_ssid, esc_url, esc_id);

    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_send(req, html, len > 0 ? len : HTTPD_RESP_USE_STRLEN);
    free(html);
    return err;
}

static esp_err_t handle_post_save(httpd_req_t *req)
{
    int total = req->content_len;
    if (total <= 0 || total >= MAX_POST_BODY_LEN) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid form submission");
        return ESP_FAIL;
    }

    char *body = malloc((size_t)total + 1);
    if (body == NULL) {
        httpd_resp_send_500(req);
        return ESP_ERR_NO_MEM;
    }

    int received = 0;
    while (received < total) {
        int r = httpd_req_recv(req, body + received, (size_t)(total - received));
        if (r <= 0) {
            free(body);
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to read body");
            return ESP_FAIL;
        }
        received += r;
    }
    body[received] = '\0';

    device_config_t next_cfg = { 0 };
    extract_form_field(body, "ssid", next_cfg.wifi_ssid, sizeof(next_cfg.wifi_ssid));
    extract_form_field(body, "pass", next_cfg.wifi_pass, sizeof(next_cfg.wifi_pass));
    extract_form_field(body, "url", next_cfg.wss_url, sizeof(next_cfg.wss_url));
    extract_form_field(body, "device_id", next_cfg.device_id, sizeof(next_cfg.device_id));
    extract_form_field(body, "token", next_cfg.auth_token, sizeof(next_cfg.auth_token));
    free(body);

    normalize_wss_url(next_cfg.wss_url, sizeof(next_cfg.wss_url));

    esp_err_t err = device_config_save(&next_cfg);
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Please fill in all required fields");
        return ESP_FAIL;
    }

    const char *resp =
        "<!doctype html><html><head><meta charset='utf-8'>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<title>Saved</title>"
        "<style>body{font-family:-apple-system,system-ui,sans-serif;background:#f4f6fb;"
        "display:flex;align-items:center;justify-content:center;min-height:100vh;margin:0;padding:20px;}"
        ".card{max-width:400px;background:#fff;border-radius:16px;padding:26px;text-align:center;"
        "box-shadow:0 8px 24px rgba(0,0,0,.07);}h1{color:#15803d;margin:0 0 10px;font-size:22px;}"
        "p{color:#5a6475;font-size:15px;margin:0;}</style></head><body><div class='card'>"
        "<h1>Settings Saved!</h1>"
        "<p>The vending controller is rebooting and connecting to your Wi-Fi now. "
        "You can close this page.</p></div></body></html>";

    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);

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

    uint8_t mac[6] = { 0 };
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);

    wifi_config_t ap_cfg = { 0 };
    snprintf((char *)ap_cfg.ap.ssid, sizeof(ap_cfg.ap.ssid),
             "VendingSetup-%02X%02X", mac[4], mac[5]);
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
