// High-DPI Bloomberg GP Candlestick Chart with MA/BOLL/RSI + Live QuickTrade Entry/SL/BE Overlays.

import { fmtCompact, fmtPrice, fmtUsd } from './utils.js';

function calcSMA(arr, period) {
  const out = new Array(arr.length).fill(null);
  let sum = 0;
  for (let i = 0; i < arr.length; i++) {
    sum += arr[i];
    if (i >= period) sum -= arr[i - period];
    if (i >= period - 1) out[i] = sum / period;
  }
  return out;
}

function calcBollinger(closes, period = 20, mult = 2) {
  const mid = calcSMA(closes, period);
  const upper = new Array(closes.length).fill(null);
  const lower = new Array(closes.length).fill(null);
  for (let i = period - 1; i < closes.length; i++) {
    let sq = 0;
    for (let j = i - period + 1; j <= i; j++) {
      const d = closes[j] - mid[i];
      sq += d * d;
    }
    const sd = Math.sqrt(sq / period);
    upper[i] = mid[i] + mult * sd;
    lower[i] = mid[i] - mult * sd;
  }
  return { mid, upper, lower };
}

function calcRSI(closes, period = 14) {
  const out = new Array(closes.length).fill(null);
  if (closes.length <= period) return out;
  let gain = 0, loss = 0;
  for (let i = 1; i <= period; i++) {
    const diff = closes[i] - closes[i - 1];
    if (diff >= 0) gain += diff;
    else loss -= diff;
  }
  let avgG = gain / period;
  let avgL = loss / period;
  out[period] = (avgG === 0 && avgL === 0) ? 50 : (avgL === 0 ? 100 : 100 - 100 / (1 + avgG / avgL));
  for (let i = period + 1; i < closes.length; i++) {
    const diff = closes[i] - closes[i - 1];
    avgG = (avgG * (period - 1) + (diff > 0 ? diff : 0)) / period;
    avgL = (avgL * (period - 1) + (diff < 0 ? -diff : 0)) / period;
    out[i] = (avgG === 0 && avgL === 0) ? 50 : (avgL === 0 ? 100 : 100 - 100 / (1 + avgG / avgL));
  }
  return out;
}

export class CandleChart {
  constructor(canvas, hudEl) {
    this.canvas = canvas;
    this.hudEl = hudEl;
    this.ctx = canvas.getContext('2d');
    this.candles = [];
    this.opts = { style: 'candles', ma: true, boll: false, rsi: false };
    this.qtPosition = null;
    this.hoverIdx = -1;
    this.hoverY = -1;

    this._onMove = (e) => {
      const r = this.canvas.getBoundingClientRect();
      const x = e.clientX - r.left;
      const y = e.clientY - r.top;
      this.hoverY = y;
      this._pickHover(x, r.width);
      this.draw();
    };
    this._onLeave = () => {
      this.hoverIdx = -1;
      this.hoverY = -1;
      this.draw();
    };
    canvas.addEventListener('mousemove', this._onMove);
    canvas.addEventListener('mouseleave', this._onLeave);
    this._ro = new ResizeObserver(() => this.draw());
    this._ro.observe(canvas.parentElement);
  }

  dispose() {
    this.canvas.removeEventListener('mousemove', this._onMove);
    this.canvas.removeEventListener('mouseleave', this._onLeave);
    this._ro.disconnect();
  }

  setData(candles) {
    this.candles = Array.isArray(candles) ? candles.map((c) => ({ ...c })) : [];
    if (this.hoverIdx >= this.candles.length) {
      this.hoverIdx = -1;
    }
    this.draw();
  }

  setOptions(opts) {
    this.opts = { ...this.opts, ...opts };
    this.draw();
  }

  setQtPosition(pos) {
    this.qtPosition = pos || null;
    this.draw();
  }

  updateLivePrice(px) {
    if (!(px > 0) || !this.candles.length) return;
    const last = this.candles[this.candles.length - 1];
    last.c = px;
    if (px > last.h) last.h = px;
    if (px < last.l) last.l = px;
    this.draw();
  }

  _pickHover(mouseX, W) {
    const padL = 8, padR = 68;
    const plotW = Math.max(1, W - padL - padR);
    const n = this.candles.length;
    if (!n || mouseX < padL || mouseX > W - padR) {
      this.hoverIdx = -1;
      return;
    }
    const idx = Math.floor(((mouseX - padL) / plotW) * n);
    this.hoverIdx = Math.max(0, Math.min(n - 1, idx));
  }

