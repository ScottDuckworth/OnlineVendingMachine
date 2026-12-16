import {
  DeviceDurableObject,
  TEST_PAYMENT_INTENT,
  type Env,
} from "./device-do.js";
import {
  renderInUsePage,
  renderOutOfServicePage,
  renderStatusPage,
  type DeviceHealthStatus,
} from "./html.js";
import { constantTimeEqual, verifyStripeSignature } from "./stripe.js";

export { DeviceDurableObject };

const NO_STORE_HEADERS = {
  "Cache-Control": "no-store",
};

function htmlResponse(html: string, status: number): Response {
  return new Response(html, {
    status,
    headers: {
      "Content-Type": "text/html; charset=utf-8",
      ...NO_STORE_HEADERS,
    },
  });
}

function getDeviceStub(env: Env, deviceId: string): DurableObjectStub {
  const id = env.DEVICE_DO.idFromName(deviceId);
  return env.DEVICE_DO.get(id);
}

interface StripeWebhookEvent {
  id?: string;
  type?: string;
  data?: {
    object?: {
      payment_intent?: string;
      amount_total?: number;
      currency?: string;
      metadata?: Record<string, string | undefined>;
    };
  };
}

export default {
  async fetch(request: Request, env: Env, _ctx: ExecutionContext): Promise<Response> {
    const url = new URL(request.url);
    const segments = url.pathname.split("/").filter(Boolean);

    // 1. WebSocket endpoint: GET /ws/:deviceId
    if (request.method === "GET" && segments.length === 2 && segments[0] === "ws") {
      const deviceId = decodeURIComponent(segments[1]);
      const authHeader = request.headers.get("Authorization") ?? "";
      const expected = env.DEVICE_AUTH_TOKEN ? `Bearer ${env.DEVICE_AUTH_TOKEN}` : "";

      if (!expected || !constantTimeEqual(authHeader, expected)) {
        return new Response("Unauthorized", { status: 401 });
      }

      const upgradeHeader = request.headers.get("Upgrade");
      if (!upgradeHeader || upgradeHeader.toLowerCase() !== "websocket") {
        return new Response("Expected WebSocket upgrade", { status: 426 });
      }

      const stub = getDeviceStub(env, deviceId);
      const doUrl = new URL(request.url);
      doUrl.pathname = "/ws";
      return stub.fetch(new Request(doUrl.toString(), request));
    }

    // 2. Customer payment gate: GET /pay/:deviceId
    if (request.method === "GET" && segments.length === 2 && segments[0] === "pay") {
      const deviceId = decodeURIComponent(segments[1]);
      const stub = getDeviceStub(env, deviceId);
      const healthRes = await stub.fetch(
        `https://device-do/health?deviceId=${encodeURIComponent(deviceId)}`
      );
      const status = (await healthRes.json()) as DeviceHealthStatus;

      if (
        status.isOnline &&
        status.isFresh &&
        status.hasBattery &&
        !status.inUse &&
        !status.isEmpty
      ) {
        if (!env.STRIPE_PAYMENT_LINK) {
          return htmlResponse(renderOutOfServicePage(deviceId), 503);
        }
        return new Response(null, {
          status: 302,
          headers: {
            Location: env.STRIPE_PAYMENT_LINK,
            ...NO_STORE_HEADERS,
          },
        });
      }

      if (status.inUse) {
        return htmlResponse(renderInUsePage(deviceId), 503);
      }

      return htmlResponse(renderOutOfServicePage(deviceId), 503);
    }

    // 3. Operator status page: GET /status or GET /status/:deviceId
    if (
      request.method === "GET" &&
      (segments.length === 1 || segments.length === 2) &&
      segments[0] === "status"
    ) {
      const deviceId =
        segments.length === 2
          ? decodeURIComponent(segments[1])
          : env.DEFAULT_DEVICE_ID || "box1";
      const stub = getDeviceStub(env, deviceId);
      const healthRes = await stub.fetch(
        `https://device-do/health?deviceId=${encodeURIComponent(deviceId)}`
      );
      const status = (await healthRes.json()) as DeviceHealthStatus;

      const accept = request.headers.get("Accept") ?? "";
      if (accept.includes("application/json")) {
        return new Response(JSON.stringify(status), {
          status: 200,
          headers: {
            "Content-Type": "application/json; charset=utf-8",
            ...NO_STORE_HEADERS,
          },
        });
      }

      return htmlResponse(renderStatusPage(status), 200);
    }

    // 4. Stripe webhook: POST /webhook/stripe
    if (
      request.method === "POST" &&
      segments.length === 2 &&
      segments[0] === "webhook" &&
      segments[1] === "stripe"
    ) {
      const rawBody = await request.text();
      const sigHeader = request.headers.get("Stripe-Signature");
      const verification = await verifyStripeSignature(
        rawBody,
        sigHeader,
        env.STRIPE_WEBHOOK_SECRET
      );

      if (!verification.valid) {
        return new Response(
          JSON.stringify({ error: verification.reason ?? "Invalid signature" }),
          {
            status: 400,
            headers: { "Content-Type": "application/json" },
          }
        );
      }

      let event: StripeWebhookEvent;
      try {
        event = JSON.parse(rawBody) as StripeWebhookEvent;
      } catch {
        return new Response("Invalid JSON payload", { status: 400 });
      }

      if (event.type === "checkout.session.completed") {
        const eventId = event.id;
        const session = event.data?.object;
        const paymentIntent = session?.payment_intent;
        const metadata = session?.metadata;
        const deviceId =
          metadata?.deviceId ||
          metadata?.device_id ||
          env.DEFAULT_DEVICE_ID ||
          "box1";
        const amountTotal =
          typeof session?.amount_total === "number" ? session.amount_total : null;
        const currency =
          typeof session?.currency === "string" ? session.currency : null;

        if (eventId && paymentIntent) {
          const stub = getDeviceStub(env, deviceId);
          await stub.fetch("https://device-do/dispense", {
            method: "POST",
            headers: { "Content-Type": "application/json" },
            body: JSON.stringify({
              eventId,
              paymentIntent,
              deviceId,
              amountTotal,
              currency,
            }),
          });
        }
      }

      return new Response(JSON.stringify({ received: true }), {
        status: 200,
        headers: { "Content-Type": "application/json" },
      });
    }

    // 5. Gated test unlock endpoint: POST /test/unlock/:deviceId
    if (
      request.method === "POST" &&
      segments.length === 3 &&
      segments[0] === "test" &&
      segments[1] === "unlock"
    ) {
      if (env.ENABLE_TEST_UNLOCK !== "true") {
        return new Response("Not Found", { status: 404 });
      }

      const authHeader = request.headers.get("Authorization") ?? "";
      const expected = env.DEVICE_AUTH_TOKEN ? `Bearer ${env.DEVICE_AUTH_TOKEN}` : "";
      if (!expected || !constantTimeEqual(authHeader, expected)) {
        return new Response("Unauthorized", { status: 401 });
      }

      const deviceId = decodeURIComponent(segments[2]);
      const eventId = `test_${crypto.randomUUID()}`;
      const stub = getDeviceStub(env, deviceId);
      const dispenseRes = await stub.fetch("https://device-do/dispense", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({
          eventId,
          paymentIntent: TEST_PAYMENT_INTENT,
          deviceId,
        }),
      });
      const result = (await dispenseRes.json()) as { status: string };

      return new Response(
        JSON.stringify({ ok: true, deviceId, eventId, status: result.status }),
        {
          status: 200,
          headers: {
            "Content-Type": "application/json",
            ...NO_STORE_HEADERS,
          },
        }
      );
    }

    // 6. Operator admin endpoint to clear empty/jammed lockout: POST /admin/clear-empty/:deviceId
    if (
      request.method === "POST" &&
      segments.length === 3 &&
      segments[0] === "admin" &&
      segments[1] === "clear-empty"
    ) {
      const authHeader = request.headers.get("Authorization") ?? "";
      const expected = env.DEVICE_AUTH_TOKEN ? `Bearer ${env.DEVICE_AUTH_TOKEN}` : "";
      if (!expected || !constantTimeEqual(authHeader, expected)) {
        return new Response("Unauthorized", { status: 401 });
      }

      const deviceId = decodeURIComponent(segments[2]);
      const stub = getDeviceStub(env, deviceId);
      await stub.fetch("https://device-do/admin/clear-empty", { method: "POST" });

      return new Response(JSON.stringify({ ok: true, deviceId, isEmpty: false }), {
        status: 200,
        headers: {
          "Content-Type": "application/json",
          ...NO_STORE_HEADERS,
        },
      });
    }

    return new Response("Not Found", { status: 404 });
  },
};
