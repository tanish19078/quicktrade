// QuickTrade Native C++20 Survival Cockpit Panels:
// RISK, STRAT, BT, WAL, PERF, BENCH, CALC, HELP.

import { FUNCTION_CATALOG, state } from './state.js';
import { qtApi } from './qt-api.js';
import { clsSign, esc, fmtPct, fmtPrice, fmtTimeUtc, fmtUsd, num } from './utils.js';

const STRAT_META = {
  adaptive:          'ER-routed regime switcher (trend -> momentum, chop -> range_mr, dead -> flat)',
  momentum:          'Trend-following pullback/continuation with ATR stop & R-multiple bracket',
  donchian_breakout: 'Donchian channel breakout with volatility-normalized stop sizing',
  donchian:          'Donchian channel breakout with volatility-normalized stop sizing',
  range_mr:          'Mean-reversion Bollinger/Z-score range fade with tight stop discipline',
  ma_cross:          'Fast/slow O(1) prefix-sum moving-average crossover baseline',
};

let livePriceResolver = null;
export function setLivePriceResolver(fn) {
  livePriceResolver = fn;
}

function downloadBlob(filename, content, mime) {
  const blob = new Blob([content], { type: mime });
  const url = URL.createObjectURL(blob);
  const a = document.createElement('a');
  a.href = url;
  a.download = filename;
  document.body.appendChild(a);
  a.click();
  a.remove();
  setTimeout(() => URL.revokeObjectURL(url), 1000);
}

