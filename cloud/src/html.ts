/**
 * Mobile-friendly HTML pages for customers and operators.
 */

export interface DeviceHealthStatus {
  deviceId: string;
  isOnline: boolean;
  isFresh: boolean;
  hasBattery: boolean;
  inUse: boolean;
  isEmpty: boolean;
  vbat: number | null;
  lastSeen: number;
  activeState: string | null;
}

function escapeHtml(input: string): string {
  return input
    .replaceAll("&", "&amp;")
    .replaceAll("<", "&lt;")
    .replaceAll(">", "&gt;")
    .replaceAll('"', "&quot;")
    .replaceAll("'", "&#39;");
}

function pageShell(title: string, accentColor: string, bodyHtml: string): string {
  return `<!doctype html>
<html lang="en">
<head>
  <meta charset="utf-8" />
  <meta name="viewport" content="width=device-width, initial-scale=1" />
  <title>${escapeHtml(title)}</title>
  <style>
    :root {
      --bg: #f6f7fb;
      --card: #ffffff;
      --text: #14171f;
      --muted: #5a6475;
      --accent: ${accentColor};
      --border: #e5e8f0;
    }
    * { box-sizing: border-box; }
    body {
      margin: 0;
      min-height: 100vh;
      display: flex;
      align-items: center;
      justify-content: center;
      padding: 20px;
      background: var(--bg);
      color: var(--text);
      font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", Roboto, Helvetica, Arial, sans-serif;
    }
    .card {
      width: 100%;
      max-width: 420px;
      background: var(--card);
      border: 1px solid var(--border);
      border-radius: 18px;
      padding: 28px 24px;
      box-shadow: 0 10px 30px rgba(18, 24, 40, 0.06);
      text-align: center;
    }
    .badge {
      display: inline-block;
      padding: 6px 12px;
      border-radius: 999px;
      font-size: 13px;
      font-weight: 600;
      background: color-mix(in srgb, var(--accent) 14%, white);
      color: var(--accent);
      margin-bottom: 14px;
    }
    h1 {
      margin: 0 0 10px;
      font-size: 22px;
      line-height: 1.25;
    }
    p {
      margin: 0 0 18px;
      color: var(--muted);
      font-size: 15px;
      line-height: 1.5;
    }
    .btn {
      display: inline-block;
      width: 100%;
      padding: 13px 18px;
      border-radius: 12px;
      background: var(--accent);
      color: #ffffff;
      font-weight: 600;
      font-size: 15px;
      text-decoration: none;
    }
    .metrics {
      text-align: left;
      margin: 18px 0 0;
      border-top: 1px solid var(--border);
      padding-top: 14px;
    }
    .row {
      display: flex;
      justify-content: space-between;
      padding: 8px 0;
      font-size: 14px;
      border-bottom: 1px solid #f0f2f7;
    }
    .row:last-child { border-bottom: none; }
    .label { color: var(--muted); }
    .val { font-weight: 600; text-align: right; }
    .sub { display: block; font-size: 12px; font-weight: 400; color: var(--muted); margin-top: 2px; }
    .batt-bar {
      width: 100%;
      height: 8px;
      background: #e5e8f0;
      border-radius: 999px;
      overflow: hidden;
      margin: 6px 0 12px;
    }
    .batt-fill {
      height: 100%;
      border-radius: 999px;
      transition: width 0.2s ease;
    }
  </style>
</head>
<body>
  <main class="card">
    ${bodyHtml}
  </main>
</body>
</html>`;
}

export function renderOutOfServicePage(deviceId: string): string {
  const safeId = escapeHtml(deviceId);
  return pageShell(
    "Temporarily Out of Service",
    "#c62828",
    `<div class="badge">Out of Service</div>
     <h1>Temporarily Out of Service</h1>
     <p>Machine <strong>${safeId}</strong> is currently unavailable. You have not been charged.</p>
     <p>Please check back shortly or contact the machine operator.</p>`
  );
}

export function renderInUsePage(deviceId: string): string {
  const safeId = escapeHtml(deviceId);
  return pageShell(
    "Machine In Use",
    "#d97706",
    `<div class="badge">Busy</div>
     <h1>Machine in use, please wait a moment</h1>
     <p>Another customer is currently completing a dispense on <strong>${safeId}</strong>. You have not been charged.</p>
     <a class="btn" href="/pay/${encodeURIComponent(deviceId)}">Try Again</a>`
  );
}

const LIPO_3S_CURVE: ReadonlyArray<readonly [number, number]> = [
  [12.6, 100],
  [12.45, 95],
  [12.33, 90],
  [12.24, 85],
  [12.06, 80],
  [11.94, 75],
  [11.85, 70],
  [11.73, 65],
  [11.61, 60],
  [11.52, 55],
  [11.46, 50],
  [11.4, 45],
  [11.37, 40],
  [11.31, 35],
  [11.25, 30],
  [11.19, 25],
  [11.13, 20],
  [11.07, 15],
  [11.01, 10],
  [10.83, 5],
  [9.9, 0],
];

