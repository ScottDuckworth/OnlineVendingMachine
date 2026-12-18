import { DurableObject } from "cloudflare:workers";
import { estimate3SLipoPercent, type DeviceHealthStatus } from "./html.js";
import { sendNotification } from "./notify.js";
import { createStripeRefund } from "./stripe.js";

export interface Env {
  DEVICE_DO: DurableObjectNamespace;
  DEVICE_AUTH_TOKEN: string;
  STRIPE_SECRET_KEY: string;
  STRIPE_WEBHOOK_SECRET: string;
  STRIPE_PAYMENT_LINK: string;
  NTFY_TOPIC?: string;
  DEFAULT_DEVICE_ID?: string;
  ENABLE_TEST_UNLOCK?: string;
}

export const TEST_PAYMENT_INTENT = "__test__";

export interface SocketAttachment {
  vbat: number | null;
  lastSeen: number;
}

export interface DispenseRequestBody {
  eventId: string;
  paymentIntent: string;
  deviceId?: string;
  amountTotal?: number | null;
  currency?: string | null;
}

export const FRESHNESS_WINDOW_MS = 15 * 60 * 1000; // 15 minutes
export const OFFLINE_ALERT_THRESHOLD_MS = 25 * 60 * 1000; // 25 minutes
export const ALERT_RATE_LIMIT_MS = 24 * 60 * 60 * 1000; // 24 hours
export const ACK_TIMEOUT_MS = 10_000; // 10 seconds
export const TURN_TIMEOUT_MS = 70_000; // 60s local + 10s network buffer
export const UNLOCK_TIMEOUT_MS = 60_000;

export const MIN_OPERATING_VBAT = 10.8;
export const LOW_BATTERY_THRESHOLD = 11.1;
export const CRITICAL_BATTERY_THRESHOLD = 10.5;
export const BATTERY_RESET_THRESHOLD = 11.7;
export const EMPTY_LOCKOUT_THRESHOLD = 2;

type DeviceInboundMessage =
  | { type: "telemetry"; vbat: number }
  | { type: "ack"; id: string }
  | { type: "result"; id: string; status: "dispensed" | "timeout" | "no_dispense"; vbat?: number };

export class DeviceDurableObject extends DurableObject<Env> {
  private readonly fetchImpl: typeof fetch;
  private readonly nowFn: () => number;

  constructor(
    ctx: DurableObjectState,
    env: Env,
    deps?: { fetchImpl?: typeof fetch; nowFn?: () => number }
  ) {
    super(ctx, env);
    this.fetchImpl = deps?.fetchImpl ?? fetch;
    this.nowFn = deps?.nowFn ?? (() => Date.now());

    this.ctx.blockConcurrencyWhile(async () => {
      this.initSchema();
      this.ctx.setWebSocketAutoResponse(
        new WebSocketRequestResponsePair("ping", "pong")
      );
    });
  }

  private initSchema(): void {
    const sql = this.ctx.storage.sql;
    sql.exec(`
      CREATE TABLE IF NOT EXISTS events (
        event_id TEXT PRIMARY KEY,
        payment_intent TEXT NOT NULL,
        state TEXT NOT NULL,
        created_at INTEGER NOT NULL,
        device_id TEXT,
        amount_total INTEGER,
        currency TEXT
      );
    `);
    // Safe additive migrations for existing Durable Object SQLite instances
    for (const colDef of [
      "device_id TEXT",
      "amount_total INTEGER",
      "currency TEXT",
    ]) {
      try {
        sql.exec(`ALTER TABLE events ADD COLUMN ${colDef};`);
      } catch {
        // Column already exists
      }
    }
    sql.exec(`
      CREATE TABLE IF NOT EXISTS alerts (
        key TEXT PRIMARY KEY,
        count INTEGER NOT NULL DEFAULT 0,
        last_sent_at INTEGER NOT NULL DEFAULT 0,
        active INTEGER NOT NULL DEFAULT 0
      );
    `);
    sql.exec(`
      CREATE TABLE IF NOT EXISTS device_state (
        id INTEGER PRIMARY KEY CHECK (id = 1),
        vbat REAL,
        last_seen INTEGER NOT NULL DEFAULT 0
      );
    `);
  }

