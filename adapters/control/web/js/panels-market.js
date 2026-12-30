// Live Hyperliquid MAINNET Public Market Panels (Zero Keys in Browser):
// MON, GP, BOOK, FUND, MOST, IMAP, EQS, DES, PORT, W, ALRT.

import { CandleChart } from './chart.js';
import { setMarketSearchProvider } from './commands.js';
import { fetchCandles, fetchFundingHistory, fetchPublicWallet, hlWs } from './feed.js';
import { markets } from './markets.js';
import { setLivePriceResolver } from './panels-qt.js';
import { qtApi } from './qt-api.js';
import { state } from './state.js';
import { clsSign, esc, fmtCompact, fmtFundingPct, fmtPct, fmtPrice, fmtTimeUtc, fmtUsd, normalizeCoin, num } from './utils.js';

function throttle(fn, ms) {
  let last = 0, timer = null, latestArgs = null;
  const wrapped = (...args) => {
    latestArgs = args;
    const now = Date.now();
    const rem = ms - (now - last);
    if (rem <= 0) {
      last = now;
      const callArgs = latestArgs;
      latestArgs = null;
      fn(...callArgs);
    } else if (!timer) {
      timer = setTimeout(() => {
        timer = null;
        last = Date.now();
        const callArgs = latestArgs || [];
        latestArgs = null;
        fn(...callArgs);
      }, rem);
    }
  };
  wrapped.cancel = () => {
    if (timer) {
      clearTimeout(timer);
      timer = null;
    }
    latestArgs = null;
  };
  return wrapped;
}

// ---------------------------------------------------------------------------
// 1. MON <GO> — Multi-Sector Mainnet Perp Monitor
// ---------------------------------------------------------------------------
function mountMonPanel(container, panel) {
  let sortKey = 'dayNtlVlm';
  let sortDir = -1;
  let filter = '';

  container.classList.add('flush');
  container.innerHTML = `
    <div class="ctrl-bar">
      <input id="mon-filter" class="qt-input" placeholder="Filter ticker / sector..." style="width:155px" />
      <span id="mon-meta" class="muted"></span>
      <span class="bar-spacer"></span>
      <span class="pill pill-ok">HL MAINNET PUBLIC</span>
    </div>
    <div style="flex:1;overflow:auto">
      <table class="dt">
        <thead>
          <tr>
            <th class="sortable" data-sort="coin">TICKER</th>
            <th class="sortable" data-sort="sector">SECT</th>
            <th class="num sortable" data-sort="midPx">LAST</th>
            <th class="num sortable" data-sort="chgPct">24H %</th>
            <th class="num sortable" data-sort="dayNtlVlm">24H VOL</th>
            <th class="num sortable" data-sort="openInterestUsd">OPEN INT</th>
            <th class="num sortable" data-sort="funding">1H FUND</th>
            <th class="num sortable" data-sort="maxLeverage">LEV</th>
            <th class="num">W</th>
          </tr>
        </thead>
        <tbody id="mon-tbody"></tbody>
      </table>
    </div>
  `;

  const tbody = container.querySelector('#mon-tbody');
  const metaEl = container.querySelector('#mon-meta');

  function renderRows() {
    let rows = markets.bySector(state.sector);
    if (filter) {
      const q = filter.toUpperCase();
      rows = rows.filter((m) => m.coin.toUpperCase().includes(q) || m.sector.includes(q));
    }
    rows = [...rows].sort((a, b) => {
      const va = a[sortKey], vb = b[sortKey];
      if (typeof va === 'string') return va.localeCompare(vb) * sortDir;
      return (num(va) - num(vb)) * sortDir;
    });

    if (metaEl) {
      metaEl.textContent = `${rows.length} / ${markets.list.length} PERPS · SECTOR: ${state.sector}`;
    }

    const watchSet = new Set(state.watchlist);
    tbody.innerHTML = rows.length
      ? rows.slice(0, 140).map((m) => `
          <tr class="clickable ${m.coin === panel.sec ? 'selected' : ''}" data-coin="${esc(m.coin)}">
            <td class="amber bold">${esc(m.coin)}</td>
            <td class="muted">${esc(m.sector)}</td>
            <td class="num bold">${fmtPrice(m.midPx)}</td>
            <td class="num ${clsSign(m.chgPct)} bold">${fmtPct(m.chgPct)}</td>
            <td class="num">${fmtCompact(m.dayNtlVlm)}</td>
            <td class="num muted">${fmtCompact(m.openInterestUsd)}</td>
            <td class="num ${clsSign(m.funding)}">${fmtFundingPct(m.funding)}</td>
            <td class="num muted">${m.maxLeverage}x</td>
            <td class="num"><button class="panel-btn" data-watch="${esc(m.coin)}" title="Toggle watchlist">${watchSet.has(m.coin) ? '*' : '+'}</button></td>
          </tr>
        `).join('')
      : `<tr><td colspan="9" class="muted" style="padding:10px">${markets.ready ? 'No matching securities' : 'Loading Hyperliquid Mainnet perp universe...'}</td></tr>`;
  }

  const throttledRender = throttle(renderRows, 500);

  container.querySelector('#mon-filter').addEventListener('input', (e) => {
    filter = e.target.value.trim();
    renderRows();
  });

  const onClick = (e) => {
    const th = e.target.closest('th[data-sort]');
    if (th) {
      const k = th.dataset.sort;
      if (sortKey === k) sortDir *= -1;
      else { sortKey = k; sortDir = k === 'coin' || k === 'sector' ? 1 : -1; }
      renderRows();
      return;
    }
    const wbtn = e.target.closest('[data-watch]');
    if (wbtn) {
      e.stopPropagation();
      state.toggleWatch(wbtn.dataset.watch);
      renderRows();
      return;
    }
    const row = e.target.closest('tr[data-coin]');
    if (row) state.setPanelSecurity(panel.id, row.dataset.coin);
  };
  container.addEventListener('click', onClick);

  renderRows();
  const offM = markets.onChange(throttledRender);
  const offS = state.on('sector', renderRows);
  const offW = state.on('watchlist', renderRows);
  const offSec = state.on('security', renderRows);
  return {
    dispose() {
      throttledRender.cancel();
      offM(); offS(); offW(); offSec();
      container.removeEventListener('click', onClick);
      container.classList.remove('flush');
    },
  };
}

