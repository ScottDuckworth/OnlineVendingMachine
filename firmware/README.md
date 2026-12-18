# QR Vending Controller — ESP32-C6 Firmware

ESP-IDF v5.x firmware for the **Seeed Studio XIAO ESP32-C6**, designed for extended battery-powered operation on a 3S LiPo battery (9.9V–12.6V via a 3.3V PFM buck regulator) using **Wi-Fi 6 (802.11ax) Individual Target Wake Time (iTWT)**.

## Hardware Pinout (Seeed Studio XIAO ESP32-C6)

Boot-strapping pins (`GPIO4`, `GPIO5`, `GPIO8`, `GPIO9`, `GPIO15`) are avoided for external peripherals. (The on-board `BOOT` button on `GPIO9` is read only as an input at startup to trigger the Wi-Fi setup portal.)

| ESP32-C6 GPIO | XIAO Pin | Function | Notes |
| :--- | :--- | :--- | :--- |
| `GPIO0` | `D0` / `A0` | Battery ADC input (`ADC1_CH0`) | 470 kΩ to `VBAT+`, 100 kΩ + 100 nF to `GND` (divider ratio `5.7`) |
| `GPIO23` | `D5` | Shared sensor power-gate (`Q1` 2N2222 base) | Active HIGH via ~1 kΩ resistor during dispense; switches Hall + IR RX/TX `GND` (0 µA sleep) |
| `GPIO17` | `D7` | Solenoid MOSFET PWM/TRIG | Active HIGH, 1.5 kHz 10-bit LEDC PWM, initialized LOW on boot |
| `GPIO19` | `D8` | IR break-beam NPN output | Internal pull-up enabled; active LOW when beam broken (configurable in `menuconfig`) |
| `GPIO20` | `D9` | Hall sensor `OUT` | Internal pull-up enabled; active LOW when magnet detected |
| `GPIO3` / `GPIO14` | On-board RF switch | Antenna select | `GPIO3` LOW enables RF switch; `GPIO14` LOW = ceramic (default), HIGH = U.FL |

## Key Features

- **Wi-Fi 6 Individual Target Wake Time (iTWT):** Negotiates an announced, trigger-enabled iTWT schedule (~1.05 s wake interval, ~16.4 ms min wake duration by default, configurable in `menuconfig`) with 802.11ax routers for ~0.8–1.2 mA idle current at 3.3 V (~0.3–0.45 mA from 3S LiPo) while keeping unlock latency snappy (~0.5 s average). Automatically suspends iTWT during an active dispense and falls back gracefully to `WIFI_PS_MIN_MODEM` + Automatic Light Sleep on non-Wi-Fi-6 routers.
- **Two-Stage Wi-Fi & Local Setup (`captive_portal.c`, `local_setup.c`, `device_config.c`):** On a fresh flash (or holding `B`/`BOOT` on `GPIO9` for 6 s anytime while running), starts a temporary open AP (`VendingSetup-XXXX`, 1 Hz LED blink) with a DNS captive portal at `http://192.168.4.1` to configure only 2.4 GHz Wi-Fi credentials. Once on Wi-Fi (or holding `B`/`BOOT` for 2 s anytime while running), advertises `http://vending.local` via mDNS (double-blink LED) with a local setup page to configure the Cloudflare Worker URL, Device ID, and Auth Token from a computer. Automatically falls back to the captive portal if Wi-Fi fails for 30 s during setup, and shuts off completely during normal operation (or enters deep sleep after 5 min / 15 min idle) for 0 µA battery overhead.
- **Low Power:** Dynamic Frequency Scaling (160 MHz / 40 MHz), FreeRTOS Tickless Idle, Automatic Light Sleep, and `WIFI_PS_MIN_MODEM`.
- **Hit-and-Hold Solenoid Driver (`solenoid.c`):** 100% duty cycle for 200 ms pull-in, then 30% duty cycle hold at 1.5 kHz, backed by a hard-capped 65 s `esp_timer` safety shutoff.
- **Switched Hall Rotation State Machine (`hall_sensor.c`):** Shares the `Q1` (`2N2222` on `GPIO23`/`D5`) low-side power-gate for 0 µA sleep draw. Supports `HOME_LEAVE_THEN_RETURN` (default: requires `NO_MAGNET` >= 100 ms to arm, then `MAGNET_DETECTED` >= 30 ms) and `END_OF_TURN_TRIGGER`.
- **Switched IR Break-Beam Verification (`ir_sensor.c`):** Drives a 2N2222 on `GPIO23` (`D5`) only during active dispense and uses an ISR-safe edge detector (2 ms glitch filter) on `GPIO19` (`D8`) to verify an item physically drops during the turn or within a 2.5 s post-turn window—reporting `no_dispense` for an automatic refund if nothing drops.
- **Rest-Only Calibrated Battery ADC (`battery_adc.c`):** 16-sample averaged curve-fitting calibrated ADC (`ADC_ATTEN_DB_12`) that refuses to sample while the solenoid is energized or within 3 seconds of turn-off.
- **Secure WebSocket Client (`ws_client.c`):** `wss://` with ESP-IDF CRT bundle, Bearer token auth, exponential-backoff reconnect, 50 s `"ping"` keep-alive for Cloudflare DO hibernation, 12-minute telemetry heartbeats, and an 8-entry duplicate `event_id` ring buffer.

## Prerequisites

- [ESP-IDF v5.2+](https://docs.espressif.com/projects/esp-idf/en/latest/esp32c6/get-started/) (tested with ESP-IDF v5.5.1).

## Build, Configure, and Flash

1. Open an **ESP-IDF Command Prompt / PowerShell** (or source `export.sh` / `export.bat`).
2. Navigate to the `firmware/` directory and set the target to `esp32c6`:
   ```bash
   cd firmware
   idf.py set-target esp32c6
   ```
3. *(Optional)* Customize hardware/TWT defaults via `menuconfig`:
   ```bash
   idf.py menuconfig
   ```
   Open **QR Vending Controller Configuration** to adjust:
   - **Wi-Fi 6 iTWT** enable, wake interval exponent/mantissa (default ~1.05 s), and minimum wake duration (default ~16.4 ms)
   - **External U.FL Antenna** toggle (default: built-in ceramic antenna)
   - **Battery Voltage Divider Ratio (x1000)** (default `5700` for 470 kΩ / 100 kΩ)
   - **Hall Effect Rotation Detection Mode** (`HOME_LEAVE_THEN_RETURN` or `END_OF_TURN_TRIGGER`)
   - *(Wi-Fi credentials, Worker URL, Device ID, and Auth Token can be left at defaults and configured from a phone via the Wi-Fi Captive Portal after flashing.)*
4. Build the firmware:
   ```bash
   idf.py build
   ```
5. Connect the Seeed Studio XIAO ESP32-C6 over USB-C and flash + monitor:
   ```bash
   idf.py -p COMx flash monitor
   ```
   *(Replace `COMx` with your serial port, e.g., `COM4` on Windows or `/dev/ttyACM0` on Linux.)*