  private readDeviceState(): SocketAttachment {
    const sql = this.ctx.storage.sql;
    const rows = sql
      .exec<{ vbat: number | null; last_seen: number }>(
        "SELECT vbat, last_seen FROM device_state WHERE id = 1"
      )
      .toArray();

    let vbat: number | null = rows.length > 0 ? rows[0].vbat : null;
    let lastSeen: number = rows.length > 0 ? rows[0].last_seen : 0;

    // Also inspect any attached WebSocket state and take the newest timestamp
    for (const ws of this.ctx.getWebSockets()) {
      const att = ws.deserializeAttachment() as SocketAttachment | null;
      if (att && typeof att.lastSeen === "number" && att.lastSeen >= lastSeen) {
        lastSeen = att.lastSeen;
        if (typeof att.vbat === "number") {
          vbat = att.vbat;
        }
      }
    }

    return { vbat, lastSeen };
  }

  private writeDeviceState(vbat: number | null, lastSeen: number, ws?: WebSocket): void {
    const sql = this.ctx.storage.sql;
    sql.exec(
      `INSERT INTO device_state (id, vbat, last_seen)
       VALUES (1, ?, ?)
       ON CONFLICT(id) DO UPDATE SET vbat = excluded.vbat, last_seen = excluded.last_seen`,
      vbat,
      lastSeen
    );

    const attachment: SocketAttachment = { vbat, lastSeen };
    if (ws) {
      ws.serializeAttachment(attachment);
    } else {
      for (const sock of this.ctx.getWebSockets()) {
        sock.serializeAttachment(attachment);
      }
    }
  }

  private getActiveDispense(): {
    event_id: string;
    payment_intent: string;
    state: string;
    created_at: number;
  } | null {
    const rows = this.ctx.storage.sql
      .exec<{
        event_id: string;
        payment_intent: string;
        state: string;
        created_at: number;
      }>(
        `SELECT event_id, payment_intent, state, created_at
         FROM events
         WHERE state IN ('pending_ack', 'waiting_for_turn')
         ORDER BY created_at DESC
         LIMIT 1`
      )
      .toArray();
    return rows.length > 0 ? rows[0] : null;
  }

  private async scheduleOfflineWatchIfIdle(now: number): Promise<void> {
    if (!this.getActiveDispense()) {
      await this.ctx.storage.setAlarm(now + OFFLINE_ALERT_THRESHOLD_MS);
    }
  }

  private resetOfflineAlertLatch(): void {
    this.ctx.storage.sql.exec(
      `INSERT INTO alerts (key, count, last_sent_at, active)
       VALUES ('offline', 0, 0, 0)
       ON CONFLICT(key) DO UPDATE SET count = 0, active = 0`
    );
  }

  private getAlertRow(key: string): {
    count: number;
    last_sent_at: number;
    active: number;
  } {
    const rows = this.ctx.storage.sql
      .exec<{ count: number; last_sent_at: number; active: number }>(
        "SELECT count, last_sent_at, active FROM alerts WHERE key = ?",
        key
      )
      .toArray();
    return rows.length > 0 ? rows[0] : { count: 0, last_sent_at: 0, active: 0 };
  }

  private setAlertRow(
    key: string,
    count: number,
    lastSentAt: number,
    active: number
  ): void {
    this.ctx.storage.sql.exec(
      `INSERT INTO alerts (key, count, last_sent_at, active)
       VALUES (?, ?, ?, ?)
       ON CONFLICT(key) DO UPDATE SET
         count = excluded.count,
         last_sent_at = excluded.last_sent_at,
         active = excluded.active`,
      key,
      count,
      lastSentAt,
      active
    );
  }

