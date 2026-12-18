#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Stage 2 setup: advertise http://vending.local via mDNS and run a
 * temporary local HTTP configuration page on port 80 over the local Wi-Fi
 * network to configure Cloudflare Worker URL, Device ID, and Auth Token
 * (plus optional Wi-Fi updates).
 *
 * On save, writes settings to NVS and reboots into normal low-power mode.
 * If idle for 15 minutes, frees mDNS, shuts down Wi-Fi, and enters deep sleep
 * to protect the 3S LiPo battery.
 */
void local_setup_run(void);

#ifdef __cplusplus
}
#endif
