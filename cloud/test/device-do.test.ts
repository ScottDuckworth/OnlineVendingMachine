import { describe, expect, it, vi } from "vitest";
import {
  ACK_TIMEOUT_MS,
  ALERT_RATE_LIMIT_MS,
  DeviceDurableObject,
  OFFLINE_ALERT_THRESHOLD_MS,
  TURN_TIMEOUT_MS,
  type Env,
} from "../src/device-do.js";
import {
  estimate3SLipoPercent,
  formatRelativeTime,
  renderStatusPage,
} from "../src/html.js";
import worker from "../src/index.js";
import { createMockDurableObjectState, MockWebSocket } from "./mocks/do-harness.js";

function createTestSetup(initialNow = 1_700_000_000_000) {
  let now = initialNow;
  const harness = createMockDurableObjectState();

  const stripeCalls: Array<{ url: string; body: string }> = [];
  const ntfyCalls: Array<{ url: string; body: string; title?: string }> = [];

  const mockFetch = vi.fn(async (input: RequestInfo | URL, init?: RequestInit) => {
    const url = typeof input === "string" ? input : input.toString();
    const body = typeof init?.body === "string" ? init.body : "";
    if (url.startsWith("https://api.stripe.com/v1/refunds")) {
      stripeCalls.push({ url, body });
      return new Response(JSON.stringify({ id: `re_${stripeCalls.length}` }), { status: 200 });
    }
    if (url.startsWith("https://ntfy.sh/")) {
      const headers = (init?.headers ?? {}) as Record<string, string>;
      ntfyCalls.push({ url, body, title: headers["Title"] });
      return new Response("ok", { status: 200 });
    }
    return new Response("unexpected", { status: 500 });
  }) as unknown as typeof fetch;

  const env: Env = {
    DEVICE_DO: {
      idFromName: (name: string) => name as unknown as DurableObjectId,
      get: () =>
        ({
          fetch: (input: RequestInfo | URL, init?: RequestInit) => {
            const req = input instanceof Request ? input : new Request(input, init);
            return deviceDo.fetch(req);
          },
        }) as unknown as DurableObjectStub,
    } as unknown as DurableObjectNamespace,
    DEVICE_AUTH_TOKEN: "super-secret-device-token",
    STRIPE_SECRET_KEY: "sk_test_123",
    STRIPE_WEBHOOK_SECRET: "whsec_test_123",
    STRIPE_PAYMENT_LINK: "https://buy.stripe.com/test_link",
    NTFY_TOPIC: "vending-alerts-secret-topic",
    DEFAULT_DEVICE_ID: "box1",
  };

  const deviceDo = new DeviceDurableObject(harness.state, env, {
    fetchImpl: mockFetch,
    nowFn: () => now,
  });

  const connectDevice = async (vbat = 11.8) => {
    const ws = new MockWebSocket();
    harness.state.acceptWebSocket(ws as unknown as WebSocket);
    await deviceDo.webSocketMessage(
      ws as unknown as WebSocket,
      JSON.stringify({ type: "telemetry", vbat })
    );
    return ws;
  };

  return {
    env,
    deviceDo,
    harness,
    stripeCalls,
    ntfyCalls,
    connectDevice,
    getNow: () => now,
    advanceTime: (ms: number) => {
      now += ms;
    },
  };
}