// ---------------------------------------------------------------------------
// 2. GP <GO> — Live Mainnet Candlestick Chart + QuickTrade SL/BE Overlays
// ---------------------------------------------------------------------------
function mountGpPanel(container, panel) {
  const interval = panel.params?.interval || '15m';
  const style = panel.params?.style || 'candles';
  const ma = panel.params?.ma !== false;
  const boll = Boolean(panel.params?.boll);
  const rsi = Boolean(panel.params?.rsi);

  container.classList.add('flush');
  container.innerHTML = `
    <div class="ctrl-bar">
      <span class="amber bold">${esc(panel.sec)}</span>
      <span id="gp-live-px" class="bold mono">—</span>
      <span id="gp-live-chg" class="mono"></span>
      <span class="bar-sep-inline"></span>
      ${['1m', '5m', '15m', '1h', '4h', '1d'].map((iv) =>
        `<button class="tbtn ${iv === interval ? 'active' : ''}" data-iv="${iv}">${iv.toUpperCase()}</button>`
      ).join('')}
      <span class="bar-sep-inline"></span>
      <button class="tbtn ${style === 'candles' ? 'active' : ''}" data-style="candles">CNDL</button>
      <button class="tbtn ${style === 'bars' ? 'active' : ''}" data-style="bars">BARS</button>
      <button class="tbtn ${style === 'line' ? 'active' : ''}" data-style="line">LINE</button>
      <span class="bar-sep-inline"></span>
      <button class="tbtn ${ma ? 'active' : ''}" data-ind="ma">MA</button>
      <button class="tbtn ${boll ? 'active' : ''}" data-ind="boll">BOLL</button>
      <button class="tbtn ${rsi ? 'active' : ''}" data-ind="rsi">RSI</button>
      <span class="bar-spacer"></span>
      <span id="gp-qt-tag"></span>
    </div>
    <div class="ctrl-bar" id="gp-hud" style="padding:2px 6px;font-size:0.86em;background:#040508"></div>
    <div class="canvas-wrap"><canvas id="gp-canvas"></canvas></div>
  `;

  const pxEl = container.querySelector('#gp-live-px');
  const chgEl = container.querySelector('#gp-live-chg');
  const qtTagEl = container.querySelector('#gp-qt-tag');
  const chart = new CandleChart(container.querySelector('#gp-canvas'), container.querySelector('#gp-hud'));
  chart.setOptions({ style, ma, boll, rsi });

  let disposed = false;

  function syncQtOverlay() {
    const pos = (qtApi.status?.open_positions || []).find((p) => p.asset === panel.sec) || null;
    chart.setQtPosition(pos);
    if (qtTagEl) {
      qtTagEl.innerHTML = pos
        ? `<span class="pill ${pos.breakeven_armed ? 'pill-ok' : 'pill-cyan'}">QT ${esc(String(pos.side).toUpperCase())} ${fmtUsd(pos.upnl_usd, true)}${pos.breakeven_armed ? ' · BE' : ''}</span>`
        : '';
    }
  }

  function syncMarketHeader() {
    const m = markets.get(panel.sec);
    if (!m) return;
    if (pxEl) pxEl.textContent = fmtPrice(m.midPx);
    if (chgEl) {
      chgEl.textContent = fmtPct(m.chgPct);
      chgEl.className = `mono ${clsSign(m.chgPct)} bold`;
    }
    chart.updateLivePrice(m.midPx);
  }

  async function loadCandles(forceRefresh = false) {
    try {
      const candles = await fetchCandles(panel.sec, interval, 180, forceRefresh);
      if (!disposed) {
        chart.setData(candles);
        syncQtOverlay();
        syncMarketHeader();
      }
    } catch (err) {
      if (!disposed && container.querySelector('#gp-hud')) {
        container.querySelector('#gp-hud').innerHTML = `<span class="dn">Candle fetch error: ${esc(err.message)}</span>`;
      }
    }
  }

  const onClick = (e) => {
    const iv = e.target.closest('[data-iv]')?.dataset.iv;
    if (iv) { state.updatePanelParams(panel.id, { interval: iv }); return; }
    const st = e.target.closest('[data-style]')?.dataset.style;
    if (st) { state.updatePanelParams(panel.id, { style: st }); return; }
    const ind = e.target.closest('[data-ind]')?.dataset.ind;
    if (ind) {
      const cur = ind === 'ma' ? ma : ind === 'boll' ? boll : rsi;
      state.updatePanelParams(panel.id, { [ind]: !cur });
    }
  };
  container.addEventListener('click', onClick);

  syncQtOverlay();
  syncMarketHeader();
  loadCandles(false);

  const throttledHeader = throttle(syncMarketHeader, 300);
  const offM = markets.onChange(throttledHeader);
  const offQ = qtApi.on('status', syncQtOverlay);
  const poll = setInterval(() => loadCandles(true), 30_000);

  return {
    dispose() {
      disposed = true;
      throttledHeader.cancel();
      clearInterval(poll);
      offM();
      offQ();
      container.removeEventListener('click', onClick);
      chart.dispose();
      container.classList.remove('flush');
    },
  };
}