/**
 * Estimate resting 3S LiPo state-of-charge percentage (0-100) from pack voltage.
 */
export function estimate3SLipoPercent(vbat: number): number {
  if (vbat >= LIPO_3S_CURVE[0][0]) return 100;
  const last = LIPO_3S_CURVE[LIPO_3S_CURVE.length - 1];
  if (vbat <= last[0]) return 0;

  for (let i = 0; i < LIPO_3S_CURVE.length - 1; i++) {
    const [vHi, pHi] = LIPO_3S_CURVE[i];
    const [vLo, pLo] = LIPO_3S_CURVE[i + 1];
    if (vbat <= vHi && vbat >= vLo) {
      const ratio = (vbat - vLo) / (vHi - vLo);
      return Math.round(pLo + ratio * (pHi - pLo));
    }
  }
  return 0;
}

/**
 * Format a millisecond epoch timestamp as a human-friendly relative string.
 */
export function formatRelativeTime(timestampMs: number, nowMs: number = Date.now()): string {
  if (timestampMs <= 0) return "Never";
  const diffSec = Math.max(0, Math.floor((nowMs - timestampMs) / 1000));
  if (diffSec < 60) return diffSec <= 5 ? "Just now" : `${diffSec}s ago`;

  const diffMin = Math.floor(diffSec / 60);
  if (diffMin < 60) return `${diffMin} min ago`;

  const diffHr = Math.floor(diffMin / 60);
  const remMin = diffMin % 60;
  if (diffHr < 24) {
    return remMin > 0 ? `${diffHr} hr ${remMin} min ago` : `${diffHr} hr ago`;
  }

  const diffDays = Math.floor(diffHr / 24);
  const remHr = diffHr % 24;
  return remHr > 0 ? `${diffDays}d ${remHr}h ago` : `${diffDays}d ago`;
}

export function renderStatusPage(
  status: DeviceHealthStatus,
  nowMs: number = Date.now()
): string {
  const ready =
    status.isOnline &&
    status.isFresh &&
    status.hasBattery &&
    !status.inUse &&
    !status.isEmpty;
  const accent = ready ? "#15803d" : status.inUse ? "#d97706" : "#c62828";
  const badgeText = ready
    ? "Ready"
    : status.inUse
      ? "In Use"
      : status.isEmpty
        ? "Empty / Out of Service"
        : "Unavailable";

  const battPct = status.vbat !== null ? estimate3SLipoPercent(status.vbat) : null;
  const battColor =
    battPct === null ? "#94a3b8" : battPct >= 30 ? "#15803d" : battPct >= 15 ? "#d97706" : "#c62828";
  const vbatText =
    status.vbat !== null && battPct !== null
      ? `${status.vbat.toFixed(2)} V (~${battPct}%)`
      : "Unknown";

  const relLastSeen = formatRelativeTime(status.lastSeen, nowMs);
  const isoLastSeen =
    status.lastSeen > 0 ? new Date(status.lastSeen).toISOString().replace("T", " ").replace(/\.\d+Z$/, " UTC") : "";

  const battBarHtml =
    battPct !== null
      ? `<div class="batt-bar" aria-label="Battery ${battPct}%"><div class="batt-fill" style="width:${battPct}%;background:${battColor};"></div></div>`
      : "";

  return pageShell(
    `Status — ${status.deviceId}`,
    accent,
    `<div class="badge">${badgeText}</div>
     <h1>Machine ${escapeHtml(status.deviceId)}</h1>
     <p>Live controller telemetry and payment gate status.</p>
     ${battBarHtml}
     <div class="metrics">
       <div class="row"><span class="label">WebSocket</span><span class="val">${status.isOnline ? "Online" : "Offline"}</span></div>
       <div class="row"><span class="label">Heartbeat Fresh</span><span class="val">${status.isFresh ? "Yes" : "Stale"}</span></div>
       <div class="row"><span class="label">Battery (3S LiPo)</span><span class="val">${escapeHtml(vbatText)}<span class="sub">${status.hasBattery ? "OK" : "Low — swap soon"}</span></span></div>
       <div class="row"><span class="label">Chute / Inventory</span><span class="val">${status.isEmpty ? "Empty / Jammed" : "OK"}</span></div>
       <div class="row"><span class="label">Session</span><span class="val">${escapeHtml(status.activeState ?? "Idle")}</span></div>
       <div class="row"><span class="label">Last Seen</span><span class="val">${escapeHtml(relLastSeen)}${isoLastSeen ? `<span class="sub">${escapeHtml(isoLastSeen)}</span>` : ""}</span></div>
     </div>`
  );
}