describe("Worker /pay/:deviceId gate and /ws/:deviceId auth", () => {
  it("redirects with 302 and Cache-Control: no-store when online, fresh, healthy battery, and idle", async () => {
    const { env, connectDevice } = createTestSetup();
    await connectDevice(11.6);

    const res = await worker.fetch(
      new Request("https://vending.example.com/pay/box1"),
      env,
      {} as ExecutionContext
    );

    expect(res.status).toBe(302);
    expect(res.headers.get("Location")).toBe("https://buy.stripe.com/test_link");
    expect(res.headers.get("Cache-Control")).toBe("no-store");
  });

  it("returns 503 Out of Service with Cache-Control: no-store when offline", async () => {
    const { env } = createTestSetup();

    const res = await worker.fetch(
      new Request("https://vending.example.com/pay/box1"),
      env,
      {} as ExecutionContext
    );

    expect(res.status).toBe(503);
    expect(res.headers.get("Cache-Control")).toBe("no-store");
    expect(await res.text()).toContain("Temporarily Out of Service");
  });

  it("returns 503 when telemetry is stale (> 15 minutes)", async () => {
    const { env, connectDevice, advanceTime } = createTestSetup();
    await connectDevice(11.6);
    advanceTime(16 * 60 * 1000);

    const res = await worker.fetch(
      new Request("https://vending.example.com/pay/box1"),
      env,
      {} as ExecutionContext
    );

    expect(res.status).toBe(503);
    expect(res.headers.get("Cache-Control")).toBe("no-store");
  });

  it("returns 503 when battery voltage is below 10.8V", async () => {
    const { env, connectDevice } = createTestSetup();
    await connectDevice(10.75);

    const res = await worker.fetch(
      new Request("https://vending.example.com/pay/box1"),
      env,
      {} as ExecutionContext
    );

    expect(res.status).toBe(503);
    expect(res.headers.get("Cache-Control")).toBe("no-store");
  });

  it("returns 503 Machine in use when a dispense session is active", async () => {
    const { env, deviceDo, connectDevice } = createTestSetup();
    await connectDevice(11.8);
    await deviceDo.handleDispense({ eventId: "evt_busy", paymentIntent: "pi_busy" });

    const res = await worker.fetch(
      new Request("https://vending.example.com/pay/box1"),
      env,
      {} as ExecutionContext
    );

    expect(res.status).toBe(503);
    expect(res.headers.get("Cache-Control")).toBe("no-store");
    expect(await res.text()).toContain("Machine in use");
  });

  it("rejects unauthorized /ws/:deviceId upgrades with 401", async () => {
    const { env } = createTestSetup();

    const res = await worker.fetch(
      new Request("https://vending.example.com/ws/box1", {
        headers: {
          Upgrade: "websocket",
          Authorization: "Bearer wrong-token",
        },
      }),
      env,
      {} as ExecutionContext
    );

    expect(res.status).toBe(401);
  });
});

