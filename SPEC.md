Below is a complete, self-contained specification you can save as `SPEC.md` (or paste directly into your Antigravity agent). It defines the monorepo layout, shared protocol, Cloudflare backend, ESP-IDF firmware, and non-technical handoff docs.

---

```markdown
# Project Specification: QR-Activated Battery Vending Controller

## 1. Objective & Architecture Overview
Build a complete, production-ready monorepo containing all software for a battery-powered, QR-code-activated gumball-style vending machine.

- **Hardware:** Seeed Studio XIAO ESP32-C3 powered by a 3S LiPo battery (9.9V–12.6V) via a 3.3V PFM buck regulator, driving a 12V solenoid (via a D4184 MOSFET module) and a switched Hall effect handle-rotation sensor.
- **Cloud Backend:** Single-service **Cloudflare Workers + SQLite-backed Durable Objects** (Free Tier) using the WebSocket Hibernation API.
- **Payments:** **Stripe Payment Links** + signed **Stripe Webhooks** + **Stripe Refunds API** for automatic refunds on failure or timeout.
- **Notifications:** **ntfy.sh** push notifications for low battery, offline alerts, and automatic refunds.
- **Deployment Goal:** Non-tech-savvy operator handoff via a one-click **"Deploy to Cloudflare"** button in `README.md`.

---

## 2. Monorepo Structure
Create a single Git repository with the following layout:

```text
/
├── README.md                  # Operator handoff guide + "Deploy to Cloudflare" button
├── SPEC.md                    # This specification
├── cloud/                     # Cloudflare Worker + Durable Object (TypeScript)
│   ├── package.json
│   ├── tsconfig.json
│   ├── wrangler.jsonc         # Must configure Durable Object with new_sqlite_classes
│   ├── src/
│   │   ├── index.ts           # Worker router (/ws, /pay, /webhook/stripe, /status)
│   │   ├── device-do.ts       # DeviceDurableObject (WebSocket Hibernation, SQLite, Alarms)
│   │   ├── stripe.ts          # HMAC-SHA256 webhook verification + Refunds API client
│   │   ├── notify.ts          # ntfy.sh push notification helper
│   │   └── html.ts            # Mobile-friendly HTML pages (Out of Service, In Use, Status)
│   └── test/                  # Vitest unit tests (Stripe sig, DO state machine, timeouts)
└── firmware/                  # ESP-IDF v5.x project (C/C++) for Seeed Studio XIAO ESP32-C3
    ├── CMakeLists.txt
    ├── sdkconfig.defaults     # Tickless idle, DFS, PM, Wi-Fi light sleep defaults
    ├── main/
    │   ├── CMakeLists.txt
    │   ├── Kconfig.projbuild  # Menuconfig options for Wi-Fi, WSS URL, Device ID, Auth Token
    │   ├── main.c             # App entry, Wi-Fi + SNTP + PM init
    │   ├── ws_client.c/.h     # esp_websocket_client, auto-reconnect, ping, JSON protocol
    │   ├── solenoid.c/.h      # LEDC PWM hit-and-hold driver + 60s hardware safety timer
    │   ├── hall_sensor.c/.h   # Switched VCC + leave-then-return rotation state machine
    │   └── battery_adc.c/.h   # Calibrated ADC reading for 3S divider (rest-only)
    └── README.md              # Build, menuconfig, and flash instructions

```

---

## 3. Shared WebSocket Protocol Contract

* **Endpoint:** `wss://<worker-host>/ws/<deviceId>`
* **Authentication:** `Authorization: Bearer <DEVICE_AUTH_TOKEN>` header on the HTTP Upgrade request. Worker rejects unauthorized upgrades with `401` before touching the Durable Object.
* **Keep-Alive:** ESP32 sends a WebSocket ping every 45–60 seconds (or text `"ping"` handled by `setWebSocketAutoResponse(new WebSocketRequestResponsePair("ping", "pong"))`) so the Durable Object remains hibernated.

### Device → Cloud Messages (JSON)

1. **Periodic Telemetry Heartbeat** (every 10–15 minutes, and immediately after any dispense/timeout):
```json
{ "type": "telemetry", "vbat": 11.42 }

```


2. **Command Acknowledgment** (sent immediately upon energizing solenoid):
```json
{ "type": "ack", "id": "<stripe_event_id>" }

```


3. **Dispense Result** (sent when handle completes rotation or 60s local timer expires):
```json
{ "type": "result", "id": "<stripe_event_id>", "status": "dispensed" | "timeout", "vbat": 11.38 }

```



### Cloud → Device Messages (JSON)

1. **Unlock Command:**
```json
{ "type": "unlock", "id": "<stripe_event_id>", "timeout_ms": 60000 }

```



---

## 4. Component 1: Cloud Backend (`cloud/`)

### Configuration & Secrets (`wrangler.jsonc`)

