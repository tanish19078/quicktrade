// Bloomberg-style <GO> command bar parser and live autocomplete engine.

import { FUNCTION_CATALOG, LAYOUT_DEFS, state } from './state.js';
import { esc, fmtPrice, normalizeCoin } from './utils.js';

const FN_SET = new Set(FUNCTION_CATALOG.map((c) => c.fn));
const SECTORS = new Set(['ALL', 'CRYPTO', 'EQUITY', 'INDEX', 'CMDTY', 'CURNCY', 'PRE-IPO']);
const INTERVAL_MAP = {
  '1M': '1m', '3M': '3m', '5M': '5m', '15M': '15m', '30M': '30m',
  '1H': '1h', '2H': '2h', '4H': '4h', '12H': '12h', '1D': '1d', '1W': '1w',
};

let marketSearchProvider = null;

export function setMarketSearchProvider(fn) {
  marketSearchProvider = fn;
}

export function buildSuggestions(raw) {
  const q = String(raw || '').trim();
  const up = q.toUpperCase();
  const out = [];

  if (!q) {
    const featured = ['TRADE', 'RISK', 'STRAT', 'MON', 'GP', 'BOOK', 'BT', 'CORR', 'MCHK', 'WAL', 'PERF', 'CALC', 'HELP'];
    for (const fn of featured) {
      const c = FUNCTION_CATALOG.find((x) => x.fn === fn);
      if (c) out.push({ cmd: c.fn, key: c.fn, tag: c.group, desc: c.desc });
    }
    return out;
  }

  // Exact/prefix function matches
  for (const c of FUNCTION_CATALOG) {
    if (c.fn.startsWith(up) || c.title.toUpperCase().includes(up) || c.desc.toUpperCase().includes(up)) {
      out.push({ cmd: c.fn, key: c.fn, tag: c.group, desc: `${c.title} — ${c.desc}` });
    }
  }

  // Special commands
  const specials = [
    { cmd: 'LAYOUT 4', key: 'LAYOUT', tag: 'CMD', desc: 'Switch layout: 1 | 2 | 12 | 4 | TOP | 6 | FREE' },
    { cmd: 'THEME CLASSIC', key: 'THEME', tag: 'CMD', desc: 'Switch theme: MODERN | CLASSIC' },
    { cmd: 'KILL', key: 'KILL', tag: 'DANGER', desc: 'Trigger emergency kill-switch & flatten all positions' },
    { cmd: 'STOP', key: 'STOP', tag: 'ENGINE', desc: 'Stop active QuickTrade session cleanly' },
    { cmd: 'BT MAINNET 15M 168', key: 'BT MAINNET', tag: 'ENGINE', desc: 'Walk-forward backtest on REAL Hyperliquid Mainnet candles' },
    { cmd: 'PAPER BTC,ETH,SOL', key: 'PAPER', tag: 'ENGINE', desc: 'Launch zero-key live Mainnet paper-trading session setup' },
    { cmd: 'BT WF 4', key: 'BT WF 4', tag: 'ENGINE', desc: 'Run 4-fold parallel walk-forward backtest across strategies' },
    { cmd: 'BTC BUY', key: '<COIN> BUY/SELL', tag: 'ENGINE', desc: 'Open Risk-Gated Order Ticket pre-filled for Long or Short' },
    { cmd: 'MCHK', key: 'MCHK', tag: 'ENGINE', desc: 'Run Hyperliquid Mainnet migration readiness checklist' },
    { cmd: 'EQS CHG>3 VOL>10M', key: 'EQS ...', tag: 'MARKET', desc: 'Run expression screener on live Mainnet perps' },
  ];
  for (const s of specials) {
    if (s.key.startsWith(up) || s.cmd.includes(up)) {
      out.push(s);
    }
  }

  // Live Mainnet ticker matches (from markets.js when loaded)
  if (marketSearchProvider) {
    const tokens = q.split(/\s+/);
    const first = tokens[0];
    const matches = marketSearchProvider(first, 10);
    for (const m of matches) {
      const suffix = tokens.length > 1 ? ` ${tokens.slice(1).join(' ').toUpperCase()}` : '';
      out.push({
        cmd: `${m.coin}${suffix}`,
        key: m.coin,
        tag: m.sector,
        desc: `${m.displayName || m.coin} Perp · ${m.maxLeverage || '?'}x`,
        px: m.midPx ? fmtPrice(m.midPx) : '',
      });
    }
  }

  return out.slice(0, 14);
}