describe("DeviceDurableObject dispense state machine & idempotency", () => {
  it("ignores duplicate Stripe webhook event_id", async () => {
    const { deviceDo, connectDevice } = createTestSetup();
    const ws = await connectDevice(11.8);

    const first = await deviceDo.handleDispense({
      eventId: "evt_dup_1",
      paymentIntent: "pi_dup_1",
    });
    const second = await deviceDo.handleDispense({
      eventId: "evt_dup_1",
      paymentIntent: "pi_dup_1",
    });

    expect(first).toEqual({ status: "pending_ack" });
    expect(second).toEqual({ status: "pending_ack", duplicate: true });
    expect(ws.sent).toHaveLength(1);
  });

  it("immediately refunds a concurrent second payment (refunded_busy) without disturbing the active dispense", async () => {
    const { deviceDo, harness, stripeCalls, ntfyCalls, connectDevice, getNow } =
      createTestSetup();
    const ws = await connectDevice(11.9);

    // Person A pays and device ACKs
    await deviceDo.handleDispense({
      eventId: "evt_A",
      paymentIntent: "pi_A",
      deviceId: "box1",
      amountTotal: 100,
      currency: "usd",
    });
    await deviceDo.webSocketMessage(
      ws as unknown as WebSocket,
      JSON.stringify({ type: "ack", id: "evt_A" })
    );
    const alarmForA = harness.getScheduledAlarm();
    expect(alarmForA).toBe(getNow() + TURN_TIMEOUT_MS);

    // Person B finishes paying while Person A is still turning the handle
    const resB = await deviceDo.handleDispense({
      eventId: "evt_B",
      paymentIntent: "pi_B",
      deviceId: "box1",
      amountTotal: 100,
      currency: "usd",
    });

    expect(resB).toEqual({ status: "refunded_busy" });
    expect(harness.sql.events.get("evt_B")?.state).toBe("refunded_busy");
    expect(ws.sent).toHaveLength(1); // No second unlock sent
    expect(harness.getScheduledAlarm()).toBe(alarmForA); // Person A's alarm untouched
    expect(stripeCalls).toHaveLength(1);
    expect(stripeCalls[0].body).toContain("payment_intent=pi_B");
    expect(ntfyCalls).toHaveLength(1);

    // Person A finishes turning the handle normally
    await deviceDo.webSocketMessage(
      ws as unknown as WebSocket,
      JSON.stringify({ type: "result", id: "evt_A", status: "dispensed", vbat: 11.85 })
    );
    expect(harness.sql.events.get("evt_A")?.state).toBe("dispensed");
    expect(stripeCalls).toHaveLength(1); // Still only Person B was refunded
  });

  it("completes happy path: unlock -> ack -> result(dispensed) with purchase ntfy alert and no refund", async () => {
    const { deviceDo, harness, stripeCalls, ntfyCalls, connectDevice, getNow } =
      createTestSetup();
    const ws = await connectDevice(11.9);

    await deviceDo.handleDispense({
      eventId: "evt_ok",
      paymentIntent: "pi_ok",
      deviceId: "box1",
      amountTotal: 100,
      currency: "usd",
    });
    expect(JSON.parse(ws.sent[0])).toEqual({
      type: "unlock",
      id: "evt_ok",
      timeout_ms: 60_000,
    });
    expect(harness.getScheduledAlarm()).toBe(getNow() + ACK_TIMEOUT_MS);

    await deviceDo.webSocketMessage(
      ws as unknown as WebSocket,
      JSON.stringify({ type: "ack", id: "evt_ok" })
    );
    expect(harness.sql.events.get("evt_ok")?.state).toBe("waiting_for_turn");
    expect(harness.getScheduledAlarm()).toBe(getNow() + TURN_TIMEOUT_MS);

    await deviceDo.webSocketMessage(
      ws as unknown as WebSocket,
      JSON.stringify({ type: "result", id: "evt_ok", status: "dispensed", vbat: 11.85 })
    );
    expect(harness.sql.events.get("evt_ok")?.state).toBe("dispensed");
    expect(stripeCalls).toHaveLength(0);
    expect(ntfyCalls).toHaveLength(1);
    expect(ntfyCalls[0].title).toBe("Vending Purchase Complete");
    expect(ntfyCalls[0].body).toContain("box1");
    expect(ntfyCalls[0].body).toContain("$1.00 USD");
    expect(ntfyCalls[0].body).toContain("11.85V (~70%)");
  });

  it("Stage 1 alarm (10s no-ACK) closes stale socket, refunds, and notifies ntfy.sh", async () => {
    const { deviceDo, harness, stripeCalls, ntfyCalls, connectDevice, advanceTime } =
      createTestSetup();
    const ws = await connectDevice(11.7);

    await deviceDo.handleDispense({ eventId: "evt_no_ack", paymentIntent: "pi_no_ack" });
    advanceTime(ACK_TIMEOUT_MS);
    await deviceDo.alarm();

    expect(ws.closed).toBe(true);
    expect(harness.sql.events.get("evt_no_ack")?.state).toBe("refunded_no_ack");
    expect(stripeCalls).toHaveLength(1);
    expect(stripeCalls[0].body).toContain("payment_intent=pi_no_ack");
    expect(ntfyCalls).toHaveLength(1);
  });

  it("Stage 2 alarm (70s no-result) marks refunded_lost_conn, refunds, and notifies ntfy.sh", async () => {
    const { deviceDo, harness, stripeCalls, ntfyCalls, connectDevice, advanceTime } =
      createTestSetup();
    const ws = await connectDevice(11.7);

    await deviceDo.handleDispense({ eventId: "evt_lost", paymentIntent: "pi_lost" });
    await deviceDo.webSocketMessage(
      ws as unknown as WebSocket,
      JSON.stringify({ type: "ack", id: "evt_lost" })
    );

    advanceTime(TURN_TIMEOUT_MS);
    await deviceDo.alarm();

    expect(harness.sql.events.get("evt_lost")?.state).toBe("refunded_lost_conn");
    expect(stripeCalls).toHaveLength(1);
    expect(stripeCalls[0].body).toContain("payment_intent=pi_lost");
    expect(ntfyCalls).toHaveLength(1);
  });

  it("local handle timeout result triggers refund and ntfy.sh alert", async () => {
    const { deviceDo, harness, stripeCalls, ntfyCalls, connectDevice } = createTestSetup();
    const ws = await connectDevice(11.7);

    await deviceDo.handleDispense({ eventId: "evt_timeout", paymentIntent: "pi_timeout" });
    await deviceDo.webSocketMessage(
      ws as unknown as WebSocket,
      JSON.stringify({ type: "ack", id: "evt_timeout" })
    );
    await deviceDo.webSocketMessage(
      ws as unknown as WebSocket,
      JSON.stringify({ type: "result", id: "evt_timeout", status: "timeout", vbat: 11.65 })
    );

    expect(harness.sql.events.get("evt_timeout")?.state).toBe("refunded_timeout");
    expect(stripeCalls).toHaveLength(1);
    expect(ntfyCalls).toHaveLength(1);
  });

  it("sends offline alert after 25 minutes without telemetry, rate-limited to once per 24h", async () => {
    const { deviceDo, ntfyCalls, connectDevice, advanceTime } = createTestSetup();
    await connectDevice(11.8);

    advanceTime(OFFLINE_ALERT_THRESHOLD_MS + 1000);
    await deviceDo.alarm();
    expect(ntfyCalls).toHaveLength(1);
    expect(ntfyCalls[0].body).toContain("Machine offline");

    // Another alarm 1 hour later should not re-alert
    advanceTime(60 * 60 * 1000);
    await deviceDo.alarm();
    expect(ntfyCalls).toHaveLength(1);

    // After 24h, it can alert again
    advanceTime(ALERT_RATE_LIMIT_MS);
    await deviceDo.alarm();
    expect(ntfyCalls).toHaveLength(2);
  });
});