// ---------------------------------------------------------------------------
// 3. BOOK <GO> — Live Mainnet L2 Orderbook Depth Ladder + Time & Sales Tape
// ---------------------------------------------------------------------------
function mountBookPanel(container, panel) {
  container.classList.add('flush');
  container.innerHTML = `
    <div class="ctrl-bar">
      <span class="amber bold">${esc(panel.sec)} L2 BOOK</span>
      <span id="bk-spread" class="mono muted">Subscribing to Mainnet l2Book + trades...</span>
      <span class="bar-spacer"></span>
      <span class="muted">CLICK PX &rarr; TRADE</span>
      <span class="pill pill-cyan">MAINNET L2 WS</span>
    </div>
    <div class="book-grid" style="padding:4px">
      <div class="book-col">
        <div class="sec-hdr" style="margin-top:0"><span>BIDS (BUY)</span><span>ASKS (SELL)</span></div>
        <div id="bk-ladder" style="display:grid;grid-template-columns:1fr 1fr;gap:4px"></div>
      </div>
      <div class="book-col">
        <div class="sec-hdr" style="margin-top:0"><span>TIME &amp; SALES TAPE</span><span>SZ · USD</span></div>
        <div id="bk-tape"></div>
      </div>
    </div>
  `;

  const spreadEl = container.querySelector('#bk-spread');
  const ladderEl = container.querySelector('#bk-ladder');
  const tapeEl = container.querySelector('#bk-tape');
  const trades = [];

  function renderBook(data) {
    const bids = (data?.levels?.[0] || []).slice(0, 15);
    const asks = (data?.levels?.[1] || []).slice(0, 15);
    if (bids.length && asks.length) {
      const bb = Number(bids[0].px), ba = Number(asks[0].px);
      const mid = (bb + ba) / 2;
      const bps = mid > 0 ? ((ba - bb) / mid) * 10000 : 0;
      spreadEl.innerHTML = `MID <strong class="amber">${fmtPrice(mid)}</strong> · SPREAD <span class="cyan">${bps.toFixed(2)} bps</span>`;
    }

    let cumB = 0, cumA = 0;
    const bRows = bids.map((l) => { cumB += Number(l.sz); return { px: Number(l.px), sz: Number(l.sz), cum: cumB }; });
    const aRows = asks.map((l) => { cumA += Number(l.sz); return { px: Number(l.px), sz: Number(l.sz), cum: cumA }; });
    const maxCum = Math.max(1e-9, cumB, cumA);

    ladderEl.innerHTML = `
      <div>
        ${bRows.map((r) => `
          <div class="depth-row clickable" data-fill-px="${r.px}" data-fill-side="bid" title="Click to load ${fmtPrice(r.px)} into TRADE ticket" style="cursor:pointer">
            <div class="depth-bar bid" style="width:${((r.cum / maxCum) * 100).toFixed(1)}%"></div>
            <span class="muted">${r.sz.toFixed(3)}</span>
            <span class="up bold">${fmtPrice(r.px)}</span>
          </div>
        `).join('')}
      </div>
      <div>
        ${aRows.map((r) => `
          <div class="depth-row clickable" data-fill-px="${r.px}" data-fill-side="ask" title="Click to load ${fmtPrice(r.px)} into TRADE ticket" style="cursor:pointer">
            <div class="depth-bar ask" style="width:${((r.cum / maxCum) * 100).toFixed(1)}%"></div>
            <span class="dn bold">${fmtPrice(r.px)}</span>
            <span class="muted">${r.sz.toFixed(3)}</span>
          </div>
        `).join('')}
      </div>
    `;
  }

  function renderTape() {
    tapeEl.innerHTML = trades.slice(0, 26).map((t) => `
      <div class="depth-row">
        <span class="muted">${fmtTimeUtc(Math.floor(t.time / 1000))}</span>
        <span class="${t.side === 'B' ? 'up' : 'dn'} bold">${fmtPrice(t.px)}</span>
        <span>${t.sz.toFixed(3)} <span class="muted">(${fmtCompact(t.px * t.sz)})</span></span>
      </div>
    `).join('') || `<div class="muted" style="padding:6px">Waiting for live Mainnet prints...</div>`;
  }

  const onLadderClick = (e) => {
    const row = e.target.closest('[data-fill-px]');
    if (!row) return;
    const px = Number(row.dataset.fillPx);
    if (px > 0) {
      state.emit('book:price', { coin: panel.sec, px, side: row.dataset.fillSide || '' });
    }
  };
  ladderEl.addEventListener('click', onLadderClick);

  const throttledBook = throttle(renderBook, 120);
  const offBook = hlWs.subscribe({ type: 'l2Book', coin: panel.sec }, throttledBook);
  const offTrades = hlWs.subscribe({ type: 'trades', coin: panel.sec }, (batch) => {
    for (const tr of batch) {
      trades.unshift({ px: Number(tr.px), sz: Number(tr.sz), side: tr.side, time: Number(tr.time) });
    }
    if (trades.length > 40) trades.length = 40;
    renderTape();
  });
  renderTape();

  return {
    dispose() {
      throttledBook.cancel();
      offBook();
      offTrades();
      ladderEl.removeEventListener('click', onLadderClick);
      container.classList.remove('flush');
    },
  };
}

// ---------------------------------------------------------------------------
// 4. FUND <GO> — Funding Rate Leaderboard + 7D History Chart
// ---------------------------------------------------------------------------
function mountFundPanel(container, panel) {
  let hist = [];
  let disposed = false;

  function render() {
    const sorted = [...markets.list].filter((m) => m.dayNtlVlm > 50_000)
      .sort((a, b) => Math.abs(b.funding) - Math.abs(a.funding));
    const cur = markets.get(panel.sec);
    const maxAbs = Math.max(1e-6, ...hist.map((h) => Math.abs(h.fundingRate)));

    container.innerHTML = `
      <div class="sec-hdr">
        <span>${esc(panel.sec)} FUNDING · 1H ${cur ? fmtFundingPct(cur.funding) : '—'} · APR ${cur ? fmtPct(cur.fundingApr) : '—'}</span>
        <span class="muted">7-DAY HOURLY HISTORY (${hist.length} HRS)</span>
      </div>
      <div style="display:flex;align-items:flex-end;gap:1px;height:68px;background:#040508;border:1px solid var(--border);padding:4px;margin-bottom:6px">
        ${hist.length ? hist.slice(-96).map((h) => {
          const pct = Math.max(6, Math.round((Math.abs(h.fundingRate) / maxAbs) * 100));
          const col = h.fundingRate >= 0 ? 'var(--green)' : 'var(--red)';
          const dt = new Date(h.time);
          const lbl = Number.isFinite(dt.getTime()) ? `${dt.toISOString().slice(5, 16)}Z` : '--';
          return `<div style="flex:1;height:${pct}%;background:${col};opacity:0.85" title="${esc(lbl)}: ${fmtFundingPct(h.fundingRate)}"></div>`;
        }).join('') : `<span class="muted">Loading ${esc(panel.sec)} funding history...</span>`}
      </div>

      <div class="sec-hdr"><span>HIGHEST MAGNITUDE MAINNET FUNDING RATES</span><span class="muted">CLICK ROW TO INSPECT</span></div>
      <table class="dt">
        <thead><tr><th>TICKER</th><th>SECT</th><th class="num">1H RATE</th><th class="num">8H EQUIV</th><th class="num">APR %</th><th class="num">OPEN INT</th><th class="num">24H VOL</th></tr></thead>
        <tbody>
          ${sorted.slice(0, 45).map((m) => `
            <tr class="clickable ${m.coin === panel.sec ? 'selected' : ''}" data-coin="${esc(m.coin)}">
              <td class="amber bold">${esc(m.coin)}</td>
              <td class="muted">${esc(m.sector)}</td>
              <td class="num ${clsSign(m.funding)} bold">${fmtFundingPct(m.funding)}</td>
              <td class="num ${clsSign(m.funding)}">${fmtFundingPct(m.funding * 8)}</td>
              <td class="num ${clsSign(m.fundingApr)}">${fmtPct(m.fundingApr)}</td>
              <td class="num">${fmtCompact(m.openInterestUsd)}</td>
              <td class="num muted">${fmtCompact(m.dayNtlVlm)}</td>
            </tr>
          `).join('')}
        </tbody>
      </table>
    `;
  }

  const onClick = (e) => {
    const row = e.target.closest('tr[data-coin]');
    if (row) state.setPanelSecurity(panel.id, row.dataset.coin);
  };
  container.addEventListener('click', onClick);

  render();
  fetchFundingHistory(panel.sec, 168).then((rows) => {
    if (!disposed) { hist = rows; render(); }
  }).catch(() => {});

  const throttledRender = throttle(render, 2000);
  const off = markets.onChange(throttledRender);
  return { dispose() { disposed = true; throttledRender.cancel(); off(); container.removeEventListener('click', onClick); } };
}

