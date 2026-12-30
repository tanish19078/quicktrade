// QuickTrade Bloomberg Terminal — Main Orchestrator.

import { executeCommand, initCommandBar } from './commands.js';
import { registerQuickTradePanels } from './panels-qt.js';
import { qtApi } from './qt-api.js';
import { FUNCTION_CATALOG, state } from './state.js';
import { clsSign, esc, fmtPrice, fmtUsd } from './utils.js';

const panelRegistry = new Map();
const mountedPanels = new Map();  // panelId -> { el, body, dispose }

export function registerPanel(fnCode, mounter) {
  panelRegistry.set(fnCode, mounter);
}

function defaultPlaceholderMount(container, panel) {
  container.innerHTML = `
    <div style="padding:14px">
      <div class="amber bold" style="margin-bottom:6px">${esc(panel.fn)} — ${esc(panel.sec)}</div>
      <div class="muted">Market data panel module pending load. Use RISK, STRAT, BT, WAL, PERF, BENCH, CALC, or HELP &lt;GO&gt;.</div>
    </div>
  `;
  return { dispose() {} };
}

function openModal(id) {
  document.getElementById(id)?.classList.remove('hidden');
}
function closeModal(id) {
  document.getElementById(id)?.classList.add('hidden');
}

const panelContext = {
  openKillModal: () => openModal('modal-kill'),
  runCommand: (cmd) => executeCommand(cmd, commandHooks),
};

const commandHooks = {
  onKill: () => openModal('modal-kill'),
  onStop: () => qtApi.stopSession(),
};

function applyThemeAndZoom() {
  document.body.classList.toggle('theme-classic', state.theme === 'classic');
  document.body.classList.toggle('theme-modern', state.theme !== 'classic');
  document.documentElement.style.setProperty('--zoom', String(state.zoom));
  const zv = document.getElementById('zoom-val');
  if (zv) zv.textContent = `${Math.round(state.zoom * 100)}%`;
}

function buildPanelElement(panel) {
  const el = document.createElement('section');
  el.className = 'panel';
  el.dataset.panelId = String(panel.id);

  const fnOpts = FUNCTION_CATALOG.map((c) =>
    `<option value="${esc(c.fn)}" ${c.fn === panel.fn ? 'selected' : ''}>${esc(c.fn)} — ${esc(c.title)}</option>`
  ).join('');

  el.innerHTML = `
    <div class="panel-hdr">
      <button class="panel-link grp-${esc(panel.link)}" data-act="link" title="Cycle link group (A / B / C / -)">${esc(panel.link)}</button>
      <span class="panel-num">${panel.id + 1}</span>
      <span class="panel-title"></span>
      <select class="panel-fn-sel" data-act="fn-sel" title="Switch panel function">${fnOpts}</select>
      <button class="panel-btn" data-act="max" title="Maximize panel">MAX</button>
    </div>
    <div class="panel-body"></div>
  `;

  if (state.layout === 'free') {
    el.style.left = `${panel.rect.x}px`;
    el.style.top = `${panel.rect.y}px`;
    el.style.width = `${panel.rect.w}px`;
    el.style.height = `${panel.rect.h}px`;
  }

  el.addEventListener('mousedown', () => state.setActivePanel(panel.id));

  el.querySelector('[data-act="link"]').addEventListener('click', (e) => {
    e.stopPropagation();
    state.cycleLinkGroup(panel.id);
  });

  el.querySelector('[data-act="fn-sel"]').addEventListener('change', (e) => {
    state.setPanelFunction(panel.id, e.target.value);
  });

  el.querySelector('[data-act="max"]').addEventListener('click', (e) => {
    e.stopPropagation();
    state.toggleMaximize(panel.id);
  });

  // Draggable header when in FREE floating window layout
  const hdr = el.querySelector('.panel-hdr');
  hdr.addEventListener('mousedown', (e) => {
    if (state.layout !== 'free' || e.target.closest('button,select')) return;
    e.preventDefault();
    const startX = e.clientX;
    const startY = e.clientY;
    const origX = panel.rect.x;
    const origY = panel.rect.y;
    const onMove = (ev) => {
      panel.rect.x = Math.max(0, origX + (ev.clientX - startX));
      panel.rect.y = Math.max(0, origY + (ev.clientY - startY));
      el.style.left = `${panel.rect.x}px`;
      el.style.top = `${panel.rect.y}px`;
    };
    const onUp = () => {
      window.removeEventListener('mousemove', onMove);
      window.removeEventListener('mouseup', onUp);
      state.save();
    };
    window.addEventListener('mousemove', onMove);
    window.addEventListener('mouseup', onUp);
  });

  return el;
}

