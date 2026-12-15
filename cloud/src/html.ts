/**
 * Mobile-friendly HTML pages for customers and operators.
 */

export interface DeviceHealthStatus {
  deviceId: string;
  isOnline: boolean;
  isFresh: boolean;
  hasBattery: boolean;
  inUse: boolean;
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
    .val { font-weight: 600; }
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

export function renderStatusPage(status: DeviceHealthStatus): string {
  const ready = status.isOnline && status.isFresh && status.hasBattery && !status.inUse;
  const accent = ready ? "#15803d" : status.inUse ? "#d97706" : "#c62828";
  const badgeText = ready ? "Ready" : status.inUse ? "In Use" : "Unavailable";
  const vbatText = status.vbat !== null ? `${status.vbat.toFixed(2)} V` : "Unknown";
  const lastSeenText =
    status.lastSeen > 0 ? new Date(status.lastSeen).toISOString() : "Never";

  return pageShell(
    `Status — ${status.deviceId}`,
    accent,
    `<div class="badge">${badgeText}</div>
     <h1>Machine ${escapeHtml(status.deviceId)}</h1>
     <p>Live controller telemetry and payment gate status.</p>
     <div class="metrics">
       <div class="row"><span class="label">WebSocket</span><span class="val">${status.isOnline ? "Online" : "Offline"}</span></div>
       <div class="row"><span class="label">Heartbeat Fresh</span><span class="val">${status.isFresh ? "Yes" : "Stale"}</span></div>
       <div class="row"><span class="label">Battery</span><span class="val">${escapeHtml(vbatText)} (${status.hasBattery ? "OK" : "Low"})</span></div>
       <div class="row"><span class="label">Session</span><span class="val">${escapeHtml(status.activeState ?? "Idle")}</span></div>
       <div class="row"><span class="label">Last Seen (UTC)</span><span class="val">${escapeHtml(lastSeenText)}</span></div>
     </div>`
  );
}
