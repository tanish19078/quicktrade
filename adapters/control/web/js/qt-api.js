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
    this.pollStatus();
    if (!this._timer) {
      this._timer = setInterval(() => {
        if (!document.hidden) this.pollStatus();
      }, 450);
    }
    document.addEventListener('visibilitychange', () => {
      if (!document.hidden) this.pollStatus();
    });
  }

  async _json(url, opts = undefined) {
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
  }

  async pollStatus() {
    if (this._inFlight) return;
    this._inFlight = true;
    try {
      const data = await this._json('/api/status');
      if (data && data.ok) {
        this.status = data;
        this.connected = true;
        this.lastError = '';
        this.emit('status', data);
      } else {
        this.connected = false;
        this.lastError = data?.error || 'status unavailable';
        this.emit('conn', false);
      }
    } catch (err) {
      this.connected = false;
      this.lastError = err.message || 'loopback unreachable';
      this.emit('conn', false);
    } finally {
      this._inFlight = false;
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
}

export const qtApi = new QuickTradeApi();
