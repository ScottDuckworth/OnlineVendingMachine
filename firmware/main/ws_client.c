#include "ws_client.h"

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "battery_adc.h"
#include "cJSON.h"
#include "device_config.h"
#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_websocket_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "hall_sensor.h"
#include "ir_sensor.h"
#include "sdkconfig.h"
#include "solenoid.h"

#define WS_PING_INTERVAL_US         (50ULL * 1000ULL * 1000ULL)      /* 50 seconds */
#define WS_TELEMETRY_INTERVAL_US    (12ULL * 60ULL * 1000ULL * 1000ULL) /* 12 minutes */
#define WS_POST_DISPENSE_REST_US    (3ULL * 1000ULL * 1000ULL)       /* 3 seconds rest-only rule */

#define WS_RECONNECT_MIN_MS         2000U
#define WS_RECONNECT_MAX_MS         60000U

#define EVENT_ID_MAX_LEN            96
#define EVENT_RING_SIZE             8
#define WS_RX_BUF_SIZE              512

static const char *TAG = "ws_client";

static esp_websocket_client_handle_t s_client = NULL;
static SemaphoreHandle_t s_lock = NULL;

static esp_timer_handle_t s_ping_timer = NULL;
static esp_timer_handle_t s_telemetry_timer = NULL;
static esp_timer_handle_t s_reconnect_timer = NULL;
static esp_timer_handle_t s_result_timer = NULL;
static esp_timer_handle_t s_drop_wait_timer = NULL;

static uint32_t s_reconnect_backoff_ms = WS_RECONNECT_MIN_MS;
static bool s_connected = false;

/* Ring buffer of last 8 seen Stripe event_ids to ignore duplicate unlock commands */
static char s_seen_ids[EVENT_RING_SIZE][EVENT_ID_MAX_LEN];
static size_t s_seen_head = 0;

typedef enum {
    DISPENSE_RESULT_DISPENSED = 0,
    DISPENSE_RESULT_TIMEOUT,
    DISPENSE_RESULT_NO_DISPENSE,
} dispense_result_t;

/* Active dispense session state */
static bool s_dispense_active = false;
static bool s_waiting_for_drop = false;
static char s_active_event_id[EVENT_ID_MAX_LEN];
static char s_pending_result_event_id[EVENT_ID_MAX_LEN];
static dispense_result_t s_pending_result = DISPENSE_RESULT_TIMEOUT;

static char s_uri_buf[300];
static char s_header_buf[200];

static bool event_id_seen(const char *id)
{
    for (size_t i = 0; i < EVENT_RING_SIZE; i++) {
        if (s_seen_ids[i][0] != '\0' && strcmp(s_seen_ids[i], id) == 0) {
            return true;
        }
    }
    return false;
}

static void record_event_id(const char *id)
{
    snprintf(s_seen_ids[s_seen_head], EVENT_ID_MAX_LEN, "%s", id);
    s_seen_head = (s_seen_head + 1) % EVENT_RING_SIZE;
}

static void ws_send_text(const char *payload)
{
    if (s_client == NULL || !esp_websocket_client_is_connected(s_client)) {
        ESP_LOGW(TAG, "Cannot send (disconnected): %s", payload);
        return;
    }
    int len = (int)strlen(payload);
    int sent = esp_websocket_client_send_text(s_client, payload, len, pdMS_TO_TICKS(5000));
    if (sent < 0) {
        ESP_LOGW(TAG, "esp_websocket_client_send_text failed");
    }
}

static void send_telemetry_now(void)
{
    float vbat = 0.0f;
    esp_err_t err = battery_adc_read_volts(&vbat);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Skipping telemetry send (ADC not ready / solenoid active)");
        return;
    }

    /* Round to 2 decimal places */
    float rounded = roundf(vbat * 100.0f) / 100.0f;
    char msg[96];
    snprintf(msg, sizeof(msg), "{\"type\":\"telemetry\",\"vbat\":%.2f}", (double)rounded);
    ESP_LOGI(TAG, "Sending telemetry: %s", msg);
    ws_send_text(msg);
}