  draw() {
    const rect = this.canvas.parentElement?.getBoundingClientRect();
    if (!rect || rect.width < 20 || rect.height < 20) return;
    const dpr = Math.min(window.devicePixelRatio || 1, 2);
    const W = Math.floor(rect.width);
    const H = Math.floor(rect.height);
    if (this.canvas.width !== W * dpr || this.canvas.height !== H * dpr) {
      this.canvas.width = W * dpr;
      this.canvas.height = H * dpr;
    }
    const ctx = this.ctx;
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);

    ctx.fillStyle = '#020306';
    ctx.fillRect(0, 0, W, H);

    const data = this.candles;
    if (!data.length) {
      ctx.fillStyle = '#788296';
      ctx.font = '11px monospace';
      ctx.fillText('Loading Hyperliquid Mainnet candles...', 12, 24);
      return;
    }

    const padL = 8, padR = 68, padT = 10, padB = 18;
    const showRsi = Boolean(this.opts.rsi) && H > 200;
    const rsiH = showRsi ? Math.floor(H * 0.22) : 0;
    const volH = Math.floor((H - padT - padB - rsiH) * 0.16);
    const mainH = Math.max(60, H - padT - padB - rsiH - volH - (showRsi ? 8 : 2));
    const volTop = padT + mainH + 2;
    const rsiTop = volTop + volH + 6;
    const plotW = Math.max(40, W - padL - padR);

    const closes = data.map((d) => d.c);
    let minP = Infinity, maxP = -Infinity, maxV = 0;
    for (const d of data) {
      if (d.l < minP) minP = d.l;
      if (d.h > maxP) maxP = d.h;
      if (d.v > maxV) maxV = d.v;
    }
    // Include active QuickTrade entry/stop levels in price scale if close enough (within 25%)
    const pos = this.qtPosition;
    if (pos) {
      for (const lv of [pos.entry_usd, pos.stop_usd]) {
        if (lv > 0 && lv > minP * 0.75 && lv < maxP * 1.25) {
          if (lv < minP) minP = lv;
          if (lv > maxP) maxP = lv;
        }
      }
    }
    const padP = Math.max((maxP - minP) * 0.06, maxP * 0.0005);
    minP -= padP;
    maxP += padP;
    const spanP = Math.max(1e-9, maxP - minP);

    const stepX = plotW / data.length;
    const xOf = (i) => padL + (i + 0.5) * stepX;
    const yOf = (p) => padT + ((maxP - p) / spanP) * mainH;

    // Price grid + right Y-axis labels
    ctx.strokeStyle = '#121622';
    ctx.lineWidth = 1;
    ctx.fillStyle = '#788296';
    ctx.font = '10px monospace';
    for (let g = 0; g <= 4; g++) {
      const y = padT + (mainH * g) / 4;
      const pv = maxP - (spanP * g) / 4;
      ctx.beginPath();
      ctx.moveTo(padL, y);
      ctx.lineTo(W - padR, y);
      ctx.stroke();
      ctx.fillText(fmtPrice(pv), W - padR + 4, y + 3);
    }

    // Bollinger Bands
    if (this.opts.boll) {
      const bb = calcBollinger(closes, 20, 2);
      ctx.fillStyle = 'rgba(86, 200, 255, 0.06)';
      ctx.beginPath();
      let started = false;
      for (let i = 0; i < data.length; i++) {
        if (bb.upper[i] == null) continue;
        if (!started) { ctx.moveTo(xOf(i), yOf(bb.upper[i])); started = true; }
        else ctx.lineTo(xOf(i), yOf(bb.upper[i]));
      }
      for (let i = data.length - 1; i >= 0; i--) {
        if (bb.lower[i] == null) continue;
        ctx.lineTo(xOf(i), yOf(bb.lower[i]));
      }
      ctx.closePath();
      ctx.fill();
      this._drawLine(bb.upper, xOf, yOf, 'rgba(86, 200, 255, 0.55)', 1);
      this._drawLine(bb.lower, xOf, yOf, 'rgba(86, 200, 255, 0.55)', 1);
    }

