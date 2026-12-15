/**
 * Lightweight in-memory DurableObjectState + WebSocket + SQLite harness for unit tests.
 */

export class MockWebSocket {
  public sent: string[] = [];
  public closed = false;
  public closeCode?: number;
  public closeReason?: string;
  private attachment: unknown = null;

  send(data: string): void {
    if (this.closed) {
      throw new Error("WebSocket is closed");
    }
    this.sent.push(data);
  }

  close(code = 1000, reason = ""): void {
    this.closed = true;
    this.closeCode = code;
    this.closeReason = reason;
  }

  serializeAttachment(value: unknown): void {
    this.attachment = structuredClone(value);
  }

  deserializeAttachment(): unknown {
    return this.attachment === null ? null : structuredClone(this.attachment);
  }
}

interface EventRow {
  event_id: string;
  payment_intent: string;
  state: string;
  created_at: number;
  device_id: string | null;
  amount_total: number | null;
  currency: string | null;
}

interface AlertRow {
  key: string;
  count: number;
  last_sent_at: number;
  active: number;
}

interface DeviceStateRow {
  id: number;
  vbat: number | null;
  last_seen: number;
}

class MockSqlStorage {
  public events = new Map<string, EventRow>();
  public alerts = new Map<string, AlertRow>();
  public deviceState: DeviceStateRow | null = null;

  exec<T = Record<string, unknown>>(query: string, ...bindings: unknown[]): { toArray: () => T[] } {
    const q = query.replace(/\s+/g, " ").trim();

    if (q.startsWith("CREATE TABLE") || q.startsWith("ALTER TABLE")) {
      return { toArray: () => [] };
    }

    if (q.startsWith("SELECT vbat, last_seen FROM device_state")) {
      return {
        toArray: () =>
          this.deviceState
            ? ([{ vbat: this.deviceState.vbat, last_seen: this.deviceState.last_seen }] as unknown as T[])
            : [],
      };
    }

    if (q.startsWith("INSERT INTO device_state")) {
      this.deviceState = {
        id: 1,
        vbat: (bindings[0] as number | null) ?? null,
        last_seen: Number(bindings[1] ?? 0),
      };
      return { toArray: () => [] };
    }

    if (q.includes("FROM events WHERE state IN ('pending_ack', 'waiting_for_turn')")) {
      const active = [...this.events.values()]
        .filter((e) => e.state === "pending_ack" || e.state === "waiting_for_turn")
        .sort((a, b) => b.created_at - a.created_at);
      return { toArray: () => (active.length > 0 ? ([active[0]] as unknown as T[]) : []) };
    }

    if (q.startsWith("SELECT state FROM events WHERE event_id = ?")) {
      const row = this.events.get(String(bindings[0]));
      return { toArray: () => (row ? ([{ state: row.state }] as unknown as T[]) : []) };
    }

    if (q.startsWith("SELECT state, payment_intent")) {
      const row = this.events.get(String(bindings[0]));
      return {
        toArray: () =>
          row
            ? ([
                {
                  state: row.state,
                  payment_intent: row.payment_intent,
                  device_id: row.device_id,
                  amount_total: row.amount_total,
                  currency: row.currency,
                },
              ] as unknown as T[])
            : [],
      };
    }

    if (q.startsWith("INSERT INTO events")) {
      const stateMatch = q.match(/'([^']+)'/);
      const state = stateMatch ? stateMatch[1] : String(bindings[2]);
      const createdAt = stateMatch ? Number(bindings[2]) : Number(bindings[3]);
      const deviceId = stateMatch
        ? ((bindings[3] as string | null) ?? null)
        : ((bindings[4] as string | null) ?? null);
      const amountTotal = stateMatch
        ? ((bindings[4] as number | null) ?? null)
        : ((bindings[5] as number | null) ?? null);
      const currency = stateMatch
        ? ((bindings[5] as string | null) ?? null)
        : ((bindings[6] as string | null) ?? null);
      this.events.set(String(bindings[0]), {
        event_id: String(bindings[0]),
        payment_intent: String(bindings[1]),
        state,
        created_at: createdAt,
        device_id: deviceId,
        amount_total: amountTotal,
        currency,
      });
      return { toArray: () => [] };
    }

    if (q.startsWith("UPDATE events SET state =")) {
      const stateMatch = q.match(/SET state = '([^']+)'/);
      const nextState = stateMatch ? stateMatch[1] : "";
      const eventId = String(bindings[0]);
      const existing = this.events.get(eventId);
      if (existing) {
        existing.state = nextState;
      }
      return { toArray: () => [] };
    }

    if (q.startsWith("SELECT count, last_sent_at, active FROM alerts WHERE key = ?")) {
      const row = this.alerts.get(String(bindings[0]));
      return {
        toArray: () =>
          row
            ? ([
                {
                  count: row.count,
                  last_sent_at: row.last_sent_at,
                  active: row.active,
                },
              ] as unknown as T[])
            : [],
      };
    }

    if (q.startsWith("INSERT INTO alerts (key, count, last_sent_at, active) VALUES ('offline'")) {
      const existing = this.alerts.get("offline");
      this.alerts.set("offline", {
        key: "offline",
        count: 0,
        last_sent_at: existing?.last_sent_at ?? 0,
        active: 0,
      });
      return { toArray: () => [] };
    }

    if (q.startsWith("INSERT INTO alerts")) {
      this.alerts.set(String(bindings[0]), {
        key: String(bindings[0]),
        count: Number(bindings[1]),
        last_sent_at: Number(bindings[2]),
        active: Number(bindings[3]),
      });
      return { toArray: () => [] };
    }

    throw new Error(`Unhandled mock SQL query: ${q}`);
  }
}

export function createMockDurableObjectState() {
  const sql = new MockSqlStorage();
  const sockets: MockWebSocket[] = [];
  let scheduledAlarm: number | null = null;
  let autoResponsePair: unknown = null;

  // Ensure WebSocketRequestResponsePair exists in Node test runtime
  if (typeof (globalThis as Record<string, unknown>).WebSocketRequestResponsePair === "undefined") {
    (globalThis as Record<string, unknown>).WebSocketRequestResponsePair = class {
      constructor(public request: string, public response: string) {}
    };
  }

  const state = {
    storage: {
      sql,
      setAlarm: async (scheduledTime: number | Date) => {
        scheduledAlarm =
          scheduledTime instanceof Date ? scheduledTime.getTime() : scheduledTime;
      },
      getAlarm: async () => scheduledAlarm,
    },
    blockConcurrencyWhile: async <T>(fn: () => Promise<T>): Promise<T> => fn(),
    acceptWebSocket: (ws: MockWebSocket) => {
      sockets.push(ws);
    },
    getWebSockets: () => sockets.filter((s) => !s.closed),
    setWebSocketAutoResponse: (pair: unknown) => {
      autoResponsePair = pair;
    },
  };

  return {
    state: state as unknown as DurableObjectState,
    sql,
    sockets,
    getScheduledAlarm: () => scheduledAlarm,
    getAutoResponsePair: () => autoResponsePair,
  };
}
