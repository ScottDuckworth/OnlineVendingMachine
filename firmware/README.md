# QR Vending Controller — ESP32-C3 Firmware

ESP-IDF v5.x firmware for the **Seeed Studio XIAO ESP32-C3**, designed for battery-powered operation on a 3S LiPo battery (9.9V–12.6V via a 3.3V PFM buck regulator).

## Hardware Pinout (Seeed Studio XIAO ESP32-C3)

Boot-strapping pins (`GPIO8`, `GPIO9`) are intentionally avoided.

| ESP32-C3 GPIO | XIAO Pin | Function | Notes |
| :--- | :--- | :--- | :--- |
| `GPIO2` | `D0` / `A0` | Battery ADC input | 470 kΩ to `VBAT+`, 100 kΩ + 100 nF to `GND` (divider ratio `5.7`) |
| `GPIO5` | `D3` | Solenoid MOSFET PWM/TRIG | Active HIGH, 1.5 kHz 10-bit LEDC PWM, initialized LOW on boot |
| `GPIO6` | `D4` | Hall sensor `VCC` power-gate | Driven HIGH only during active unlock; LOW during sleep (0 µA draw) |
| `GPIO7` | `D5` | Hall sensor `OUT` | Internal pull-up enabled; active LOW when magnet detected |

## Key Features

- **Wi-Fi Captive Portal (`captive_portal.c`, `device_config.c`):** On a fresh flash (or when holding the XIAO's on-board `BOOT` button on `GPIO9` for 2 seconds at power-on/reset), starts a temporary open AP (`VendingSetup-XXXX`) with a DNS captive portal and mobile web form at `http://192.168.4.1` to configure Wi-Fi SSID/password, Cloudflare Worker URL, Device ID, and Auth Token into NVS flash. Shuts down completely on save (reboot) or after 5 minutes of inactivity (deep sleep) for 0 µA battery overhead during normal operation.
- **Low Power:** Dynamic Frequency Scaling (160 MHz / 40 MHz), FreeRTOS Tickless Idle, Automatic Light Sleep, and `WIFI_PS_MIN_MODEM`.
- **Hit-and-Hold Solenoid Driver (`solenoid.c`):** 100% duty cycle for 200 ms pull-in, then 30% duty cycle hold at 1.5 kHz, backed by a hard-capped 65 s `esp_timer` safety shutoff.
- **Switched Hall Rotation State Machine (`hall_sensor.c`):** Powers `GPIO6` only during active dispense. Supports `HOME_LEAVE_THEN_RETURN` (default: requires `NO_MAGNET` >= 100 ms to arm, then `MAGNET_DETECTED` >= 30 ms) and `END_OF_TURN_TRIGGER`.
- **Rest-Only Calibrated Battery ADC (`battery_adc.c`):** 16-sample averaged curve-fitting calibrated ADC (`ADC_ATTEN_DB_12`) that refuses to sample while the solenoid is energized or within 3 seconds of turn-off.
- **Secure WebSocket Client (`ws_client.c`):** `wss://` with ESP-IDF CRT bundle, Bearer token auth, exponential-backoff reconnect, 50 s `"ping"` keep-alive for Cloudflare DO hibernation, 12-minute telemetry heartbeats, and an 8-entry duplicate `event_id` ring buffer.

## Prerequisites

- [ESP-IDF v5.2+](https://docs.espressif.com/projects/esp-idf/en/latest/esp32c3/get-started/) (tested with ESP-IDF v5.5.1).

## Build, Configure, and Flash

1. Open an **ESP-IDF Command Prompt / PowerShell** (or source `export.sh` / `export.bat`).
2. Navigate to the `firmware/` directory and set the target to `esp32c3`:
   ```bash
   cd firmware
   idf.py set-target esp32c3
   ```
3. Configure Wi-Fi credentials, Worker WSS URL, Device ID, Auth Token, Hall sensor mode, and ADC divider ratio:
   ```bash
   idf.py menuconfig
   ```
   Open **QR Vending Controller Configuration** and set:
   - **Wi-Fi SSID** & **Wi-Fi Password**
   - **Cloudflare Worker Base WSS URL** (e.g., `wss://qr-vending-controller.your-subdomain.workers.dev`)
   - **Device ID** (e.g., `box1`)
   - **Device Auth Token** (must match `DEVICE_AUTH_TOKEN` in Cloudflare)
   - **Battery Voltage Divider Ratio (x1000)** (default `5700` for 470 kΩ / 100 kΩ)
   - **Hall Effect Rotation Detection Mode** (`HOME_LEAVE_THEN_RETURN` or `END_OF_TURN_TRIGGER`)
4. Build the firmware:
   ```bash
   idf.py build
   ```
5. Connect the Seeed Studio XIAO ESP32-C3 over USB-C and flash + monitor:
   ```bash
   idf.py -p COMx flash monitor
   ```
   *(Replace `COMx` with your serial port, e.g., `COM4` on Windows or `/dev/ttyACM0` on Linux.)*