// ---------------------------------------------------------------------------
// 5. MOST <GO> — Top 24H Gainers, Losers & Volume Leaders
// ---------------------------------------------------------------------------
function mountMostPanel(container, panel) {
  function render() {
    const liquid = markets.bySector(state.sector).filter((m) => m.dayNtlVlm > 100_000 && m.midPx > 0);
    const gainers = [...liquid].sort((a, b) => b.chgPct - a.chgPct).slice(0, 12);
    const losers = [...liquid].sort((a, b) => a.chgPct - b.chgPct).slice(0, 12);

    const mkTable = (rows) => `
      <table class="dt">
        <thead><tr><th>TICKER</th><th class="num">LAST</th><th class="num">24H %</th><th class="num">VOL</th></tr></thead>
        <tbody>
          ${rows.map((m) => `
            <tr class="clickable" data-coin="${esc(m.coin)}">
              <td class="amber bold">${esc(m.coin)}</td>
              <td class="num">${fmtPrice(m.midPx)}</td>
              <td class="num ${clsSign(m.chgPct)} bold">${fmtPct(m.chgPct)}</td>
              <td class="num muted">${fmtCompact(m.dayNtlVlm)}</td>
            </tr>
          `).join('')}
        </tbody>
      </table>
    `;

    container.innerHTML = `
      <div style="display:grid;grid-template-columns:1fr 1fr;gap:8px">
        <div>
          <div class="sec-hdr"><span>TOP 24H GAINERS (${esc(state.sector)})</span></div>
          ${mkTable(gainers)}
        </div>
        <div>
          <div class="sec-hdr"><span>TOP 24H LOSERS (${esc(state.sector)})</span></div>
          ${mkTable(losers)}
        </div>
      </div>
    `;
  }

  const onClick = (e) => {
    const row = e.target.closest('tr[data-coin]');
    if (row) state.setPanelSecurity(panel.id, row.dataset.coin);
  };
  container.addEventListener('click', onClick);

  render();
  const throttledRender = throttle(render, 1500);
  const offM = markets.onChange(throttledRender);
  const offS = state.on('sector', render);
  return { dispose() { throttledRender.cancel(); offM(); offS(); container.removeEventListener('click', onClick); } };
}

// ---------------------------------------------------------------------------
// 6. IMAP <GO> — Color-Coded Market Heatmap
// ---------------------------------------------------------------------------
function mountImapPanel(container, panel) {
  function tileColor(chg) {
    const clamped = Math.max(-10, Math.min(10, chg));
    const a = Math.min(0.85, 0.14 + (Math.abs(clamped) / 10) * 0.65);
    if (clamped > 0.15) return `rgba(16, 130, 88, ${a.toFixed(2)})`;
    if (clamped < -0.15) return `rgba(176, 26, 34, ${a.toFixed(2)})`;
    return '#141824';
  }

  function render() {
    const rows = markets.bySector(state.sector).filter((m) => m.midPx > 0).slice(0, 64);
    container.innerHTML = `
      <div class="sec-hdr"><span>MAINNET MARKET HEATMAP · ${esc(state.sector)} (${rows.length})</span><span class="muted">SORTED BY 24H VOLUME</span></div>
      <div class="imap-grid">
        ${rows.map((m) => `
          <div class="imap-tile" data-coin="${esc(m.coin)}" style="background:${tileColor(m.chgPct)}">
            <div style="display:flex;justify-content:space-between;font-weight:700">
              <span>${esc(m.displayName)}</span>
              <span class="muted" style="font-size:0.8em">${esc(m.sector.slice(0, 3))}</span>
            </div>
            <div class="bold mono">${fmtPct(m.chgPct)}</div>
            <div class="muted mono" style="font-size:0.8em">${fmtCompact(m.dayNtlVlm)}</div>
          </div>
        `).join('')}
      </div>
    `;
  }

  const onClick = (e) => {
    const tile = e.target.closest('.imap-tile[data-coin]');
    if (tile) state.setPanelSecurity(panel.id, tile.dataset.coin);
  };
  container.addEventListener('click', onClick);

  render();
  const throttledRender = throttle(render, 1500);
  const offM = markets.onChange(throttledRender);
  const offS = state.on('sector', render);
  return { dispose() { throttledRender.cancel(); offM(); offS(); container.removeEventListener('click', onClick); } };
}

// ---------------------------------------------------------------------------
// 7. EQS <GO> — Expression Market Screener
// ---------------------------------------------------------------------------
function parseUnitNumber(raw) {
  const m = /^(-?\d+(?:\.\d+)?)([KMB])?$/i.exec(String(raw || '').trim());
  if (!m) return NaN;
  const v = Number(m[1]);
  const mult = { K: 1e3, M: 1e6, B: 1e9 }[(m[2] || '').toUpperCase()] || 1;
  return v * mult;
}

function evalScreener(expr, list) {
  const tokens = String(expr || '').trim().split(/\s+/).filter(Boolean);
  if (!tokens.length) return list;
  const preds = [];
  for (const tk of tokens) {
    const m = /^([A-Z]+)(>=|<=|>|<|=)(.+)$/i.exec(tk);
    if (!m) continue;
    const field = m[1].toUpperCase();
    const op = m[2];
    const rhsRaw = m[3].toUpperCase();
    const rhs = parseUnitNumber(rhsRaw);
    preds.push((row) => {
      if (field === 'SECTOR' || field === 'SECT') return row.sector === rhsRaw;
      const lhs = field === 'CHG' ? row.chgPct
        : field === 'VOL' ? row.dayNtlVlm
        : field === 'OI' ? row.openInterestUsd
        : field === 'FUND' ? row.funding * 100
        : field === 'APR' ? row.fundingApr
        : field === 'LEV' ? row.maxLeverage
        : field === 'PX' ? row.midPx
        : NaN;
      if (!Number.isFinite(lhs) || !Number.isFinite(rhs)) return true;
      if (op === '>') return lhs > rhs;
      if (op === '>=') return lhs >= rhs;
      if (op === '<') return lhs < rhs;
      if (op === '<=') return lhs <= rhs;
      return Math.abs(lhs - rhs) < 1e-6;
    });
  }
  return list.filter((r) => preds.every((fn) => fn(r)));
}