static void ping_timer_cb(void *arg)
{
    (void)arg;
    if (s_connected) {
        ws_send_text("ping");
    }
}

static void telemetry_timer_cb(void *arg)
{
    (void)arg;
    if (s_connected && !solenoid_is_active()) {
        send_telemetry_now();
    }
}

static void schedule_reconnect(void);

static void reconnect_timer_cb(void *arg)
{
    (void)arg;
    if (s_client != NULL && !s_connected) {
        ESP_LOGI(TAG, "Attempting WebSocket reconnect...");
        esp_err_t err = esp_websocket_client_start(s_client);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Reconnect start returned %s", esp_err_to_name(err));
            schedule_reconnect();
        }
    }
}

static void schedule_reconnect(void)
{
    if (s_reconnect_timer == NULL) {
        return;
    }
    esp_timer_stop(s_reconnect_timer);
    uint32_t delay_ms = s_reconnect_backoff_ms;
    if (s_reconnect_backoff_ms < WS_RECONNECT_MAX_MS) {
        s_reconnect_backoff_ms *= 2U;
        if (s_reconnect_backoff_ms > WS_RECONNECT_MAX_MS) {
            s_reconnect_backoff_ms = WS_RECONNECT_MAX_MS;
        }
    }
    ESP_LOGI(TAG, "Scheduling WebSocket reconnect in %" PRIu32 " ms", delay_ms);
    esp_timer_start_once(s_reconnect_timer, (uint64_t)delay_ms * 1000ULL);
}

static const char *dispense_result_str(dispense_result_t res)
{
    switch (res) {
    case DISPENSE_RESULT_DISPENSED:
        return "dispensed";
    case DISPENSE_RESULT_NO_DISPENSE:
        return "no_dispense";
    case DISPENSE_RESULT_TIMEOUT:
    default:
        return "timeout";
    }
}

static void post_dispense_result_timer_cb(void *arg)
{
    (void)arg;
    char event_id[EVENT_ID_MAX_LEN];
    dispense_result_t res = DISPENSE_RESULT_TIMEOUT;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    snprintf(event_id, sizeof(event_id), "%s", s_pending_result_event_id);
    res = s_pending_result;
    xSemaphoreGive(s_lock);

    float vbat = 0.0f;
    esp_err_t err = battery_adc_read_volts(&vbat);
    float rounded = (err == ESP_OK) ? (roundf(vbat * 100.0f) / 100.0f) : 0.0f;
    const char *status_str = dispense_result_str(res);

    char msg[192];
    if (err == ESP_OK) {
        snprintf(msg, sizeof(msg),
                 "{\"type\":\"result\",\"id\":\"%s\",\"status\":\"%s\",\"vbat\":%.2f}",
                 event_id, status_str, (double)rounded);
    } else {
        snprintf(msg, sizeof(msg),
                 "{\"type\":\"result\",\"id\":\"%s\",\"status\":\"%s\"}",
                 event_id, status_str);
    }

    ESP_LOGI(TAG, "Sending dispense result: %s", msg);
    ws_send_text(msg);

    /* Spec: send telemetry immediately after any dispense/timeout */
    if (err == ESP_OK) {
        char tel[96];
        snprintf(tel, sizeof(tel), "{\"type\":\"telemetry\",\"vbat\":%.2f}", (double)rounded);
        ws_send_text(tel);
    }

    /* Resume Wi-Fi 6 iTWT immediately after result + telemetry have been sent */
    vending_itwt_suspend(1);
}