  private async evaluateBatteryHysteresis(vbat: number, now: number): Promise<void> {
    if (vbat >= BATTERY_RESET_THRESHOLD) {
      const lowRow = this.getAlertRow("battery_low");
      const critRow = this.getAlertRow("battery_critical");
      this.setAlertRow("battery_low", 0, lowRow.last_sent_at, 0);
      this.setAlertRow("battery_critical", 0, critRow.last_sent_at, 0);
      return;
    }

    let sentCritical = false;

    // Critical threshold (< 10.0V)
    const crit = this.getAlertRow("battery_critical");
    if (vbat < CRITICAL_BATTERY_THRESHOLD) {
      const nextCount = crit.count + 1;
      const canSend =
        nextCount >= 2 &&
        (crit.active === 0 || now - crit.last_sent_at >= ALERT_RATE_LIMIT_MS);
      if (canSend) {
        const pct = estimate3SLipoPercent(vbat);
        await sendNotification(
          this.env.NTFY_TOPIC,
          `CRITICAL battery level: ${vbat.toFixed(2)}V (~${pct}%) — replace or recharge 3S LiPo immediately.`,
          {
            title: "Vending Battery Critical",
            priority: "urgent",
            tags: ["rotating_light", "battery"],
          },
          this.fetchImpl
        );
        this.setAlertRow("battery_critical", nextCount, now, 1);
        sentCritical = true;
      } else {
        this.setAlertRow("battery_critical", nextCount, crit.last_sent_at, crit.active);
      }
    } else if (crit.count !== 0) {
      this.setAlertRow("battery_critical", 0, crit.last_sent_at, crit.active);
    }

    // Low warning threshold (< 10.5V)
    const low = this.getAlertRow("battery_low");
    if (vbat < LOW_BATTERY_THRESHOLD) {
      const nextCount = low.count + 1;
      const canSend =
        !sentCritical &&
        nextCount >= 2 &&
        (low.active === 0 || now - low.last_sent_at >= ALERT_RATE_LIMIT_MS);
      if (canSend) {
        const pct = estimate3SLipoPercent(vbat);
        await sendNotification(
          this.env.NTFY_TOPIC,
          `Low battery warning: ${vbat.toFixed(2)}V (~${pct}%) — schedule a battery swap soon.`,
          {
            title: "Vending Battery Low",
            priority: "high",
            tags: ["warning", "battery"],
          },
          this.fetchImpl
        );
        this.setAlertRow("battery_low", nextCount, now, 1);
      } else {
        this.setAlertRow("battery_low", nextCount, low.last_sent_at, low.active);
      }
    } else if (low.count !== 0) {
      this.setAlertRow("battery_low", 0, low.last_sent_at, low.active);
    }
  }

  private formatPurchaseAmount(
    amountTotal: number | null | undefined,
    currency: string | null | undefined
  ): string | null {
    if (typeof amountTotal !== "number" || !Number.isFinite(amountTotal)) {
      return null;
    }
    const major = (amountTotal / 100).toFixed(2);
    const code = (currency || "USD").toUpperCase();
    return code === "USD" ? `$${major} USD` : `${major} ${code}`;
  }

  private async notifyPurchaseDispensed(
    paymentIntent: string,
    deviceId: string | null,
    amountTotal: number | null,
    currency: string | null,
    vbat: number | null
  ): Promise<void> {
    const label = deviceId || this.env.DEFAULT_DEVICE_ID || "box1";
    const vbatPart =
      vbat !== null
        ? ` — battery ${vbat.toFixed(2)}V (~${estimate3SLipoPercent(vbat)}%)`
        : "";

    if (paymentIntent === TEST_PAYMENT_INTENT) {
      await sendNotification(
        this.env.NTFY_TOPIC,
        `[TEST] Test dispense completed on ${label}${vbatPart}.`,
        {
          title: "Vending Test Dispense Complete",
          priority: "default",
          tags: ["test_tube", "white_check_mark"],
        },
        this.fetchImpl
      );
      return;
    }

    const formatted = this.formatPurchaseAmount(amountTotal, currency);
    const amountPart = formatted ? ` (${formatted})` : "";
    await sendNotification(
      this.env.NTFY_TOPIC,
      `Purchase dispensed on ${label}${amountPart}${vbatPart}.`,
      {
        title: "Vending Purchase Complete",
        priority: "default",
        tags: ["tada", "moneybag"],
      },
      this.fetchImpl
    );
  }

  private async refundAndNotify(
    paymentIntent: string,
    eventId: string,
    reasonCode: string,
    humanReason: string
  ): Promise<void> {
    if (paymentIntent === TEST_PAYMENT_INTENT) {
      await sendNotification(
        this.env.NTFY_TOPIC,
        `[TEST] ${humanReason} (event ${eventId}). Stripe refund skipped for test unlock.`,
        {
          title: "Vending Test Unlock Failed/Timed Out",
          priority: "default",
          tags: ["test_tube", "warning"],
        },
        this.fetchImpl
      );
      return;
    }

    const refund = await createStripeRefund(
      this.env.STRIPE_SECRET_KEY,
      paymentIntent,
      reasonCode,
      this.fetchImpl
    );

    const refundNote = refund.ok
      ? `Automatic refund issued (${refund.refundId ?? "ok"}).`
      : `Automatic refund FAILED (${refund.error ?? "unknown error"}) — manual refund needed for ${paymentIntent}.`;

    await sendNotification(
      this.env.NTFY_TOPIC,
      `${humanReason} (event ${eventId}). ${refundNote}`,
      {
        title: "Vending Automatic Refund",
        priority: refund.ok ? "high" : "urgent",
        tags: ["money_with_wings", "warning"],
      },
      this.fetchImpl
    );
  }