function csvCell(v) {
  if (typeof v === 'number') return Number.isFinite(v) ? String(v) : '';
  let s = v === null || v === undefined ? '' : String(v);
  if (/^[\t\r\n]|^\s*[=+\-@]/.test(s)) s = `'${s}`;
  return /[",\r\n]/.test(s) ? `"${s.replace(/"/g, '""')}"` : s;
}

function formatModeLabel(s) {
  if (!s) return 'IDLE';
  if (s.mode === 'paper') return s.paper_mainnet === false ? 'PAPER·TESTNET' : 'PAPER·MAINNET';
  return String(s.mode || 'idle').toUpperCase();
}

function getRefPrice(coin) {
  // During an active offline Sim session, use the Sim session's synthetic mark price
  // so pre-filled order tickets match simulator execution prices instead of live Mainnet.
  const s = qtApi.status;
  if (s?.running && s?.mode === 'sim') {
    if (s.asset_prices && s.asset_prices[coin] > 0) return s.asset_prices[coin];
    if (s.last_price_usd > 0) return s.last_price_usd;
  }
  if (livePriceResolver) {
    const px = livePriceResolver(coin);
    if (px > 0) return px;
  }
  if (s?.asset_prices && s.asset_prices[coin] > 0) return s.asset_prices[coin];
  return s?.last_price_usd || 65000;
}

// ---------------------------------------------------------------------------
// 1. RISK <GO> — Survival Risk Cockpit
// ---------------------------------------------------------------------------
function mountRiskPanel(container, panel, ctx) {
  function render() {
    const s = qtApi.status;
    if (!s) {
      container.innerHTML = `<div class="muted" style="padding:12px">Connecting to QuickTrade C++20 loopback engine (/api/status)...</div>`;
      return;
    }

    const states = ['IDLE', 'STARTING', 'RECONCILING', 'LIVE', 'BLIND', 'FLATTENING', 'HALTED'];
    const curState = s.app_state || 'IDLE';

    const dailyLim = num(s.daily_limit_usd, 200);
    const dailyHr = num(s.daily_headroom_usd, dailyLim);
    const dailyUsed = Math.max(0, dailyLim - dailyHr);
    const dailyPct = dailyLim > 0 ? Math.min(100, (dailyUsed / dailyLim) * 100) : 0;
    const dailyTripPct = num(s.daily_loss_trip_bps, 7000) / 100;

    const overallLim = num(s.overall_limit_usd, 300);
    const overallHr = num(s.overall_headroom_usd, overallLim);
    const overallUsed = Math.max(0, overallLim - overallHr);
    const overallPct = overallLim > 0 ? Math.min(100, (overallUsed / overallLim) * 100) : 0;
    const floatTripPct = num(s.floating_loss_trip_bps, 7000) / 100;

    const heatUsd = num(s.open_heat_usd, 0);
    const heatCap = num(s.open_heat_cap_usd, 0);
    const heatPct = heatCap > 0 ? Math.min(100, (heatUsd / heatCap) * 100) : 0;

    const throttlePct = num(s.drawdown_throttle_bps, 10000) / 100;
    const meterCls = (pct, trip) => (pct >= trip ? 'danger' : pct >= trip * 0.65 ? 'warn' : 'ok');

    const posRows = (s.open_positions || []).map((p) => `
      <tr class="clickable" data-coin="${esc(p.asset)}">
        <td class="amber bold">${esc(p.asset)}</td>
        <td class="${p.side === 'long' ? 'up' : 'dn'} bold">${esc(String(p.side || '').toUpperCase())}</td>
        <td class="num">${esc(p.qty)}</td>
        <td class="num">${fmtPrice(p.entry_usd)}</td>
        <td class="num">${fmtPrice(p.mark_usd)}</td>
        <td class="num">
          ${p.stop_usd > 0 ? fmtPrice(p.stop_usd) : '<span class="muted">—</span>'}
          ${p.breakeven_armed ? ' <span class="pill pill-ok">BE</span>' : ''}
        </td>
        <td class="num ${p.open_heat_usd > 0 ? 'amber' : 'up'}">${fmtUsd(p.open_heat_usd)}</td>
        <td class="num ${clsSign(p.upnl_usd)} bold">${fmtUsd(p.upnl_usd, true)}</td>
        <td class="num"><button class="panel-btn" data-close-pos="${esc(p.asset)}" title="Close single position via OrderManager">CLOSE</button></td>
      </tr>
    `).join('');

    const evRows = (s.recent_events || []).slice(0, 12).map((e) => `
      <div class="ev-row">
        <span class="ev-ts">${fmtTimeUtc(e.ts)}</span>
        <span class="ev-lvl-${esc(e.level)}">${esc(String(e.level || 'info').toUpperCase())}</span>
        <span>${esc(e.msg)}</span>
      </div>
    `).join('');

    container.innerHTML = `
      <div class="sm-stepper">
        ${states.map((st, idx) => `
          ${idx > 0 ? '<span class="sm-arrow">&rarr;</span>' : ''}
          <span class="sm-step ${curState === st ? `active-${esc(st)}` : ''}">${esc(st)}</span>
        `).join('')}
        <span class="bar-spacer"></span>
        ${s.kill_switch_armed ? `<span class="pill pill-err">KILL ARMED: ${esc(s.kill_reason || 'tripped')}</span>` : `<span class="pill pill-ok">KILL CLEAN</span>`}
      </div>

      <div class="kpi-grid">
        <div class="kpi-card">
          <div class="kpi-lbl">EQUITY</div>
          <div class="kpi-val">${fmtUsd(s.equity_usd)}</div>
          <div class="kpi-sub">BAL ${fmtUsd(s.balance_usd)}</div>
        </div>
        <div class="kpi-card">
          <div class="kpi-lbl">NET P&amp;L</div>
          <div class="kpi-val ${clsSign(s.net_pnl_usd)}">${fmtUsd(s.net_pnl_usd, true)}</div>
          <div class="kpi-sub">HWM ${fmtUsd(s.hwm_usd)}</div>
        </div>
        <div class="kpi-card">
          <div class="kpi-lbl">MAX DD / THROTTLE</div>
          <div class="kpi-val ${s.max_dd_usd > 0 ? 'amber' : 'up'}">${fmtUsd(s.max_dd_usd)}</div>
          <div class="kpi-sub">RISK SCALE ${throttlePct.toFixed(0)}%</div>
        </div>
        <div class="kpi-card">
          <div class="kpi-lbl">EXPOSURE / MARGIN</div>
          <div class="kpi-val">${fmtUsd(s.exposure_notional_usd)}</div>
          <div class="kpi-sub">FREE ${fmtUsd(s.free_margin_usd)}</div>
        </div>
        <div class="kpi-card">
          <div class="kpi-lbl">SESSION / STREAK</div>
          <div class="kpi-val">${esc(formatModeLabel(s))} · ${esc(s.strategy)}</div>
          <div class="kpi-sub">
            W/L ${num(s.wins)}/${num(s.losses)} · BE ${num(s.breakeven_moves)}
            ${s.cooldown_remaining_s > 0 ? ` · <span class="dn">CD ${s.cooldown_remaining_s}s</span>` : ` · L-STRK ${num(s.consecutive_losses)}`}
          </div>
        </div>
      </div>

      <div class="meter-list">
        <div class="meter-row">
          <div class="meter-head">
            <span class="amber bold">DAILY LOSS HEADROOM</span>
            <span class="mono">USED ${fmtUsd(dailyUsed)} / ${fmtUsd(dailyLim)} (${dailyPct.toFixed(1)}%) · REM ${fmtUsd(dailyHr)}</span>
          </div>
          <div class="meter-track">
            <div class="meter-fill ${meterCls(dailyPct, dailyTripPct)}" style="width:${dailyPct.toFixed(1)}%"></div>
            <div class="meter-tick" style="left:${dailyTripPct}%"><span class="meter-tick-lbl">${dailyTripPct.toFixed(0)}%</span></div>
          </div>
        </div>

        <div class="meter-row">
          <div class="meter-head">
            <span class="amber bold">OVERALL DRAWDOWN HEADROOM</span>
            <span class="mono">USED ${fmtUsd(overallUsed)} / ${fmtUsd(overallLim)} (${overallPct.toFixed(1)}%) · REM ${fmtUsd(overallHr)}</span>
          </div>
          <div class="meter-track">
            <div class="meter-fill ${meterCls(overallPct, floatTripPct)}" style="width:${overallPct.toFixed(1)}%"></div>
            <div class="meter-tick" style="left:${floatTripPct}%"><span class="meter-tick-lbl">${floatTripPct.toFixed(0)}%</span></div>
          </div>
        </div>

        <div class="meter-row">
          <div class="meter-head">
            <span class="cyan bold">PORTFOLIO OPEN HEAT (MARK-TO-STOP)</span>
            <span class="mono">${fmtUsd(heatUsd)} / ${heatCap > 0 ? fmtUsd(heatCap) : 'UNCAP'} (${heatPct.toFixed(1)}%)</span>
          </div>
          <div class="meter-track">
            <div class="meter-fill ${heatPct > 85 ? 'danger' : heatPct > 55 ? 'warn' : 'ok'}" style="width:${heatPct.toFixed(1)}%"></div>
          </div>
        </div>
      </div>

      <div class="btn-row" style="margin-bottom:6px">
        <button class="kbtn kbtn-kill" data-act="kill">EMERGENCY KILL &amp; FLATTEN</button>
        <button class="kbtn kbtn-red" data-act="stop" ${s.running ? '' : 'disabled'}>STOP SESSION</button>
        <button class="kbtn kbtn-qt" data-act="goto-strat">LAUNCH / CONFIGURE</button>
        <span class="bar-spacer"></span>
        <span class="muted">TICKS ${num(s.ticks).toLocaleString()}${s.total_ticks ? ` / ${num(s.total_ticks).toLocaleString()}` : ''} · ORDERS ${num(s.orders_sent)} · FILLS ${num(s.fills)}</span>
      </div>

      <div class="sec-hdr">
        <span>OPEN POSITIONS &amp; PROTECTIVE STOPS (${(s.open_positions || []).length})</span>
        <span class="muted">CLICK ROW TO SYNC CHART</span>
      </div>
      <table class="dt">
        <thead>
          <tr><th>ASSET</th><th>SIDE</th><th class="num">QTY</th><th class="num">ENTRY</th><th class="num">MARK</th><th class="num">STOP / BE</th><th class="num">HEAT</th><th class="num">uPNL</th><th class="num">ACT</th></tr>
        </thead>
        <tbody>
          ${posRows || `<tr><td colspan="9" class="muted">No open positions</td></tr>`}
        </tbody>
      </table>

      <div class="sec-hdr"><span>ENGINE AUDIT EVENTS</span><span class="muted">UTC</span></div>
      <div class="ev-log">${evRows || `<div class="ev-row muted">No events yet</div>`}</div>
    `;
  }

  const onClick = async (e) => {
    const closeCoin = e.target.closest('[data-close-pos]')?.dataset.closePos;
    if (closeCoin) {
      e.stopPropagation();
      await qtApi.closePosition(closeCoin);
      return;
    }
    const act = e.target.closest('[data-act]')?.dataset.act;
    if (act === 'kill') ctx.openKillModal();
    else if (act === 'stop') await qtApi.stopSession();
    else if (act === 'goto-strat') state.setPanelFunction(panel.id, 'STRAT');
    const row = e.target.closest('tr[data-coin]');
    if (row) state.setPanelSecurity(panel.id, row.dataset.coin);
  };
  container.addEventListener('click', onClick);
  render();
  const off = qtApi.on('status', render);
  return {
    dispose() {
      off();
      container.removeEventListener('click', onClick);
    },
  };
}

// ---------------------------------------------------------------------------
// 2. STRAT <GO> — Session Launcher & Strategy Switcher
// ---------------------------------------------------------------------------
function mountStratPanel(container, panel) {
  const validModes = new Set(['paper', 'sim', 'hyperliquid']);
  const initMode = validModes.has(panel.params?.mode) ? panel.params.mode : 'paper';
  const rawStrat = panel.params?.strategy;
  const initStrat = (rawStrat && rawStrat !== 'all' && Object.hasOwn(STRAT_META, rawStrat))
    ? rawStrat
    : 'adaptive';
  let form = {
    mode: initMode,
    strategy: initStrat,
    assets: panel.params?.assets || 'BTC,ETH,SOL',
    ticks: 4000,
    seed: 7,
    step_delay_ms: 30,
    paper_mainnet: true,
    warmup_candles: true,
    dry_run: true,
    mainnet: false,
  };
  let feedback = '';
  let starting = false;
  let hlCheckResult = null;
  let disposed = false;

  function render() {
    if (disposed) return;
    if (container.querySelector('#st-assets')) syncInputs();
    const cfg = qtApi.config;
    const s = qtApi.status;
    const strategies = cfg?.strategies?.length
      ? cfg.strategies
      : [{ name: 'adaptive' }, { name: 'momentum' }, { name: 'donchian_breakout' }, { name: 'range_mr' }, { name: 'ma_cross' }];
    const mainnetAllowed = Boolean(cfg?.mainnet_allowed);
    const hlCompiled = cfg?.hyperliquid_compiled !== false;
    if (!hlCompiled && form.mode === 'paper') form.mode = 'sim';
    const keyReady = Boolean(cfg?.hyperliquid_key_configured);
    const lim = cfg?.limits || {};
    const rules = cfg?.rules || {};

    const startLabel = starting
      ? 'STARTING...'
      : (form.mode === 'paper'
          ? `START PAPER (${form.paper_mainnet ? 'MAINNET' : 'TESTNET'} FEED)`
          : `START ${form.mode.toUpperCase()} SESSION`);

    container.innerHTML = `
      <div class="sec-hdr">
        <span>EXECUTION MODE &amp; VENUE SAFETY</span>
        <span class="pill ${mainnetAllowed ? 'pill-err' : 'pill-ok'}">${mainnetAllowed ? 'MAINNET EXEC UNLOCKED' : 'MAINNET EXEC LOCKED'}</span>
      </div>
      <div class="btn-row" style="margin-bottom:6px">
        <button class="kbtn ${form.mode === 'paper' ? 'kbtn-amber' : ''}" data-mode="paper" ${hlCompiled ? '' : 'disabled'}>PAPER MAINNET (LIVE FEED, 0 KEYS)</button>
        <button class="kbtn ${form.mode === 'sim' ? 'kbtn-amber' : ''}" data-mode="sim">OFFLINE SIMULATOR</button>
        <button class="kbtn ${form.mode === 'hyperliquid' ? 'kbtn-amber' : ''}" data-mode="hyperliquid" ${hlCompiled ? '' : 'disabled'}>HYPERLIQUID PERPS L1</button>
        <span class="bar-spacer"></span>
        <button class="kbtn kbtn-fn" data-act="hl-check-main">CHECK HL MAINNET /INFO</button>
        <button class="tbtn" data-act="hl-check-test">CHECK TESTNET</button>
      </div>

      ${form.mode === 'paper' ? `
        <div class="kpi-card" style="margin-bottom:6px">
          <div class="btn-row">
            <label class="up bold"><input type="checkbox" id="st-paper-main" ${form.paper_mainnet ? 'checked' : ''} /> MAINNET PUBLIC WS FEED (wss://api.hyperliquid.xyz/ws)</label>
            <label style="margin-left:10px"><input type="checkbox" id="st-warmup" ${form.warmup_candles ? 'checked' : ''} /> WARMUP 1M CANDLES (pre-fill PriceRing)</label>
          </div>
          <div class="kpi-sub" style="margin-top:4px">
            <span class="cyan">Zero private keys · Zero /exchange posts · Full C++20 RiskEngine + 1.2R BE/Trail + ExchangeSimulator on live Hyperliquid prices (matches GP &amp; BOOK 1:1)</span>
          </div>
        </div>
      ` : ''}

      ${form.mode === 'hyperliquid' ? `
        <div class="kpi-card" style="margin-bottom:6px">
          <div class="btn-row">
            <label><input type="checkbox" id="st-dryrun" ${form.dry_run ? 'checked' : ''} /> DRY-RUN (sign EIP-712 locally, no /exchange POST)</label>
            <label style="margin-left:10px" class="${mainnetAllowed ? 'dn bold' : 'muted'}">
              <input type="checkbox" id="st-mainnet" ${form.mainnet && mainnetAllowed ? 'checked' : ''} ${mainnetAllowed ? '' : 'disabled'} />
              MAINNET EXECUTION ${mainnetAllowed ? '(REAL FUNDS!)' : '(restart with --mainnet --i-understand-mainnet)'}
            </label>
          </div>
          <div class="kpi-sub" style="margin-top:4px">
            Private Key Env: ${keyReady ? '<span class="up bold">HYPERLIQUID_PRIVATE_KEY CONFIGURED (stays inside C++ RAM)</span>' : '<span class="dn">HYPERLIQUID_PRIVATE_KEY NOT SET</span>'}
          </div>
        </div>
      ` : ''}

      <div class="sec-hdr"><span>BUILT-IN C++20 STRATEGIES (STATIC REGISTRY)</span><span class="muted">CLICK TO SELECT</span></div>
      <div class="strat-grid">
        ${strategies.map((st) => `
          <div class="strat-card ${form.strategy === st.name ? 'selected' : ''}" data-strat="${esc(st.name)}">
            <div class="strat-name">${esc(st.name.toUpperCase())}</div>
            <div class="strat-desc">${esc(STRAT_META[st.name] || 'Built-in QuickTrade strategy')}</div>
          </div>
        `).join('')}
      </div>

      <div class="sec-hdr"><span>UNIVERSE &amp; SESSION PARAMETERS</span></div>
      <div class="ctrl-bar" style="border:1px solid var(--border);margin-bottom:6px">
        <label class="muted">ASSETS</label>
        <input id="st-assets" class="qt-input" style="width:150px" value="${esc(form.assets)}" />
        <button class="tbtn" data-preset="BTC">BTC</button>
        <button class="tbtn" data-preset="BTC,ETH,SOL">BTC,ETH,SOL</button>
        <button class="tbtn" data-preset="BTC,ETH,SOL,HYPE">4-COIN</button>
        ${form.mode === 'sim' ? `
          <label class="muted">TICKS</label>
          <input id="st-ticks" class="qt-input" type="number" style="width:74px" value="${esc(form.ticks)}" />
          <label class="muted">SEED</label>
          <input id="st-seed" class="qt-input" type="number" style="width:54px" value="${esc(form.seed)}" />
          <label class="muted">DELAY ms</label>
          <input id="st-delay" class="qt-input" type="number" style="width:54px" value="${esc(form.step_delay_ms)}" />
        ` : ''}
      </div>

      <div class="btn-row" style="margin-bottom:6px">
        <button class="kbtn kbtn-green" data-act="start" ${starting || s?.running ? 'disabled' : ''}>${esc(startLabel)}</button>
        <button class="kbtn kbtn-red" data-act="stop" ${s?.running ? '' : 'disabled'}>STOP SESSION</button>
        <span id="st-feedback" class="mono ${feedback.startsWith('ERR') ? 'dn' : 'up'}">${esc(feedback)}</span>
      </div>

      ${hlCheckResult ? `
        <div class="sec-hdr"><span>C++ LIBCURL HYPERLIQUID /INFO RESULT (${esc(hlCheckResult.network || 'ERR')})</span></div>
        <div class="kpi-card" style="margin-bottom:6px">
          ${hlCheckResult.ok ? `
            <div class="up bold">OK · ${esc(hlCheckResult.endpoint)} · ${num(hlCheckResult.universe_assets)} PERPS · ${num(hlCheckResult.live_mids)} LIVE MIDS</div>
            <div class="mono" style="margin-top:4px">
              ${(hlCheckResult.coins || []).map((c) => `${esc(c.coin)} #${c.asset_id} $${fmtPrice(c.mid_usd)} (${c.max_leverage}x)`).join('  |  ')}
            </div>
          ` : `<div class="dn">${esc(hlCheckResult.error || 'failed')}</div>`}
        </div>
      ` : ''}

      <div class="sec-hdr"><span>ACTIVE RUNTIME.YAML SURVIVAL GUARDRAILS</span></div>
      <table class="dt">
        <tbody>
          <tr><td class="muted">Initial / Profit Target</td><td class="num">${fmtUsd(rules.initial_balance_usd)} / ${fmtUsd(rules.profit_target_usd)}</td><td class="muted">Max DD / Daily Loss</td><td class="num">${fmtUsd(rules.max_overall_dd_usd)} / ${fmtUsd(rules.max_daily_loss_usd)}</td></tr>
          <tr><td class="muted">Risk / Trade</td><td class="num">${(num(lim.max_risk_per_trade_bps) / 100).toFixed(2)}% eq</td><td class="muted">Kill Switch Trip</td><td class="num dn">${(num(lim.floating_loss_trip_bps) / 100).toFixed(0)}% headroom</td></tr>
          <tr><td class="muted">Breakeven / Trail</td><td class="num">${(num(lim.breakeven_trigger_r_bps) / 10000).toFixed(2)}R / ${(num(lim.trail_distance_r_bps) / 10000).toFixed(2)}R</td><td class="muted">Open Heat Cap</td><td class="num">${(num(lim.max_portfolio_open_risk_bps) / 100).toFixed(0)}% headroom</td></tr>
          <tr><td class="muted">Leverage Cap (BTC-ETH / Alt)</td><td class="num">${num(lim.max_leverage_btc_eth)}x / ${num(lim.max_leverage_other_crypto)}x</td><td class="muted">Round-Trip Cost / Loss Cooldown</td><td class="num">${num(lim.round_trip_cost_bps)} bps · ${num(lim.loss_streak_trigger)}L/${num(lim.loss_streak_cooldown_s)}s</td></tr>
        </tbody>
      </table>
    `;
  }

  function syncInputs() {
    const a = container.querySelector('#st-assets');
    if (a) form.assets = a.value.trim() || 'BTC';
    const t = container.querySelector('#st-ticks');
    if (t) form.ticks = Math.max(100, parseInt(t.value, 10) || 4000);
    const sd = container.querySelector('#st-seed');
    if (sd) form.seed = Math.max(1, parseInt(sd.value, 10) || 7);
    const dl = container.querySelector('#st-delay');
    if (dl) form.step_delay_ms = Math.max(0, parseInt(dl.value, 10) || 0);
    const pm = container.querySelector('#st-paper-main');
    if (pm) form.paper_mainnet = pm.checked;
    const wu = container.querySelector('#st-warmup');
    if (wu) form.warmup_candles = wu.checked;
    const dr = container.querySelector('#st-dryrun');
    if (dr) form.dry_run = dr.checked;
    const mn = container.querySelector('#st-mainnet');
    if (mn) form.mainnet = mn.checked;
  }

  const onClick = async (e) => {
    const modeBtn = e.target.closest('[data-mode]');
    if (modeBtn) {
      syncInputs();
      form.mode = modeBtn.dataset.mode;
      render();
      return;
    }
    const sc = e.target.closest('[data-strat]');
    if (sc) {
      syncInputs();
      form.strategy = sc.dataset.strat;
      render();
      return;
    }
    const pr = e.target.closest('[data-preset]');
    if (pr) {
      form.assets = pr.dataset.preset;
      render();
      return;
    }
    const act = e.target.closest('[data-act]')?.dataset.act;
    if (!act) return;
    syncInputs();
    if (act === 'start') {
      if (starting) return;
      starting = true;
      feedback = 'Starting...';
      render();
      try {
        const payload = {
          mode: form.mode,
          strategy: form.strategy,
          asset: form.assets,
          ticks: form.ticks,
          seed: form.seed,
          step_delay_ms: form.step_delay_ms,
          ticks_per_step: 25,
          dry_run: form.mode === 'paper' ? true : form.dry_run,
          mainnet: form.mode === 'hyperliquid' ? form.mainnet : false,
          paper_mainnet: form.paper_mainnet,
          warmup_candles: form.warmup_candles,
        };
        const res = await qtApi.startSession(payload);
        if (disposed) return;
        feedback = res.ok ? `Started ${form.mode} (${form.strategy} on ${form.assets})` : `ERR: ${res.error}`;
      } finally {
        starting = false;
        if (!disposed) render();
      }
    } else if (act === 'stop') {
      await qtApi.stopSession();
      feedback = 'Session stopped';
      render();
    } else if (act === 'hl-check-main' || act === 'hl-check-test') {
      const net = act === 'hl-check-main' ? 'mainnet' : 'testnet';
      feedback = `Querying C++ libcurl -> Hyperliquid ${net.toUpperCase()} /info...`;
      render();
      hlCheckResult = await qtApi.runHlCheck(net);
      feedback = hlCheckResult.ok ? `Hyperliquid ${net.toUpperCase()} OK` : `ERR: ${hlCheckResult.error}`;
      render();
    }
  };

  const onChange = (e) => {
    if (e.target.id === 'st-paper-main' || e.target.id === 'st-warmup' ||
        e.target.id === 'st-dryrun' || e.target.id === 'st-mainnet') {
      syncInputs();
      render();
    }
  };

  container.addEventListener('click', onClick);
  container.addEventListener('change', onChange);
  render();
  const off1 = qtApi.on('config', render);
  const off2 = qtApi.on('status', () => {
    const startBtn = container.querySelector('[data-act="start"]');
    const stopBtn = container.querySelector('[data-act="stop"]');
    if (startBtn && stopBtn) {
      startBtn.disabled = starting || Boolean(qtApi.status?.running);
      stopBtn.disabled = !qtApi.status?.running;
    }
  });
  return {
    dispose() {
      disposed = true;
      off1();
      off2();
      container.removeEventListener('click', onClick);
      container.removeEventListener('change', onChange);
    },
  };
}

// ---------------------------------------------------------------------------
// 3. BT <GO> — Parallel Walk-Forward Backtest Lab
// ---------------------------------------------------------------------------
function mountBacktestPanel(container, panel) {
  let req = {
    source: panel.params?.source || 'mainnet',
    interval: panel.params?.interval || '15m',
    hours: panel.params?.hours || 168,
    strategy: panel.params?.strategy || 'all',
    assets: panel.params?.assets || 'BTC,ETH,SOL',
    ticks: panel.params?.ticks || 2000,
    walk_forward: panel.params?.walk_forward || 4,
    funding_ppm: 13,
    seed: 7,
  };
  let running = false;
  let result = null;
  let errMsg = '';
  let disposed = false;

  container.innerHTML = `
    <div id="bt-controls" class="ctrl-bar" style="border:1px solid var(--border);margin-bottom:6px"></div>
    <div id="bt-results"></div>
  `;
  const ctrlEl = container.querySelector('#bt-controls');
  const resEl = container.querySelector('#bt-results');

  function renderControls() {
    if (disposed) return;
    const isLiveSrc = req.source !== 'synthetic';
    ctrlEl.innerHTML = `
      <label class="muted">DATA</label>
      <select id="bt-source" class="qt-select">
        <option value="mainnet" ${req.source === 'mainnet' ? 'selected' : ''}>REAL HL MAINNET</option>
        <option value="synthetic" ${req.source === 'synthetic' ? 'selected' : ''}>OFFLINE SYNTHETIC</option>
        <option value="testnet" ${req.source === 'testnet' ? 'selected' : ''}>HL TESTNET</option>
      </select>
      <label class="muted">STRAT</label>
      <select id="bt-strat" class="qt-select">
        ${['all', 'adaptive', 'momentum', 'donchian_breakout', 'range_mr', 'ma_cross'].map((s) =>
          `<option value="${s}" ${req.strategy === s ? 'selected' : ''}>${s.toUpperCase()}</option>`
        ).join('')}
      </select>
      <label class="muted">ASSETS</label>
      <input id="bt-assets" class="qt-input" style="width:105px" value="${esc(req.assets)}" />
      ${isLiveSrc ? `
        <label class="muted">TF</label>
        <select id="bt-iv" class="qt-select">
          ${['1m', '3m', '5m', '15m', '30m', '1h', '4h'].map((iv) =>
            `<option value="${iv}" ${req.interval === iv ? 'selected' : ''}>${iv}</option>`
          ).join('')}
        </select>
        <label class="muted">HRS</label>
        <input id="bt-hours" class="qt-input" type="number" min="6" max="504" style="width:56px" value="${esc(req.hours)}" />
      ` : `
        <label class="muted">TICKS</label>
        <input id="bt-ticks" class="qt-input" type="number" style="width:68px" value="${esc(req.ticks)}" />
        <label class="muted">SEED</label>
        <input id="bt-seed" class="qt-input" type="number" style="width:48px" value="${esc(req.seed)}" />
      `}
      <label class="muted">WF</label>
      <input id="bt-wf" class="qt-input" type="number" min="1" max="8" style="width:42px" value="${esc(req.walk_forward)}" />
      <label class="muted">FUND</label>
      <input id="bt-fund" class="qt-input" type="number" style="width:48px" value="${esc(req.funding_ppm)}" />
      <button id="bt-run" class="kbtn kbtn-amber" ${running ? 'disabled' : ''}>${running ? 'RUNNING...' : 'RUN PARALLEL BT'}</button>
    `;
    ctrlEl.querySelector('#bt-source')?.addEventListener('change', (e) => {
      syncFields();
      req.source = e.target.value;
      renderControls();
    });
    ctrlEl.querySelector('#bt-run')?.addEventListener('click', runNow);
  }

  function renderResults() {
    if (disposed) return;
    const runBtn = ctrlEl.querySelector('#bt-run');
    if (runBtn) {
      runBtn.disabled = running;
      runBtn.textContent = running ? 'RUNNING...' : 'RUN PARALLEL BT';
    }
    const rows = (result?.results || []).map((r) => {
      const wf = r.walk_forward;
      const wfHtml = wf
        ? `<div class="wf-strip">${(wf.folds || []).map((f) => `
            <span class="wf-fold ${f.halted ? 'halt' : f.net_pnl_usd >= 0 ? 'pos' : 'neg'}" title="Fold ${f.fold}: DD ${fmtUsd(f.max_dd_usd)}, ${f.trades} trades, WR ${f.win_rate_pct.toFixed(0)}%">
              F${f.fold}:${f.halted ? 'HALT' : fmtUsd(f.net_pnl_usd, true)}
            </span>
          `).join('')}</div>`
        : '<span class="muted">1-pass</span>';
      return `
        <tr>
          <td class="amber bold">${esc(r.strategy)}</td>
          <td class="num ${clsSign(r.net_pnl_usd)} bold">${fmtUsd(r.net_pnl_usd, true)}</td>
          <td class="num ${clsSign(r.net_return_pct)}">${fmtPct(r.net_return_pct)}</td>
          <td class="num dn">${fmtUsd(r.max_dd_usd)}</td>
          <td class="num">${num(r.sharpe).toFixed(2)}</td>
          <td class="num">${num(r.profit_factor).toFixed(2)}</td>
          <td class="num">${num(r.win_rate_pct).toFixed(1)}%</td>
          <td class="num">${num(r.trades)}</td>
          <td class="num cyan">${num(r.breakeven_moves)}</td>
          <td class="num ${clsSign(r.funding_usd)}">${fmtUsd(r.funding_usd, true)}</td>
          <td>${wf ? `<span class="${wf.survival_rate_pct >= 100 ? 'up' : 'dn'} bold">${wf.folds_survived}/${wf.folds_requested}</span> ` : ''}${wfHtml}</td>
        </tr>
      `;
    }).join('');

    resEl.innerHTML = `
      ${errMsg ? `<div class="dn" style="margin-bottom:6px">${esc(errMsg)}</div>` : ''}
      ${result ? `
        <div class="sec-hdr">
          <span>${esc(String(result.source || 'synthetic').toUpperCase())} ${result.hours ? `(${esc(result.interval)} · ${num(result.hours)}h) ` : ''}· ${esc((result.assets || []).join(','))} · ${num(result.ticks).toLocaleString()} TICKS · ${num(result.walk_forward)}x WF</span>
          <span class="btn-row">
            <span class="up">${num(result.elapsed_ms).toFixed(1)} ms (4-THREAD C++20)</span>
            <button id="bt-exp-csv" class="tbtn">EXPORT CSV</button>
            <button id="bt-exp-json" class="tbtn">EXPORT JSON</button>
          </span>
        </div>
        <table class="dt">
          <thead>
            <tr>
              <th>STRATEGY</th><th class="num">NET P&amp;L</th><th class="num">RET</th><th class="num">MAX DD</th>
              <th class="num">SHARPE</th><th class="num">PF</th><th class="num">WIN%</th><th class="num">TRADES</th>
              <th class="num">BE</th><th class="num">FUNDING</th><th>WALK-FORWARD OOS FOLDS</th>
            </tr>
          </thead>
          <tbody>${rows}</tbody>
        </table>
      ` : `<div class="muted" style="padding:12px">Click <strong>RUN PARALLEL BT</strong> (or type <code>BT MAINNET 15M 168 &lt;GO&gt;</code>) to run K-fold walk-forward validation on real Hyperliquid Mainnet candles or offline synthetic regimes.</div>`}
    `;

    resEl.querySelector('#bt-exp-json')?.addEventListener('click', () => {
      if (!result) return;
      const stamp = new Date().toISOString().replace(/[:.]/g, '-').slice(0, 19);
      downloadBlob(`quicktrade-bt-${result.source || 'run'}-${stamp}.json`, JSON.stringify(result, null, 2), 'application/json');
    });
    resEl.querySelector('#bt-exp-csv')?.addEventListener('click', () => {
      if (!result?.results?.length) return;
      const hdr = ['strategy', 'source', 'interval', 'assets', 'ticks', 'net_pnl_usd', 'net_return_pct', 'max_dd_usd', 'sharpe', 'profit_factor', 'win_rate_pct', 'trades', 'wins', 'losses', 'breakeven_moves', 'funding_usd', 'wf_survived', 'wf_folds', 'halted'];
      const lines = [hdr.join(',')];
      const assetsStr = (result.assets || []).join('|');
      for (const r of result.results) {
        lines.push([
          r.strategy, result.source || '', result.interval || '', assetsStr, num(r.ticks),
          num(r.net_pnl_usd), num(r.net_return_pct), num(r.max_dd_usd), num(r.sharpe),
          num(r.profit_factor), num(r.win_rate_pct), num(r.trades), num(r.wins), num(r.losses),
          num(r.breakeven_moves), num(r.funding_usd),
          r.walk_forward ? num(r.walk_forward.folds_survived) : '',
          r.walk_forward ? num(r.walk_forward.folds_requested) : '',
          Boolean(r.halted),
        ].map(csvCell).join(','));
      }
      const stamp = new Date().toISOString().replace(/[:.]/g, '-').slice(0, 19);
      downloadBlob(`quicktrade-bt-${result.source || 'run'}-${stamp}.csv`, `${lines.join('\r\n')}\r\n`, 'text/csv;charset=utf-8');
    });
  }

  function syncFields() {
    const g = (id) => ctrlEl.querySelector(id);
    if (g('#bt-source')) req.source = g('#bt-source').value;
    if (g('#bt-strat')) req.strategy = g('#bt-strat').value;
    if (g('#bt-assets')) req.assets = g('#bt-assets').value.trim() || 'BTC';
    if (g('#bt-iv')) req.interval = g('#bt-iv').value;
    if (g('#bt-hours')) req.hours = Math.max(6, Math.min(504, parseInt(g('#bt-hours').value, 10) || 168));
    if (g('#bt-ticks')) req.ticks = Math.max(400, Math.min(20000, parseInt(g('#bt-ticks').value, 10) || 2000));
    if (g('#bt-wf')) req.walk_forward = Math.max(1, Math.min(8, parseInt(g('#bt-wf').value, 10) || 4));
    if (g('#bt-fund')) req.funding_ppm = parseInt(g('#bt-fund').value, 10) || 0;
    if (g('#bt-seed')) req.seed = parseInt(g('#bt-seed').value, 10) || 7;
  }

  async function runNow() {
    if (running) return;
    syncFields();
    running = true;
    errMsg = '';
    renderResults();
    try {
      const res = await qtApi.runBacktest(req);
      if (disposed) return;
      if (res.ok) result = res;
      else errMsg = res.error || 'Backtest failed';
    } catch (err) {
      if (!disposed) errMsg = err?.message || 'Backtest failed';
    } finally {
      if (!disposed) {
        running = false;
        renderResults();
      }
    }
  }

  renderControls();
  renderResults();
  if (panel.params?.autoRun) {
    panel.params.autoRun = false;
    state.save();
    runNow();
  }
  return { dispose() { disposed = true; } };
}

// ---------------------------------------------------------------------------
// 4. WAL <GO> — SQLite WAL Crash-Recovery & Audit Inspector
// ---------------------------------------------------------------------------
function mountWalPanel(container) {
  let data = null;
  let filter = '';
  let loading = false;
  let disposed = false;

  container.innerHTML = `
    <div class="ctrl-bar" style="border:1px solid var(--border);margin-bottom:6px">
      <button id="wal-refresh" class="kbtn kbtn-amber">REFRESH WAL</button>
      <input id="wal-filter" class="qt-input" placeholder="Filter events (kind / payload)..." style="width:200px" />
      <button id="wal-exp-csv" class="tbtn" disabled>EXPORT CSV</button>
      <button id="wal-exp-json" class="tbtn" disabled>EXPORT JSON</button>
      <span class="bar-spacer"></span>
      <span id="wal-db-meta" class="muted"></span>
    </div>
    <div id="wal-body"></div>
  `;

  const btnRefresh = container.querySelector('#wal-refresh');
  const btnCsv = container.querySelector('#wal-exp-csv');
  const btnJson = container.querySelector('#wal-exp-json');
  const filterIn = container.querySelector('#wal-filter');
  const metaEl = container.querySelector('#wal-db-meta');
  const bodyEl = container.querySelector('#wal-body');

  async function refresh() {
    loading = true;
    renderBody();
    const res = await qtApi.fetchJournal(80);
    if (disposed) return;
    data = res;
    loading = false;
    renderBody();
  }

  function renderBody() {
    if (disposed) return;
    if (btnRefresh) {
      btnRefresh.disabled = loading;
      btnRefresh.textContent = loading ? 'LOADING...' : 'REFRESH WAL';
    }
    const canExport = Boolean(data?.ok);
    if (btnCsv) btnCsv.disabled = !canExport;
    if (btnJson) btnJson.disabled = !canExport;
    if (metaEl) {
      metaEl.innerHTML = `DB: ${esc(data?.path || 'logs/journal.db')} ${data ? (data.exists ? '<span class="up">[FOUND]</span>' : '<span class="amber">[NO FILE YET]</span>') : ''}`;
    }

    const rec = data?.recovery || {};
    const stops = data?.trailing_stops || [];
    const evs = (data?.events || []).filter((e) =>
      !filter || `${e.kind} ${e.payload}`.toLowerCase().includes(filter.toLowerCase())
    );

    bodyEl.innerHTML = data?.ok === false
      ? `<div class="dn">${esc(data.error)}</div>`
      : `
        <div class="kpi-grid">
          <div class="kpi-card"><div class="kpi-lbl">PERSISTED HWM</div><div class="kpi-val">${fmtUsd(rec.max_hwm_usd)}</div><div class="kpi-sub">DAILY RESET: ${rec.daily_reset_today ? '<span class="up">TODAY</span>' : 'NONE'}</div></div>
          <div class="kpi-card"><div class="kpi-lbl">REALIZED P&amp;L</div><div class="kpi-val ${clsSign(rec.realized_pnl_usd)}">${fmtUsd(rec.realized_pnl_usd, true)}</div><div class="kpi-sub">FEES ${fmtUsd(rec.fees_usd)}</div></div>
          <div class="kpi-card"><div class="kpi-lbl">TRADES / W-L</div><div class="kpi-val">${num(rec.total_trades)} (${num(rec.wins)}W/${num(rec.losses)}L)</div><div class="kpi-sub">LOSS STREAK ${num(rec.consecutive_losses)}</div></div>
          <div class="kpi-card"><div class="kpi-lbl">SAFETY COUNTERS</div><div class="kpi-val ${num(rec.unresolved_intents) > 0 || num(rec.kill_switch_trips) > 0 ? 'dn' : 'up'}">${num(rec.unresolved_intents)} UNRES</div><div class="kpi-sub">KILLS ${num(rec.kill_switch_trips)} · DIV ${num(rec.reconcile_divergences)}</div></div>
        </div>

        <div class="sec-hdr"><span>PERSISTED TRAILING-STOP WATERMARKS (${stops.length})</span></div>
        <table class="dt">
          <thead><tr><th>ASSET</th><th>SIDE</th><th class="num">QTY</th><th class="num">ENTRY</th><th class="num">STOP</th><th class="num">BEST MARK</th><th>BE</th><th class="num">SL OID</th></tr></thead>
          <tbody>
            ${stops.length ? stops.map((st) => `
              <tr>
                <td class="amber bold">${esc(st.asset)}</td>
                <td class="${st.side === 'long' ? 'up' : 'dn'}">${esc(String(st.side).toUpperCase())}</td>
                <td class="num">${esc(st.qty)}</td>
                <td class="num">${fmtPrice(st.entry_usd)}</td>
                <td class="num">${fmtPrice(st.stop_usd)}</td>
                <td class="num">${fmtPrice(st.best_mark_usd)}</td>
                <td>${st.breakeven_armed ? '<span class="up bold">YES</span>' : 'NO'}</td>
                <td class="num muted">${esc(st.sl_oid)}</td>
              </tr>
            `).join('') : `<tr><td colspan="8" class="muted">No persisted trailing stops</td></tr>`}
          </tbody>
        </table>

        <div class="sec-hdr"><span>RECENT WAL EVENTS (${evs.length})</span></div>
        <table class="dt">
          <thead><tr><th class="num">ID</th><th>UTC</th><th>KIND</th><th>PAYLOAD</th></tr></thead>
          <tbody>
            ${evs.length ? evs.map((e) => `
              <tr>
                <td class="num muted">${num(e.id)}</td>
                <td class="muted">${fmtTimeUtc(e.ts_s)}</td>
                <td class="cyan bold">${esc(e.kind)}</td>
                <td class="mono" style="max-width:420px;overflow:hidden;text-overflow:ellipsis">${esc(e.payload)}</td>
              </tr>
            `).join('') : `<tr><td colspan="4" class="muted">No WAL journal events recorded on disk yet (live Hyperliquid sessions write to logs/journal.db)</td></tr>`}
          </tbody>
        </table>
      `;
  }

  btnRefresh.addEventListener('click', refresh);
  btnJson?.addEventListener('click', () => {
    if (!data?.ok) return;
    const stamp = new Date().toISOString().replace(/[:.]/g, '-').slice(0, 19);
    downloadBlob(`quicktrade-wal-${stamp}.json`, JSON.stringify(data, null, 2), 'application/json');
  });
  btnCsv?.addEventListener('click', () => {
    if (!data?.ok) return;
    const evs = (data.events || []).filter((e) =>
      !filter || `${e.kind} ${e.payload}`.toLowerCase().includes(filter.toLowerCase())
    );
    const lines = ['id,ts_utc,kind,payload'];
    for (const e of evs) {
      const d = new Date(Number(e.ts_s) * 1000);
      const iso = e.ts_s && Number.isFinite(d.getTime()) ? d.toISOString() : '';
      lines.push([num(e.id), iso, e.kind || '', e.payload || ''].map(csvCell).join(','));
    }
    const stamp = new Date().toISOString().replace(/[:.]/g, '-').slice(0, 19);
    downloadBlob(`quicktrade-wal-events-${stamp}.csv`, `${lines.join('\r\n')}\r\n`, 'text/csv;charset=utf-8');
  });
  filterIn.addEventListener('input', (e) => {
    filter = e.target.value;
    renderBody();
  });

  refresh();
  return { dispose() { disposed = true; } };
}

// ---------------------------------------------------------------------------
// 5. PERF <GO> — High-DPI Live Equity & Drawdown Curve
// ---------------------------------------------------------------------------
function mountPerfPanel(container) {
  container.classList.add('flush');
  container.innerHTML = `
    <div class="ctrl-bar" id="perf-hdr"></div>
    <div class="canvas-wrap"><canvas id="perf-canvas"></canvas></div>
  `;
  const hdr = container.querySelector('#perf-hdr');
  const canvas = container.querySelector('#perf-canvas');
  const ctx = canvas.getContext('2d');

  function draw() {
    const s = qtApi.status;
    const hist = s?.equity_history || [];
    const wr = (s && s.closes > 0) ? ((s.wins / s.closes) * 100).toFixed(1) : '0.0';
    hdr.innerHTML = s
      ? `
        <span class="amber bold">EQUITY CURVE</span>
        <span>EQ <strong>${fmtUsd(s.equity_usd)}</strong></span>
        <span class="${clsSign(s.net_pnl_usd)} bold">${fmtUsd(s.net_pnl_usd, true)}</span>
        <span class="muted">HWM ${fmtUsd(s.hwm_usd)}</span>
        <span class="dn">MAX DD ${fmtUsd(s.max_dd_usd)}</span>
        <span class="bar-spacer"></span>
        <span class="muted">CLOSES ${num(s.closes)} · WIN ${wr}% · BE ${num(s.breakeven_moves)}</span>
      `
      : `<span class="muted">Waiting for QuickTrade session telemetry...</span>`;

    const rect = canvas.parentElement.getBoundingClientRect();
    const dpr = Math.min(window.devicePixelRatio || 1, 2);
    const W = Math.max(200, Math.floor(rect.width));
    const H = Math.max(140, Math.floor(rect.height));
    if (canvas.width !== W * dpr || canvas.height !== H * dpr) {
      canvas.width = W * dpr;
      canvas.height = H * dpr;
    }
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);

    ctx.fillStyle = '#030407';
    ctx.fillRect(0, 0, W, H);

    if (hist.length < 2) {
      ctx.fillStyle = '#788296';
      ctx.font = '12px monospace';
      ctx.fillText('Start a Sim or Hyperliquid session (STRAT <GO>) to stream live equity & drawdown', 14, 28);
      return;
    }

    const padL = 62, padR = 14, padT = 16, padB = 22;
    const eqH = Math.floor((H - padT - padB) * 0.72);
    const ddTop = padT + eqH + 8;
    const ddH = Math.max(24, H - ddTop - padB);
    const plotW = W - padL - padR;

    const eqs = hist.map((p) => p.eq);
    let runHwm = eqs[0];
    const dds = eqs.map((v) => {
      if (v > runHwm) runHwm = v;
      return Math.max(0, runHwm - v);
    });
    const initRef = num(s.initial_equity_usd, 0) > 0 ? num(s.initial_equity_usd) : eqs[0];
    const minEq = Math.min(...eqs, initRef) * 0.999;
    const maxEq = Math.max(...eqs, runHwm) * 1.001;
    const spanEq = Math.max(1e-6, maxEq - minEq);
    const maxDd = Math.max(1, ...dds, num(s.overall_limit_usd, 1) * 0.1);

    // Grid lines
    ctx.strokeStyle = '#141925';
    ctx.lineWidth = 1;
    ctx.fillStyle = '#788296';
    ctx.font = '10px monospace';
    for (let i = 0; i <= 4; i++) {
      const y = padT + (eqH * i) / 4;
      const val = maxEq - (spanEq * i) / 4;
      ctx.beginPath();
      ctx.moveTo(padL, y);
      ctx.lineTo(W - padR, y);
      ctx.stroke();
      ctx.fillText(`$${val.toFixed(0)}`, 4, y + 3);
    }

    const xOf = (i) => padL + (plotW * i) / (hist.length - 1);
    const yEq = (v) => padT + ((maxEq - v) / spanEq) * eqH;

    // Baseline dashed initial equity
    const initEq = num(s.initial_equity_usd, eqs[0]);
    if (initEq >= minEq && initEq <= maxEq) {
      ctx.save();
      ctx.setLineDash([4, 4]);
      ctx.strokeStyle = '#394359';
      ctx.beginPath();
      ctx.moveTo(padL, yEq(initEq));
      ctx.lineTo(W - padR, yEq(initEq));
      ctx.stroke();
      ctx.restore();
    }

    // Equity area + line
    const up = eqs[eqs.length - 1] >= initEq;
    ctx.beginPath();
    eqs.forEach((v, i) => {
      const x = xOf(i), y = yEq(v);
      if (i === 0) ctx.moveTo(x, y);
      else ctx.lineTo(x, y);
    });
    ctx.strokeStyle = up ? '#4af6c3' : '#ff433d';
    ctx.lineWidth = 1.8;
    ctx.stroke();

    ctx.lineTo(xOf(eqs.length - 1), padT + eqH);
    ctx.lineTo(padL, padT + eqH);
    ctx.closePath();
    ctx.fillStyle = up ? 'rgba(74, 246, 195, 0.10)' : 'rgba(255, 67, 61, 0.10)';
    ctx.fill();

    // Underwater drawdown bars
    ctx.strokeStyle = '#1a2030';
    ctx.beginPath();
    ctx.moveTo(padL, ddTop);
    ctx.lineTo(W - padR, ddTop);
    ctx.stroke();
    ctx.fillStyle = '#ff433d';
    ctx.fillText(`DD -$${maxDd.toFixed(0)}`, 4, ddTop + ddH - 2);

    ctx.fillStyle = 'rgba(255, 67, 61, 0.55)';
    const bw = Math.max(1.5, plotW / hist.length);
    dds.forEach((d, i) => {
      if (d <= 0) return;
      const h = (d / maxDd) * ddH;
      ctx.fillRect(xOf(i) - bw / 2, ddTop, bw, h);
    });
  }

  const ro = new ResizeObserver(draw);
  ro.observe(canvas.parentElement);
  const off = qtApi.on('status', draw);
  draw();
  return {
    dispose() {
      off();
      ro.disconnect();
      container.classList.remove('flush');
    },
  };
}

// ---------------------------------------------------------------------------
// 6. BENCH <GO> — C++20 Hot-Path Throughput Benchmark
// ---------------------------------------------------------------------------
function mountBenchPanel(container) {
  let running = false;
  let data = null;
  let disposed = false;

  function render() {
    if (disposed) return;
    const rows = data?.results || [];
    const maxTps = Math.max(0.1, ...rows.map((r) => num(r.m_ticks_per_sec)));
    container.innerHTML = `
      <div class="ctrl-bar" style="border:1px solid var(--border);margin-bottom:6px">
        <button id="bench-run" class="kbtn kbtn-amber" ${running ? 'disabled' : ''}>${running ? 'BENCHMARKING 50K TICKS/STRAT...' : 'RUN C++20 BENCHMARK'}</button>
        <span class="muted">Full end-to-end RiskEngine + SHA-NI HMAC + SQLite + ExchangeSimulator pipeline</span>
      </div>
      ${rows.length ? `
        <table class="dt">
          <thead><tr><th>STRATEGY</th><th class="num">TICKS</th><th class="num">TIME (ms)</th><th class="num">M TICKS/S</th><th class="num">NS/TICK</th><th class="num">TRADES</th><th class="num">NET P&amp;L</th><th>THROUGHPUT</th></tr></thead>
          <tbody>
            ${rows.map((r) => {
              const pct = Math.min(100, (num(r.m_ticks_per_sec) / maxTps) * 100);
              return `
                <tr>
                  <td class="amber bold">${esc(r.strategy)}</td>
                  <td class="num">${num(r.ticks).toLocaleString()}</td>
                  <td class="num">${num(r.ms).toFixed(2)}</td>
                  <td class="num up bold">${num(r.m_ticks_per_sec).toFixed(2)}M</td>
                  <td class="num cyan">${num(r.ns_per_tick).toFixed(0)} ns</td>
                  <td class="num">${num(r.trades)}</td>
                  <td class="num ${clsSign(r.net_pnl_usd)}">${fmtUsd(r.net_pnl_usd, true)}</td>
                  <td style="width:120px"><div class="meter-track"><div class="meter-fill ok" style="width:${pct.toFixed(0)}%"></div></div></td>
                </tr>
              `;
            }).join('')}
          </tbody>
        </table>
      ` : `<div class="muted" style="padding:12px">Click <strong>RUN C++20 BENCHMARK</strong> to measure real-time native engine latency and throughput on this machine.</div>`}
    `;
    container.querySelector('#bench-run')?.addEventListener('click', async () => {
      running = true;
      render();
      const res = await qtApi.runBenchmark();
      if (disposed) return;
      data = res;
      running = false;
      render();
    });
  }

  render();
  return { dispose() { disposed = true; } };
}

// ---------------------------------------------------------------------------
// 7. CALC <GO> — Fixed-Point Position Sizing, LeverageCap & 1.2R BE Calculator
// ---------------------------------------------------------------------------
function mountCalcPanel(container, panel) {
  const refPx = getRefPrice(panel.sec);
  let form = {
    coin: panel.sec,
    side: 'long',
    entry: refPx,
    stop: Number((refPx * 0.985).toFixed(refPx > 100 ? 2 : 5)),
    equity: num(qtApi.status?.equity_usd, num(qtApi.config?.rules?.initial_balance_usd, 5000)),
    dailyHr: num(qtApi.status?.daily_headroom_usd, num(qtApi.config?.rules?.max_daily_loss_usd, 200)),
    overallHr: num(qtApi.status?.overall_headroom_usd, num(qtApi.config?.rules?.max_overall_dd_usd, 300)),
  };

  function compute() {
    const lim = qtApi.config?.limits || {};
    const rules = qtApi.config?.rules || {};
    const maxRiskBps = num(lim.max_risk_per_trade_bps, 200);
    const dailyUseBps = num(lim.max_daily_headroom_use_bps, 2500);
    const overallUseBps = num(lim.max_overall_headroom_use_bps, 1000);
    const rtBps = num(lim.round_trip_cost_bps, 26);
    const beRBps = num(lim.breakeven_trigger_r_bps, 12000);
    const trailRBps = num(lim.trail_distance_r_bps, 12000);
    const maxDd = num(rules.max_overall_dd_usd, 300);
    const thStart = num(lim.drawdown_throttle_start_bps, 3000);
    const thMin = num(lim.drawdown_min_scale_bps, 2500);

    const equity = Math.max(0, num(form.equity));
    const dailyHr = Math.max(0, num(form.dailyHr));
    const overallHr = Math.max(0, num(form.overallHr));
    const baseRisk = Math.max(0, Math.min(
      (equity * maxRiskBps) / 10000,
      (dailyHr * dailyUseBps) / 10000,
      (overallHr * overallUseBps) / 10000,
    ));

    // Exact SizingPolicy::drawdown_throttle_scale_bps mirror
    let scaleBps = 10000;
    if (thStart > 0 && thMin < 10000 && maxDd > 0) {
      const ddUsed = Math.max(0, Math.min(maxDd, maxDd - overallHr));
      const usedBps = (ddUsed * 10000) / maxDd;
      if (usedBps > thStart) {
        const span = Math.max(1, 10000 - thStart);
        const prog = Math.min(span, usedBps - thStart);
        scaleBps = Math.max(thMin, 10000 - ((10000 - thMin) * prog) / span);
      }
    }
    const throttledRisk = (baseRisk * scaleBps) / 10000;

    const validSide = form.entry > 0 && form.stop > 0 &&
      ((form.side === 'long') ? (form.stop < form.entry) : (form.stop > form.entry));
    const gap = Math.abs(form.entry - form.stop);
    const costPerUnit = (form.entry * rtBps) / 10000;
    const effGap = gap + costPerUnit;
    const rawQty = (validSide && effGap > 0) ? (throttledRisk / effGap) : 0;

    const isMajor = form.coin === 'BTC' || form.coin === 'ETH';
    const maxLev = isMajor ? num(lim.max_leverage_btc_eth, 3) : num(lim.max_leverage_other_crypto, 2);
    const maxNotional = equity * maxLev;
    const levQty = form.entry > 0 ? (maxNotional / form.entry) : 0;
    const approvedQty = Math.max(0, Math.min(rawQty, levQty));
    const notional = approvedQty * form.entry;
    const effLev = equity > 0 ? notional / equity : 0;

    const dir = form.side === 'long' ? 1 : -1;
    const beTriggerPx = validSide ? form.entry + dir * gap * (beRBps / 10000) : 0;
    const beStopPx = validSide ? form.entry + dir * costPerUnit : 0;
    const trailDistPx = validSide ? gap * (trailRBps / 10000) : 0;

    return {
      validSide, baseRisk, scaleBps, throttledRisk, gap, costPerUnit,
      approvedQty, notional, maxLev, maxNotional, effLev, beTriggerPx, beStopPx, trailDistPx,
      cappedByLev: rawQty > levQty && validSide,
    };
  }

  function render() {
    const c = compute();
    container.innerHTML = `
      <div class="sec-hdr">
        <span>QUICKTRADE FIXED-POINT SIZING &amp; BREAKEVEN CALCULATOR (${esc(form.coin)})</span>
        <button id="calc-sync" class="tbtn">SYNC LIVE PRICE &amp; EQUITY</button>
      </div>
      <div class="ctrl-bar" style="border:1px solid var(--border);margin-bottom:6px">
        <label class="muted">SIDE</label>
        <select id="calc-side" class="qt-select">
          <option value="long" ${form.side === 'long' ? 'selected' : ''}>LONG</option>
          <option value="short" ${form.side === 'short' ? 'selected' : ''}>SHORT</option>
        </select>
        <label class="muted">ENTRY</label>
        <input id="calc-entry" class="qt-input" type="number" step="any" style="width:92px" value="${esc(form.entry)}" />
        <label class="muted">STOP</label>
        <input id="calc-stop" class="qt-input" type="number" step="any" style="width:92px" value="${esc(form.stop)}" />
        <label class="muted">EQUITY $</label>
        <input id="calc-eq" class="qt-input" type="number" step="any" style="width:76px" value="${esc(form.equity)}" />
        <label class="muted">DAILY HR</label>
        <input id="calc-dhr" class="qt-input" type="number" step="any" style="width:66px" value="${esc(form.dailyHr)}" />
        <label class="muted">DD HR</label>
        <input id="calc-ohr" class="qt-input" type="number" step="any" style="width:66px" value="${esc(form.overallHr)}" />
      </div>

      ${!c.validSide ? `<div class="pill pill-err" style="margin-bottom:6px">INVALID STOP GEOMETRY: ${form.side === 'long' ? 'LONG requires STOP < ENTRY' : 'SHORT requires STOP > ENTRY'} (RiskReasonV1::InvalidStopGeometry)</div>` : ''}

      <div class="kpi-grid">
        <div class="kpi-card">
          <div class="kpi-lbl">APPROVED QTY</div>
          <div class="kpi-val amber">${c.approvedQty > 0 ? c.approvedQty.toFixed(6) : '0'} ${esc(form.coin)}</div>
          <div class="kpi-sub">${c.cappedByLev ? '<span class="yellow">CLAMPED BY LEVERAGE CAP</span>' : 'RISK-BUDGET SIZED'}</div>
        </div>
        <div class="kpi-card">
          <div class="kpi-lbl">NOTIONAL / LEVERAGE</div>
          <div class="kpi-val">${fmtUsd(c.notional)}</div>
          <div class="kpi-sub">${c.effLev.toFixed(2)}x / CAP ${c.maxLev}x (${fmtUsd(c.maxNotional)})</div>
        </div>
        <div class="kpi-card">
          <div class="kpi-lbl">THROTTLED RISK BUDGET</div>
          <div class="kpi-val up">${fmtUsd(c.throttledRisk)}</div>
          <div class="kpi-sub">BASE ${fmtUsd(c.baseRisk)} · SCALE ${(c.scaleBps / 100).toFixed(0)}%</div>
        </div>
        <div class="kpi-card">
          <div class="kpi-lbl">1.2R BREAKEVEN TRIGGER</div>
          <div class="kpi-val cyan">${fmtPrice(c.beTriggerPx)}</div>
          <div class="kpi-sub">FEE-COVERED BE STOP: ${fmtPrice(c.beStopPx)}</div>
        </div>
      </div>

      <table class="dt">
        <tbody>
          <tr><td class="muted">Stop Distance (1R)</td><td class="num">${fmtPrice(c.gap)} (${form.entry > 0 ? ((c.gap / form.entry) * 100).toFixed(2) : '0.00'}%)</td><td class="muted">Est. Round-Trip Drag / Unit</td><td class="num">${fmtPrice(c.costPerUnit)}</td></tr>
          <tr><td class="muted">Monotonic Trail Distance</td><td class="num">${fmtPrice(c.trailDistPx)} behind peak</td><td class="muted">Worst-Case Stop + Drag Loss</td><td class="num dn">${fmtUsd(c.approvedQty * (c.gap + c.costPerUnit))}</td></tr>
        </tbody>
      </table>
    `;

    const bind = (id, key, parse = (v) => Number(v) || 0) => {
      const el = container.querySelector(id);
      if (!el) return;
      el.addEventListener('change', () => {
        form[key] = parse(el.value);
        render();
      });
    };
    bind('#calc-side', 'side', (v) => v);
    bind('#calc-entry', 'entry');
    bind('#calc-stop', 'stop');
    bind('#calc-eq', 'equity');
    bind('#calc-dhr', 'dailyHr');
    bind('#calc-ohr', 'overallHr');
    container.querySelector('#calc-sync')?.addEventListener('click', () => {
      const px = getRefPrice(panel.sec);
      form.coin = panel.sec;
      form.entry = px;
      form.stop = Number((px * (form.side === 'long' ? 0.985 : 1.015)).toFixed(px > 100 ? 2 : 5));
      if (qtApi.status) {
        form.equity = num(qtApi.status.equity_usd, form.equity);
        form.dailyHr = num(qtApi.status.daily_headroom_usd, form.dailyHr);
        form.overallHr = num(qtApi.status.overall_headroom_usd, form.overallHr);
      }
      render();
    });
  }

  render();
  return { dispose() {} };
}

// ---------------------------------------------------------------------------
// 8. HELP <GO> — Command & Shortcut Directory
// ---------------------------------------------------------------------------
function mountHelpPanel(container, panel, ctx) {
  container.innerHTML = `
    <div class="sec-hdr"><span>QUICKTRADE TERMINAL ARCHITECTURE</span><span class="up">HYBRID MAINNET + LOOPBACK C++20</span></div>
    <div class="kpi-grid" style="margin-bottom:8px">
      <div class="kpi-card">
        <div class="kpi-lbl">PUBLIC MARKET PLANE</div>
        <div class="kpi-val cyan">HYPERLIQUID MAINNET</div>
        <div class="kpi-sub">Direct browser WS (wss://api.hyperliquid.xyz/ws) · 0 keys · 0 C++ CPU load</div>
      </div>
      <div class="kpi-card">
        <div class="kpi-lbl">PRIVATE EXECUTION PLANE</div>
        <div class="kpi-val amber">C++20 LOOPBACK 127.0.0.1</div>
        <div class="kpi-sub">Keys never leave C++ RAM · RiskEngine · KillSwitch · SQLite WAL</div>
      </div>
    </div>

    <div class="sec-hdr"><span>CLICKABLE COMMAND DIRECTORY</span><span class="muted">CLICK ANY ROW TO LAUNCH IN ACTIVE PANEL</span></div>
    <table class="dt">
      <thead><tr><th>MNEMONIC</th><th>GROUP</th><th>FUNCTION</th><th>DESCRIPTION</th></tr></thead>
      <tbody>
        ${FUNCTION_CATALOG.map((c) => `
          <tr class="clickable" data-run="${esc(c.fn)}">
            <td class="amber bold">${esc(c.fn)}</td>
            <td><span class="pill ${c.group === 'ENGINE' ? 'pill-amber' : 'pill-cyan'}">${esc(c.group)}</span></td>
            <td class="bold">${esc(c.title)}</td>
            <td class="muted">${esc(c.desc)}</td>
          </tr>
        `).join('')}
      </tbody>
    </table>

    <div class="sec-hdr"><span>COMMAND BAR EXAMPLES &amp; SHORTCUTS</span></div>
    <div class="kpi-card mono" style="line-height:1.6">
      <div><span class="amber">BTC GP 15M</span> — Switch Link Group to BTC &amp; open 15-minute candlesticks with QuickTrade SL/BE overlays</div>
      <div><span class="amber">ETH BOOK</span> — Live Mainnet L2 orderbook &amp; time-and-sales tape for ETH</div>
      <div><span class="amber">EQS CHG&gt;3 VOL&gt;10M</span> — Screen all Mainnet perps up &gt;3% with &gt;$10M 24H volume</div>
      <div><span class="amber">BT WF 4</span> — Run 4-fold parallel walk-forward comparison across all built-in C++20 strategies</div>
      <div><span class="amber">LAYOUT 6</span> / <span class="amber">THEME CLASSIC</span> / <span class="amber">KILL</span> — Change grid, switch retro theme, or trip emergency flatten</div>
      <div class="muted" style="margin-top:4px">Keys: <strong>/</strong> Focus Command · <strong>Esc</strong> Cancel · <strong>Alt+1..6</strong> Select Panel · <strong>Alt+M</strong> Maximize Panel</div>
    </div>
  `;

  const onClick = (e) => {
    const row = e.target.closest('tr[data-run]');
    if (!row) return;
    if (ctx.runCommand) ctx.runCommand(row.dataset.run);
  };
  container.addEventListener('click', onClick);
  return {
    dispose() {
      container.removeEventListener('click', onClick);
    },
  };
}

// ---------------------------------------------------------------------------
// 9. TRADE <GO> — Risk-Gated Manual Bracket Order Ticket (Never Bypasses RiskEngine)
// ---------------------------------------------------------------------------
function mountTradePanel(container, panel) {
  const refPx = getRefPrice(panel.sec);
  const initSide = panel.params?.side === 'short' ? 'short' : 'long';
  const prec = refPx >= 100 ? 2 : refPx >= 1 ? 4 : 6;
  let side = initSide;
  let disposed = false;
  let previewTimer = null;
  let previewSeq = 0;
  let lastRiskSig = '';
  let lastPreview = null;
  let submitting = false;

  const stopInit = Number((refPx * (side === 'long' ? 0.985 : 1.015)).toFixed(prec));
  const tpInit = Number((refPx * (side === 'long' ? 1.045 : 0.955)).toFixed(prec));

  container.innerHTML = `
    <div class="sec-hdr">
      <span>RISK-GATED EXECUTION TICKET — ${esc(panel.sec)} (100% THROUGH C++20 RISKENGINE)</span>
      <span id="tr-session-pill" class="pill pill-muted">IDLE</span>
    </div>
    <div class="btn-row" style="margin-bottom:6px">
      <button id="tr-long" class="kbtn ${side === 'long' ? 'kbtn-green' : ''}">BUY / LONG</button>
      <button id="tr-short" class="kbtn ${side === 'short' ? 'kbtn-red' : ''}">SELL / SHORT</button>
      <span class="bar-spacer"></span>
      <button id="tr-fill-px" class="tbtn">SYNC LIVE PX</button>
      <button id="tr-goto-strat" class="tbtn">SESSION SETUP</button>
    </div>

    <div class="ctrl-bar" style="border:1px solid var(--border);margin-bottom:6px">
      <label class="muted">ENTRY</label>
      <input id="tr-entry" class="qt-input" type="number" step="any" style="width:94px" value="${esc(refPx)}" />
      <label class="muted">STOP (REQ)</label>
      <input id="tr-stop" class="qt-input" type="number" step="any" style="width:94px" value="${esc(stopInit)}" />
      <button class="tbtn" data-sl="0.5">0.5%</button>
      <button class="tbtn" data-sl="1.0">1%</button>
      <button class="tbtn" data-sl="1.5">1.5%</button>
      <button class="tbtn" data-sl="2.0">2%</button>
    </div>

    <div class="ctrl-bar" style="border:1px solid var(--border);margin-bottom:6px">
      <label class="muted">TP (OPT)</label>
      <input id="tr-tp" class="qt-input" type="number" step="any" style="width:94px" value="${esc(tpInit)}" />
      <button class="tbtn" data-tp="2">2R</button>
      <button class="tbtn" data-tp="3">3R</button>
      <button class="tbtn" data-tp="0">NONE</button>
      <span class="bar-sep-inline"></span>
      <label class="muted">QTY (0=AUTO)</label>
      <input id="tr-qty" class="qt-input" type="number" step="any" min="0" style="width:76px" value="0" />
    </div>

    <div id="tr-preview" class="kpi-card" style="margin-bottom:6px">Evaluating C++20 RiskEngine preview...</div>

    <div class="btn-row" style="margin-bottom:6px">
      <button id="tr-submit" class="kbtn kbtn-amber">SUBMIT VIA C++20 RISKENGINE</button>
      <span id="tr-result" class="mono"></span>
    </div>

    <div id="tr-pos-box"></div>
  `;

  const pillEl = container.querySelector('#tr-session-pill');
  const btnLong = container.querySelector('#tr-long');
  const btnShort = container.querySelector('#tr-short');
  const entryIn = container.querySelector('#tr-entry');
  const stopIn = container.querySelector('#tr-stop');
  const tpIn = container.querySelector('#tr-tp');
  const qtyIn = container.querySelector('#tr-qty');
  const prevEl = container.querySelector('#tr-preview');
  const submitBtn = container.querySelector('#tr-submit');
  const resEl = container.querySelector('#tr-result');
  const posBox = container.querySelector('#tr-pos-box');

  function readPayload() {
    const tpStr = tpIn.value.trim();
    const qtyStr = qtyIn.value.trim();
    return {
      asset: panel.sec,
      side,
      entry_usd: entryIn.value.trim(),
      stop_usd: stopIn.value.trim(),
      tp_usd: tpStr.length ? tpStr : null,
      qty: qtyStr.length ? qtyStr : '0',
    };
  }

  function renderSessionStatus() {
    if (disposed) return;
    const s = qtApi.status;
    const running = Boolean(s?.running);
    const st = s?.app_state || 'IDLE';
    pillEl.textContent = running ? `${formatModeLabel(s)} · ${st}` : 'NO ACTIVE SESSION';
    pillEl.className = `pill ${running && st === 'LIVE' ? 'pill-ok' : running ? 'pill-warn' : 'pill-muted'}`;

    const rejected = !lastPreview || !lastPreview.ok || lastPreview.outcome === 'reject';
    submitBtn.disabled = submitting || !running || st !== 'LIVE' || rejected;

    const open = s?.open_positions || [];
    posBox.innerHTML = open.length ? `
      <div class="sec-hdr"><span>OPEN SESSION POSITIONS (${open.length})</span><span class="muted">REDUCE-ONLY CLOSE</span></div>
      <table class="dt">
        <thead><tr><th>ASSET</th><th>SIDE</th><th class="num">QTY</th><th class="num">ENTRY</th><th class="num">STOP</th><th class="num">uPNL</th><th class="num">ACT</th></tr></thead>
        <tbody>
          ${open.map((p) => `
            <tr>
              <td class="amber bold">${esc(p.asset)}</td>
              <td class="${p.side === 'long' ? 'up' : 'dn'} bold">${esc(String(p.side).toUpperCase())}</td>
              <td class="num">${esc(p.qty)}</td>
              <td class="num">${fmtPrice(p.entry_usd)}</td>
              <td class="num">${p.stop_usd > 0 ? fmtPrice(p.stop_usd) : '—'}${p.breakeven_armed ? ' <span class="up">BE</span>' : ''}</td>
              <td class="num ${clsSign(p.upnl_usd)} bold">${fmtUsd(p.upnl_usd, true)}</td>
              <td class="num"><button class="panel-btn" data-tr-close="${esc(p.asset)}">CLOSE</button></td>
            </tr>
          `).join('')}
        </tbody>
      </table>
    ` : '';
  }

  async function runPreview() {
    if (disposed) return;
    const seq = ++previewSeq;
    const payload = readPayload();
    const res = await qtApi.previewRisk(payload);
    if (disposed || seq !== previewSeq) return;
    lastPreview = res;
    if (!res.ok) {
      prevEl.innerHTML = `<span class="dn bold">INVALID INPUT:</span> ${esc(res.error || 'check fields')}`;
      renderSessionStatus();
      return;
    }
    const verdictCls = res.outcome === 'reject' ? 'pill-err' : res.outcome === 'resize' ? 'pill-warn' : 'pill-ok';
    prevEl.innerHTML = `
      <div class="btn-row" style="margin-bottom:5px">
        <span class="pill ${verdictCls}">RISKENGINE: ${esc(String(res.outcome).toUpperCase())}</span>
        <span class="mono bold">${esc(res.reason)}${res.detail ? ` — ${esc(res.detail)}` : ''}</span>
        <span class="bar-spacer"></span>
        <span class="muted">THROTTLE ${(num(res.drawdown_throttle_bps) / 100).toFixed(0)}%</span>
      </div>
      <div class="kpi-grid" style="margin-bottom:0">
        <div class="kpi-card"><div class="kpi-lbl">APPROVED QTY</div><div class="kpi-val amber">${esc(res.approved_qty)} ${esc(res.asset)}</div><div class="kpi-sub">NOTIONAL ${fmtUsd(res.notional_usd)}</div></div>
        <div class="kpi-card"><div class="kpi-lbl">LEVERAGE / CAP</div><div class="kpi-val">${num(res.effective_leverage).toFixed(2)}x / ${num(res.max_leverage)}x</div><div class="kpi-sub">RISK ${fmtUsd(res.risk_usd)}</div></div>
        <div class="kpi-card"><div class="kpi-lbl">OPEN HEAT AFTER</div><div class="kpi-val cyan">${fmtUsd(res.open_heat_after_usd)}</div><div class="kpi-sub">CAP ${fmtUsd(res.open_heat_cap_usd)} (WAS ${fmtUsd(res.open_heat_before_usd)})</div></div>
        <div class="kpi-card"><div class="kpi-lbl">1.2R BE TRIGGER</div><div class="kpi-val up">${fmtPrice(res.breakeven_trigger_usd)}</div><div class="kpi-sub">BE STOP ${fmtPrice(res.breakeven_stop_usd)}</div></div>
      </div>
    `;
    renderSessionStatus();
  }

  function schedulePreview(invalidate = true) {
    if (invalidate) {
      ++previewSeq;
      lastPreview = null;
      renderSessionStatus();
    }
    if (previewTimer) clearTimeout(previewTimer);
    previewTimer = setTimeout(runPreview, 160);
  }

  function setSide(next) {
    side = next;
    btnLong.className = `kbtn ${side === 'long' ? 'kbtn-green' : ''}`;
    btnShort.className = `kbtn ${side === 'short' ? 'kbtn-red' : ''}`;
    const e = Number(entryIn.value) || getRefPrice(panel.sec);
    const p = e >= 100 ? 2 : e >= 1 ? 4 : 6;
    stopIn.value = Number((e * (side === 'long' ? 0.985 : 1.015)).toFixed(p));
    tpIn.value = Number((e * (side === 'long' ? 1.045 : 0.955)).toFixed(p));
    schedulePreview();
  }

  btnLong.addEventListener('click', () => setSide('long'));
  btnShort.addEventListener('click', () => setSide('short'));
  [entryIn, stopIn, tpIn, qtyIn].forEach((el) => el.addEventListener('input', schedulePreview));

  container.querySelector('#tr-fill-px')?.addEventListener('click', () => {
    const px = getRefPrice(panel.sec);
    const p = px >= 100 ? 2 : px >= 1 ? 4 : 6;
    entryIn.value = Number(px.toFixed(p));
    stopIn.value = Number((px * (side === 'long' ? 0.985 : 1.015)).toFixed(p));
    tpIn.value = Number((px * (side === 'long' ? 1.045 : 0.955)).toFixed(p));
    schedulePreview();
  });

  container.querySelector('#tr-goto-strat')?.addEventListener('click', () => {
    state.setPanelFunction(panel.id, 'STRAT');
  });

  submitBtn.addEventListener('click', async () => {
    if (submitting) return;
    submitting = true;
    resEl.textContent = 'Submitting through RiskEngine...';
    resEl.className = 'mono amber';
    renderSessionStatus();
    try {
      const res = await qtApi.submitManualOrder(readPayload());
      if (disposed) return;
      if (res.ok) {
        resEl.textContent = `OK: ${res.exec_status || res.outcome} ${res.qty || ''} @ ${fmtPrice(res.avg_fill_usd)} (${res.detail || 'filled'})`;
        resEl.className = 'mono up bold';
      } else {
        const why = res.exec_status && res.reason === 'approved'
          ? res.exec_status
          : (res.reason || res.error || 'denied');
        resEl.textContent = `REJECTED: ${why}${res.detail ? ` (${res.detail})` : ''}`;
        resEl.className = 'mono dn bold';
      }
    } catch (err) {
      if (!disposed) {
        resEl.textContent = `ERR: ${err?.message || 'submit failed'}`;
        resEl.className = 'mono dn bold';
      }
    } finally {
      if (!disposed) {
        submitting = false;
        schedulePreview(false);
        renderSessionStatus();
      }
    }
  });

  const onClick = async (e) => {
    const slPct = e.target.closest('[data-sl]')?.dataset.sl;
    if (slPct) {
      const en = Number(entryIn.value) || getRefPrice(panel.sec);
      const p = en >= 100 ? 2 : en >= 1 ? 4 : 6;
      const pct = Number(slPct) / 100;
      stopIn.value = Number((en * (side === 'long' ? 1 - pct : 1 + pct)).toFixed(p));
      schedulePreview();
      return;
    }
    const tpR = e.target.closest('[data-tp]')?.dataset.tp;
    if (tpR !== undefined) {
      const rMult = Number(tpR);
      if (rMult === 0) { tpIn.value = ''; }
      else {
        const en = Number(entryIn.value) || 0;
        const sl = Number(stopIn.value) || 0;
        const gap = Math.abs(en - sl);
        const p = en >= 100 ? 2 : en >= 1 ? 4 : 6;
        const rawTp = side === 'long' ? en + gap * rMult : en - gap * rMult;
        const roundedTp = Number(Math.max(1e-6, rawTp).toFixed(p));
        tpIn.value = (side === 'short' && (rawTp <= 0 || roundedTp >= en)) ? '' : roundedTp;
      }
      schedulePreview();
      return;
    }
    const closeCoin = e.target.closest('[data-tr-close]')?.dataset.trClose;
    if (closeCoin) {
      resEl.textContent = `Closing ${closeCoin}...`;
      const cr = await qtApi.closePosition(closeCoin);
      if (disposed) return;
      resEl.textContent = cr.ok ? `CLOSED ${closeCoin} (${cr.detail || 'ok'})` : `CLOSE ERR: ${cr.error || cr.detail || 'failed'}`;
      resEl.className = `mono ${cr.ok ? 'up' : 'dn'} bold`;
      schedulePreview();
    }
  };
  container.addEventListener('click', onClick);

  renderSessionStatus();
  runPreview();
  const off = qtApi.on('status', (s) => {
    renderSessionStatus();
    const sig = s
      ? `${s.running}|${s.app_state}|${s.kill_switch_armed}|${s.asset}|${(s.open_positions || []).length}|${Math.round(num(s.equity_usd))}|${Math.round(num(s.open_heat_usd))}|${s.cooldown_remaining_s}`
      : '';
    if (sig !== lastRiskSig) {
      lastRiskSig = sig;
      schedulePreview(false);
    }
  });

  const offBookPx = state.on('book:price', ({ coin, px }) => {
    if (disposed || coin !== panel.sec || !(px > 0)) return;
    if (qtApi.status?.running && qtApi.status?.mode === 'sim') {
      resEl.textContent = 'Ignored Mainnet BOOK price while offline SIM is active';
      resEl.className = 'mono amber';
      return;
    }
    const p = px >= 100 ? 2 : px >= 1 ? 4 : 6;
    const step = 10 ** -p;
    const roundedEntry = Number(px.toFixed(p));
    const prevEntry = Number(entryIn.value) || px;
    const prevStop = Number(stopIn.value) || 0;
    const prevDistPct = (prevEntry > 0 && prevStop > 0)
      ? Math.min(0.15, Math.max(0.002, Math.abs(prevEntry - prevStop) / prevEntry))
      : 0.015;
    entryIn.value = roundedEntry;
    let roundedStop = Number((px * (side === 'long' ? 1 - prevDistPct : 1 + prevDistPct)).toFixed(p));
    if (side === 'long' && roundedStop >= roundedEntry) roundedStop = Number(Math.max(1e-6, roundedEntry - step).toFixed(p));
    if (side === 'short' && roundedStop <= roundedEntry) roundedStop = Number((roundedEntry + step).toFixed(p));
    stopIn.value = roundedStop;
    if (tpIn.value.trim().length) {
      const prevTp = Number(tpIn.value) || 0;
      const oldGap = Math.abs(prevEntry - prevStop);
      const rMult = (oldGap > 0 && prevTp > 0) ? Math.min(10, Math.max(1, Math.abs(prevTp - prevEntry) / oldGap)) : 3;
      const newGap = Math.abs(roundedEntry - roundedStop);
      const rawTp = side === 'long' ? roundedEntry + newGap * rMult : roundedEntry - newGap * rMult;
      const roundedTp = Number(Math.max(1e-6, rawTp).toFixed(p));
      tpIn.value = (side === 'short' && (rawTp <= 0 || roundedTp >= roundedEntry)) ? '' : roundedTp;
    }
    resEl.textContent = `Loaded ${fmtPrice(px)} from BOOK`;
    resEl.className = 'mono cyan';
    schedulePreview();
  });

  return {
    dispose() {
      disposed = true;
      if (previewTimer) clearTimeout(previewTimer);
      off();
      offBookPx();
      container.removeEventListener('click', onClick);
    },
  };
}

// ---------------------------------------------------------------------------
// 10. MCHK <GO> — Hyperliquid Mainnet Migration Readiness Checklist
// ---------------------------------------------------------------------------
function mountMchkPanel(container, panel) {
  let checks = [];
  let running = false;
  let startingPaper = false;
  let paperMsg = '';
  let paperMsgCls = 'mono';
  let disposed = false;

  async function runDiagnostics() {
    if (running) return;
    running = true;
    render();
    try {
      const [cfg, hl, wal] = await Promise.all([
        qtApi.fetchConfig(),
        qtApi.runHlCheck('mainnet'),
        qtApi.fetchJournal(20),
      ]);
      if (disposed) return;

      const cfgOk = Boolean(cfg?.ok);
      const lim = cfg?.limits || {};
      const rules = cfg?.rules || {};
      const rec = wal?.recovery || {};
      const tripBps = num(lim.floating_loss_trip_bps, 0);
      const guardrailsOk = cfgOk && tripBps > 0 && tripBps <= 7500 &&
        num(lim.breakeven_trigger_r_bps, 0) > 0 && num(lim.max_portfolio_open_risk_bps, 0) > 0;

      checks = [
        {
          name: 'C++20 Loopback Engine & Hyperliquid Adapter',
          status: cfgOk && cfg?.hyperliquid_compiled ? 'PASS' : 'FAIL',
          detail: cfgOk
            ? (cfg?.hyperliquid_compiled ? 'quicktrade_hyperliquid compiled (Keccak-256 + EIP-712 + TLS WS)' : 'Hyperliquid support not compiled')
            : `Loopback unreachable: ${cfg?.error || 'error'}`,
        },
        {
          name: 'Hyperliquid Mainnet Public /info Connectivity',
          status: hl?.ok ? 'PASS' : 'FAIL',
          detail: hl?.ok
            ? `${hl.endpoint} reachable · ${num(hl.universe_assets)} perps · ${num(hl.live_mids)} live mids`
            : `Unreachable: ${hl?.error || 'network error'}`,
        },
        {
          name: 'HYPERLIQUID_PRIVATE_KEY Environment Variable',
          status: !cfgOk ? 'FAIL' : (cfg?.hyperliquid_key_configured ? 'PASS' : 'WARN'),
          detail: !cfgOk
            ? 'Config unavailable'
            : (cfg?.hyperliquid_key_configured
                ? 'Configured in native C++ process env (use trade-only API Agent Wallet)'
                : 'Not set — required before live/dry-run --live-hl execution (public feeds need no key)'),
        },
        {
          name: 'Mainnet Execution Double-Opt-In Guard',
          status: !cfgOk ? 'FAIL' : (cfg?.mainnet_allowed ? 'WARN' : 'PASS'),
          detail: !cfgOk
            ? 'Config unavailable'
            : (cfg?.mainnet_allowed
                ? 'MAINNET EXECUTION UNLOCKED (--mainnet --i-understand-mainnet active!)'
                : 'MAINNET EXECUTION LOCKED (safe default; restart with --mainnet --i-understand-mainnet when ready)'),
        },
        {
          name: 'Survival Guardrails (Kill 70% / 1.2R BE-Trail / Open Heat)',
          status: !cfgOk ? 'FAIL' : (guardrailsOk ? 'PASS' : 'WARN'),
          detail: cfgOk
            ? `DD $${num(rules.max_overall_dd_usd)} · Daily $${num(rules.max_daily_loss_usd)} · Kill ${(tripBps / 100).toFixed(0)}% · BE/Trail ${(num(lim.breakeven_trigger_r_bps) / 10000).toFixed(1)}R · Heat ${(num(lim.max_portfolio_open_risk_bps) / 100).toFixed(0)}%`
            : 'Config unavailable',
        },
        {
          name: 'SQLite WAL Crash-Recovery Integrity',
          status: !wal?.ok ? 'FAIL' : (num(rec.unresolved_intents) === 0 ? 'PASS' : 'WARN'),
          detail: !wal?.ok
            ? `WAL read error: ${wal?.error || 'unavailable'}`
            : (wal?.exists
                ? `${wal.path} · unresolved=${num(rec.unresolved_intents)} · kill_trips=${num(rec.kill_switch_trips)} · divergences=${num(rec.reconcile_divergences)}`
                : `Fresh journal (${wal?.path || 'logs/journal.db'}) — will initialize on first live session`),
        },
      ];
    } finally {
      if (!disposed) {
        running = false;
        render();
      }
    }
  }

  function render() {
    if (disposed) return;
    const passN = checks.filter((c) => c.status === 'PASS').length;
    const failN = checks.filter((c) => c.status === 'FAIL').length;
    container.innerHTML = `
      <div class="ctrl-bar" style="border:1px solid var(--border);margin-bottom:6px">
        <button id="mchk-rerun" class="kbtn kbtn-amber" ${running ? 'disabled' : ''}>${running ? 'RUNNING DIAGNOSTICS...' : 'RE-RUN MAINNET PREFLIGHT'}</button>
        <button id="mchk-paper" class="kbtn kbtn-green" ${startingPaper || qtApi.status?.running ? 'disabled' : ''}>${startingPaper ? 'STARTING PAPER...' : 'START PAPER MAINNET (BTC,ETH,SOL)'}</button>
        <button id="mchk-bt" class="kbtn kbtn-fn">RUN 72H REAL MAINNET BACKTEST</button>
        <button id="mchk-strat" class="tbtn">SESSION LAUNCHER</button>
        <span class="bar-spacer"></span>
        <span class="pill ${failN > 0 ? 'pill-err' : passN === checks.length && checks.length ? 'pill-ok' : 'pill-warn'}">
          ${checks.length ? `${passN}/${checks.length} GREEN` : 'CHECKING...'}
        </span>
      </div>
      ${paperMsg ? `<div id="mchk-paper-msg" class="${esc(paperMsgCls)}" style="margin-bottom:4px">${esc(paperMsg)}</div>` : ''}
      <table class="dt">
        <thead><tr><th>GATE</th><th>STATUS</th><th>DIAGNOSTIC DETAIL</th></tr></thead>
        <tbody>
          ${checks.map((c) => `
            <tr>
              <td class="bold">${esc(c.name)}</td>
              <td><span class="pill ${c.status === 'PASS' ? 'pill-ok' : c.status === 'WARN' ? 'pill-warn' : 'pill-err'}">${esc(c.status)}</span></td>
              <td class="muted">${esc(c.detail)}</td>
            </tr>
          `).join('') || `<tr><td colspan="3" class="muted">Running live Mainnet preflight gates...</td></tr>`}
        </tbody>
      </table>
      <div class="sec-hdr"><span>RECOMMENDED MAINNET CUTOVER SEQUENCE</span></div>
      <div class="kpi-card mono" style="line-height:1.55">
        <div>1. Run <strong>BT MAINNET 15M 168</strong> to verify all strategies survive real recent Hyperliquid Mainnet volatility.</div>
        <div>2. Soak-test live Mainnet price action with ZERO keys using <strong>PAPER MAINNET</strong> (<code>STRAT &lt;GO&gt;</code> or <code>quicktrade_agent --paper-hl --assets BTC,ETH,SOL</code>) + test manual <code>TRADE &lt;GO&gt;</code> brackets and <code>GP</code> overlays.</div>
        <div>3. Create a trade-only Hyperliquid <strong>API Agent Wallet</strong> (no withdraw permission) and set <code>HYPERLIQUID_PRIVATE_KEY</code> + <code>HYPERLIQUID_ACCOUNT_ADDRESS</code>.</div>
        <div>4. Start dry-run Mainnet first: <code>quicktrade_agent --serve --mainnet --i-understand-mainnet</code>, verify EIP-712 signing &amp; <code>WAL &lt;GO&gt;</code> checkpoints, then uncheck DRY-RUN with small capital.</div>
      </div>
    `;

    container.querySelector('#mchk-rerun')?.addEventListener('click', runDiagnostics);
    container.querySelector('#mchk-paper')?.addEventListener('click', async () => {
      if (startingPaper) return;
      startingPaper = true;
      paperMsg = 'Starting Paper Mainnet (BTC,ETH,SOL)...';
      paperMsgCls = 'mono amber';
      render();
      try {
        const res = await qtApi.startSession({
          mode: 'paper',
          strategy: 'adaptive',
          asset: 'BTC,ETH,SOL',
          paper_mainnet: true,
          warmup_candles: true,
          dry_run: true,
          mainnet: false,
        });
        if (disposed) return;
        paperMsg = res.ok ? 'Paper Mainnet LIVE on BTC,ETH,SOL (zero keys, zero real funds)' : `ERR: ${res.error}`;
        paperMsgCls = `mono ${res.ok ? 'up bold' : 'dn bold'}`;
      } finally {
        startingPaper = false;
        if (!disposed) render();
      }
    });
    container.querySelector('#mchk-bt')?.addEventListener('click', () => {
      state.setPanelFunction(panel.id, 'BT', { source: 'mainnet', interval: '15m', hours: 72, walk_forward: 4, autoRun: true });
    });
    container.querySelector('#mchk-strat')?.addEventListener('click', () => {
      state.setPanelFunction(panel.id, 'STRAT');
    });
  }

  const offStatus = qtApi.on('status', () => {
    const btn = container.querySelector('#mchk-paper');
    if (btn) btn.disabled = startingPaper || Boolean(qtApi.status?.running);
  });
  runDiagnostics();
  return { dispose() { disposed = true; offStatus(); } };
}

export function registerQuickTradePanels(register) {
  register('TRADE', mountTradePanel);
  register('RISK', mountRiskPanel);
  register('STRAT', mountStratPanel);
  register('BT', mountBacktestPanel);
  register('WAL', mountWalPanel);
  register('PERF', mountPerfPanel);
  register('BENCH', mountBenchPanel);
  register('CALC', mountCalcPanel);
  register('MCHK', mountMchkPanel);
  register('HELP', mountHelpPanel);
}