describe("Battery alert hysteresis", () => {
  it("requires 2 consecutive readings below 11.1V, rate-limits to 24h, and resets at >= 11.7V", async () => {
    const { deviceDo, ntfyCalls, connectDevice, advanceTime } = createTestSetup();
    const ws = await connectDevice(11.8);

    // 1st low reading: no alert yet
    await deviceDo.webSocketMessage(
      ws as unknown as WebSocket,
      JSON.stringify({ type: "telemetry", vbat: 11.05 })
    );
    expect(ntfyCalls).toHaveLength(0);

    // 2nd consecutive low reading: alert sent!
    await deviceDo.webSocketMessage(
      ws as unknown as WebSocket,
      JSON.stringify({ type: "telemetry", vbat: 11.0 })
    );
    expect(ntfyCalls).toHaveLength(1);
    expect(ntfyCalls[0].body).toContain("Low battery");
    expect(ntfyCalls[0].body).toMatch(/11\.00V \(~\d+%\)/);

    // 3rd low reading 10 minutes later: rate-limited (no duplicate alert)
    advanceTime(10 * 60 * 1000);
    await deviceDo.webSocketMessage(
      ws as unknown as WebSocket,
      JSON.stringify({ type: "telemetry", vbat: 10.95 })
    );
    expect(ntfyCalls).toHaveLength(1);

    // Battery swapped / recharged to >= 11.7V: resets latch
    await deviceDo.webSocketMessage(
      ws as unknown as WebSocket,
      JSON.stringify({ type: "telemetry", vbat: 12.2 })
    );

    // Two new low readings after recharge should alert again immediately
    await deviceDo.webSocketMessage(
      ws as unknown as WebSocket,
      JSON.stringify({ type: "telemetry", vbat: 11.05 })
    );
    expect(ntfyCalls).toHaveLength(1);

    await deviceDo.webSocketMessage(
      ws as unknown as WebSocket,
      JSON.stringify({ type: "telemetry", vbat: 10.95 })
    );
    expect(ntfyCalls).toHaveLength(2);
  });

  it("requires 2 consecutive readings below 10.5V for critical alert", async () => {
    const { deviceDo, ntfyCalls, connectDevice } = createTestSetup();
    const ws = await connectDevice(11.8);

    await deviceDo.webSocketMessage(
      ws as unknown as WebSocket,
      JSON.stringify({ type: "telemetry", vbat: 10.45 })
    );
    expect(ntfyCalls).toHaveLength(0);

    await deviceDo.webSocketMessage(
      ws as unknown as WebSocket,
      JSON.stringify({ type: "telemetry", vbat: 10.4 })
    );
    expect(ntfyCalls).toHaveLength(1);
    expect(ntfyCalls[0].body).toContain("CRITICAL battery");
    expect(ntfyCalls[0].body).toMatch(/10\.40V \(~\d+%\)/);
  });
});

