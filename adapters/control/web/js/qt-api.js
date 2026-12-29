// Loopback QuickTrade C++20 control-plane API client (127.0.0.1 only — private keys stay in C++ RAM).

class QuickTradeApi {
  constructor() {
    this.status = null;
    this.config = null;
    this.connected = false;
    this.lastError = '';
    this.listeners = new Map();
    this._timer = null;
    this._inFlight = false;
    this._pendingForce = false;
    this._etag = null;
  }

  on(ev, fn) {
    if (!this.listeners.has(ev)) this.listeners.set(ev, new Set());
    this.listeners.get(ev).add(fn);
    return () => this.listeners.get(ev)?.delete(fn);
  }

  emit(ev, data) {
    const set = this.listeners.get(ev);
    if (!set) return;
    for (const fn of set) {
      try { fn(data); } catch (err) { console.error(`[qt-api:${ev}]`, err); }
    }
  }

  start() {
    this.fetchConfig();
    this.pollStatus(true);
    if (!this._timer) {
      this._timer = setInterval(() => {
        if (!document.hidden) this.pollStatus(false);
      }, 300);
    }
    document.addEventListener('visibilitychange', () => {
      if (!document.hidden) this.pollStatus(false);
    });
  }

  async _json(url, opts = undefined) {
    try {
      const headers = opts?.body
        ? { 'Content-Type': 'application/json', 'X-QuickTrade-Client': '1' }
        : { 'X-QuickTrade-Client': '1' };
      const resp = await fetch(url, {
        cache: 'no-store',
        headers,
        ...opts,
      });
      const data = await resp.json().catch(() => ({ ok: false, error: `HTTP ${resp.status}` }));
      if (!resp.ok && data.ok !== false) {
        return { ok: false, status: resp.status, error: data.error || `HTTP ${resp.status}` };
      }
      return data;
    } catch (err) {
      return { ok: false, error: err?.message || 'loopback request failed' };
    }
  }

  async pollStatus(force = false) {
    if (this._inFlight) {
      if (force) this._pendingForce = true;
      return;
    }
    this._inFlight = true;
    const wasConnected = this.connected;
    try {
      const headers = { 'X-QuickTrade-Client': '1' };
      if (!force && this._etag) headers['If-None-Match'] = this._etag;
      const resp = await fetch('/api/status', { cache: 'no-store', headers });
      if (resp.status === 304) {
        if (!this.connected) {
          this.connected = true;
          this.lastError = '';
          this.emit('conn', true);
        }
        return;
      }
      const data = await resp.json().catch(() => ({ ok: false, error: `HTTP ${resp.status}` }));
      if (resp.ok && data && data.ok) {
        const et = resp.headers.get('ETag');
        if (et) this._etag = et;
        this.status = data;
        this.connected = true;
        this.lastError = '';
        this.emit('status', data);
        if (!wasConnected) this.fetchConfig();
      } else {
        this._etag = null;
        this.connected = false;
        this.lastError = data?.error || `HTTP ${resp.status}`;
        this.emit('conn', false);
      }
    } catch (err) {
      this._etag = null;
      this.connected = false;
      this.lastError = err.message || 'loopback unreachable';
      this.emit('conn', false);
    } finally {
      this._inFlight = false;
      if (this._pendingForce) {
        this._pendingForce = false;
        this.pollStatus(true);
      }
    }
  }

  async fetchConfig() {
    try {
      const data = await this._json('/api/strategies');
      if (data && data.ok) {
        this.config = data;
        this.emit('config', data);
      }
      return data;
    } catch (err) {
      return { ok: false, error: err.message };
    }
  }

  async startSession(payload) {
    const data = await this._json('/api/start', {
      method: 'POST',
      body: JSON.stringify(payload),
    });
    if (data && data.ok) {
      this.status = data;
      this.emit('status', data);
    }
    return data;
  }

  async stopSession() {
    const data = await this._json('/api/stop', { method: 'POST', body: '{}' });
    if (data && data.ok) {
      this.status = data;
      this.emit('status', data);
    }
    return data;
  }

  async killAndFlatten() {
    const data = await this._json('/api/kill', { method: 'POST', body: '{}' });
    if (data && data.ok) {
      this.status = data;
      this.emit('status', data);
    }
    return data;
  }

  async fetchJournal(limit = 80) {
    return this._json(`/api/journal?limit=${encodeURIComponent(limit)}`);
  }

  async runBacktest(params) {
    return this._json('/api/backtest', {
      method: 'POST',
      body: JSON.stringify(params || {}),
    });
  }

  async runBenchmark() {
    return this._json('/api/bench', { method: 'POST', body: '{}' });
  }

  async runHlCheck(network = 'mainnet') {
    const q = network === 'testnet' ? '?network=testnet' : '?network=mainnet';
    return this._json(`/api/hl-check${q}`);
  }

  async previewRisk(payload) {
    return this._json('/api/risk-preview', {
      method: 'POST',
      body: JSON.stringify(payload || {}),
    });
  }

  async submitManualOrder(payload) {
    const data = await this._json('/api/order', {
      method: 'POST',
      body: JSON.stringify(payload || {}),
    });
    this._etag = null;
    this.pollStatus(true);
    return data;
  }

  async closePosition(asset) {
    const data = await this._json('/api/close', {
      method: 'POST',
      body: JSON.stringify({ asset }),
    });
    this._etag = null;
    this.pollStatus(true);
    return data;
  }
}

export const qtApi = new QuickTradeApi();
