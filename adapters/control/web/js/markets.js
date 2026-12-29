// Hyperliquid MAINNET Multi-Sector Perp Universe (Native Crypto + HIP-3 Builder DEXs).

import { hlInfo, hlWs } from './feed.js';
import { state } from './state.js';
import { setCoinCanonicalizer } from './utils.js';

const CMDTY_SYMS = new Set(['GOLD', 'XAU', 'SILVER', 'XAG', 'CL', 'WTI', 'BRENT', 'OIL', 'NG', 'NATGAS', 'COPPER', 'HG', 'PLATINUM', 'PAXG', 'XAUT']);
const INDEX_SYMS = new Set(['SPX', 'SP500', 'SPY', 'NDX', 'NQ', 'QQQ', 'DJI', 'RUT', 'IWM', 'VIX', 'FTSE', 'DAX', 'NIKKEI', 'HSI', 'XYZ100', 'US500', 'USTECH', 'MAG7', 'SEMIS']);
const CURNCY_SYMS = new Set(['EUR', 'EURUSD', 'GBP', 'GBPUSD', 'JPY', 'USDJPY', 'CHF', 'AUD', 'CAD', 'CNH', 'DXY', 'KRW', 'MXN', 'INR']);
const PREIPO_SYMS = new Set(['OPENAI', 'SPACEX', 'ANTHROPIC', 'STRIPE', 'DATABRICKS', 'XAI', 'ANDURIL', 'PERPLEXITY', 'DISCORD', 'CANVA', 'FIGMA', 'KRKN']);

function classifySector(coin, dex) {
  if (!dex) {
    const u = coin.toUpperCase();
    if (CMDTY_SYMS.has(u)) return 'CMDTY';
    return 'CRYPTO';
  }
  const base = coin.includes(':') ? coin.split(':')[1].toUpperCase() : coin.toUpperCase();
  const clean = base.replace(/[-_]?USD[TC]?$/, '');
  if (PREIPO_SYMS.has(clean) || dex.toLowerCase().includes('vntl')) return 'PRE-IPO';
  if (CMDTY_SYMS.has(clean)) return 'CMDTY';
  if (INDEX_SYMS.has(clean)) return 'INDEX';
  if (CURNCY_SYMS.has(clean)) return 'CURNCY';
  return 'EQUITY';
}

class MainnetMarkets {
  constructor() {
    this.byCoin = new Map();
    this.byUpper = new Map();
    this.list = [];
    this.dexCount = 1;
    this.subscribedDexes = new Set();
    this._allMidsHandler = (data) => this._onAllMids(data);
    this.ready = false;
    this.lastUpdated = 0;
    this.listeners = new Set();
    this._refreshTimer = null;
    this._tapeCallback = null;
    this._lastTapeAt = 0;
    setCoinCanonicalizer((raw) => this.canonicalCoin(raw));
  }

  onChange(fn) {
    this.listeners.add(fn);
    return () => this.listeners.delete(fn);
  }

  _emit() {
    for (const fn of this.listeners) {
      try { fn(); } catch (_) {}
    }
  }

  async start(onTapeUpdate) {
    this._tapeCallback = onTapeUpdate || null;
    await this.refreshUniverse();
    hlWs.start();
    hlWs.subscribe({ type: 'allMids' }, this._allMidsHandler);
    if (!this._refreshTimer) {
      this._refreshTimer = setInterval(() => {
        if (!document.hidden) this.refreshUniverse();
      }, 20_000);
    }
  }

  async refreshUniverse() {
    try {
      const [nativeRes, dexRes] = await Promise.all([
        hlInfo({ type: 'metaAndAssetCtxs' }),
        hlInfo({ type: 'perpDexs' }).catch(() => []),
      ]);
      this._ingestMetaCtx(nativeRes, '');

      // Also pull HIP-3 Mainnet builder DEXs (equities, indices, commodities, FX, pre-IPO)
      const dexNames = [];
      if (Array.isArray(dexRes)) {
        for (const item of dexRes) {
          if (item && typeof item === 'object' && typeof item.name === 'string' && item.name.trim()) {
            dexNames.push(item.name.trim());
          }
        }
      }
      this.dexCount = 1 + dexNames.length;
      if (dexNames.length) {
        await Promise.all(
          dexNames.slice(0, 8).map(async (dex) => {
            try {
              const res = await hlInfo({ type: 'metaAndAssetCtxs', dex }, 8000);
              this._ingestMetaCtx(res, dex);
              if (!this.subscribedDexes.has(dex)) {
                this.subscribedDexes.add(dex);
                hlWs.subscribe({ type: 'allMids', dex }, this._allMidsHandler);
              }
            } catch (_) {
              // Individual builder DEX unavailable; ignore cleanly
            }
          })
        );
      }

      this.list = Array.from(this.byCoin.values()).sort((a, b) => b.dayNtlVlm - a.dayNtlVlm);
      this.ready = true;
      this.lastUpdated = Date.now();
      this._emit();
      this._pushTape(true);
    } catch (err) {
      console.warn('[markets] refreshUniverse failed:', err?.message || err);
    }
  }

