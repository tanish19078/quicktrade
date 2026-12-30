// Central terminal workspace state: 7 layouts, link groups A/B/C, hash routing, persistence.

import { normalizeCoin } from './utils.js';

const STORAGE_KEY = 'quicktrade_terminal_state_v1';

export const LAYOUT_DEFS = {
  '1':   { label: '1',   count: 1 },
  '2':   { label: '2',   count: 2 },
  '12':  { label: '1+2', count: 3 },
  '4':   { label: '4',   count: 4 },
  'top': { label: 'TOP', count: 3 },
  '6':   { label: '6',   count: 6 },
  'free':{ label: 'FREE',count: 4 },
};

export const LINK_GROUPS = ['A', 'B', 'C', '-'];

export const FUNCTION_CATALOG = [
  // Market functions (Hyperliquid Mainnet public feeds)
  { fn: 'MON',   group: 'MARKET', title: 'Multi-Sector Monitor',        desc: 'Live Mainnet perp universe across Crypto/Equity/Index/Cmdty/FX' },
  { fn: 'GP',    group: 'MARKET', title: 'Price Chart + QT Overlays',   desc: 'Candlesticks, MA/BOLL/RSI + live QuickTrade Entry/SL/BE lines' },
  { fn: 'BOOK',  group: 'MARKET', title: 'L2 Orderbook & Tape',         desc: 'Live Mainnet L2 depth ladder, spread bps & time-and-sales' },
  { fn: 'FUND',  group: 'MARKET', title: 'Funding Rate Monitor',        desc: '1H/8H/APR funding rates + historical funding bar chart' },
  { fn: 'MOST',  group: 'MARKET', title: 'Top Movers (24H)',            desc: 'Biggest 24H gainers, losers, volume & OI leaders' },
  { fn: 'IMAP',  group: 'MARKET', title: 'Market Sector Heatmap',       desc: 'Color-coded sector treemap by 24H change & volume' },
  { fn: 'EQS',   group: 'MARKET', title: 'Expression Screener',         desc: 'Filter Mainnet perps e.g. CHG>3 VOL>10M FUND<0' },
  { fn: 'DES',   group: 'MARKET', title: 'Security Specs & QT Caps',    desc: 'Hyperliquid asset specs + QuickTrade LeverageCap & sizing' },
  { fn: 'PORT',  group: 'MARKET', title: 'Positions & Wallet Viewer',   desc: 'QuickTrade live positions + public Mainnet address lookup' },
  { fn: 'CORR',  group: 'MARKET', title: 'Correlation & Vol Matrix',    desc: 'Live Mainnet return correlations & realized vol across perps' },
  { fn: 'W',     group: 'MARKET', title: 'Watchlist',                   desc: 'Pinned securities with live Mainnet prices & quick switch' },
  { fn: 'ALRT',  group: 'MARKET', title: 'Price Alerts',                desc: 'Browser price-cross alerts evaluated on live Mainnet ticks' },
  // QuickTrade native C++20 engine functions
  { fn: 'TRADE', group: 'ENGINE', title: 'Risk-Gated Order Ticket',     desc: 'Manual Long/Short bracket ticket via C++20 RiskEngine preview' },
  { fn: 'RISK',  group: 'ENGINE', title: 'Survival Risk Cockpit',       desc: 'StateMachine, 70% Kill meters, Open Heat, Throttle, Positions' },
  { fn: 'STRAT', group: 'ENGINE', title: 'Session & Strategy Launcher', desc: 'Start/Stop Paper Mainnet (0 keys), Sim, or Hyperliquid sessions' },
  { fn: 'BT',    group: 'ENGINE', title: 'Parallel Backtest Lab',       desc: 'Real Mainnet candle & synthetic K-fold walk-forward lab' },
  { fn: 'WAL',   group: 'ENGINE', title: 'SQLite WAL Recovery Audit',   desc: 'Crash-recovery HWM, daily baseline, trailing stops & event log' },
  { fn: 'PERF',  group: 'ENGINE', title: 'Live Equity & Drawdown',      desc: 'High-DPI equity curve, HWM line & underwater drawdown' },
  { fn: 'BENCH', group: 'ENGINE', title: 'C++20 Throughput Benchmark',  desc: '50k-tick/strategy pipeline speed test (M ticks/s, ns/tick)' },
  { fn: 'CALC',  group: 'ENGINE', title: 'Fixed-Point Sizing Calc',     desc: 'Exact headroom sizing, fee drag, 1.2R BE & trailing stop calc' },
  { fn: 'MCHK',  group: 'ENGINE', title: 'Mainnet Readiness Check',     desc: 'Live pre-flight diagnostic gate before Mainnet cutover' },
  { fn: 'HELP',  group: 'SYSTEM', title: 'Command & Shortcut Guide',    desc: 'Clickable Bloomberg + QuickTrade command directory' },
];

