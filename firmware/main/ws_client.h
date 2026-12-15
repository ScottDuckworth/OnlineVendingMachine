#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Initialize and start the secure WebSocket client to the Cloudflare Worker.
 * Should be called after Wi-Fi has obtained an IP address.
 */
esp_err_t ws_client_start(void);

#ifdef __cplusplus
}
#endif