function updatePanelHeader(panel, el) {
  const fnMeta = FUNCTION_CATALOG.find((c) => c.fn === panel.fn);
  const titleEl = el.querySelector('.panel-title');
  if (titleEl) {
    const showSec = !['RISK', 'STRAT', 'BT', 'WAL', 'PERF', 'BENCH', 'MCHK', 'HELP', 'MOST', 'IMAP', 'EQS', 'MON', 'CORR', 'W', 'ALRT'].includes(panel.fn);
    titleEl.textContent = showSec
      ? `${panel.sec} · ${panel.fn} ${fnMeta ? `(${fnMeta.title})` : ''}`
      : `${panel.fn} — ${fnMeta ? fnMeta.title : ''}`;
  }
  const linkBtn = el.querySelector('.panel-link');
  if (linkBtn) {
    linkBtn.textContent = panel.link;
    linkBtn.className = `panel-link grp-${panel.link}`;
  }
  const sel = el.querySelector('.panel-fn-sel');
  if (sel && sel.value !== panel.fn) sel.value = panel.fn;
  el.classList.toggle('active', state.activePanelId === panel.id);
  el.classList.toggle('maximized', state.maximizedPanelId === panel.id);
}

function mountSinglePanel(panelId) {
  const slot = mountedPanels.get(panelId);
  if (!slot) return;
  if (slot.dispose) {
    try { slot.dispose(); } catch (err) { console.error('[panel dispose]', err); }
    slot.dispose = null;
  }
  const panel = state.panels[panelId];
  slot.body.innerHTML = '';
  slot.body.className = 'panel-body';
  updatePanelHeader(panel, slot.el);
  const mounter = panelRegistry.get(panel.fn) || defaultPlaceholderMount;
  const handle = mounter(slot.body, panel, panelContext);
  slot.dispose = handle?.dispose || null;
}

function rebuildWorkspace() {
  for (const slot of mountedPanels.values()) {
    if (slot.dispose) {
      try { slot.dispose(); } catch (_) {}
    }
  }
  mountedPanels.clear();

  const ws = document.getElementById('workspace');
  ws.innerHTML = '';
  ws.className = `workspace layout-${state.layout}`;
  if (state.maximizedPanelId !== null) ws.classList.add('has-maximized');

  const count = state.visibleCount();
  for (let i = 0; i < count; i++) {
    const panel = state.panels[i];
    const el = buildPanelElement(panel);
    ws.appendChild(el);
    mountedPanels.set(i, { el, body: el.querySelector('.panel-body'), dispose: null });
    mountSinglePanel(i);
  }
  syncChromeHighlights();
}

function syncChromeHighlights() {
  const active = state.getActivePanel();
  const badge = document.getElementById('active-panel-badge');
  if (badge) badge.textContent = `P${active.id + 1}`;

  const hint = document.getElementById('cmd-sec-hint');
  if (hint) hint.textContent = `ACTIVE: ${active.sec} · ${active.fn} · LINK ${active.link}`;

  document.querySelectorAll('#layout-bar [data-layout]').forEach((b) => {
    b.classList.toggle('active', b.dataset.layout === state.layout);
  });
  document.querySelectorAll('#sector-bar [data-sector]').forEach((b) => {
    b.classList.toggle('active', b.dataset.sector === state.sector);
  });
  document.querySelectorAll('#fn-bar [data-fn]').forEach((b) => {
    b.classList.toggle('active', b.dataset.fn === active.fn);
  });
  const ws = document.getElementById('workspace');
  if (ws) ws.classList.toggle('has-maximized', state.maximizedPanelId !== null);
  for (const [id, slot] of mountedPanels.entries()) {
    updatePanelHeader(state.panels[id], slot.el);
  }
}

