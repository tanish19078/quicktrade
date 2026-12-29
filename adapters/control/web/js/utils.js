// Shared XSS-safe escaping and Bloomberg-style fixed-width numeric formatters.

const ESC_MAP = {
  '&': '&amp;',
  '<': '&lt;',
  '>': '&gt;',
  '"': '&quot;',
  "'": '&#39;',
};

export function esc(v) {
  return String(v ?? '').replace(/[&<>"']/g, (ch) => ESC_MAP[ch]);
}

export function num(v, fallback = 0) {
  const n = Number(v);
  return Number.isFinite(n) ? n : fallback;
}

export function fmtPrice(p) {
  const n = num(p, NaN);
  if (!Number.isFinite(n) || n === 0) return '—';
  const abs = Math.abs(n);
  if (abs >= 10000) return n.toLocaleString('en-US', { minimumFractionDigits: 1, maximumFractionDigits: 1 });
  if (abs >= 100) return n.toLocaleString('en-US', { minimumFractionDigits: 2, maximumFractionDigits: 2 });
  if (abs >= 1) return n.toLocaleString('en-US', { minimumFractionDigits: 4, maximumFractionDigits: 4 });
  if (abs >= 0.01) return n.toFixed(5);
  return n.toFixed(7);
}

export function fmtUsd(v, signed = false) {
  const n = num(v, 0);
  const sign = signed ? (n > 0 ? '+' : n < 0 ? '-' : '') : (n < 0 ? '-' : '');
  return `${sign}$${Math.abs(n).toLocaleString('en-US', { minimumFractionDigits: 2, maximumFractionDigits: 2 })}`;
}

export function fmtCompact(v) {
  const n = num(v, 0);
  const abs = Math.abs(n);
  const sign = n < 0 ? '-' : '';
  if (abs >= 1e9) return `${sign}$${(abs / 1e9).toFixed(2)}B`;
  if (abs >= 1e6) return `${sign}$${(abs / 1e6).toFixed(2)}M`;
  if (abs >= 1e3) return `${sign}$${(abs / 1e3).toFixed(1)}K`;
  return `${sign}$${abs.toFixed(0)}`;
}

export function fmtPct(v, signed = true) {
  const n = num(v, 0);
  const sign = signed && n > 0 ? '+' : '';
  return `${sign}${n.toFixed(2)}%`;
}

export function fmtFundingPct(hourlyRate) {
  const n = num(hourlyRate, 0) * 100;
  const sign = n > 0 ? '+' : '';
  return `${sign}${n.toFixed(4)}%`;
}

export function fmtTimeUtc(tsSec) {
  const n = Number(tsSec);
  if (!Number.isFinite(n) || n <= 0) return '--:--:--';
  const d = new Date(n * 1000);
  if (!Number.isFinite(d.getTime())) return '--:--:--';
  return d.toISOString().slice(11, 19);
}

export function clsSign(v) {
  const n = num(v, 0);
  if (n > 1e-9) return 'up';
  if (n < -1e-9) return 'dn';
  return 'muted';
}

let coinCanonicalizer = null;
export function setCoinCanonicalizer(fn) {
  coinCanonicalizer = fn;
}

export function normalizeCoin(raw) {
  const s = String(raw || '').trim();
  if (!s) return 'BTC';
  if (coinCanonicalizer) {
    const canon = coinCanonicalizer(s);
    if (canon) return canon;
  }
  // Preserve HIP-3 builder prefix casing if present (e.g. "xyz:NVDA")
  const colon = s.indexOf(':');
  if (colon > 0) {
    return `${s.slice(0, colon).toLowerCase()}:${s.slice(colon + 1).toUpperCase()}`;
  }
  // Preserve Hyperliquid k-prefixed native symbols (kPEPE, kSHIB, kBONK, kFLOKI, etc.)
  if (/^k[A-Za-z0-9]+$/.test(s) && s[0] === 'k') {
    return `k${s.slice(1).toUpperCase()}`;
  }
  return s.toUpperCase();
}