describe("Gated POST /test/unlock/:deviceId endpoint", () => {
  it("returns 404 when ENABLE_TEST_UNLOCK is not true", async () => {
    const { env, connectDevice } = createTestSetup();
    await connectDevice(11.8);

    const res = await worker.fetch(
      new Request("https://vending.example.com/test/unlock/box1", {
        method: "POST",
        headers: { Authorization: `Bearer ${env.DEVICE_AUTH_TOKEN}` },
      }),
      env,
      {} as ExecutionContext
    );

    expect(res.status).toBe(404);
  });

  it("returns 401 when ENABLE_TEST_UNLOCK is true but Bearer token is invalid", async () => {
    const { env, connectDevice } = createTestSetup();
    env.ENABLE_TEST_UNLOCK = "true";
    await connectDevice(11.8);

    const res = await worker.fetch(
      new Request("https://vending.example.com/test/unlock/box1", {
        method: "POST",
        headers: { Authorization: "Bearer wrong-token" },
      }),
      env,
      {} as ExecutionContext
    );

    expect(res.status).toBe(401);
  });

  it("triggers unlock over WebSocket and skips Stripe refund on timeout", async () => {
    const { env, deviceDo, stripeCalls, ntfyCalls, connectDevice, advanceTime } =
      createTestSetup();
    env.ENABLE_TEST_UNLOCK = "true";
    const ws = await connectDevice(11.8);

    const res = await worker.fetch(
      new Request("https://vending.example.com/test/unlock/box1", {
        method: "POST",
        headers: { Authorization: `Bearer ${env.DEVICE_AUTH_TOKEN}` },
      }),
      env,
      {} as ExecutionContext
    );

    expect(res.status).toBe(200);
    const body = (await res.json()) as { ok: boolean; eventId: string; status: string };
    expect(body.ok).toBe(true);
    expect(body.eventId).toMatch(/^test_/);
    expect(body.status).toBe("pending_ack");
    expect(ws.sent).toHaveLength(1);

    // Simulate Stage 1 timeout: should notify ntfy.sh but NOT call Stripe Refunds API
    advanceTime(ACK_TIMEOUT_MS);
    await deviceDo.alarm();

    expect(stripeCalls).toHaveLength(0);
    expect(ntfyCalls).toHaveLength(1);
    expect(ntfyCalls[0].body).toContain("[TEST]");
  });
});

describe("Status page 3S LiPo percentage and relative last-seen helpers", () => {
  it("estimates 3S LiPo state-of-charge accurately across the resting OCV curve", () => {
    expect(estimate3SLipoPercent(12.6)).toBe(100);
    expect(estimate3SLipoPercent(11.85)).toBe(70);
    expect(estimate3SLipoPercent(11.46)).toBe(50);
    expect(estimate3SLipoPercent(11.13)).toBe(20);
    expect(estimate3SLipoPercent(9.9)).toBe(0);
    expect(estimate3SLipoPercent(9.5)).toBe(0);
  });

  it("formats relative last-seen timestamps cleanly", () => {
    const now = 1_700_000_000_000;
    expect(formatRelativeTime(0, now)).toBe("Never");
    expect(formatRelativeTime(now - 3_000, now)).toBe("Just now");
    expect(formatRelativeTime(now - 45_000, now)).toBe("45s ago");
    expect(formatRelativeTime(now - 7 * 60_000, now)).toBe("7 min ago");
    expect(formatRelativeTime(now - (2 * 60 + 15) * 60_000, now)).toBe("2 hr 15 min ago");
  });

  it("renders battery percentage bar and relative last-seen in /status HTML", () => {
    const now = 1_700_000_000_000;
    const html = renderStatusPage(
      {
        deviceId: "box1",
        isOnline: true,
        isFresh: true,
        hasBattery: true,
        inUse: false,
        isEmpty: false,
        vbat: 11.85,
        lastSeen: now - 4 * 60_000,
        activeState: null,
      },
      now
    );

    expect(html).toContain("11.85 V (~70%)");
    expect(html).toContain("4 min ago");
    expect(html).toContain('aria-label="Battery 70%"');
  });
});