function mountEqsPanel(container, panel) {
  let expr = panel.params?.expr || 'VOL>10M';

  container.innerHTML = `
    <div class="ctrl-bar" style="border:1px solid var(--border);margin-bottom:6px">
      <label class="amber bold">EXPR</label>
      <input id="eqs-expr" class="qt-input" style="flex:1;min-width:180px" value="${esc(expr)}" placeholder="e.g. CHG>2 VOL>10M OI>5M FUND<0 LEV>=20" />
      <button class="tbtn" data-p="CHG>3 VOL>10M">MOMENTUM</button>
      <button class="tbtn" data-p="VOL>50M">LIQUID &gt;50M</button>
      <button class="tbtn" data-p="FUND<0 VOL>5M">NEG FUND</button>
      <button class="tbtn" data-p="SECTOR=EQUITY">EQUITIES</button>
    </div>
    <div id="eqs-body"></div>
  `;

  const exprIn = container.querySelector('#eqs-expr');
  const bodyEl = container.querySelector('#eqs-body');

  function renderBody() {
    const matches = evalScreener(expr, markets.list);
    bodyEl.innerHTML = `
      <div class="sec-hdr"><span>MATCHED SECURITIES: ${matches.length}</span><span class="muted">FIELDS: CHG VOL OI FUND APR LEV PX SECTOR</span></div>
      <table class="dt">
        <thead><tr><th>TICKER</th><th>SECT</th><th class="num">LAST</th><th class="num">24H %</th><th class="num">24H VOL</th><th class="num">OI</th><th class="num">1H FUND</th><th class="num">LEV</th></tr></thead>
        <tbody>
          ${matches.slice(0, 80).map((m) => `
            <tr class="clickable" data-coin="${esc(m.coin)}">
              <td class="amber bold">${esc(m.coin)}</td>
              <td class="muted">${esc(m.sector)}</td>
              <td class="num">${fmtPrice(m.midPx)}</td>
              <td class="num ${clsSign(m.chgPct)} bold">${fmtPct(m.chgPct)}</td>
              <td class="num">${fmtCompact(m.dayNtlVlm)}</td>
              <td class="num muted">${fmtCompact(m.openInterestUsd)}</td>
              <td class="num ${clsSign(m.funding)}">${fmtFundingPct(m.funding)}</td>
              <td class="num muted">${m.maxLeverage}x</td>
            </tr>
          `).join('') || `<tr><td colspan="8" class="muted">No securities match expression</td></tr>`}
        </tbody>
      </table>
    `;
  }

  exprIn.addEventListener('input', () => {
    expr = exprIn.value.trim();
    renderBody();
  });

  const onClick = (e) => {
    const p = e.target.closest('[data-p]')?.dataset.p;
    if (p) { expr = p; exprIn.value = p; renderBody(); return; }
    const row = e.target.closest('tr[data-coin]');
    if (row) state.setPanelSecurity(panel.id, row.dataset.coin);
  };
  container.addEventListener('click', onClick);

  renderBody();
  const throttledRender = throttle(renderBody, 2000);
  const off = markets.onChange(throttledRender);
  return { dispose() { throttledRender.cancel(); off(); container.removeEventListener('click', onClick); } };
}

// ---------------------------------------------------------------------------
// 8. DES <GO> — Security Description & QuickTrade Risk Cap Preview
// ---------------------------------------------------------------------------
function mountDesPanel(container, panel) {
  function render() {
    const m = markets.get(panel.sec);
    const lim = qtApi.config?.limits || {};
    const eq = num(qtApi.status?.equity_usd, num(qtApi.config?.rules?.initial_balance_usd, 5000));
    const isMajor = panel.sec === 'BTC' || panel.sec === 'ETH';
    const qtLev = isMajor ? num(lim.max_leverage_btc_eth, 3) : num(lim.max_leverage_other_crypto, 2);

    container.innerHTML = `
      <div class="sec-hdr">
        <span>SECURITY DESCRIPTION — ${esc(panel.sec)} PERP (HYPERLIQUID MAINNET)</span>
        <span class="pill pill-cyan">${esc(m?.sector || 'PERP')} · DEX: ${esc(m?.dex || 'native')}</span>
      </div>
      ${m ? `
        <div class="kpi-grid">
          <div class="kpi-card"><div class="kpi-lbl">MID / MARK</div><div class="kpi-val amber">${fmtPrice(m.midPx)}</div><div class="kpi-sub">ORACLE ${fmtPrice(m.oraclePx)}</div></div>
          <div class="kpi-card"><div class="kpi-lbl">24H CHANGE</div><div class="kpi-val ${clsSign(m.chgPct)}">${fmtPct(m.chgPct)}</div><div class="kpi-sub">PREV ${fmtPrice(m.prevDayPx)}</div></div>
          <div class="kpi-card"><div class="kpi-lbl">24H VOLUME</div><div class="kpi-val">${fmtCompact(m.dayNtlVlm)}</div><div class="kpi-sub">OI ${fmtCompact(m.openInterestUsd)}</div></div>
          <div class="kpi-card"><div class="kpi-lbl">FUNDING (1H / APR)</div><div class="kpi-val ${clsSign(m.funding)}">${fmtFundingPct(m.funding)}</div><div class="kpi-sub">APR ${fmtPct(m.fundingApr)}</div></div>
        </div>
        <table class="dt" style="margin-bottom:8px">
          <tbody>
            <tr><td class="muted">Hyperliquid Asset Index</td><td class="num">#${m.assetIndex}</td><td class="muted">Size Decimals (truncate down)</td><td class="num">${m.szDecimals}</td></tr>
            <tr><td class="muted">Exchange Max Leverage</td><td class="num">${m.maxLeverage}x</td><td class="muted">QuickTrade LeverageCap</td><td class="num amber bold">${qtLev}x (${fmtUsd(eq * qtLev)} max notional)</td></tr>
            <tr><td class="muted">Premium vs Oracle</td><td class="num ${clsSign(m.premium)}">${(m.premium * 10000).toFixed(2)} bps</td><td class="muted">Open Interest (Base)</td><td class="num">${m.openInterest.toLocaleString('en-US', { maximumFractionDigits: 2 })}</td></tr>
          </tbody>
        </table>
      ` : `<div class="muted" style="padding:10px">Security <strong>${esc(panel.sec)}</strong> not found in loaded Mainnet universe yet.</div>`}
      <div class="btn-row">
        <button class="kbtn kbtn-amber" data-go="TRADE">TRADE TICKET</button>
        <button class="kbtn kbtn-qt" data-go="CALC">SIZING CALC</button>
        <button class="kbtn kbtn-fn" data-go="GP">CANDLE CHART</button>
        <button class="kbtn kbtn-fn" data-go="BOOK">L2 ORDERBOOK</button>
      </div>
    `;
  }

  const onClick = (e) => {
    const fn = e.target.closest('[data-go]')?.dataset.go;
    if (fn) state.setPanelFunction(panel.id, fn);
  };
  container.addEventListener('click', onClick);

  render();
  const throttledRender = throttle(render, 1000);
  const off = markets.onChange(throttledRender);
  return { dispose() { throttledRender.cancel(); off(); container.removeEventListener('click', onClick); } };
}