* Use `new_sqlite_classes: ["DeviceDurableObject"]` in `migrations`.
* Required Secrets / Env Vars:
* `DEVICE_AUTH_TOKEN`: Shared secret for ESP32 WebSocket auth.
* `STRIPE_SECRET_KEY`: Used to call `POST https://api.stripe.com/v1/refunds`.
* `STRIPE_WEBHOOK_SECRET`: Used to verify `Stripe-Signature` header (`t=...,v1=...`) via Web Crypto HMAC-SHA256 with constant-time comparison and 5-minute replay tolerance.
* `STRIPE_PAYMENT_LINK`: Destination URL for `/pay/:deviceId` redirects.
* `NTFY_TOPIC`: Random secret topic string for `https://ntfy.sh/<NTFY_TOPIC>`.
* `DEFAULT_DEVICE_ID`: Default device ID (e.g., `box1`) if Stripe webhook metadata does not specify one.



### HTTP Routes (`src/index.ts`)

* **`GET /ws/:deviceId`**: Validate `DEVICE_AUTH_TOKEN`, then forward WebSocket upgrade to the `DeviceDurableObject` for `deviceId`.
* **`GET /pay/:deviceId`**: Query `DeviceDurableObject` health gate.
* Pass criteria: `isOnline` (`getWebSockets().length > 0`), `isFresh` (`Date.now() - lastSeen < 15 * 60 * 1000`), `hasBattery` (`vbat >= 10.2`), and `!inUse` (no active `pending_ack` or `waiting_for_turn` session).
* If pass: Return `302 Found` to `STRIPE_PAYMENT_LINK` with `Cache-Control: no-store`.
* If `inUse`: Return `503` HTML ("Machine in use, please wait a moment") with `Cache-Control: no-store`.
* Otherwise: Return `503` HTML ("Temporarily Out of Service") with `Cache-Control: no-store`.


* **`POST /webhook/stripe`**:
* Verify `Stripe-Signature` using raw request body. Return `400` on invalid signature.
* Handle `checkout.session.completed` (extract `event.id`, `payment_intent`, and `deviceId` from metadata or `DEFAULT_DEVICE_ID`).
* Forward to `DeviceDurableObject` and return `200 OK` immediately (do not hold the HTTP response open for hardware timeouts).



### Durable Object Logic (`src/device-do.ts`)

* **WebSocket Hibernation:** Accept sockets with `this.ctx.acceptWebSocket(server)`. Persist `{ vbat, lastSeen }` on the socket via `ws.serializeAttachment()` and in SQLite. Never rely on in-memory fields surviving hibernation.
* **SQLite Tables:**
* `events (event_id TEXT PRIMARY KEY, payment_intent TEXT, state TEXT, created_at INTEGER)` — enforces idempotency against Stripe webhook retries.
* `alerts (key TEXT PRIMARY KEY, count INTEGER, last_sent_at INTEGER, active INTEGER)` — tracks battery/offline hysteresis.


* **Two-Stage Dispense State Machine (using Durable Object Alarms):**
1. **`pending_ack` (10s Alarm):**
* Deduplicate `event_id`. If already processed, return.
* Insert row with `state = 'pending_ack'`, send `unlock` JSON over active WebSocket, set DO Alarm for `now + 10_000`.
* If no active WebSocket exists, immediately refund via Stripe API and notify `ntfy.sh`.


2. **On `ack` received:**
* Update row to `state = 'waiting_for_turn'`, move DO Alarm to `now + 70_000` (60s local timeout + 10s network buffer).


3. **On `result` received:**
* If `dispensed`: Update `state = 'dispensed'`, reschedule alarm for offline heartbeat watch.
* If `timeout`: Update `state = 'refunded_timeout'`, issue Stripe refund for `payment_intent`, notify `ntfy.sh`, reschedule alarm for offline heartbeat watch.


4. **On `alarm()` firing:**
* If active row is `pending_ack`: Close stale WebSocket, mark `refunded_no_ack`, issue Stripe refund, notify `ntfy.sh`.
* If active row is `waiting_for_turn`: Mark `refunded_lost_conn`, issue Stripe refund, notify `ntfy.sh`.
* If no active dispense and `now - lastSeen > 25 * 60 * 1000`: Send `"Machine offline — check battery or Wi-Fi"` to `ntfy.sh` (max once per 24h until reconnected).




* **Battery Alert Hysteresis:**
* Low warning threshold: `< 10.5V`. Critical threshold: `< 10.0V`.
* Require 2 consecutive readings below threshold before alerting.
* Rate-limit alerts to once per 24 hours; reset alert latch when `vbat >= 11.5V`.



---

## 5. Component 2: Firmware (`firmware/`)

### Target & Pinout (Seeed Studio XIAO ESP32-C3)

Avoid boot-strapping pins (`GPIO8`, `GPIO9`).