describe("IR break-beam no_dispense refund and 2-consecutive empty lockout", () => {
  it("refunds on no_dispense, locks out /pay after 2 consecutive no_dispense events, and clears via admin endpoint", async () => {
    const { env, deviceDo, harness, stripeCalls, ntfyCalls, connectDevice } =
      createTestSetup();
    const ws = await connectDevice(11.85);

    // 1st no_dispense: refunds and alerts, but machine stays available
    await deviceDo.handleDispense({ eventId: "evt_nd1", paymentIntent: "pi_nd1" });
    await deviceDo.webSocketMessage(
      ws as unknown as WebSocket,
      JSON.stringify({ type: "ack", id: "evt_nd1" })
    );
    await deviceDo.webSocketMessage(
      ws as unknown as WebSocket,
      JSON.stringify({ type: "result", id: "evt_nd1", status: "no_dispense", vbat: 11.8 })
    );

    expect(harness.sql.events.get("evt_nd1")?.state).toBe("refunded_no_dispense");
    expect(stripeCalls).toHaveLength(1);
    expect(stripeCalls[0].body).toContain("payment_intent=pi_nd1");
    expect(ntfyCalls).toHaveLength(1);
    expect(deviceDo.getHealthStatus("box1").isEmpty).toBe(false);

    let payRes = await worker.fetch(
      new Request("https://vending.example.com/pay/box1"),
      env,
      {} as ExecutionContext
    );
    expect(payRes.status).toBe(302);

    // 2nd consecutive no_dispense: refunds, alerts OUT OF SERVICE, and blocks /pay with 503
    await deviceDo.handleDispense({ eventId: "evt_nd2", paymentIntent: "pi_nd2" });
    await deviceDo.webSocketMessage(
      ws as unknown as WebSocket,
      JSON.stringify({ type: "ack", id: "evt_nd2" })
    );
    await deviceDo.webSocketMessage(
      ws as unknown as WebSocket,
      JSON.stringify({ type: "result", id: "evt_nd2", status: "no_dispense", vbat: 11.75 })
    );

    expect(harness.sql.events.get("evt_nd2")?.state).toBe("refunded_no_dispense");
    expect(stripeCalls).toHaveLength(2);
    expect(ntfyCalls).toHaveLength(2);
    expect(ntfyCalls[1].body).toContain("OUT OF SERVICE");
    expect(deviceDo.getHealthStatus("box1").isEmpty).toBe(true);

    payRes = await worker.fetch(
      new Request("https://vending.example.com/pay/box1"),
      env,
      {} as ExecutionContext
    );
    expect(payRes.status).toBe(503);
    expect(await payRes.text()).toContain("Temporarily Out of Service");

    // Unauthorized clear fails with 401
    const badClear = await worker.fetch(
      new Request("https://vending.example.com/admin/clear-empty/box1", {
        method: "POST",
        headers: { Authorization: "Bearer wrong" },
      }),
      env,
      {} as ExecutionContext
    );
    expect(badClear.status).toBe(401);

    // Authorized clear resets empty lockout and re-opens /pay
    const goodClear = await worker.fetch(
      new Request("https://vending.example.com/admin/clear-empty/box1", {
        method: "POST",
        headers: { Authorization: `Bearer ${env.DEVICE_AUTH_TOKEN}` },
      }),
      env,
      {} as ExecutionContext
    );
    expect(goodClear.status).toBe(200);
    expect(deviceDo.getHealthStatus("box1").isEmpty).toBe(false);

    payRes = await worker.fetch(
      new Request("https://vending.example.com/pay/box1"),
      env,
      {} as ExecutionContext
    );
    expect(payRes.status).toBe(302);
  });
});