static void finish_dispense(dispense_result_t res)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_dispense_active) {
        xSemaphoreGive(s_lock);
        return;
    }

    s_dispense_active = false;
    s_waiting_for_drop = false;
    snprintf(s_pending_result_event_id, sizeof(s_pending_result_event_id), "%s", s_active_event_id);
    s_pending_result = res;
    s_active_event_id[0] = '\0';
    xSemaphoreGive(s_lock);

    /* Ensure drop wait timer, IR sensor, Hall sensor, shared Q1 power-gate, and solenoid are all off */
    if (s_drop_wait_timer != NULL) {
        esp_timer_stop(s_drop_wait_timer);
    }
    ir_sensor_stop();
    hall_sensor_stop();
    sensor_power_set(false);
    solenoid_lock();

    /* Wait 3 seconds for battery voltage to recover before sampling ADC */
    esp_timer_stop(s_result_timer);
    esp_timer_start_once(s_result_timer, WS_POST_DISPENSE_REST_US);
}

static void drop_wait_timer_cb(void *arg)
{
    (void)arg;
    if (ir_sensor_was_broken()) {
        ESP_LOGI(TAG, "Item drop detected just before post-turn window expired");
        finish_dispense(DISPENSE_RESULT_DISPENSED);
    } else {
        ESP_LOGW(TAG, "No item detected by IR break-beam after handle rotation");
        finish_dispense(DISPENSE_RESULT_NO_DISPENSE);
    }
}

#if CONFIG_VENDING_IR_SENSOR_ENABLE
static void on_ir_drop(void *user_ctx)
{
    (void)user_ctx;
    bool waiting = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    waiting = s_dispense_active && s_waiting_for_drop;
    xSemaphoreGive(s_lock);

    if (waiting) {
        ESP_LOGI(TAG, "Item drop verified during post-turn window");
        finish_dispense(DISPENSE_RESULT_DISPENSED);
    }
}
#endif

static void on_hall_rotation(void *user_ctx)
{
    (void)user_ctx;
    /* Immediately lock solenoid and power off Hall sensor so no second turn is possible */
    hall_sensor_stop();
    solenoid_lock();

#if CONFIG_VENDING_IR_SENSOR_ENABLE
    if (ir_sensor_was_broken()) {
        ESP_LOGI(TAG, "Dispense complete (handle rotated + IR beam already broken)");
        finish_dispense(DISPENSE_RESULT_DISPENSED);
        return;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_dispense_active) {
        xSemaphoreGive(s_lock);
        ir_sensor_stop();
        return;
    }
    s_waiting_for_drop = true;
    xSemaphoreGive(s_lock);

    ESP_LOGI(TAG, "Handle rotated — waiting up to %d ms for IR break-beam drop",
             CONFIG_VENDING_IR_POST_TURN_MS);
    esp_timer_stop(s_drop_wait_timer);
    esp_timer_start_once(s_drop_wait_timer, (uint64_t)CONFIG_VENDING_IR_POST_TURN_MS * 1000ULL);
#else
    ESP_LOGI(TAG, "Dispense complete (handle rotation detected; IR verification disabled)");
    finish_dispense(DISPENSE_RESULT_DISPENSED);
#endif
}

static void on_solenoid_timeout(void *user_ctx)
{
    (void)user_ctx;
#if CONFIG_VENDING_IR_SENSOR_ENABLE
    if (ir_sensor_was_broken()) {
        ESP_LOGW(TAG, "60s timer expired but IR beam was broken — reporting dispensed");
        finish_dispense(DISPENSE_RESULT_DISPENSED);
        return;
    }
#endif
    ESP_LOGW(TAG, "Dispense timed out (60s safety limit)");
    finish_dispense(DISPENSE_RESULT_TIMEOUT);
}

static void handle_unlock_command(const char *event_id, uint32_t timeout_ms)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);

    if (event_id_seen(event_id)) {
        ESP_LOGW(TAG, "Ignoring duplicate unlock event_id: %s", event_id);
        xSemaphoreGive(s_lock);
        return;
    }
    if (s_dispense_active) {
        ESP_LOGW(TAG, "Ignoring unlock %s: another dispense is already active", event_id);
        xSemaphoreGive(s_lock);
        return;
    }

    record_event_id(event_id);
    s_dispense_active = true;
    s_waiting_for_drop = false;
    snprintf(s_active_event_id, sizeof(s_active_event_id), "%s", event_id);
    xSemaphoreGive(s_lock);

    /* Suspend iTWT for the dispense window so ACK and result send without TWT delay */
    vending_itwt_suspend(timeout_ms + 5000U);

    /* Power on shared Q1 (2N2222) low-side switch for Hall + IR sensors */
    sensor_power_set(true);

    esp_err_t err = ESP_OK;