* **`GPIO2` (`D0`/`A0`)**: Battery ADC input (470 kΩ to `VBAT+`, 100 kΩ + 100 nF to `GND`; divider ratio = `5.7`).
* **`GPIO5` (`D3`)**: Solenoid MOSFET PWM/TRIG output (active HIGH, initialized LOW on boot).
* **`GPIO6` (`D4`)**: Hall effect sensor `VCC` power-gate (driven HIGH only during active unlock; LOW during sleep for 0 µA draw).
* **`GPIO7` (`D5`)**: Hall effect sensor `OUT` (`GPIO_PULLUP_ENABLE`, active LOW when magnet detected).

### Power Management (`sdkconfig.defaults` + `main.c`)

* Enable `CONFIG_PM_ENABLE=y`, `CONFIG_FREERTOS_USE_TICKLESS_IDLE=y`, `CONFIG_PM_DFS_INIT_AUTO=y`.
* Configure `esp_pm_config_t` for ESP32-C3 (`max_freq_mhz = 160`, `min_freq_mhz = 40`, `light_sleep_enable = true`).
* Set Wi-Fi power save to `WIFI_PS_MIN_MODEM` so the chip enters Automatic Light Sleep between DTIM beacons (~3–3.6 mA average).
* Ensure no busy-wait loops or unnecessary timers keep the CPU awake when idle.

### Solenoid PWM Hit-and-Hold (`solenoid.c`)

* Use ESP-IDF `ledc` peripheral at **1.5 kHz** (10-bit resolution) for compatibility with optoisolated D4184 modules.
* On `unlock`:
1. Drive `GPIO5` to **100% duty cycle for 200 ms** (pull-in).
2. Drop to **30% duty cycle** (hold).
3. Start an `esp_timer` one-shot safety timer for `timeout_ms` (default 60,000 ms, hard-capped at 65,000 ms).


* On completion or timeout: Set PWM duty to `0`, stop timer, drive `GPIO5` LOW.

### Hall Effect Rotation Detection (`hall_sensor.c`)

* Power on `GPIO6` (`HIGH`), wait 10 ms for sensor stabilization.
* Implement a **leave-then-return** state machine (handles a magnet resting at home):
* If magnet is initially present, require `NO_MAGNET` continuously for >= 100 ms before arming.
* Once armed, require `MAGNET_DETECTED` continuously for >= 30 ms (debounce) to confirm full handle rotation.
* Make the mode configurable via `Kconfig` (`HOME_LEAVE_THEN_RETURN` vs `END_OF_TURN_TRIGGER`).


* Immediately power off `GPIO6` (`LOW`) once rotation is detected or timeout expires.

### Battery Voltage Sensing (`battery_adc.c`)

* Use `esp_adc/adc_oneshot.h` with `adc_cali` curve-fitting calibration (`ADC_ATTEN_DB_12`).
* Average 16 samples and multiply by `5.7` (470k/100k divider, configurable in `Kconfig`).
* **Rest-only rule:** Never sample while the solenoid is energized. Wait at least 3 seconds after solenoid de-energization before taking the post-dispense voltage reading.

### WebSocket Client (`ws_client.c`)

* Use `esp_websocket_client` over `wss://` with `esp_crt_bundle_attach` for TLS verification.
* Send `Authorization: Bearer <token>` header.
* Enable automatic reconnect with exponential backoff.
* Send keep-alive ping every 50 seconds; send `telemetry` JSON every 12 minutes.
* Maintain a small ring buffer (last 8 `event_id`s) in RAM to ignore duplicate `unlock` commands.

---

## 6. Component 3: Handoff Documentation (`README.md`)

Include a clear, non-technical setup guide covering:

1. A **"Deploy to Cloudflare"** button (`https://deploy.workers.cloudflare.com/?url=<repo_url>`) pointing to `cloud/`.
2. Step-by-step instructions to create a Stripe Payment Link, configure the Stripe Webhook (`checkout.session.completed`), and paste the secrets into the Cloudflare dashboard.
3. Step-by-step instructions to install the **ntfy** mobile app and subscribe to the private topic.
4. How to generate and print the static QR code pointing to `https://<worker>.workers.dev/pay/box1`.

---

## 7. Verification & Acceptance Criteria

1. **Cloud Unit Tests (`cloud/test/`):** Run `npm test` and verify passing tests for:
* Stripe HMAC-SHA256 signature verification (valid, invalid, expired timestamp).
* `/pay/:deviceId` gate logic (online + good battery → 302; offline, stale, low battery, or in-use → 503 with `Cache-Control: no-store`).
* Duplicate Stripe webhook `event.id` is ignored.
* Stage 1 (10s no-ACK) and Stage 2 (70s no-result) alarms trigger Stripe refund + `ntfy.sh` alert.
* Battery hysteresis requires 2 consecutive low readings and resets above 11.5V.


2. **Firmware Build:** Ensure `firmware/` is valid ESP-IDF v5.x C code targeting `esp32c3` with zero compiler warnings when built with `idf.py set-target esp32c3 && idf.py build`.

```