// ---------------------------------------------------------------------------
// 9. PORT <GO> — QuickTrade Live Positions + Public Mainnet Address Viewer
// ---------------------------------------------------------------------------
function mountPortPanel(container, panel) {
  let addr = localStorage.getItem('qt_port_addr') || '';
  let walletData = null;
  let walletErr = '';
  let loading = false;
  let disposed = false;

  container.innerHTML = `
    <div id="port-qt-body"></div>
    <div class="sec-hdr"><span>PUBLIC HYPERLIQUID MAINNET WALLET INSPECTOR (READ-ONLY)</span></div>
    <div class="ctrl-bar" style="border:1px solid var(--border);margin-bottom:6px">
      <input id="port-addr" class="qt-input" style="flex:1" placeholder="0x... Hyperliquid Mainnet address (read-only /info lookup)" value="${esc(addr)}" />
      <button id="port-load" class="kbtn kbtn-amber">INSPECT</button>
    </div>
    <div id="port-wallet-body"></div>
  `;

  const qtBody = container.querySelector('#port-qt-body');
  const addrIn = container.querySelector('#port-addr');
  const loadBtn = container.querySelector('#port-load');
  const walletBody = container.querySelector('#port-wallet-body');

  function renderQt() {
    if (disposed) return;
    const qtPos = qtApi.status?.open_positions || [];
    qtBody.innerHTML = `
      <div class="sec-hdr"><span>QUICKTRADE C++20 ENGINE POSITIONS (${qtPos.length})</span><span>EQ ${fmtUsd(qtApi.status?.equity_usd)}</span></div>
      <table class="dt" style="margin-bottom:8px">
        <thead><tr><th>ASSET</th><th>SIDE</th><th class="num">QTY</th><th class="num">ENTRY</th><th class="num">MARK</th><th class="num">STOP</th><th class="num">uPNL</th><th class="num">ACT</th></tr></thead>
        <tbody>
          ${qtPos.length ? qtPos.map((p) => `
            <tr class="clickable" data-coin="${esc(p.asset)}">
              <td class="amber bold">${esc(p.asset)}</td>
              <td class="${p.side === 'long' ? 'up' : 'dn'} bold">${esc(String(p.side).toUpperCase())}</td>
              <td class="num">${esc(p.qty)}</td>
              <td class="num">${fmtPrice(p.entry_usd)}</td>
              <td class="num">${fmtPrice(p.mark_usd)}</td>
              <td class="num">${p.stop_usd > 0 ? fmtPrice(p.stop_usd) : '—'}${p.breakeven_armed ? ' <span class="up">BE</span>' : ''}</td>
              <td class="num ${clsSign(p.upnl_usd)} bold">${fmtUsd(p.upnl_usd, true)}</td>
              <td class="num"><button class="panel-btn" data-port-close="${esc(p.asset)}">CLOSE</button></td>
            </tr>
          `).join('') : `<tr><td colspan="8" class="muted">No active QuickTrade positions</td></tr>`}
        </tbody>
      </table>
    `;
  }

  function renderWallet() {
    if (disposed) return;
    loadBtn.disabled = loading;
    loadBtn.textContent = loading ? 'LOADING...' : 'INSPECT';
    const ms = walletData?.state?.marginSummary;
    const ap = (walletData?.state?.assetPositions || []).filter((x) => Number(x?.position?.szi || 0) !== 0);
    walletBody.innerHTML = `
      ${walletErr ? `<div class="dn" style="margin-bottom:6px">${esc(walletErr)}</div>` : ''}
      ${ms ? `
        <div class="kpi-grid">
          <div class="kpi-card"><div class="kpi-lbl">ACCOUNT VALUE</div><div class="kpi-val">${fmtUsd(ms.accountValue)}</div></div>
          <div class="kpi-card"><div class="kpi-lbl">TOTAL NOTIONAL</div><div class="kpi-val">${fmtUsd(ms.totalNtlPos)}</div></div>
          <div class="kpi-card"><div class="kpi-lbl">MARGIN USED</div><div class="kpi-val amber">${fmtUsd(ms.totalMarginUsed)}</div></div>
          <div class="kpi-card"><div class="kpi-lbl">OPEN ORDERS</div><div class="kpi-val cyan">${walletData.orders.length}</div></div>
        </div>
        <table class="dt">
          <thead><tr><th>COIN</th><th class="num">SIZE</th><th class="num">ENTRY</th><th class="num">VALUE</th><th class="num">uPNL</th><th class="num">LIQ PX</th></tr></thead>
          <tbody>
            ${ap.length ? ap.map(({ position: p }) => {
              const sz = Number(p.szi);
              const upnl = Number(p.unrealizedPnl);
              return `
                <tr class="clickable" data-coin="${esc(p.coin)}">
                  <td class="amber bold">${esc(p.coin)}</td>
                  <td class="num ${sz >= 0 ? 'up' : 'dn'} bold">${sz}</td>
                  <td class="num">${fmtPrice(p.entryPx)}</td>
                  <td class="num">${fmtUsd(p.positionValue)}</td>
                  <td class="num ${clsSign(upnl)} bold">${fmtUsd(upnl, true)}</td>
                  <td class="num dn">${p.liquidationPx ? fmtPrice(p.liquidationPx) : '—'}</td>
                </tr>
              `;
            }).join('') : `<tr><td colspan="6" class="muted">Wallet has no open perp positions</td></tr>`}
          </tbody>
        </table>
      ` : ''}
    `;
  }

  async function lookup() {
    addr = addrIn.value.trim();
    if (!addr || !addr.startsWith('0x') || addr.length < 40) {
      walletErr = 'Enter a valid 0x... Hyperliquid Mainnet address';
      renderWallet();
      return;
    }
    localStorage.setItem('qt_port_addr', addr);
    loading = true;
    walletErr = '';
    renderWallet();
    try {
      const res = await fetchPublicWallet(addr);
      if (disposed) return;
      walletData = res;
    } catch (err) {
      if (disposed) return;
      walletErr = err.message || 'Lookup failed';
      walletData = null;
    } finally {
      if (!disposed) {
        loading = false;
        renderWallet();
      }
    }
  }

  loadBtn.addEventListener('click', lookup);
  addrIn.addEventListener('keydown', (e) => { if (e.key === 'Enter') lookup(); });

  const onClick = async (e) => {
    const closeCoin = e.target.closest('[data-port-close]')?.dataset.portClose;
    if (closeCoin) {
      e.stopPropagation();
      await qtApi.closePosition(closeCoin);
      return;
    }
    const row = e.target.closest('tr[data-coin]');
    if (row) state.setPanelSecurity(panel.id, row.dataset.coin);
  };
  container.addEventListener('click', onClick);

  renderQt();
  renderWallet();
  const off = qtApi.on('status', renderQt);
  return { dispose() { disposed = true; off(); container.removeEventListener('click', onClick); } };
}