#if CONFIG_VENDING_IR_SENSOR_ENABLE
    err = ir_sensor_start(on_ir_drop, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ir_sensor_start failed: %s", esp_err_to_name(err));
        sensor_power_set(false);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_dispense_active = false;
        s_active_event_id[0] = '\0';
        xSemaphoreGive(s_lock);
        return;
    }
#endif

    err = hall_sensor_start(on_hall_rotation, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "hall_sensor_start failed: %s", esp_err_to_name(err));
        ir_sensor_stop();
        sensor_power_set(false);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_dispense_active = false;
        s_active_event_id[0] = '\0';
        xSemaphoreGive(s_lock);
        return;
    }

    err = solenoid_unlock(timeout_ms, on_solenoid_timeout, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "solenoid_unlock failed: %s", esp_err_to_name(err));
        ir_sensor_stop();
        hall_sensor_stop();
        sensor_power_set(false);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_dispense_active = false;
        s_active_event_id[0] = '\0';
        xSemaphoreGive(s_lock);
        return;
    }

    /* Send ACK immediately upon energizing solenoid */
    char ack[160];
    snprintf(ack, sizeof(ack), "{\"type\":\"ack\",\"id\":\"%s\"}", event_id);
    ESP_LOGI(TAG, "Sending ACK: %s", ack);
    ws_send_text(ack);
}

static void handle_ws_text_message(const char *data, int len)
{
    if (len <= 0 || len >= WS_RX_BUF_SIZE) {
        return;
    }

    char buf[WS_RX_BUF_SIZE];
    memcpy(buf, data, (size_t)len);
    buf[len] = '\0';

    if (strcmp(buf, "pong") == 0) {
        return;
    }

    cJSON *root = cJSON_Parse(buf);
    if (root == NULL) {
        ESP_LOGW(TAG, "Failed to parse JSON message");
        return;
    }

    const cJSON *type_item = cJSON_GetObjectItemCaseSensitive(root, "type");
    if (cJSON_IsString(type_item) && type_item->valuestring != NULL &&
        strcmp(type_item->valuestring, "unlock") == 0) {
        const cJSON *id_item = cJSON_GetObjectItemCaseSensitive(root, "id");
        const cJSON *timeout_item = cJSON_GetObjectItemCaseSensitive(root, "timeout_ms");

        if (cJSON_IsString(id_item) && id_item->valuestring != NULL && id_item->valuestring[0] != '\0') {
            uint32_t timeout_ms = 60000U;
            if (cJSON_IsNumber(timeout_item) && timeout_item->valuedouble > 0.0) {
                timeout_ms = (uint32_t)timeout_item->valuedouble;
            }
            handle_unlock_command(id_item->valuestring, timeout_ms);
        }
    }

    cJSON_Delete(root);
}

static void ws_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data)
{
    (void)handler_args;
    (void)base;
    esp_websocket_event_data_t *data = (esp_websocket_event_data_t *)event_data;

    switch (event_id) {
    case WEBSOCKET_EVENT_CONNECTED:
        ESP_LOGI(TAG, "WebSocket connected to %s", s_uri_buf);
        s_connected = true;
        s_reconnect_backoff_ms = WS_RECONNECT_MIN_MS;
        esp_timer_stop(s_reconnect_timer);

        esp_timer_stop(s_ping_timer);
        esp_timer_start_periodic(s_ping_timer, WS_PING_INTERVAL_US);

        esp_timer_stop(s_telemetry_timer);
        esp_timer_start_periodic(s_telemetry_timer, WS_TELEMETRY_INTERVAL_US);

        if (!solenoid_is_active()) {
            send_telemetry_now();
        }
        break;

    case WEBSOCKET_EVENT_DISCONNECTED:
    case WEBSOCKET_EVENT_CLOSED:
        ESP_LOGW(TAG, "WebSocket disconnected");
        s_connected = false;
        esp_timer_stop(s_ping_timer);
        esp_timer_stop(s_telemetry_timer);
        schedule_reconnect();
        break;

    case WEBSOCKET_EVENT_DATA:
        if (data->op_code == 0x01 && data->data_ptr != NULL && data->data_len > 0) {
            handle_ws_text_message(data->data_ptr, data->data_len);
        }
        break;

    case WEBSOCKET_EVENT_ERROR:
        ESP_LOGE(TAG, "WebSocket error");
        break;

    default:
        break;
    }
}