export function defaultPanels() {
  return [
    { id: 0, fn: 'MON',  sec: 'BTC', link: 'A', params: {}, rect: { x: 8,   y: 8,   w: 620, h: 360 } },
    { id: 1, fn: 'GP',   sec: 'BTC', link: 'A', params: { interval: '15m', ma: true, boll: false, rsi: false, style: 'candles' }, rect: { x: 636, y: 8,   w: 640, h: 360 } },
    { id: 2, fn: 'BOOK', sec: 'BTC', link: 'A', params: {}, rect: { x: 8,   y: 376, w: 620, h: 330 } },
    { id: 3, fn: 'RISK', sec: 'BTC', link: '-', params: {}, rect: { x: 636, y: 376, w: 640, h: 330 } },
    { id: 4, fn: 'STRAT',sec: 'ETH', link: 'B', params: {}, rect: { x: 60,  y: 60,  w: 580, h: 320 } },
    { id: 5, fn: 'BT',   sec: 'SOL', link: 'B', params: {}, rect: { x: 100, y: 100, w: 580, h: 320 } },
  ];
}

class TerminalState {
  constructor() {
    this.listeners = new Map();
    this.history = [];
    this.layout = '4';
    this.activePanelId = 0;
    this.maximizedPanelId = null;
    this.sector = 'ALL';
    this.theme = 'modern';
    this.zoom = 1;
    this.panels = defaultPanels();
    this.watchlist = ['BTC', 'ETH', 'SOL', 'HYPE', 'ARB', 'DOGE'];
    this.alerts = [];
    this.load();
    this.applyHash();
  }

  on(ev, fn) {
    if (!this.listeners.has(ev)) this.listeners.set(ev, new Set());
    this.listeners.get(ev).add(fn);
    return () => this.listeners.get(ev)?.delete(fn);
  }

  emit(ev, payload) {
    const set = this.listeners.get(ev);
    if (!set) return;
    for (const fn of set) {
      try { fn(payload); } catch (err) { console.error(`[state:${ev}]`, err); }
    }
  }

  load() {
    try {
      const raw = localStorage.getItem(STORAGE_KEY);
      if (!raw) return;
      const saved = JSON.parse(raw);
      if (saved.layout && LAYOUT_DEFS[saved.layout]) this.layout = saved.layout;
      if (saved.theme === 'modern' || saved.theme === 'classic') this.theme = saved.theme;
      if (typeof saved.zoom === 'number' && saved.zoom >= 0.8 && saved.zoom <= 1.3) this.zoom = saved.zoom;
      if (typeof saved.sector === 'string') this.sector = saved.sector;
      if (Array.isArray(saved.watchlist) && saved.watchlist.length) this.watchlist = saved.watchlist.slice(0, 40);
      if (Array.isArray(saved.alerts)) this.alerts = saved.alerts.slice(0, 40);
      if (Array.isArray(saved.panels) && saved.panels.length >= 6) {
        const defs = defaultPanels();
        this.panels = defs.map((d, i) => ({
          ...d,
          ...(saved.panels[i] || {}),
          id: i,
          params: { ...d.params, ...((saved.panels[i] && saved.panels[i].params) || {}) },
          rect: { ...d.rect, ...((saved.panels[i] && saved.panels[i].rect) || {}) },
        }));
      }
    } catch (_) {
      // Ignore corrupt localStorage
    }
  }

