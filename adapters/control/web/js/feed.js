// Hyperliquid MAINNET Public Market Data Transport (Read-Only, Zero Private Keys).
// Direct browser WebSocket (wss://api.hyperliquid.xyz/ws) + REST /info (https://api.hyperliquid.xyz/info).

export const HL_MAINNET_INFO_URL = 'https://api.hyperliquid.xyz/info';
export const HL_MAINNET_WS_URL = 'wss://api.hyperliquid.xyz/ws';

const candleCache = new Map();  // key -> { ts, data }
const CANDLE_TTL_MS = 20_000;

export async function hlInfo(body, timeoutMs = 12_000) {
  const ctrl = new AbortController();
  const timer = setTimeout(() => ctrl.abort(), timeoutMs);
  try {
    const resp = await fetch(HL_MAINNET_INFO_URL, {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify(body),
      signal: ctrl.signal,
    });
    if (!resp.ok) throw new Error(`Hyperliquid /info HTTP ${resp.status}`);
    return await resp.json();
  } finally {
    clearTimeout(timer);
  }
}

const INTERVAL_MS = {
  '1m': 60_000,
  '3m': 180_000,
  '5m': 300_000,
  '15m': 900_000,
  '30m': 1_800_000,
  '1h': 3_600_000,
  '2h': 7_200_000,
  '4h': 14_400_000,
  '12h': 43_200_000,
  '1d': 86_400_000,
  '1w': 604_800_000,
};

export async function fetchCandles(coin, interval = '15m', bars = 180, forceRefresh = false) {
  const iv = INTERVAL_MS[interval] ? interval : '15m';
  const key = `${coin}|${iv}|${bars}`;
  const cached = candleCache.get(key);
  if (!forceRefresh && cached && (Date.now() - cached.ts) < CANDLE_TTL_MS) {
    return cached.data.map((c) => ({ ...c }));
  }
  const endTime = Date.now();
  const startTime = endTime - INTERVAL_MS[iv] * bars;
  const raw = await hlInfo({
    type: 'candleSnapshot',
    req: { coin, interval: iv, startTime, endTime },
  });
  const data = Array.isArray(raw)
    ? raw
        .map((c) => ({
          t: Number(c.t),
          T: Number(c.T),
          o: Number(c.o),
          h: Number(c.h),
          l: Number(c.l),
          c: Number(c.c),
          v: Number(c.v),
          n: Number(c.n || 0),
        }))
        .filter((c) => Number.isFinite(c.t) && Number.isFinite(c.o) && Number.isFinite(c.h) && Number.isFinite(c.l) && Number.isFinite(c.c))
    : [];
  candleCache.set(key, { ts: Date.now(), data });
  if (candleCache.size > 60) {
    const oldest = candleCache.keys().next().value;
    candleCache.delete(oldest);
  }
  return data.map((c) => ({ ...c }));
}

export async function fetchFundingHistory(coin, hours = 168) {
  const startTime = Date.now() - hours * 3_600_000;
  const raw = await hlInfo({ type: 'fundingHistory', coin, startTime });
  return Array.isArray(raw)
    ? raw.map((r) => ({
        time: Number(r.time),
        fundingRate: Number(r.fundingRate),
        premium: Number(r.premium || 0),
      }))
    : [];
}

export async function fetchPublicWallet(address) {
  const user = String(address || '').trim();
  const [state, orders, fills] = await Promise.all([
    hlInfo({ type: 'clearinghouseState', user }),
    hlInfo({ type: 'frontendOpenOrders', user }).catch(() => []),
    hlInfo({ type: 'userFills', user }).catch(() => []),
  ]);
  return {
    state,
    orders: Array.isArray(orders) ? orders : [],
    fills: Array.isArray(fills) ? fills.slice(0, 60) : [],
  };
}

function subKey(sub) {
  const keys = Object.keys(sub).sort();
  return keys.map((k) => `${k}=${sub[k]}`).join('&');
}

class HlMainnetWs {
  constructor() {
    this.ws = null;
    this.connected = false;
    this.reconnectDelay = 1000;
    this.lastMsgAt = 0;
    this.subs = new Map();        // key -> { payload, listeners: Set }
    this.statusListeners = new Set();
    this._pingTimer = null;
    this._watchdogTimer = null;
    this._reconnectTimer = null;
    this._started = false;
  }

  onStatus(fn) {
    this.statusListeners.add(fn);
    return () => this.statusListeners.delete(fn);
  }

  _emitStatus(connected, detail = '') {
    this.connected = connected;
    for (const fn of this.statusListeners) {
      try { fn(connected, detail); } catch (_) {}
    }
  }