// ---------------------------------------------------------------------------
// 10. W <GO> — Live Watchlist
// ---------------------------------------------------------------------------
function mountWatchPanel(container, panel) {
  container.innerHTML = `
    <div class="ctrl-bar" style="border:1px solid var(--border);margin-bottom:6px">
      <input id="w-add-in" class="qt-input" placeholder="Add coin (e.g. HYPE, kPEPE, xyz:NVDA)" style="width:220px" />
      <button id="w-add-btn" class="kbtn kbtn-amber">ADD</button>
    </div>
    <div id="w-body"></div>
  `;
  const addIn = container.querySelector('#w-add-in');
  const addBtn = container.querySelector('#w-add-btn');
  const bodyEl = container.querySelector('#w-body');

  function renderBody() {
    bodyEl.innerHTML = `
      <table class="dt">
        <thead><tr><th>TICKER</th><th>SECT</th><th class="num">LAST</th><th class="num">24H %</th><th class="num">VOL</th><th class="num">1H FUND</th><th></th></tr></thead>
        <tbody>
          ${state.watchlist.map((c) => {
            const m = markets.get(c);
            return `
              <tr class="clickable" data-coin="${esc(m?.coin || c)}">
                <td class="amber bold">${esc(m?.coin || c)}</td>
                <td class="muted">${esc(m?.sector || '—')}</td>
                <td class="num bold">${m ? fmtPrice(m.midPx) : '—'}</td>
                <td class="num ${m ? clsSign(m.chgPct) : 'muted'} bold">${m ? fmtPct(m.chgPct) : '—'}</td>
                <td class="num muted">${m ? fmtCompact(m.dayNtlVlm) : '—'}</td>
                <td class="num ${m ? clsSign(m.funding) : 'muted'}">${m ? fmtFundingPct(m.funding) : '—'}</td>
                <td class="num"><button class="panel-btn" data-rm="${esc(c)}">X</button></td>
              </tr>
            `;
          }).join('')}
        </tbody>
      </table>
    `;
  }

  const doAdd = () => {
    const v = addIn.value.trim();
    if (v) {
      state.toggleWatch(normalizeCoin(v));
      addIn.value = '';
    }
  };
  addBtn.addEventListener('click', doAdd);
  addIn.addEventListener('keydown', (e) => { if (e.key === 'Enter') doAdd(); });

  const onClick = (e) => {
    const rm = e.target.closest('[data-rm]')?.dataset.rm;
    if (rm) { e.stopPropagation(); state.toggleWatch(rm); return; }
    const row = e.target.closest('tr[data-coin]');
    if (row) state.setPanelSecurity(panel.id, row.dataset.coin);
  };
  container.addEventListener('click', onClick);

  renderBody();
  const throttledRender = throttle(renderBody, 800);
  const offM = markets.onChange(throttledRender);
  const offW = state.on('watchlist', renderBody);
  return { dispose() { throttledRender.cancel(); offM(); offW(); container.removeEventListener('click', onClick); } };
}

// ---------------------------------------------------------------------------
// 11. ALRT <GO> — Live Mainnet Price Alerts
// ---------------------------------------------------------------------------
function mountAlertPanel(container, panel) {
  const refPx = markets.getPrice(panel.sec) || '';
  container.innerHTML = `
    <div class="ctrl-bar" style="border:1px solid var(--border);margin-bottom:6px">
      <input id="al-coin" class="qt-input" style="width:82px" value="${esc(panel.sec)}" />
      <select id="al-op" class="qt-select"><option value=">=">&gt;=</option><option value="<=">&lt;=</option></select>
      <input id="al-px" class="qt-input" type="number" step="any" style="width:100px" value="${esc(refPx)}" placeholder="Target price" />
      <button id="al-add" class="kbtn kbtn-amber">SET ALERT</button>
    </div>
    <div id="al-body"></div>
  `;

  const coinIn = container.querySelector('#al-coin');
  const opSel = container.querySelector('#al-op');
  const pxIn = container.querySelector('#al-px');
  const addBtn = container.querySelector('#al-add');
  const bodyEl = container.querySelector('#al-body');

  function renderBody() {
    bodyEl.innerHTML = `
      <table class="dt">
        <thead><tr><th>COIN</th><th>CONDITION</th><th class="num">LIVE PX</th><th>STATUS</th><th></th></tr></thead>
        <tbody>
          ${state.alerts.length ? state.alerts.map((a) => {
            const px = markets.getPrice(a.coin);
            return `
              <tr class="clickable" data-coin="${esc(a.coin)}">
                <td class="amber bold">${esc(a.coin)}</td>
                <td class="mono">${esc(a.op)} ${fmtPrice(a.price)}</td>
                <td class="num">${fmtPrice(px)}</td>
                <td>${a.triggered ? `<span class="pill pill-ok">HIT @ ${fmtPrice(a.triggeredPx)} (${fmtTimeUtc(a.triggeredAt)})</span>` : `<span class="pill pill-muted">ARMED</span>`}</td>
                <td class="num"><button class="panel-btn" data-del="${esc(a.id)}">X</button></td>
              </tr>
            `;
          }).join('') : `<tr><td colspan="5" class="muted">No alerts armed. Evaluated locally on live Mainnet WS ticks.</td></tr>`}
        </tbody>
      </table>
    `;
  }

  addBtn.addEventListener('click', () => {
    const c = coinIn.value.trim();
    const op = opSel.value;
    const px = Number(pxIn.value);
    if (c && px > 0) state.addAlert(c, op, px);
  });

  const onClick = (e) => {
    const del = e.target.closest('[data-del]')?.dataset.del;
    if (del) { e.stopPropagation(); state.removeAlert(del); return; }
    const row = e.target.closest('tr[data-coin]');
    if (row) state.setPanelSecurity(panel.id, row.dataset.coin);
  };
  container.addEventListener('click', onClick);

  renderBody();
  const throttledRender = throttle(renderBody, 1200);
  const offM = markets.onChange(throttledRender);
  const offA = state.on('alerts', renderBody);
  return { dispose() { throttledRender.cancel(); offM(); offA(); container.removeEventListener('click', onClick); } };
}