function updateEngineBadges() {
  const s = qtApi.status;
  const cfg = qtApi.config;
  const engEl = document.getElementById('badge-engine');
  const lockEl = document.getElementById('badge-mainnet-lock');
  const stQt = document.getElementById('st-qt');
  const stEq = document.getElementById('st-eq');

  if (cfg && lockEl) {
    if (cfg.mainnet_allowed) {
      lockEl.textContent = 'EXEC: MAINNET UNLOCKED';
      lockEl.className = 'pill pill-err';
    } else {
      lockEl.textContent = 'EXEC: MAINNET LOCKED';
      lockEl.className = 'pill pill-ok';
    }
  }

  if (!qtApi.connected || !s) {
    if (engEl) { engEl.textContent = 'ENGINE: OFFLINE'; engEl.className = 'pill pill-err'; }
    if (stQt) stQt.innerHTML = `<span class="dot dot-err"></span>C++20 LOOPBACK OFFLINE`;
    return;
  }

  const st = s.app_state || 'IDLE';
  if (engEl) {
    const modeTag = s.mode === 'paper'
      ? (s.paper_mainnet === false ? 'PAPER·TESTNET' : 'PAPER·MAINNET')
      : String(s.mode || '').toUpperCase();
    engEl.textContent = `ENGINE: ${st}${s.running ? ` (${modeTag})` : ''}`;
    engEl.className = `pill ${st === 'LIVE' ? 'pill-ok' : st === 'BLIND' ? 'pill-warn' : st === 'HALTED' || st === 'FLATTENING' ? 'pill-err' : 'pill-muted'}`;
  }
  if (stQt) {
    stQt.innerHTML = `<span class="dot dot-ok"></span>C++20 127.0.0.1 · ${esc(st)}`;
  }
  if (stEq) {
    stEq.innerHTML = `EQ <strong>${fmtUsd(s.equity_usd)}</strong> · P&amp;L <span class="${clsSign(s.net_pnl_usd)}">${fmtUsd(s.net_pnl_usd, true)}</span> · HEAT <span class="amber">${fmtUsd(s.open_heat_usd)}</span>`;
  }
}

export function updateFeedBadge(connected, subtitle = '') {
  const el = document.getElementById('badge-feed');
  const stWs = document.getElementById('st-ws');
  if (el) {
    el.textContent = connected ? `HL MAINNET: LIVE${subtitle ? ` (${subtitle})` : ''}` : `HL MAINNET: ${subtitle || 'RECONNECTING'}`;
    el.className = `pill ${connected ? 'pill-ok' : 'pill-warn'}`;
  }
  if (stWs) {
    stWs.innerHTML = `<span class="dot ${connected ? 'dot-ok' : 'dot-warn'}"></span>HL MAINNET PUBLIC WS ${connected ? 'LIVE' : esc(subtitle || 'CONNECTING')}`;
  }
}

export function updateTickerTape(items) {
  const track = document.getElementById('ticker-track');
  if (!track || !items?.length) return;
  const html = items.map((m) => `
    <span class="tape-item" data-coin="${esc(m.coin)}">
      <span class="tape-sym">${esc(m.coin)}</span>
      <span>${fmtPrice(m.midPx)}</span>
      <span class="${clsSign(m.chgPct)}">${m.chgPct >= 0 ? '+' : ''}${Number(m.chgPct || 0).toFixed(2)}%</span>
    </span>
  `).join('');
  // Duplicate once for smooth marquee
  track.innerHTML = html + html;
}

function startClock() {
  const el = document.getElementById('clock-utc');
  const tick = () => {
    if (el) el.textContent = `${new Date().toISOString().slice(11, 19)} UTC`;
  };
  tick();
  setInterval(tick, 1000);
}