  start() {
    if (this._started) return;
    this._started = true;
    this._connect();
    this._pingTimer = setInterval(() => {
      if (this.ws && this.ws.readyState === WebSocket.OPEN) {
        try { this.ws.send(JSON.stringify({ method: 'ping' })); } catch (_) {}
      }
    }, 25_000);
    this._watchdogTimer = setInterval(() => {
      if (this.ws && this.ws.readyState === WebSocket.OPEN && this.lastMsgAt > 0) {
        if (Date.now() - this.lastMsgAt > 35_000) {
          try { this.ws.close(); } catch (_) {}
        }
      }
    }, 10_000);
  }

  _connect() {
    if (this._reconnectTimer) {
      clearTimeout(this._reconnectTimer);
      this._reconnectTimer = null;
    }
    try {
      this._emitStatus(false, 'CONNECTING');
      const ws = new WebSocket(HL_MAINNET_WS_URL);
      this.ws = ws;

      ws.onopen = () => {
        if (this.ws !== ws) return;
        this.reconnectDelay = 1000;
        this.lastMsgAt = Date.now();
        this._emitStatus(true, '');
        for (const entry of this.subs.values()) {
          this._send({ method: 'subscribe', subscription: entry.payload });
        }
      };

      ws.onmessage = (ev) => {
        if (this.ws !== ws) return;
        this.lastMsgAt = Date.now();
        let msg;
        try { msg = JSON.parse(ev.data); } catch (_) { return; }
        if (!msg || !msg.channel || msg.channel === 'pong' || msg.channel === 'subscriptionResponse') return;
        this._dispatch(msg.channel, msg.data);
      };

      ws.onerror = () => {
        // onclose handles reconnect
      };

      ws.onclose = () => {
        if (this.ws !== ws) return;
        this.ws = null;
        this._emitStatus(false, `RETRY ${Math.round(this.reconnectDelay / 1000)}s`);
        const wait = this.reconnectDelay;
        this.reconnectDelay = Math.min(15_000, Math.round(this.reconnectDelay * 1.7));
        this._reconnectTimer = setTimeout(() => this._connect(), wait);
      };
    } catch (_) {
      this._emitStatus(false, 'OFFLINE');
      this._reconnectTimer = setTimeout(() => this._connect(), 5000);
    }
  }

  _send(obj) {
    if (this.ws && this.ws.readyState === WebSocket.OPEN) {
      try { this.ws.send(JSON.stringify(obj)); } catch (_) {}
    }
  }

  _dispatch(channel, data) {
    if (channel === 'allMids') {
      const invoked = new Set();
      for (const entry of this.subs.values()) {
        if (entry.payload?.type !== 'allMids') continue;
        if (data?.dex && entry.payload?.dex && entry.payload.dex !== data.dex) continue;
        for (const fn of entry.listeners) {
          if (invoked.has(fn)) continue;
          invoked.add(fn);
          try { fn(data); } catch (_) {}
        }
      }
      return;
    }
    if (channel === 'l2Book' && data?.coin) {
      const entry = this.subs.get(subKey({ type: 'l2Book', coin: data.coin }));
      if (entry) {
        for (const fn of entry.listeners) {
          try { fn(data); } catch (_) {}
        }
      }
      return;
    }
    if (channel === 'trades' && Array.isArray(data) && data.length) {
      const coin = data[0]?.coin;
      if (coin) {
        const entry = this.subs.get(subKey({ type: 'trades', coin }));
        if (entry) {
          for (const fn of entry.listeners) {
            try { fn(data); } catch (_) {}
          }
        }
      }
      return;
    }
    if (channel === 'activeAssetCtx' && data?.coin) {
      const entry = this.subs.get(subKey({ type: 'activeAssetCtx', coin: data.coin }));
      if (entry) {
        for (const fn of entry.listeners) {
          try { fn(data); } catch (_) {}
        }
      }
    }
  }

  subscribe(payload, listener) {
    const key = subKey(payload);
    let entry = this.subs.get(key);
    if (!entry) {
      entry = { payload, listeners: new Set() };
      this.subs.set(key, entry);
      this._send({ method: 'subscribe', subscription: payload });
    }
    entry.listeners.add(listener);
    return () => {
      const cur = this.subs.get(key);
      if (!cur) return;
      cur.listeners.delete(listener);
      if (cur.listeners.size === 0) {
        this.subs.delete(key);
        this._send({ method: 'unsubscribe', subscription: cur.payload });
      }
    };
  }
}

export const hlWs = new HlMainnetWs();
