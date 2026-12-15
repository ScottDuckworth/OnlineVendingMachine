import { describe, expect, it, vi } from "vitest";
import {
  computeHmacSha256Hex,
  createStripeRefund,
  verifyStripeSignature,
} from "../src/stripe.js";

describe("Stripe HMAC-SHA256 webhook verification", () => {
  const secret = "whsec_test_secret_123456";
  const payload = JSON.stringify({
    id: "evt_123",
    type: "checkout.session.completed",
    data: { object: { payment_intent: "pi_abc" } },
  });

  it("accepts a valid signature within the 5-minute window", async () => {
    const now = 1_700_000_000;
    const ts = now - 60;
    const sig = await computeHmacSha256Hex(secret, `${ts}.${payload}`);
    const header = `t=${ts},v1=${sig}`;

    const res = await verifyStripeSignature(payload, header, secret, now);
    expect(res.valid).toBe(true);
  });

  it("accepts when one of multiple v1 signatures matches", async () => {
    const now = 1_700_000_000;
    const sig = await computeHmacSha256Hex(secret, `${now}.${payload}`);
    const header = `t=${now},v1=deadbeef,v1=${sig}`;

    const res = await verifyStripeSignature(payload, header, secret, now);
    expect(res.valid).toBe(true);
  });

  it("rejects an invalid signature", async () => {
    const now = 1_700_000_000;
    const header = `t=${now},v1=0000000000000000000000000000000000000000000000000000000000000000`;

    const res = await verifyStripeSignature(payload, header, secret, now);
    expect(res.valid).toBe(false);
    expect(res.reason).toContain("mismatch");
  });

  it("rejects a tampered payload", async () => {
    const now = 1_700_000_000;
    const sig = await computeHmacSha256Hex(secret, `${now}.${payload}`);
    const header = `t=${now},v1=${sig}`;

    const res = await verifyStripeSignature(payload + " ", header, secret, now);
    expect(res.valid).toBe(false);
  });

  it("rejects an expired timestamp (> 5 minutes old)", async () => {
    const now = 1_700_000_000;
    const expiredTs = now - 301;
    const sig = await computeHmacSha256Hex(secret, `${expiredTs}.${payload}`);
    const header = `t=${expiredTs},v1=${sig}`;

    const res = await verifyStripeSignature(payload, header, secret, now);
    expect(res.valid).toBe(false);
    expect(res.reason).toContain("tolerance");
  });

  it("rejects missing or malformed headers", async () => {
    expect((await verifyStripeSignature(payload, null, secret)).valid).toBe(false);
    expect((await verifyStripeSignature(payload, "t=abc", secret)).valid).toBe(false);
  });
});

describe("Stripe Refunds API client", () => {
  it("POSTs form-encoded payment_intent with Bearer auth and Idempotency-Key", async () => {
    const mockFetch = vi.fn(async () =>
      new Response(JSON.stringify({ id: "re_999" }), { status: 200 })
    ) as unknown as typeof fetch;

    const result = await createStripeRefund(
      "sk_test_key",
      "pi_12345",
      "handle_timeout",
      mockFetch
    );

    expect(result).toEqual({ ok: true, refundId: "re_999", status: 200 });
    expect(mockFetch).toHaveBeenCalledTimes(1);
    const [url, init] = (mockFetch as unknown as ReturnType<typeof vi.fn>).mock.calls[0];
    expect(url).toBe("https://api.stripe.com/v1/refunds");
    expect(init.method).toBe("POST");
    expect(init.headers.Authorization).toBe("Bearer sk_test_key");
    expect(init.headers["Idempotency-Key"]).toBe("vending-refund-pi_12345");
    expect(init.body).toContain("payment_intent=pi_12345");
  });
});