  _ingestMetaCtx(res, dex) {
    if (!Array.isArray(res) || res.length < 2) return;
    const meta = res[0];
    const ctxs = res[1];
    const universe = meta?.universe;
    if (!Array.isArray(universe) || !Array.isArray(ctxs)) return;

    for (let i = 0; i < universe.length && i < ctxs.length; i++) {
      const u = universe[i];
      const c = ctxs[i];
      if (!u || !u.name || u.isDelisted) continue;
      const coin = u.name;
      const markPx = Number(c?.markPx || 0);
      const midPx = Number(c?.midPx || markPx || 0);
      const prevDayPx = Number(c?.prevDayPx || 0);
      const oraclePx = Number(c?.oraclePx || markPx || 0);
      const dayNtlVlm = Number(c?.dayNtlVlm || 0);
      const openInterest = Number(c?.openInterest || 0);
      const funding = Number(c?.funding || 0);
      const premium = Number(c?.premium || 0);
      const chgPct = (prevDayPx > 0 && midPx > 0) ? ((midPx - prevDayPx) / prevDayPx) * 100 : 0;

      const prev = this.byCoin.get(coin);
      this.byUpper.set(coin.toUpperCase(), coin);
      this.byCoin.set(coin, {
        coin,
        displayName: coin.includes(':') ? coin.split(':')[1] : coin,
        dex: dex || 'native',
        sector: classifySector(coin, dex),
        assetIndex: i,
        szDecimals: Number(u.szDecimals || 0),
        maxLeverage: Number(u.maxLeverage || 1),
        midPx: midPx || prev?.midPx || 0,
        markPx,
        oraclePx,
        prevDayPx,
        chgPct,
        dayNtlVlm,
        openInterest,
        openInterestUsd: openInterest * (markPx || midPx),
        funding,
        fundingApr: funding * 24 * 365 * 100,
        premium,
      });
    }
  }

  _onAllMids(data) {
    const mids = data?.mids;
    if (!mids || typeof mids !== 'object') return;
    let touched = false;
    for (const [coin, pxStr] of Object.entries(mids)) {
      const m = this.byCoin.get(coin);
      if (!m) continue;
      const px = Number(pxStr);
      if (!(px > 0)) continue;
      m.midPx = px;
      if (m.prevDayPx > 0) {
        m.chgPct = ((px - m.prevDayPx) / m.prevDayPx) * 100;
      }
      touched = true;
    }
    if (touched) {
      this._evaluateAlerts();
      this._emit();
      this._pushTape(false);
    }
  }

  _evaluateAlerts() {
    if (!state.alerts.length) return;
    let changed = false;
    for (const a of state.alerts) {
      if (a.triggered) continue;
      const m = this.get(a.coin);
      if (!m || !(m.midPx > 0)) continue;
      const hit = (a.op === '>=') ? (m.midPx >= a.price) : (m.midPx <= a.price);
      if (hit) {
        a.triggered = true;
        a.triggeredPx = m.midPx;
        a.triggeredAt = Math.floor(Date.now() / 1000);
        changed = true;
      }
    }
    if (changed) {
      state.save();
      state.emit('alerts');
    }
  }

  _pushTape(force) {
    if (!this._tapeCallback || !this.list.length) return;
    const now = Date.now();
    if (!force && now - this._lastTapeAt < 5000) return;
    this._lastTapeAt = now;
    // Top 22 liquid markets across sectors
    const top = this.list.filter((m) => m.midPx > 0).slice(0, 22);
    this._tapeCallback(top);
  }

  canonicalCoin(raw) {
    const s = String(raw || '').trim();
    if (!s) return null;
    if (this.byCoin.has(s)) return s;
    return this.byUpper.get(s.toUpperCase()) || null;
  }

  get(coin) {
    if (!coin) return null;
    const direct = this.byCoin.get(coin);
    if (direct) return direct;
    const canon = this.byUpper.get(String(coin).toUpperCase());
    return canon ? this.byCoin.get(canon) || null : null;
  }

  getPrice(coin) {
    return this.get(coin)?.midPx || 0;
  }

  bySector(sector) {
    if (!sector || sector === 'ALL') return this.list;
    return this.list.filter((m) => m.sector === sector);
  }

  search(query, limit = 10) {
    const q = String(query || '').trim().toUpperCase();
    if (!q) return this.list.slice(0, limit);
    const exact = [];
    const prefix = [];
    const sub = [];
    for (const m of this.list) {
      const c = m.coin.toUpperCase();
      const d = m.displayName.toUpperCase();
      if (c === q || d === q) exact.push(m);
      else if (c.startsWith(q) || d.startsWith(q)) prefix.push(m);
      else if (c.includes(q) || d.includes(q)) sub.push(m);
    }
    return [...exact, ...prefix, ...sub].slice(0, limit);
  }
}

export const markets = new MainnetMarkets();