esp_err_t ws_client_start(void)
{
    if (s_client != NULL) {
        return ESP_OK;
    }

    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }

    esp_timer_create_args_t ping_args = {
        .callback = ping_timer_cb,
        .name = "ws_ping",
        .dispatch_method = ESP_TIMER_TASK,
        .skip_unhandled_events = true,
    };
    esp_err_t err = esp_timer_create(&ping_args, &s_ping_timer);
    if (err != ESP_OK) {
        return err;
    }

    esp_timer_create_args_t tel_args = {
        .callback = telemetry_timer_cb,
        .name = "ws_tel",
        .dispatch_method = ESP_TIMER_TASK,
        .skip_unhandled_events = true,
    };
    err = esp_timer_create(&tel_args, &s_telemetry_timer);
    if (err != ESP_OK) {
        return err;
    }

    esp_timer_create_args_t reconn_args = {
        .callback = reconnect_timer_cb,
        .name = "ws_reconn",
        .dispatch_method = ESP_TIMER_TASK,
        .skip_unhandled_events = true,
    };
    err = esp_timer_create(&reconn_args, &s_reconnect_timer);
    if (err != ESP_OK) {
        return err;
    }

    esp_timer_create_args_t res_args = {
        .callback = post_dispense_result_timer_cb,
        .name = "ws_result",
        .dispatch_method = ESP_TIMER_TASK,
        .skip_unhandled_events = false,
    };
    err = esp_timer_create(&res_args, &s_result_timer);
    if (err != ESP_OK) {
        return err;
    }

    esp_timer_create_args_t drop_args = {
        .callback = drop_wait_timer_cb,
        .name = "ws_drop_wait",
        .dispatch_method = ESP_TIMER_TASK,
        .skip_unhandled_events = false,
    };
    err = esp_timer_create(&drop_args, &s_drop_wait_timer);
    if (err != ESP_OK) {
        return err;
    }

    const device_config_t *cfg = device_config_get();
    snprintf(s_uri_buf, sizeof(s_uri_buf), "%s/ws/%s",
             cfg->wss_url, cfg->device_id);
    snprintf(s_header_buf, sizeof(s_header_buf), "Authorization: Bearer %s\r\n",
             cfg->auth_token);

    esp_websocket_client_config_t ws_cfg = {
        .uri = s_uri_buf,
        .headers = s_header_buf,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .disable_auto_reconnect = true,
        .network_timeout_ms = 10000,
    };

    s_client = esp_websocket_client_init(&ws_cfg);
    if (s_client == NULL) {
        return ESP_FAIL;
    }

    err = esp_websocket_register_events(s_client, WEBSOCKET_EVENT_ANY, ws_event_handler, NULL);
    if (err != ESP_OK) {
        return err;
    }

    ESP_LOGI(TAG, "Starting WebSocket client -> %s", s_uri_buf);
    return esp_websocket_client_start(s_client);
}

void ws_client_on_wifi_connected(void)
{
    if (s_client == NULL || s_connected || s_reconnect_timer == NULL) {
        return;
    }
    ESP_LOGI(TAG, "Wi-Fi online — triggering immediate WebSocket connect");
    s_reconnect_backoff_ms = WS_RECONNECT_MIN_MS;
    esp_timer_stop(s_reconnect_timer);
    esp_timer_start_once(s_reconnect_timer, 100ULL * 1000ULL); /* 100 ms */
}
