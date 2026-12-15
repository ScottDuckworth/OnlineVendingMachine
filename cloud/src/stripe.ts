/**
 * Stripe webhook HMAC-SHA256 verification and Refunds API client.
 * Uses only Web Crypto API and fetch so it runs natively on Cloudflare Workers.
 */

const DEFAULT_TOLERANCE_SECONDS = 300; // 5 minutes

export interface StripeVerificationResult {
  valid: boolean;
  reason?: string;
}

export interface StripeRefundResult {
  ok: boolean;
  refundId?: string;
  status: number;
  error?: string;
}

/**
 * Constant-time comparison of two UTF-8 strings.
 */
export function constantTimeEqual(a: string, b: string): boolean {
  const enc = new TextEncoder();
  const aBytes = enc.encode(a);
  const bBytes = enc.encode(b);

  if (aBytes.length !== bBytes.length) {
    // Still run a dummy loop to avoid early-return timing clues on equal-length checks
    let dummy = 1;
    for (let i = 0; i < aBytes.length; i++) {
      dummy |= aBytes[i] ^ (bBytes[i % Math.max(bBytes.length, 1)] ?? 0);
    }
    return dummy === 0 && false;
  }

  let diff = 0;
  for (let i = 0; i < aBytes.length; i++) {
    diff |= aBytes[i] ^ bBytes[i];
  }
  return diff === 0;
}

/**
 * Compute HMAC-SHA256 hex digest using Web Crypto.
 */
export async function computeHmacSha256Hex(secret: string, message: string): Promise<string> {
  const enc = new TextEncoder();
  const key = await crypto.subtle.importKey(
    "raw",
    enc.encode(secret),
    { name: "HMAC", hash: "SHA-256" },
    false,
    ["sign"]
  );
  const sigBuffer = await crypto.subtle.sign("HMAC", key, enc.encode(message));
  const bytes = new Uint8Array(sigBuffer);
  let hex = "";
  for (let i = 0; i < bytes.length; i++) {
    hex += bytes[i].toString(16).padStart(2, "0");
  }
  return hex;
}

/**
 * Verify a Stripe `Stripe-Signature` header (`t=...,v1=...`) against the raw request body.
 */
export async function verifyStripeSignature(
  rawBody: string,
  signatureHeader: string | null,
  webhookSecret: string,
  nowSeconds: number = Math.floor(Date.now() / 1000),
  toleranceSeconds: number = DEFAULT_TOLERANCE_SECONDS
): Promise<StripeVerificationResult> {
  if (!signatureHeader) {
    return { valid: false, reason: "Missing Stripe-Signature header" };
  }
  if (!webhookSecret) {
    return { valid: false, reason: "Missing webhook secret" };
  }

  let timestamp: number | null = null;
  const signatures: string[] = [];

  for (const part of signatureHeader.split(",")) {
    const idx = part.indexOf("=");
    if (idx === -1) continue;
    const key = part.slice(0, idx).trim();
    const value = part.slice(idx + 1).trim();
    if (key === "t") {
      const parsed = Number(value);
      if (Number.isInteger(parsed) && parsed > 0) {
        timestamp = parsed;
      }
    } else if (key === "v1" && value.length > 0) {
      signatures.push(value);
    }
  }

  if (timestamp === null || signatures.length === 0) {
    return { valid: false, reason: "Malformed Stripe-Signature header" };
  }

  if (Math.abs(nowSeconds - timestamp) > toleranceSeconds) {
    return { valid: false, reason: "Signature timestamp outside tolerance window" };
  }

  const signedPayload = `${timestamp}.${rawBody}`;
  const expectedSig = await computeHmacSha256Hex(webhookSecret, signedPayload);

  let matched = false;
  for (const candidate of signatures) {
    if (constantTimeEqual(candidate.toLowerCase(), expectedSig.toLowerCase())) {
      matched = true;
    }
  }

  if (!matched) {
    return { valid: false, reason: "Signature mismatch" };
  }

  return { valid: true };
}

/**
 * Issue a full refund for a Stripe PaymentIntent via POST /v1/refunds.
 */
export async function createStripeRefund(
  stripeSecretKey: string,
  paymentIntentId: string,
  reasonNote?: string,
  fetchImpl: typeof fetch = fetch
): Promise<StripeRefundResult> {
  if (!stripeSecretKey) {
    return { ok: false, status: 0, error: "Missing STRIPE_SECRET_KEY" };
  }
  if (!paymentIntentId) {
    return { ok: false, status: 0, error: "Missing payment_intent ID" };
  }

  const body = new URLSearchParams();
  body.set("payment_intent", paymentIntentId);
  if (reasonNote) {
    body.set("metadata[vending_reason]", reasonNote);
  }

  try {
    const response = await fetchImpl("https://api.stripe.com/v1/refunds", {
      method: "POST",
      headers: {
        Authorization: `Bearer ${stripeSecretKey}`,
        "Content-Type": "application/x-www-form-urlencoded",
        "Idempotency-Key": `vending-refund-${paymentIntentId}`,
      },
      body: body.toString(),
    });

    const data = (await response.json().catch(() => ({}))) as {
      id?: string;
      error?: { message?: string };
    };

    if (!response.ok) {
      return {
        ok: false,
        status: response.status,
        error: data.error?.message ?? `Stripe API error (${response.status})`,
      };
    }

    return {
      ok: true,
      refundId: data.id,
      status: response.status,
    };
  } catch (err) {
    return {
      ok: false,
      status: 0,
      error: err instanceof Error ? err.message : String(err),
    };
  }
}