export function executeCommand(raw, hooks = {}) {
  const trimmed = String(raw || '').trim();
  if (!trimmed) return false;
  const tokens = trimmed.split(/\s+/);
  const t0 = tokens[0].toUpperCase();
  const active = state.getActivePanel();

  // Emergency / session control verbs
  if (t0 === 'KILL' || t0 === 'HALT' || t0 === 'FLATTEN') {
    if (hooks.onKill) hooks.onKill();
    return true;
  }
  if (t0 === 'STOP') {
    if (hooks.onStop) hooks.onStop();
    return true;
  }
  if (t0 === 'LAYOUT' && tokens[1]) {
    const lv = tokens[1].toLowerCase();
    if (LAYOUT_DEFS[lv]) {
      state.setLayout(lv);
      return true;
    }
  }
  if (t0 === 'THEME' && tokens[1]) {
    const tv = tokens[1].toLowerCase();
    if (tv === 'modern' || tv === 'classic') {
      state.setTheme(tv);
      return true;
    }
  }
  if (t0 === 'SECTOR' && tokens[1]) {
    const sv = tokens[1].toUpperCase();
    if (SECTORS.has(sv)) {
      state.setSector(sv);
      state.setPanelFunction(active.id, 'MON');
      return true;
    }
  }
  if (SECTORS.has(t0) && tokens.length === 1) {
    state.setSector(t0);
    state.setPanelFunction(active.id, 'MON');
    return true;
  }

  // EQS expression e.g. "EQS CHG>3 VOL>10M"
  if (t0 === 'EQS') {
    const expr = tokens.slice(1).join(' ');
    state.setPanelFunction(active.id, 'EQS', expr ? { expr } : null);
    return true;
  }

  // BT args e.g. "BT WF 4", "BT MAINNET 15M 168", "BT ADAPTIVE 4000"
  if (t0 === 'BT') {
    const BT_INTERVALS = new Set(['1m', '3m', '5m', '15m', '30m', '1h', '4h']);
    const extra = {};
    for (let i = 1; i < tokens.length; i++) {
      const rawTok = tokens[i];
      const tk = rawTok.toUpperCase();
      if (tk === 'MAINNET' || tk === 'REAL') {
        extra.source = 'mainnet';
      } else if (tk === 'TESTNET') {
        extra.source = 'testnet';
      } else if (tk === 'SYNTH' || tk === 'SYNTHETIC') {
        extra.source = 'synthetic';
      } else if (INTERVAL_MAP[tk] && BT_INTERVALS.has(INTERVAL_MAP[tk])) {
        extra.interval = INTERVAL_MAP[tk];
      } else if (tk === 'WF' && tokens[i + 1]) {
        extra.walk_forward = Math.max(1, Math.min(8, parseInt(tokens[++i], 10) || 4));
      } else if (/^\d+H$/i.test(tk)) {
        extra.hours = Math.max(6, Math.min(504, parseInt(tk, 10) || 168));
      } else if (/^\d+$/.test(tk)) {
        const val = parseInt(tk, 10);
        if (extra.source && extra.source !== 'synthetic' && val <= 504) extra.hours = Math.max(6, val);
        else extra.ticks = Math.max(400, Math.min(20000, val));
      } else if (['ALL', 'ADAPTIVE', 'MOMENTUM', 'DONCHIAN', 'DONCHIAN_BREAKOUT', 'RANGE_MR', 'MA_CROSS'].includes(tk)) {
        extra.strategy = (tk === 'DONCHIAN') ? 'donchian_breakout' : tk.toLowerCase();
      } else if (rawTok.includes(',')) {
        extra.assets = rawTok.split(',').map((s) => normalizeCoin(s)).filter(Boolean).join(',');
      }
    }
    extra.autoRun = true;
    state.setPanelFunction(active.id, 'BT', extra);
    return true;
  }

  // Shorthand PAPER [ASSETS] -> STRAT panel pre-configured in Paper Mainnet mode
  if (t0 === 'PAPER') {
    const extra = { mode: 'paper' };
    if (tokens[1]) {
      extra.assets = tokens[1].split(',').map((s) => normalizeCoin(s)).filter(Boolean).join(',');
    }
    state.setPanelFunction(active.id, 'STRAT', extra);
    return true;
  }

  // Shorthand BUY / SELL / ORD -> TRADE ticket
  if (t0 === 'BUY' || t0 === 'LONG' || t0 === 'SELL' || t0 === 'SHORT' || t0 === 'ORD') {
    const side = (t0 === 'SELL' || t0 === 'SHORT') ? 'short' : 'long';
    if (tokens[1]) {
      state.setPanelSecurityAndFunction(active.id, normalizeCoin(tokens[1]), 'TRADE', { side });
    } else {
      state.setPanelFunction(active.id, 'TRADE', { side });
    }
    return true;
  }

  // Pure function mnemonic (optionally with GP interval e.g. "GP 1H")
  if (FN_SET.has(t0)) {
    const extra = {};
    if (t0 === 'GP' && tokens[1]) {
      const iv = INTERVAL_MAP[tokens[1].toUpperCase()];
      if (iv) extra.interval = iv;
    }
    state.setPanelFunction(active.id, t0, Object.keys(extra).length ? extra : null);
    return true;
  }

  // Ticker + optional function + optional interval (e.g. "ETH", "SOL GP 1H", "xyz:NVDA BOOK")
  const coin = normalizeCoin(tokens[0]);
  const maybeFn = tokens[1] ? tokens[1].toUpperCase() : null;
  const maybeIv = tokens[2] ? INTERVAL_MAP[tokens[2].toUpperCase()] : null;

  if (maybeFn === 'BUY' || maybeFn === 'LONG' || maybeFn === 'SELL' || maybeFn === 'SHORT' || maybeFn === 'ORD') {
    const side = (maybeFn === 'SELL' || maybeFn === 'SHORT') ? 'short' : 'long';
    state.setPanelSecurityAndFunction(active.id, coin, 'TRADE', { side });
  } else if (maybeFn && FN_SET.has(maybeFn)) {
    const extra = (maybeFn === 'GP' && maybeIv) ? { interval: maybeIv } : null;
    state.setPanelSecurityAndFunction(active.id, coin, maybeFn, extra);
  } else if (maybeFn && INTERVAL_MAP[maybeFn]) {
    state.setPanelSecurityAndFunction(active.id, coin, 'GP', { interval: INTERVAL_MAP[maybeFn] });
  } else {
    state.setPanelSecurity(active.id, coin);
  }
  return true;
}