  async fetch(request: Request): Promise<Response> {
    const url = new URL(request.url);

    if (url.pathname === "/ws") {
      return this.handleWebSocketUpgrade(request);
    }

    if (url.pathname === "/health") {
      const deviceId = url.searchParams.get("deviceId") ?? this.env.DEFAULT_DEVICE_ID ?? "box1";
      return Response.json(this.getHealthStatus(deviceId));
    }

    if (url.pathname === "/dispense" && request.method === "POST") {
      const body = (await request.json()) as DispenseRequestBody;
      const result = await this.handleDispense(body);
      return Response.json(result);
    }

    if (url.pathname === "/admin/clear-empty" && request.method === "POST") {
      this.clearEmptyLockout();
      return Response.json({ ok: true, isEmpty: false });
    }

    return new Response("Not Found", { status: 404 });
  }

  private async handleWebSocketUpgrade(request: Request): Promise<Response> {
    const upgradeHeader = request.headers.get("Upgrade");
    if (!upgradeHeader || upgradeHeader.toLowerCase() !== "websocket") {
      return new Response("Expected WebSocket upgrade", { status: 426 });
    }

    // Close any previous sockets for this device so only the newest connection is tracked
    for (const existing of this.ctx.getWebSockets()) {
      try {
        existing.close(1000, "Replaced by new connection");
      } catch {
        // Ignore already-closed sockets
      }
    }

    const pair = new WebSocketPair();
    const client = pair[0];
    const server = pair[1];

    this.ctx.acceptWebSocket(server);

    const now = this.nowFn();
    const prev = this.readDeviceState();
    this.writeDeviceState(prev.vbat, now, server);
    this.resetOfflineAlertLatch();
    await this.scheduleOfflineWatchIfIdle(now);

    return new Response(null, { status: 101, webSocket: client });
  }

  public clearEmptyLockout(): void {
    const prev = this.getAlertRow("empty_lockout");
    this.setAlertRow("empty_lockout", 0, prev.last_sent_at, 0);
  }

  public getHealthStatus(deviceId: string): DeviceHealthStatus {
    const now = this.nowFn();
    const sockets = this.ctx.getWebSockets();
    const state = this.readDeviceState();
    const active = this.getActiveDispense();
    const emptyAlert = this.getAlertRow("empty_lockout");

    const isOnline = sockets.length > 0;
    const isFresh = state.lastSeen > 0 && now - state.lastSeen < FRESHNESS_WINDOW_MS;
    const hasBattery = state.vbat !== null && state.vbat >= MIN_OPERATING_VBAT;
    const inUse = active !== null;
    const isEmpty = emptyAlert.active === 1;

    return {
      deviceId,
      isOnline,
      isFresh,
      hasBattery,
      inUse,
      isEmpty,
      vbat: state.vbat,
      lastSeen: state.lastSeen,
      activeState: active ? active.state : null,
    };
  }