    // Candles / Bars / Line
    const cw = Math.max(1.5, Math.min(10, stepX * 0.7));
    if (this.opts.style === 'line') {
      this._drawLine(closes, xOf, yOf, '#ffa028', 1.6);
    } else {
      for (let i = 0; i < data.length; i++) {
        const d = data[i];
        const x = xOf(i);
        const up = d.c >= d.o;
        const col = up ? '#4af6c3' : '#ff433d';
        ctx.strokeStyle = col;
        ctx.fillStyle = col;
        ctx.lineWidth = 1;

        // Wick
        ctx.beginPath();
        ctx.moveTo(x, yOf(d.h));
        ctx.lineTo(x, yOf(d.l));
        ctx.stroke();

        if (this.opts.style === 'bars') {
          ctx.beginPath();
          ctx.moveTo(x - cw / 2, yOf(d.o));
          ctx.lineTo(x, yOf(d.o));
          ctx.moveTo(x, yOf(d.c));
          ctx.lineTo(x + cw / 2, yOf(d.c));
          ctx.stroke();
        } else {
          const y1 = yOf(d.o);
          const y2 = yOf(d.c);
          const top = Math.min(y1, y2);
          const bh = Math.max(1, Math.abs(y2 - y1));
          ctx.fillRect(x - cw / 2, top, cw, bh);
        }
      }
    }

    // Moving Averages MA20 (amber) & MA50 (cyan)
    if (this.opts.ma) {
      this._drawLine(calcSMA(closes, 20), xOf, yOf, '#ffa028', 1.2);
      this._drawLine(calcSMA(closes, 50), xOf, yOf, '#56c8ff', 1.2);
    }

    // Volume histogram
    if (maxV > 0) {
      for (let i = 0; i < data.length; i++) {
        const d = data[i];
        const vh = (d.v / maxV) * (volH - 2);
        ctx.fillStyle = d.c >= d.o ? 'rgba(74, 246, 195, 0.32)' : 'rgba(255, 67, 61, 0.32)';
        ctx.fillRect(xOf(i) - cw / 2, volTop + volH - vh, cw, vh);
      }
    }

    // RSI(14) subpane
    if (showRsi) {
      const rsi = calcRSI(closes, 14);
      ctx.strokeStyle = '#1b2233';
      ctx.beginPath();
      ctx.moveTo(padL, rsiTop);
      ctx.lineTo(W - padR, rsiTop);
      ctx.stroke();
      const yR = (v) => rsiTop + ((100 - v) / 100) * rsiH;
      ctx.save();
      ctx.setLineDash([3, 3]);
      ctx.strokeStyle = '#394359';
      for (const lv of [70, 30]) {
        ctx.beginPath();
        ctx.moveTo(padL, yR(lv));
        ctx.lineTo(W - padR, yR(lv));
        ctx.stroke();
        ctx.fillStyle = '#788296';
        ctx.fillText(String(lv), W - padR + 4, yR(lv) + 3);
      }
      ctx.restore();
      this._drawLine(rsi, xOf, yR, '#b983ff', 1.3);
      ctx.fillStyle = '#b983ff';
      ctx.fillText('RSI(14)', padL + 4, rsiTop + 10);
    }

    // Last price dashed line + right-axis pill
    const last = data[data.length - 1];
    this._drawPriceTag(last.c, yOf(last.c), padL, W - padR, last.c >= last.o ? '#4af6c3' : '#ff433d', '#000', '');

    // QuickTrade Native Position Overlays (Entry + Stop-Loss / Breakeven-Locked Trailing Stop)
    if (pos) {
      if (pos.entry_usd > 0 && pos.entry_usd >= minP && pos.entry_usd <= maxP) {
        const lbl = `QT ${String(pos.side || '').toUpperCase()} ENTRY ${fmtUsd(pos.upnl_usd, true)}`;
        this._drawPriceTag(pos.entry_usd, yOf(pos.entry_usd), padL, W - padR, '#56c8ff', '#000', lbl);
      }
      if (pos.stop_usd > 0 && pos.stop_usd >= minP && pos.stop_usd <= maxP) {
        const col = pos.breakeven_armed ? '#4af6c3' : '#ff433d';
        const lbl = pos.breakeven_armed
          ? `QT TRAIL STOP [BE LOCKED]`
          : `QT PROTECTIVE STOP (HEAT ${fmtUsd(pos.open_heat_usd)})`;
        this._drawPriceTag(pos.stop_usd, yOf(pos.stop_usd), padL, W - padR, col, '#000', lbl);
      }
    }