export function initCommandBar(hooks = {}) {
  const input = document.getElementById('cmd-input');
  const dropdown = document.getElementById('cmd-dropdown');
  const btnGo = document.getElementById('btn-go');
  let selectedIdx = -1;
  let currentOpts = [];

  function hide() {
    dropdown.classList.add('hidden');
    selectedIdx = -1;
  }

  function renderDropdown() {
    currentOpts = buildSuggestions(input.value);
    if (!currentOpts.length) {
      hide();
      return;
    }
    selectedIdx = Math.min(selectedIdx, currentOpts.length - 1);
    dropdown.innerHTML = currentOpts.map((opt, idx) => `
      <div class="cmd-opt ${idx === selectedIdx ? 'selected' : ''}" data-idx="${idx}">
        <span class="cmd-opt-key">${esc(opt.key)}</span>
        <span class="cmd-opt-tag">${esc(opt.tag)}</span>
        <span class="cmd-opt-desc">${esc(opt.desc)}</span>
        ${opt.px ? `<span class="cmd-opt-px">${esc(opt.px)}</span>` : ''}
      </div>
    `).join('');
    dropdown.classList.remove('hidden');
  }

  function run(text) {
    const ok = executeCommand(text, hooks);
    if (ok) {
      input.value = '';
      hide();
      input.blur();
    }
  }

  input.addEventListener('focus', renderDropdown);
  input.addEventListener('input', () => {
    selectedIdx = -1;
    renderDropdown();
  });

  input.addEventListener('keydown', (e) => {
    if (e.key === 'ArrowDown') {
      e.preventDefault();
      if (dropdown.classList.contains('hidden')) renderDropdown();
      selectedIdx = (selectedIdx + 1) % Math.max(1, currentOpts.length);
      renderDropdown();
    } else if (e.key === 'ArrowUp') {
      e.preventDefault();
      if (!currentOpts.length) return;
      selectedIdx = (selectedIdx - 1 + currentOpts.length) % currentOpts.length;
      renderDropdown();
    } else if (e.key === 'Tab') {
      if (currentOpts.length) {
        e.preventDefault();
        const pick = currentOpts[Math.max(0, selectedIdx)];
        input.value = pick.cmd;
        renderDropdown();
      }
    } else if (e.key === 'Enter') {
      e.preventDefault();
      if (selectedIdx >= 0 && currentOpts[selectedIdx]) {
        run(currentOpts[selectedIdx].cmd);
      } else {
        run(input.value);
      }
    } else if (e.key === 'Escape') {
      input.value = '';
      hide();
      input.blur();
    }
  });

  dropdown.addEventListener('mousedown', (e) => {
    const row = e.target.closest('.cmd-opt');
    if (!row) return;
    e.preventDefault();
    const idx = Number(row.dataset.idx);
    if (currentOpts[idx]) run(currentOpts[idx].cmd);
  });

  btnGo.addEventListener('click', () => run(input.value));

  document.addEventListener('click', (e) => {
    if (!e.target.closest('#cmd-bar')) hide();
  });

  return {
    focus() {
      input.focus();
      input.select();
      renderDropdown();
    },
    clear() {
      input.value = '';
      hide();
      input.blur();
    },
  };
}
