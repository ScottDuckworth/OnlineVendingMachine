#pragma once

#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Initialize and start the secure WebSocket client to the Cloudflare Worker.
 * Should be called after Wi-Fi has obtained an IP address.
 */
esp_err_t ws_client_start(void);

/**
 * Temporarily suspend Wi-Fi 6 iTWT during an active dispense for minimal latency.
 * Implemented in main.c; no-op when iTWT is not active.
 */
void vending_itwt_suspend(uint32_t duration_ms);

#ifdef __cplusplus
}
#endif