async function boot() {
  registerQuickTradePanels(registerPanel);

  // Dynamically load optional Mainnet market plane modules when present (Commit 3)
  try {
    const mod = await import('./panels-market.js');
    if (mod && typeof mod.initMarketPlane === 'function') {
      await mod.initMarketPlane({
        registerPanel,
        updateFeedBadge,
        updateTickerTape,
      });
    }
  } catch (err) {
    // Market plane not yet installed or failed to load; QuickTrade cockpit still works 100%
    if (err && !String(err.message || '').includes('Failed to fetch') && !String(err.message || '').includes('404')) {
      console.warn('[market-plane]', err);
    }
  }

  applyThemeAndZoom();
  rebuildWorkspace();
  startClock();

  const cmdBar = initCommandBar(commandHooks);

  // Row 1 controls
  document.getElementById('btn-cancel')?.addEventListener('click', () => {
    cmdBar.clear();
    if (state.maximizedPanelId !== null) state.toggleMaximize(state.maximizedPanelId);
  });
  document.getElementById('btn-back')?.addEventListener('click', () => state.goBack());

  document.getElementById('sector-bar')?.addEventListener('click', (e) => {
    const btn = e.target.closest('[data-sector]');
    if (!btn) return;
    state.setSector(btn.dataset.sector);
    const active = state.getActivePanel();
    if (active.fn !== 'MON' && active.fn !== 'IMAP' && active.fn !== 'EQS') {
      state.setPanelFunction(active.id, 'MON');
    }
    syncChromeHighlights();
  });

  document.getElementById('fn-bar')?.addEventListener('click', (e) => {
    const btn = e.target.closest('[data-fn]');
    if (!btn) return;
    state.setPanelFunction(state.activePanelId, btn.dataset.fn);
  });

  document.getElementById('layout-bar')?.addEventListener('click', (e) => {
    const btn = e.target.closest('[data-layout]');
    if (btn) state.setLayout(btn.dataset.layout);
  });

  document.getElementById('btn-display')?.addEventListener('click', () => openModal('modal-display'));
  document.getElementById('btn-max-active')?.addEventListener('click', () => state.toggleMaximize(state.activePanelId));
  document.getElementById('btn-kill-global')?.addEventListener('click', () => openModal('modal-kill'));

  document.getElementById('btn-confirm-kill')?.addEventListener('click', async () => {
    await qtApi.killAndFlatten();
    closeModal('modal-kill');
  });

  document.getElementById('btn-reset-ws')?.addEventListener('click', () => {
    state.resetDefaults();
    closeModal('modal-display');
  });

  document.querySelectorAll('[data-close]').forEach((b) => {
    b.addEventListener('click', () => closeModal(b.dataset.close));
  });
  document.querySelectorAll('[data-set-theme]').forEach((b) => {
    b.addEventListener('click', () => state.setTheme(b.dataset.setTheme));
  });
  document.querySelectorAll('[data-set-zoom]').forEach((b) => {
    b.addEventListener('click', () => state.setZoom(b.dataset.setZoom));
  });

  document.getElementById('ticker-tape')?.addEventListener('click', (e) => {
    const item = e.target.closest('.tape-item[data-coin]');
    if (item) state.setPanelSecurity(state.activePanelId, item.dataset.coin);
  });

  // Global keyboard shortcuts
  document.addEventListener('keydown', (e) => {
    const inField = e.target.matches('input,textarea,select');
    if (e.key === '/' && !inField) {
      e.preventDefault();
      cmdBar.focus();
    } else if (e.key === 'Escape') {
      closeModal('modal-display');
      closeModal('modal-kill');
      if (state.maximizedPanelId !== null) state.toggleMaximize(state.maximizedPanelId);
    } else if (e.altKey && e.key >= '1' && e.key <= '6') {
      e.preventDefault();
      state.setActivePanel(Number(e.key) - 1);
    } else if (e.altKey && e.key.toLowerCase() === 'm') {
      e.preventDefault();
      state.toggleMaximize(state.activePanelId);
    }
  });

  // State subscriptions
  state.on('layout', rebuildWorkspace);
  state.on('theme', applyThemeAndZoom);
  state.on('panel', (id) => {
    if (mountedPanels.has(id)) mountSinglePanel(id);
    syncChromeHighlights();
  });
  state.on('active', syncChromeHighlights);
  state.on('maximize', syncChromeHighlights);
  state.on('sector', syncChromeHighlights);

  // QuickTrade loopback engine API polling
  qtApi.on('status', updateEngineBadges);
  qtApi.on('config', updateEngineBadges);
  qtApi.on('conn', updateEngineBadges);
  qtApi.start();
}

boot();