  public async handleDispense(
    body: DispenseRequestBody
  ): Promise<{ status: string; duplicate?: boolean }> {
    const { eventId, paymentIntent } = body;
    const deviceId = body.deviceId ?? this.env.DEFAULT_DEVICE_ID ?? "box1";
    const amountTotal =
      typeof body.amountTotal === "number" && Number.isFinite(body.amountTotal)
        ? body.amountTotal
        : null;
    const currency = typeof body.currency === "string" ? body.currency : null;
    const now = this.nowFn();

    // Idempotency check against Stripe webhook retries
    const existing = this.ctx.storage.sql
      .exec<{ state: string }>(
        "SELECT state FROM events WHERE event_id = ?",
        eventId
      )
      .toArray();
    if (existing.length > 0) {
      return { status: existing[0].state, duplicate: true };
    }

    // Reject concurrent payments while another dispense is already in progress
    // without disturbing the active session, WebSocket, or alarm.
    if (this.getActiveDispense() !== null) {
      this.ctx.storage.sql.exec(
        "INSERT INTO events (event_id, payment_intent, state, created_at, device_id, amount_total, currency) VALUES (?, ?, 'refunded_busy', ?, ?, ?, ?)",
        eventId,
        paymentIntent,
        now,
        deviceId,
        amountTotal,
        currency
      );
      await this.refundAndNotify(
        paymentIntent,
        eventId,
        "device_busy",
        "Payment received while another dispense was already in progress"
      );
      return { status: "refunded_busy" };
    }

    const sockets = this.ctx.getWebSockets();
    if (sockets.length === 0) {
      this.ctx.storage.sql.exec(
        "INSERT INTO events (event_id, payment_intent, state, created_at, device_id, amount_total, currency) VALUES (?, ?, 'refunded_offline', ?, ?, ?, ?)",
        eventId,
        paymentIntent,
        now,
        deviceId,
        amountTotal,
        currency
      );
      await this.refundAndNotify(
        paymentIntent,
        eventId,
        "device_offline",
        "Payment received while machine was offline"
      );
      return { status: "refunded_offline" };
    }

    this.ctx.storage.sql.exec(
      "INSERT INTO events (event_id, payment_intent, state, created_at, device_id, amount_total, currency) VALUES (?, ?, 'pending_ack', ?, ?, ?, ?)",
      eventId,
      paymentIntent,
      now,
      deviceId,
      amountTotal,
      currency
    );

    const unlockPayload = JSON.stringify({
      type: "unlock",
      id: eventId,
      timeout_ms: UNLOCK_TIMEOUT_MS,
    });

    const activeSocket = sockets[sockets.length - 1];
    try {
      activeSocket.send(unlockPayload);
    } catch {
      try {
        activeSocket.close(1011, "send_failed");
      } catch {
        // Ignore already-closed socket
      }
      this.ctx.storage.sql.exec(
        "UPDATE events SET state = 'refunded_no_ack' WHERE event_id = ?",
        eventId
      );
      await this.refundAndNotify(
        paymentIntent,
        eventId,
        "ws_send_failed",
        "Failed to send unlock command to machine"
      );
      return { status: "refunded_no_ack" };
    }

    await this.ctx.storage.setAlarm(now + ACK_TIMEOUT_MS);
    return { status: "pending_ack" };
  }

  async webSocketMessage(ws: WebSocket, message: string | ArrayBuffer): Promise<void> {
    const raw =
      typeof message === "string"
        ? message
        : new TextDecoder().decode(message);

    if (raw === "ping") {
      try {
        ws.send("pong");
      } catch {
        // ignore
      }
      return;
    }

    let parsed: DeviceInboundMessage;
    try {
      parsed = JSON.parse(raw) as DeviceInboundMessage;
    } catch {
      return;
    }

    const now = this.nowFn();
    const prev = this.readDeviceState();
    this.resetOfflineAlertLatch();

    if (parsed.type === "telemetry" && typeof parsed.vbat === "number" && Number.isFinite(parsed.vbat)) {
      this.writeDeviceState(parsed.vbat, now, ws);
      await this.evaluateBatteryHysteresis(parsed.vbat, now);
      await this.scheduleOfflineWatchIfIdle(now);
      return;
    }

    if (parsed.type === "ack" && typeof parsed.id === "string") {
      this.writeDeviceState(prev.vbat, now, ws);
      const rows = this.ctx.storage.sql
        .exec<{ state: string }>(
          "SELECT state FROM events WHERE event_id = ?",
          parsed.id
        )
        .toArray();

      if (rows.length > 0 && rows[0].state === "pending_ack") {
        this.ctx.storage.sql.exec(
          "UPDATE events SET state = 'waiting_for_turn' WHERE event_id = ?",
          parsed.id
        );
        await this.ctx.storage.setAlarm(now + TURN_TIMEOUT_MS);
      }
      return;
    }

    if (
      parsed.type === "result" &&
      typeof parsed.id === "string" &&
      (parsed.status === "dispensed" ||
        parsed.status === "timeout" ||
        parsed.status === "no_dispense")
    ) {
      const nextVbat =
        typeof parsed.vbat === "number" && Number.isFinite(parsed.vbat)
          ? parsed.vbat
          : prev.vbat;
      this.writeDeviceState(nextVbat, now, ws);
      if (typeof parsed.vbat === "number" && Number.isFinite(parsed.vbat)) {
        await this.evaluateBatteryHysteresis(parsed.vbat, now);
      }

      const rows = this.ctx.storage.sql
        .exec<{
          state: string;
          payment_intent: string;
          device_id: string | null;
          amount_total: number | null;
          currency: string | null;
        }>(
          "SELECT state, payment_intent, device_id, amount_total, currency FROM events WHERE event_id = ?",
          parsed.id
        )
        .toArray();

      if (
        rows.length > 0 &&
        (rows[0].state === "pending_ack" || rows[0].state === "waiting_for_turn")
      ) {
        if (parsed.status === "dispensed") {
          this.ctx.storage.sql.exec(
            "UPDATE events SET state = 'dispensed' WHERE event_id = ?",
            parsed.id
          );
          this.clearEmptyLockout();
          await this.notifyPurchaseDispensed(
            rows[0].payment_intent,
            rows[0].device_id,
            rows[0].amount_total,
            rows[0].currency,
            nextVbat
          );
        } else if (parsed.status === "no_dispense") {
          this.ctx.storage.sql.exec(
            "UPDATE events SET state = 'refunded_no_dispense' WHERE event_id = ?",
            parsed.id
          );
          const prevEmpty = this.getAlertRow("empty_lockout");
          const nextCount = prevEmpty.count + 1;
          const lockedOut = nextCount >= EMPTY_LOCKOUT_THRESHOLD;
          this.setAlertRow(
            "empty_lockout",
            nextCount,
            lockedOut ? now : prevEmpty.last_sent_at,
            lockedOut ? 1 : 0
          );
          const reasonMsg = lockedOut
            ? `Handle was turned but no item crossed the IR sensor (${nextCount} consecutive) — machine is now OUT OF SERVICE until refilled/cleared`
            : "Handle was turned but no item crossed the IR sensor — machine may be empty or jammed";
          await this.refundAndNotify(
            rows[0].payment_intent,
            parsed.id,
            "no_dispense",
            reasonMsg
          );
        } else {
          this.ctx.storage.sql.exec(
            "UPDATE events SET state = 'refunded_timeout' WHERE event_id = ?",
            parsed.id
          );
          await this.refundAndNotify(
            rows[0].payment_intent,
            parsed.id,
            "handle_timeout",
            "Customer did not turn the handle within 60 seconds"
          );
        }
        await this.scheduleOfflineWatchIfIdle(now);
      }
    }
  }

