#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Start a temporary SoftAP ("VendingSetup-XXXX") with a DNS captive portal and
 * mobile-friendly HTTP setup form at http://192.168.4.1.
 *
 * When the user saves valid settings, they are written to NVS and the ESP32-C3
 * restarts into normal low-power STA mode. If idle for 5 minutes, the portal
 * shuts down and enters deep sleep to protect the 3S LiPo battery.
 */
void captive_portal_run(void);

#ifdef __cplusplus
}
#endif