// ---------------------------------------------------------------------------
// 12. CORR <GO> — Live Mainnet Return Correlation & Realized Volatility Matrix
// ---------------------------------------------------------------------------
function mountCorrPanel(container, panel) {
  let basket = 'BTC,ETH,SOL,HYPE,ARB,DOGE,SUI,AVAX';
  let interval = '1h';
  let loading = false;
  let runSeq = 0;
  let matrix = null;
  let errMsg = '';
  let disposed = false;

  container.innerHTML = `
    <div class="ctrl-bar" style="border:1px solid var(--border);margin-bottom:6px">
      <label class="muted">BASKET</label>
      <input id="corr-coins" class="qt-input" style="flex:1;min-width:170px" value="${esc(basket)}" />
      <select id="corr-iv" class="qt-select">
        <option value="15m">15m (72b)</option>
        <option value="1h" selected>1h (72b)</option>
        <option value="4h">4h (72b)</option>
      </select>
      <button id="corr-run" class="kbtn kbtn-amber">COMPUTE</button>
    </div>
    <div id="corr-body"></div>
  `;

  const coinsIn = container.querySelector('#corr-coins');
  const ivSel = container.querySelector('#corr-iv');
  const runBtn = container.querySelector('#corr-run');
  const bodyEl = container.querySelector('#corr-body');

  function corrBg(r, diag) {
    if (diag) return '#1c2436';
    if (r === null || !Number.isFinite(r)) return '#090b10';
    if (r >= 0.75) return 'rgba(255, 67, 61, 0.42)';
    if (r >= 0.45) return 'rgba(255, 160, 40, 0.28)';
    if (r <= -0.35) return 'rgba(86, 200, 255, 0.30)';
    return '#090b10';
  }

  function renderBody() {
    if (disposed) return;
    runBtn.disabled = loading;
    runBtn.textContent = loading ? 'FETCHING...' : 'COMPUTE';
    if (errMsg) {
      bodyEl.innerHTML = `<div class="dn">${esc(errMsg)}</div>`;
      return;
    }
    if (!matrix) {
      bodyEl.innerHTML = `<div class="muted" style="padding:10px">Fetching live Hyperliquid Mainnet candles for correlation &amp; volatility analysis...</div>`;
      return;
    }
    const { coins, corr, annVol } = matrix;
    bodyEl.innerHTML = `
      <div class="sec-hdr"><span>MAINNET LOG-RETURN CORRELATION MATRIX (${esc(interval)}, 72 BARS)</span><span class="dn">RED &gt;= 0.75 = CORRELATED OPEN HEAT RISK</span></div>
      <table class="dt" style="margin-bottom:8px">
        <thead>
          <tr>
            <th>COIN</th>
            <th class="num">ANN VOL</th>
            ${coins.map((c) => `<th class="num">${esc(c)}</th>`).join('')}
          </tr>
        </thead>
        <tbody>
          ${coins.map((c, i) => `
            <tr class="clickable" data-coin="${esc(c)}">
              <td class="amber bold">${esc(c)}</td>
              <td class="num cyan bold">${annVol[i].toFixed(0)}%</td>
              ${coins.map((_, j) => {
                const v = corr[i][j];
                return `<td class="num mono ${v === null ? 'muted' : ''}" style="background:${corrBg(v, i === j)}">${v === null ? '—' : v.toFixed(2)}</td>`;
              }).join('')}
            </tr>
          `).join('')}
        </tbody>
      </table>
    `;
  }

  async function compute() {
    if (loading) return;
    const seq = ++runSeq;
    basket = coinsIn.value.trim() || 'BTC,ETH,SOL,HYPE';
    interval = ivSel.value || '1h';
    const reqCoins = [...new Set(basket.split(',').map((s) => normalizeCoin(s)).filter(Boolean))].slice(0, 10);
    if (reqCoins.length < 2) {
      errMsg = 'Enter at least 2 comma-separated Mainnet coins';
      renderBody();
      return;
    }
    loading = true;
    errMsg = '';
    renderBody();
    try {
      const series = await Promise.all(
        reqCoins.map(async (coin) => {
          try {
            const bars = await fetchCandles(coin, interval, 72);
            const rets = new Map();
            for (let i = 1; i < bars.length; i++) {
              if (bars[i - 1].c > 0 && bars[i].c > 0) {
                rets.set(bars[i].t, Math.log(bars[i].c / bars[i - 1].c));
              }
            }
            return { coin, rets };
          } catch (_) {
            return { coin, rets: new Map() };
          }
        })
      );
      if (disposed || seq !== runSeq) return;

      const valid = series.filter((s) => s.rets.size >= 10);
      if (valid.length < 2) {
        errMsg = 'Could not load enough Mainnet candles for selected basket';
        return;
      }

      const barsPerYear = interval === '15m' ? 35040 : interval === '4h' ? 2190 : 8760;
      const n = valid.length;
      const corr = Array.from({ length: n }, () => new Array(n).fill(null));
      const annVol = new Array(n).fill(0);

      for (let i = 0; i < n; i++) {
        const vals = Array.from(valid[i].rets.values());
        const mean = vals.reduce((a, b) => a + b, 0) / vals.length;
        const variance = vals.reduce((a, b) => a + (b - mean) * (b - mean), 0) / Math.max(1, vals.length - 1);
        annVol[i] = Math.sqrt(variance * barsPerYear) * 100;
        corr[i][i] = 1;
        for (let j = i + 1; j < n; j++) {
          const xs = [], ys = [];
          for (const [ts, rv] of valid[i].rets.entries()) {
            if (valid[j].rets.has(ts)) {
              xs.push(rv);
              ys.push(valid[j].rets.get(ts));
            }
          }
          let r = null;
          if (xs.length >= 5) {
            const mx = xs.reduce((a, b) => a + b, 0) / xs.length;
            const my = ys.reduce((a, b) => a + b, 0) / ys.length;
            let cov = 0, vx = 0, vy = 0;
            for (let k = 0; k < xs.length; k++) {
              const dx = xs[k] - mx, dy = ys[k] - my;
              cov += dx * dy;
              vx += dx * dx;
              vy += dy * dy;
            }
            const denom = Math.sqrt(vx) * Math.sqrt(vy);
            r = denom > 0 ? Math.max(-1, Math.min(1, cov / denom)) : 0;
          }
          corr[i][j] = r;
          corr[j][i] = r;
        }
      }
      matrix = { coins: valid.map((v) => v.coin), corr, annVol };
    } catch (err) {
      if (!disposed && seq === runSeq) errMsg = err.message || 'Correlation fetch failed';
    } finally {
      if (!disposed && seq === runSeq) {
        loading = false;
        renderBody();
      }
    }
  }

  runBtn.addEventListener('click', compute);
  coinsIn.addEventListener('keydown', (e) => { if (e.key === 'Enter') compute(); });
  const onClick = (e) => {
    const row = e.target.closest('tr[data-coin]');
    if (row) state.setPanelSecurity(panel.id, row.dataset.coin);
  };
  container.addEventListener('click', onClick);

  compute();
  return { dispose() { disposed = true; container.removeEventListener('click', onClick); } };
}

// ---------------------------------------------------------------------------
// Entry Point called from app.js
// ---------------------------------------------------------------------------
export async function initMarketPlane({ registerPanel, updateFeedBadge, updateTickerTape }) {
  registerPanel('MON', mountMonPanel);
  registerPanel('GP', mountGpPanel);
  registerPanel('BOOK', mountBookPanel);
  registerPanel('FUND', mountFundPanel);
  registerPanel('MOST', mountMostPanel);
  registerPanel('IMAP', mountImapPanel);
  registerPanel('EQS', mountEqsPanel);
  registerPanel('DES', mountDesPanel);
  registerPanel('PORT', mountPortPanel);
  registerPanel('CORR', mountCorrPanel);
  registerPanel('W', mountWatchPanel);
  registerPanel('ALRT', mountAlertPanel);

  setMarketSearchProvider((q, lim) => markets.search(q, lim));
  setLivePriceResolver((coin) => markets.getPrice(coin));

  hlWs.onStatus((connected, detail) => {
    const sub = connected && markets.list.length ? `${markets.list.length} PERPS` : detail;
    updateFeedBadge(connected, sub);
  });

  markets.onChange(() => {
    if (hlWs.connected && markets.list.length) {
      updateFeedBadge(true, `${markets.list.length} PERPS`);
    }
  });

  // Start Mainnet universe + WS non-blocking so shell paints instantaneously
  markets.start(updateTickerTape);
}