  async webSocketClose(
    ws: WebSocket,
    code: number,
    reason: string,
    _wasClean: boolean
  ): Promise<void> {
    try {
      ws.close(code, reason);
    } catch {
      // ignore
    }
  }

  async webSocketError(ws: WebSocket, _error: unknown): Promise<void> {
    try {
      ws.close(1011, "WebSocket error");
    } catch {
      // ignore
    }
  }

  async alarm(): Promise<void> {
    const now = this.nowFn();
    const active = this.getActiveDispense();

    if (active) {
      if (active.state === "pending_ack") {
        // Stage 1 timeout: device did not ACK within 10 seconds
        for (const ws of this.ctx.getWebSockets()) {
          try {
            ws.close(1011, "ACK timeout");
          } catch {
            // ignore
          }
        }
        this.ctx.storage.sql.exec(
          "UPDATE events SET state = 'refunded_no_ack' WHERE event_id = ?",
          active.event_id
        );
        await this.refundAndNotify(
          active.payment_intent,
          active.event_id,
          "no_ack_timeout",
          "Machine did not acknowledge unlock command within 10s"
        );
      } else if (active.state === "waiting_for_turn") {
        // Stage 2 timeout: device did not report dispense result within 70 seconds
        this.ctx.storage.sql.exec(
          "UPDATE events SET state = 'refunded_lost_conn' WHERE event_id = ?",
          active.event_id
        );
        await this.refundAndNotify(
          active.payment_intent,
          active.event_id,
          "result_timeout",
          "Lost connection while waiting for handle rotation (70s timeout)"
        );
      }

      await this.scheduleOfflineWatchIfIdle(now);
      return;
    }

    // No active dispense — check offline heartbeat watch
    const state = this.readDeviceState();
    if (state.lastSeen > 0 && now - state.lastSeen > OFFLINE_ALERT_THRESHOLD_MS) {
      const offlineAlert = this.getAlertRow("offline");
      if (
        offlineAlert.active === 0 ||
        now - offlineAlert.last_sent_at >= ALERT_RATE_LIMIT_MS
      ) {
        await sendNotification(
          this.env.NTFY_TOPIC,
          "Machine offline — check battery or Wi-Fi",
          {
            title: "Vending Machine Offline",
            priority: "high",
            tags: ["electric_plug", "warning"],
          },
          this.fetchImpl
        );
        this.setAlertRow("offline", offlineAlert.count + 1, now, 1);
      }
      await this.ctx.storage.setAlarm(now + ALERT_RATE_LIMIT_MS);
    }
  }
}