    // Time X-axis labels
    ctx.fillStyle = '#788296';
    ctx.font = '10px monospace';
    const xTicks = Math.min(data.length, 6, Math.max(1, Math.floor(plotW / 85)));
    for (let k = 0; k < xTicks; k++) {
      const idx = xTicks === 1 ? 0 : Math.floor((k / (xTicks - 1)) * (data.length - 1));
      const d = new Date(data[idx].t);
      if (!Number.isFinite(d.getTime())) continue;
      const label = `${String(d.getUTCMonth() + 1).padStart(2, '0')}/${String(d.getUTCDate()).padStart(2, '0')} ${d.toISOString().slice(11, 16)}`;
      ctx.fillText(label, Math.max(padL, xOf(idx) - 28), H - 4);
    }

    // Crosshair + OHLCV HUD
    const focusIdx = (this.hoverIdx >= 0 && this.hoverIdx < data.length) ? this.hoverIdx : data.length - 1;
    const fc = data[focusIdx];
    if (this.hoverIdx >= 0 && this.hoverIdx < data.length) {
      const cx = xOf(focusIdx);
      ctx.save();
      ctx.setLineDash([3, 3]);
      ctx.strokeStyle = 'rgba(255, 160, 40, 0.55)';
      ctx.beginPath();
      ctx.moveTo(cx, padT);
      ctx.lineTo(cx, padT + mainH + volH);
      if (this.hoverY >= padT && this.hoverY <= padT + mainH) {
        ctx.moveTo(padL, this.hoverY);
        ctx.lineTo(W - padR, this.hoverY);
      }
      ctx.stroke();
      ctx.restore();
    }

    if (this.hudEl && fc) {
      const pct = fc.o > 0 ? ((fc.c - fc.o) / fc.o) * 100 : 0;
      const cls = pct >= 0 ? 'up' : 'dn';
      const dt = new Date(fc.t);
      const ts = Number.isFinite(dt.getTime()) ? dt.toISOString().slice(5, 16).replace('T', ' ') : '--/-- --:--';
      this.hudEl.innerHTML = `
        <span class="muted">${ts}Z</span>
        <span>O <strong>${fmtPrice(fc.o)}</strong></span>
        <span>H <strong class="up">${fmtPrice(fc.h)}</strong></span>
        <span>L <strong class="dn">${fmtPrice(fc.l)}</strong></span>
        <span>C <strong class="${cls}">${fmtPrice(fc.c)}</strong></span>
        <span class="${cls}">(${pct >= 0 ? '+' : ''}${pct.toFixed(2)}%)</span>
        <span class="muted">V ${fmtCompact(fc.v * fc.c)}</span>
      `;
    }
  }

  _drawLine(series, xOf, yOf, color, width) {
    const ctx = this.ctx;
    ctx.strokeStyle = color;
    ctx.lineWidth = width;
    ctx.beginPath();
    let started = false;
    for (let i = 0; i < series.length; i++) {
      const v = series[i];
      if (v == null || !Number.isFinite(v)) { started = false; continue; }
      if (!started) { ctx.moveTo(xOf(i), yOf(v)); started = true; }
      else ctx.lineTo(xOf(i), yOf(v));
    }
    ctx.stroke();
  }

  _drawPriceTag(price, y, x1, x2, bg, fg, banner) {
    const ctx = this.ctx;
    ctx.save();
    ctx.setLineDash([4, 3]);
    ctx.strokeStyle = bg;
    ctx.lineWidth = 1.2;
    ctx.beginPath();
    ctx.moveTo(x1, y);
    ctx.lineTo(x2, y);
    ctx.stroke();
    ctx.restore();

    if (banner) {
      ctx.font = 'bold 10px monospace';
      const tw = ctx.measureText(banner).width + 8;
      ctx.fillStyle = bg;
      ctx.fillRect(x1 + 4, y - 13, tw, 13);
      ctx.fillStyle = fg;
      ctx.fillText(banner, x1 + 8, y - 3);
    }

    const txt = fmtPrice(price);
    ctx.font = 'bold 10px monospace';
    ctx.fillStyle = bg;
    ctx.fillRect(x2 + 1, y - 7, 65, 14);
    ctx.fillStyle = fg;
    ctx.fillText(txt, x2 + 4, y + 3);
  }
}