  save() {
    try {
      const cleanPanels = this.panels.map((p) => {
        const { autoRun: _drop, ...restParams } = p.params || {};
        return { ...p, params: restParams };
      });
      localStorage.setItem(STORAGE_KEY, JSON.stringify({
        layout: this.layout,
        theme: this.theme,
        zoom: this.zoom,
        sector: this.sector,
        watchlist: this.watchlist,
        alerts: this.alerts,
        panels: cleanPanels,
      }));
    } catch (_) {}
  }

  resetDefaults() {
    this.layout = '4';
    this.activePanelId = 0;
    this.maximizedPanelId = null;
    this.sector = 'ALL';
    this.theme = 'modern';
    this.zoom = 1;
    this.panels = defaultPanels();
    this.save();
    this.emit('theme');
    this.emit('layout');
  }

  applyHash() {
    const h = (location.hash || '').replace(/^#/, '').trim();
    if (!h) return;
    const parts = h.split('/').filter(Boolean);
    if (parts.length >= 1) {
      const sec = normalizeCoin(parts[0]);
      const fn = parts[1] ? parts[1].toUpperCase() : null;
      const p = this.getActivePanel();
      if (fn && FUNCTION_CATALOG.some((c) => c.fn === fn)) {
        p.fn = fn;
      }
      if (sec) this.setPanelSecurity(p.id, sec, false);
    }
  }

  updateHash() {
    const p = this.getActivePanel();
    const target = `#${p.sec}/${p.fn}`;
    if (location.hash !== target) {
      try { history.replaceState(null, '', target); } catch (_) {}
    }
  }

  visibleCount() {
    return (LAYOUT_DEFS[this.layout] || LAYOUT_DEFS['4']).count;
  }

  getActivePanel() {
    const count = this.visibleCount();
    if (this.activePanelId >= count) this.activePanelId = 0;
    return this.panels[this.activePanelId];
  }

  setActivePanel(id) {
    if (id < 0 || id >= this.visibleCount()) return;
    if (this.activePanelId === id) return;
    this.activePanelId = id;
    this.updateHash();
    this.emit('active', id);
  }

  setLayout(layout) {
    if (!LAYOUT_DEFS[layout]) return;
    this.layout = layout;
    this.maximizedPanelId = null;
    if (this.activePanelId >= this.visibleCount()) this.activePanelId = 0;
    this.save();
    this.emit('layout', layout);
  }

  toggleMaximize(panelId = this.activePanelId) {
    this.maximizedPanelId = (this.maximizedPanelId === panelId) ? null : panelId;
    this.emit('maximize', this.maximizedPanelId);
  }

  setSector(sector) {
    this.sector = sector;
    this.save();
    this.emit('sector', sector);
  }

  setTheme(theme) {
    this.theme = theme === 'classic' ? 'classic' : 'modern';
    this.save();
    this.emit('theme');
  }

  setZoom(zoom) {
    this.zoom = Math.max(0.8, Math.min(1.25, Number(zoom) || 1));
    this.save();
    this.emit('theme');
  }

  cycleLinkGroup(panelId) {
    const p = this.panels[panelId];
    if (!p) return;
    const idx = LINK_GROUPS.indexOf(p.link);
    p.link = LINK_GROUPS[(idx + 1) % LINK_GROUPS.length];
    this.save();
    this.emit('panel', panelId);
  }

  pushHistory(panel) {
    this.history.push({ panelId: panel.id, fn: panel.fn, sec: panel.sec, params: { ...panel.params } });
    if (this.history.length > 40) this.history.shift();
  }

  goBack() {
    const prev = this.history.pop();
    if (!prev) return false;
    const p = this.panels[prev.panelId];
    if (!p) return false;
    p.fn = prev.fn;
    p.sec = prev.sec;
    p.params = { ...prev.params };
    this.activePanelId = p.id;
    this.save();
    this.updateHash();
    this.emit('panel', p.id);
    this.emit('active', p.id);
    return true;
  }

  setPanelFunction(panelId, fn, extraParams = null) {
    const p = this.panels[panelId];
    if (!p) return;
    this.pushHistory(p);
    p.fn = fn;
    if (extraParams) p.params = { ...p.params, ...extraParams };
    this.save();
    this.updateHash();
    this.emit('panel', panelId);
  }

  // Functions whose body depends on panel.sec and should remount when security changes.
  _needsRemountOnSecurity(fn) {
    return fn === 'GP' || fn === 'BOOK' || fn === 'FUND' || fn === 'DES' ||
           fn === 'CALC' || fn === 'PORT' || fn === 'TRADE';
  }

  setPanelSecurity(panelId, coin, recordHistory = true) {
    const sec = normalizeCoin(coin);
    const src = this.panels[panelId];
    if (!src) return;
    if (recordHistory) this.pushHistory(src);
    const remount = new Set();
    src.sec = sec;
    if (this._needsRemountOnSecurity(src.fn)) remount.add(src.id);
    if (src.link && src.link !== '-') {
      for (const p of this.panels) {
        if (p.link === src.link) {
          p.sec = sec;
          if (this._needsRemountOnSecurity(p.fn)) remount.add(p.id);
        }
      }
    }
    this.save();
    this.updateHash();
    for (const id of remount) this.emit('panel', id);
    this.emit('security', { sec, link: src.link });
    this.emit('active', this.activePanelId);
  }

  // Atomic security + function change (single history push, single panel remount).
  setPanelSecurityAndFunction(panelId, coin, fn, extraParams = null) {
    const sec = normalizeCoin(coin);
    const src = this.panels[panelId];
    if (!src) return;
    this.pushHistory(src);
    src.sec = sec;
    src.fn = fn;
    if (extraParams) src.params = { ...src.params, ...extraParams };
    const remount = new Set([panelId]);
    if (src.link && src.link !== '-') {
      for (const p of this.panels) {
        if (p.id !== panelId && p.link === src.link) {
          p.sec = sec;
          if (this._needsRemountOnSecurity(p.fn)) remount.add(p.id);
        }
      }
    }
    this.save();
    this.updateHash();
    for (const id of remount) this.emit('panel', id);
    this.emit('security', { sec, link: src.link });
    this.emit('active', this.activePanelId);
  }

  updatePanelParams(panelId, patch) {
    const p = this.panels[panelId];
    if (!p) return;
    p.params = { ...p.params, ...patch };
    this.save();
    this.emit('panel', panelId);
  }

  toggleWatch(coin) {
    const c = normalizeCoin(coin);
    const idx = this.watchlist.indexOf(c);
    if (idx >= 0) this.watchlist.splice(idx, 1);
    else this.watchlist.unshift(c);
    this.save();
    this.emit('watchlist');
  }

  addAlert(coin, op, price) {
    this.alerts.unshift({
      id: `${Date.now()}-${Math.random().toString(36).slice(2, 6)}`,
      coin: normalizeCoin(coin),
      op: op === '<=' ? '<=' : '>=',
      price: Number(price),
      triggered: false,
      createdAt: Math.floor(Date.now() / 1000),
    });
    this.save();
    this.emit('alerts');
  }

  removeAlert(id) {
    this.alerts = this.alerts.filter((a) => a.id !== id);
    this.save();
    this.emit('alerts');
  }
}

export const state = new TerminalState();
