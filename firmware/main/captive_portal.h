#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Stage 1 setup: start a temporary open SoftAP ("VendingSetup-XXXX") with a DNS
 * captive portal and mobile-friendly HTTP form at http://192.168.4.1 to configure
 * 2.4 GHz Wi-Fi credentials.
 *
 * On save, settings are written to NVS and the ESP32-C6 reboots into STA mode
 * (either Stage 2 local setup at http://vending.local or normal mode if
 * cloud settings are already saved). If idle for 5 minutes, enters deep sleep
 * to protect the 3S LiPo battery.
 */
void captive_portal_run(void);

#ifdef __cplusplus
}
#endif
