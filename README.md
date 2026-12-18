# QR-Activated Battery Vending Controller

A complete, battery-powered, QR-code-activated vending machine controller built on a **Seeed Studio XIAO ESP32-C6** (with Wi-Fi 6 Target Wake Time), **Cloudflare Workers + SQLite Durable Objects**, **Stripe Payment Links & Webhooks**, and **ntfy.sh** alerts.

Customers scan a static QR code on the machine, pay via Stripe, and turn the handle to dispense. If the machine is offline, busy, low on battery, or the customer doesn't turn the handle within 60 seconds, the system either blocks payment upfront or issues an **automatic Stripe refund** and sends you a push notification.

---

## Operator Setup Guide (No Coding Required)

### Step 1: Deploy the Cloud Backend to Cloudflare

Deploy the `cloud/` Worker directly to a free [Cloudflare account](https://dash.cloudflare.com/sign-up) using Wrangler (no GitHub account required — you only need [Node.js](https://nodejs.org/) installed on the computer running the deploy):

1. Open a terminal in the `cloud/` folder and install dependencies:
   ```bash
   cd cloud
   npm install
   ```
2. Sign in to the target Cloudflare account (this opens a browser window to authorize Wrangler):
   ```bash
   npx wrangler login
   ```
   *(If you are deploying to a friend's or another operator's Cloudflare account from a computer you've already logged into, run `npx wrangler logout` first, then `npx wrangler login`, and confirm the active account with `npx wrangler whoami`.)*
3. Deploy the Worker and its SQLite Durable Object:
   ```bash
   npm run deploy
   ```
   *(On a brand-new Cloudflare account, Wrangler will prompt you to choose a free `*.workers.dev` subdomain on the first deploy.)*
4. Copy the live Worker URL printed at the end — it will look like:
   `https://qr-vending-controller.<your-subdomain>.workers.dev`

> **Windows PowerShell note:** If PowerShell reports that `running scripts is disabled on this system`, use `npm.cmd` and `npx.cmd` instead (for example, `npm.cmd install`, `npx.cmd wrangler login`, and `npm.cmd run deploy`).

---

### Step 2: Create a Stripe Payment Link

1. Sign in to the [Stripe Dashboard](https://dashboard.stripe.com/).
   - *(If Stripe asks "How do you want to accept payments?", select **Shareable payment links**, leave **Invoices** unchecked, and click **Save**.)*
   - *(Use a **Sandbox** while testing, or your **Live** account when ready to accept real payments.)*
2. In the left sidebar, go to **Product catalog** → **+ Add product**, set your item name and price, and save.
3. Create a Payment Link for your product (any of these work):
   - Open your product, find the price row under **Pricing**, and click **`...`** on the far right of that price row → **Create payment link**; **or**
   - Click the purple **`+`** button in the top-right corner → **Payment link** and select your product; **or**
   - Type `Payment links` in the top search bar and click **+ New**.
4. *(Optional, for multiple machines)* Under **Metadata**, add `deviceId` = `box1` (if omitted, the backend uses `DEFAULT_DEVICE_ID`, which defaults to `box1`).
5. Copy the Payment Link URL (it starts with `https://buy.stripe.com/...`).

---

### Step 3: Configure the Stripe Webhook

1. In the Stripe Dashboard, click **Developers** (bottom-left) or search for **Webhooks** in the top search bar to open **Workbench → Webhooks**, then click **+ Add destination**.
2. Configure the event destination:
   - **Event destination scope:** **Your account**
   - **Payload style:** **Snapshot** *(important — do **not** select **Thin**; the Worker expects the full snapshot event payload)*
   - **Events:** Search for and check **`checkout.session.completed`**
   - Click **Continue**.
3. Under **Destination type**, select **Webhook endpoint** and click **Continue**.
4. Fill in the destination details:
   - **Destination name:** any descriptive label (e.g., `QR Vending Controller`)
   - **Endpoint URL:**
     ```text
     https://qr-vending-controller.<your-subdomain>.workers.dev/webhook/stripe
     ```
   - **Description:** *(optional)* e.g., `Unlocks vending machine on checkout.session.completed`
   - Leave **Activate destination** checked and click **Create destination**.
5. On the destination details page (right side under **Signing secret**), click the **eye icon** to reveal and copy the `whsec_...` value.
6. Copy your **Secret key** (`sk_live_...` for production or `sk_test_...` for Sandbox/testing) from the **API keys** card on the **Home** page (or **Developers → API keys**). *(You do not need the Publishable key `pk_...`.)*

---

### Step 4: Set Up Push Notifications with ntfy

1. Install the free **ntfy** app on your phone:
   - [iOS App Store](https://apps.apple.com/us/app/ntfy/id1625396347)
   - [Google Play Store](https://play.google.com/store/apps/details?id=io.heckel.ntfy)
2. Open the **ntfy** app, tap **+**, and tap **Generate name** to create a random private topic name (or type your own long, hard-to-guess name like `vending-box1-9f3a8c2e7b41` — treat it like a password).
3. Tap **Subscribe**, and copy/note the exact topic name for Step 5 below.
4. You will now receive instant phone alerts for:
   - Completed purchases (device ID, amount, and battery voltage)
   - Automatic refunds (timeout, offline, or lost connection)
   - Empty or jammed machine alerts (no item detected by IR sensor; automatically marks the machine Out of Service after 2 consecutive misses)
   - Low battery warnings (`< 11.1V` and critical `< 10.5V`)
   - Machine offline alerts (`> 25 minutes` without a heartbeat)

---

### Step 5: Paste Your Secrets into Cloudflare

1. Open the [Cloudflare Dashboard](https://dash.cloudflare.com/) → **Workers & Pages** → select **`qr-vending-controller`**.
2. Go to **Settings** → **Variables and Secrets** and add the following **Secrets** (encrypted):

| Secret Name | Value |
| :--- | :--- |
| `DEVICE_AUTH_TOKEN` | A long random password you invent (must match the token configured on the ESP32-C6) |
| `STRIPE_SECRET_KEY` | Your Stripe Secret Key (`sk_live_...` or `sk_test_...`) |
| `STRIPE_WEBHOOK_SECRET` | Your Stripe Webhook Signing Secret (`whsec_...`) |
| `STRIPE_PAYMENT_LINK` | Your Stripe Payment Link (`https://buy.stripe.com/...`) |
| `NTFY_TOPIC` | Your private ntfy topic name (e.g., `vending-box1-9f3a8c2e7b41`) |

3. *(Optional)* Verify `DEFAULT_DEVICE_ID` is set to `box1` under Plaintext Variables.
4. Click **Deploy** / **Save** to apply the secrets.

---

### Step 6: Configure the Vending Machine Over Wi-Fi (Phone Setup)

You do not need a computer or app to configure Wi-Fi or your Cloudflare settings on the machine:

1. Power on the vending controller. On a fresh board (or anytime you hold the XIAO ESP32-C6's **BOOT** button for 2 seconds while powering on/resetting), its built-in yellow user LED (`GPIO15`) **blinks at 1 Hz** and it broadcasts a temporary setup Wi-Fi network named **`VendingSetup-XXXX`**.
2. Join **`VendingSetup-XXXX`** from any iPhone or Android phone. A setup page will pop up automatically (if not, open `http://192.168.4.1` in your browser).
3. Enter:
   - Your **2.4 GHz Wi-Fi Network Name** and **Password**
   - Your **Cloudflare Worker URL** (`https://qr-vending-controller.<your-subdomain>.workers.dev`)
   - **Device ID** (`box1`)
   - **Device Auth Token** (the exact `DEVICE_AUTH_TOKEN` you set in Step 5)
4. Tap **Save & Reboot**. Settings are saved to flash, the setup network shuts off completely (zero battery overhead), and the controller connects to your Wi-Fi and Cloudflare Worker.

> **Battery protection:** If setup mode is left idle for 5 minutes without saving, the controller automatically enters deep sleep to protect the battery.

---

### Step 7: Generate and Print Your Static QR Code

1. Use any free QR code generator to create a **static URL QR code** pointing to your Worker's payment gate (NOT directly to Stripe):
   ```text
   https://qr-vending-controller.<your-subdomain>.workers.dev/pay/box1
   ```
2. Print and affix the QR code to the front of your vending machine.
   - **Why `/pay/box1` instead of Stripe directly?** Before redirecting to Stripe, the Worker checks in real time that the machine is online, recently checked in, has a healthy battery (`>= 10.8V`), is not locked out as empty/jammed (after 2 consecutive failed IR drops), and is not currently in use. If anything is wrong, the customer sees a friendly "Temporarily Out of Service" or "Machine in use" page and is never charged.
3. Bookmark your live operator status page on your phone:
   ```text
   https://qr-vending-controller.<your-subdomain>.workers.dev/status/box1
   ```
   *(If the machine is locked Out of Service after 2 consecutive empty/jammed vends, refill/unjam it and clear the lockout with `POST /admin/clear-empty/box1` using `Authorization: Bearer <DEVICE_AUTH_TOKEN>`, or run a successful test unlock.)*

---

## Monorepo Layout

```text
/
├── README.md        # This operator handoff guide
├── SPEC.md          # Complete technical specification
├── cloud/           # Cloudflare Worker + SQLite Durable Object (TypeScript + Vitest)
└── firmware/        # ESP-IDF v5.x firmware for Seeed Studio XIAO ESP32-C6 (C)
```

- **Cloud development & tests:** See `cloud/package.json` (`npm install && npm test`).
- **ESP32-C6 firmware build & flash:** See [`firmware/README.md`](firmware/README.md).

---

## Testing Without Real Payments

You can verify the cloud backend, WebSocket connection, solenoid PWM, Hall effect sensor, and battery telemetry without spending real money using any of the options below.

### Option 1: Direct Test Unlock Endpoint (Fastest for Hardware Testing)

The Worker includes a gated `POST /test/unlock/:deviceId` route that bypasses Stripe completely while exercising the real Durable Object state machine, WebSocket `unlock` → `ack` → `result` flow, solenoid, and Hall sensor. If a test unlock times out, Stripe refunds are skipped and you receive a `[TEST]` notification in `ntfy`.

1. In the Cloudflare Dashboard → **Workers & Pages** → **`qr-vending-controller`** → **Settings** → **Variables and Secrets**, add a plaintext variable:
   - `ENABLE_TEST_UNLOCK` = `true`
2. Trigger an unlock using your `DEVICE_AUTH_TOKEN`:
   - **curl (macOS / Linux / Git Bash):**
     ```bash
     curl -X POST \
       -H "Authorization: Bearer YOUR_DEVICE_AUTH_TOKEN" \
       https://qr-vending-controller.<your-subdomain>.workers.dev/test/unlock/box1
     ```
   - **PowerShell (Windows):**
     ```powershell
     Invoke-RestMethod -Method Post `
       -Headers @{ Authorization = "Bearer YOUR_DEVICE_AUTH_TOKEN" } `
       -Uri "https://qr-vending-controller.<your-subdomain>.workers.dev/test/unlock/box1"
     ```
3. **Important:** Remove `ENABLE_TEST_UNLOCK` (or set it to `false`) once bench testing is complete. When disabled, the route returns `404 Not Found`.

### Option 2: Stripe Sandbox / Test Mode (Full End-to-End Including Refunds)

1. Open a **Sandbox** (or toggle **Test mode** ON) in the [Stripe Dashboard](https://dashboard.stripe.com/).
2. Follow Steps 2 and 3 above inside the Sandbox to create a test Payment Link and Webhook destination (`checkout.session.completed` with **Snapshot** payload style), and set your Cloudflare secrets to the `sk_test_...`, `whsec_...`, and test Payment Link values.
3. Scan `/pay/box1` and check out with Stripe's test card (`4242 4242 4242 4242`, any future expiry and CVC), or trigger a webhook from the Stripe CLI:
   ```bash
   stripe trigger checkout.session.completed
   ```
4. Verify both happy-path dispenses and 60-second automatic refunds in the Stripe Test Dashboard.

### Option 3: Firmware-Only Serial Monitoring

Connect the XIAO ESP32-C6 via USB-C and run `idf.py -p COMx monitor` from `firmware/` to watch live logs for Wi-Fi connection, Wi-Fi 6 iTWT negotiation, SNTP sync, battery ADC readings, WebSocket heartbeats, solenoid pull-in/hold PWM transitions, and Hall sensor arm/trigger events.

---

## System Wiring Schematic

![QR-Activated Vending Controller System Wiring Schematic](docs/wiring-schematic.svg)

### Bill of Materials & Pinout Summary

| Component | Value / Part | Connection |
| :--- | :--- | :--- |
| **Microcontroller** | Seeed Studio XIAO ESP32-C6 | Powered via `3V3` pin directly from 3.3 V PFM buck (bypasses on-board LDO) |
| **Battery & Fuse** | 3S LiPo (9.9–12.6 V) + **F1** 3 A–5 A inline fuse | `VBAT+` through fuse to Buck `VIN`, D4184 `VIN+`, Solenoid `+`, and `R1` |
| **3.3 V Regulator** | Low-Iq 3.3 V PFM Buck Converter | `VIN` ← fused `VBAT+`; `VOUT` → XIAO `3V3`, Hall `VCC`, and IR RX/TX `VCC` |
| **Battery Sense Divider** | **R1** `470 kΩ` (1%), **R2** `100 kΩ` (1%), **C1** `100 nF` | Midpoint (`VBAT / 5.7`) → XIAO **`D0` / `A0` (`GPIO0`)**; `C1` parallel to `R2` |
| **Solenoid Drive** | D4184 Optoisolated MOSFET Module + **C2** `100 µF / 16 V` *(optional)* | `TRIG` ← XIAO **`D7` (`GPIO17`)** (1.5 kHz PWM); `C2` across `VBAT+`/`GND` near module |
| **12 V Solenoid & Flyback** | 12 V Latch Solenoid + **D1** `1N4007` (or `1N5819`) | Coil between `VBAT+` and D4184 `OUT-`; `D1` cathode to `VBAT+`, anode to `OUT-` |
| **Hall Rotation Sensor** | A3144 / 3144E Open-Collector Hall Switch (active LOW) | `VCC` → `3.3 V`; `GND` → `Q1` Collector; `OUT` → XIAO **`D9` (`GPIO20`)** (internal pull-up) |
| **IR Break-Beam & Switch** | NPN IR Receiver + Emitter + **Q1** `2N2222` + **R3** `1 kΩ` | RX/TX `VCC` → `3.3 V`; RX/TX `GND` → `Q1` Collector; `Q1` Emitter → `GND`; `Q1` Base ← `R3` ← **`D5` (`GPIO23`)**; RX `OUT` → **`D8` (`GPIO19`)** (internal pull-up, active LOW) |
