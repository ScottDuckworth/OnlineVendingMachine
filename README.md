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
4. Note the live Worker URL printed at the end — it will look like:
   `https://qr-vending-controller.<your-subdomain>.workers.dev`
5. Open the [Cloudflare Dashboard](https://dash.cloudflare.com/) → **Workers & Pages** → select **`qr-vending-controller`** → **Settings** → **Variables and Secrets**. **Keep this tab open**—you will add each encrypted **Secret** here as you create it in Steps 2–4.

> **Windows PowerShell note:** If PowerShell reports that `running scripts is disabled on this system`, use `npm.cmd` and `npx.cmd` instead (for example, `npm.cmd install`, `npx.cmd wrangler login`, and `npm.cmd run deploy`).

---

### Step 2: Set Up Stripe (Add Secrets as You Go)

Sign in to the [Stripe Dashboard](https://dashboard.stripe.com/).
- *(If Stripe asks "How do you want to accept payments?", select **Shareable payment links**, leave **Invoices** unchecked, and click **Save**.)*
- *(Use a **Sandbox** while testing, or your **Live** account when ready to accept real payments.)*

#### 2A. Create a Payment Link → `STRIPE_PAYMENT_LINK`
1. In the left sidebar, go to **Product catalog** → **+ Add product**, set your item name and price, and save.
2. Create a Payment Link for your product (any of these work):
   - Open your product, find the price row under **Pricing**, and click **`...`** on the far right of that price row → **Create payment link**; **or**
   - Click the purple **`+`** button in the top-right corner → **Payment link** and select your product; **or**
   - Type `Payment links` in the top search bar and click **+ New**.
3. *(Optional, for multiple machines)* Under **Metadata**, add `deviceId` = `box1` (if omitted, the backend uses `DEFAULT_DEVICE_ID`, which defaults to `box1`).
4. Copy the Payment Link URL (`https://buy.stripe.com/...`).
5. In your open **Cloudflare Variables and Secrets** tab, click **+ Add**, choose type **Secret**, set Name = **`STRIPE_PAYMENT_LINK`**, and paste that URL.

#### 2B. Copy Your API Secret Key → `STRIPE_SECRET_KEY`
This key allows the Worker to issue automatic refunds if a dispense fails or times out. *(It is different from the Webhook Signing Secret in 2C below, and you do **not** need the Publishable key `pk_...`.)*

1. In the Stripe Dashboard, click **Developers** (bottom-left) → **API keys** (or search `API keys` in the top search bar).
2. Under **Standard keys**, find **Secret key**:
   - **Sandbox / Test mode:** click **Reveal test key** and copy the `sk_test_...` value.
   - **Live mode:** click **Reveal live key** to copy `sk_live_...`. *(Stripe only lets you reveal a live secret key once—if it was already revealed previously, click **Create secret key**, or **Create restricted key** with **Refunds: Write** permission.)*
3. In your open **Cloudflare Variables and Secrets** tab, add a **Secret** named **`STRIPE_SECRET_KEY`** with that `sk_live_...` / `sk_test_...` value.

#### 2C. Configure the Webhook → `STRIPE_WEBHOOK_SECRET`
This signing secret lets the Worker verify that incoming payment notifications genuinely came from Stripe.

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
6. In your open **Cloudflare Variables and Secrets** tab, add a **Secret** named **`STRIPE_WEBHOOK_SECRET`** with that `whsec_...` value.

---

### Step 3: Set Up Push Notifications with ntfy → `NTFY_TOPIC`

1. Install the free **ntfy** app on your phone:
   - [iOS App Store](https://apps.apple.com/us/app/ntfy/id1625396347)
   - [Google Play Store](https://play.google.com/store/apps/details?id=io.heckel.ntfy)
2. Open the **ntfy** app, tap **+**, and type a long, hard-to-guess private topic name (e.g., `vending-box1-9f3a8c2e7b41` — treat it like a password, since anyone who knows the topic name can read or send alerts to it).
3. Tap **Subscribe**.
4. In your open **Cloudflare Variables and Secrets** tab, add a **Secret** named **`NTFY_TOPIC`** with that exact topic name.
5. You will now receive instant phone alerts for:
   - Completed purchases (device ID, amount, and battery voltage)
   - Automatic refunds (timeout, offline, or lost connection)
   - Empty or jammed machine alerts (no item detected by IR sensor; automatically marks the machine Out of Service after 2 consecutive misses)
   - Low battery warnings (`< 11.1V` and critical `< 10.5V`)
   - Machine offline alerts (`> 25 minutes` without a heartbeat)

---

### Step 4: Add `DEVICE_AUTH_TOKEN`, Verify & Deploy Cloudflare

1. Invent a long random password for **`DEVICE_AUTH_TOKEN`** and copy it to your clipboard (you will paste it into the vending controller in Step 5 right after deploying).
2. In your open **Cloudflare Variables and Secrets** tab, add a **Secret** named **`DEVICE_AUTH_TOKEN`** with that password.
3. Confirm you now have all **5 encrypted Secrets** defined:

| Secret Name | Expected Format |
| :--- | :--- |
| `DEVICE_AUTH_TOKEN` | Your invented device password (copied to clipboard for Step 5) |
| `STRIPE_PAYMENT_LINK` | `https://buy.stripe.com/...` (from Step 2A) |
| `STRIPE_SECRET_KEY` | `sk_live_...` or `sk_test_...` (from Step 2B — **API keys**) |
| `STRIPE_WEBHOOK_SECRET` | `whsec_...` (from Step 2C — **Webhooks**) |
| `NTFY_TOPIC` | Your private ntfy topic name (from Step 3) |

4. *(Optional)* Verify `DEFAULT_DEVICE_ID` is set to `box1` under Plaintext Variables.
5. Click **Deploy** / **Save** to apply all secrets to your live Worker.

---

### Step 5: Connect & Pair the Vending Machine

Now that your cloud backend is live, connect the controller to Wi-Fi from your phone and paste your Worker URL and `DEVICE_AUTH_TOKEN` from your computer:

1. Power on the vending controller. On a fresh board (or anytime while running, by holding the XIAO ESP32-C6's **`B` (BOOT)** button for **6 seconds** until the LED fast-blinks), its built-in yellow user LED (`GPIO15`) **blinks at 1 Hz** and it broadcasts a temporary setup Wi-Fi network named **`VendingSetup-XXXX`**.
2. Join **`VendingSetup-XXXX`** from any iPhone or Android phone. A setup page will pop up automatically (if not, open `http://192.168.4.1` in your browser).
3. Enter your **2.4 GHz Wi-Fi Network Name** and **Wi-Fi Password**, then tap **Save & Connect**.
4. The controller reboots and joins your Wi-Fi network. *(If the Wi-Fi password was mistyped, it automatically falls back to `VendingSetup-XXXX` after 30 seconds.)*
5. Once connected to your Wi-Fi, the yellow LED **double-blinks every 2 seconds**. On your computer (connected to the same Wi-Fi network), open:
   ```text
   http://vending.local
   ```
   *(If `.local` doesn't resolve on your network, open the device's IP address from your router instead.)*
6. Enter:
   - **Cloudflare Worker URL** (from Step 1)
   - **Device ID** (`box1`, or your machine's ID)
   - **Device Auth Token** (paste the exact `DEVICE_AUTH_TOKEN` from Step 4)
7. Click **Save & Reboot**. Settings are saved to flash, the local setup server and mDNS shut off completely (zero battery overhead, yellow LED turns off), and the controller connects to your Cloudflare Worker in low-power mode.
8. Wait ~10–15 seconds, then open your live status page to confirm the vending controller is **Online** and reporting its battery voltage:
   ```text
   https://qr-vending-controller.<your-subdomain>.workers.dev/status/box1
   ```
   *(Bookmark this page on your phone! If the machine is ever locked Out of Service after 2 consecutive empty/jammed vends, refill/unjam it and clear the lockout with `POST /admin/clear-empty/box1` using `Authorization: Bearer <DEVICE_AUTH_TOKEN>`, or run a successful test unlock.)*

> **Battery protection & re-entering setup later:** Stage 1 (captive portal) deep-sleeps after 5 minutes of inactivity, and Stage 2 (`http://vending.local`) deep-sleeps after 15 minutes of inactivity. Once configured, the local web server shuts off completely (port 80 closed). Anytime while the controller is powered on, hold **`B` (BOOT)** for **2 seconds** (yellow LED turns solid ON, then release) to reboot into `http://vending.local`, or hold **`B` (BOOT)** for **6 seconds** (yellow LED fast-blinks) to reboot into `VendingSetup-XXXX` to change Wi-Fi.

---

### Step 6: Generate and Print Your Static QR Code

1. Use [QRNovo](https://qrnovo.com/) (or any free static QR code generator) to create a **static URL QR code** pointing to your Worker's payment gate (NOT directly to Stripe):
   ```text
   https://qr-vending-controller.<your-subdomain>.workers.dev/pay/box1
   ```
2. Print and affix the QR code to the front of your vending machine.
   - **Why `/pay/box1` instead of Stripe directly?** Before redirecting to Stripe, the Worker checks in real time that the machine is online, recently checked in, has a healthy battery (`>= 10.8V`), is not locked out as empty/jammed (after 2 consecutive failed IR drops), and is not currently in use. If anything is wrong, the customer sees a friendly "Temporarily Out of Service" or "Machine in use" page and is never charged.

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
2. Follow Step 2 above inside the Sandbox to create a test Payment Link, copy the `sk_test_...` API Secret Key, and create a Webhook destination (`checkout.session.completed` with **Snapshot** payload style), updating your Cloudflare secrets to those Sandbox values.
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
