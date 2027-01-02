#include "historical_feeder.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <string_view>

namespace quicktrade::backtest {

namespace {

// Strict fast signed 64-bit decimal parser matching std::from_chars semantics
// (exact full-span match, no leading whitespace, overflow-safe for valid int64).
inline bool parse_i64_exact(const char* p, const char* end, std::int64_t& out) noexcept {
  if (p >= end) return false;
  bool neg = false;
  if (*p == '-') {
    neg = true;
    ++p;
    if (p >= end) return false;
  }
  std::uint64_t v = 0;
  constexpr std::uint64_t kMaxPos = static_cast<std::uint64_t>(INT64_MAX);
  constexpr std::uint64_t kMaxNeg = kMaxPos + 1ULL;
  const std::uint64_t limit = neg ? kMaxNeg : kMaxPos;
  while (p < end) {
    const unsigned d = static_cast<unsigned>(static_cast<unsigned char>(*p)) - '0';
    if (d > 9U) return false;
    if (v > (limit - d) / 10ULL) return false;
    v = v * 10ULL + d;
    ++p;
  }
  out = neg ? static_cast<std::int64_t>(0ULL - v) : static_cast<std::int64_t>(v);
  return true;
}

}  // namespace

bool HistoricalFeeder::load(const std::string& csv_path) {
  std::ifstream f(csv_path, std::ios::binary | std::ios::ate);
  if (!f.is_open()) return false;
  const auto len = f.tellg();
  if (len <= 0) return false;
  std::string buf(static_cast<std::size_t>(len), '\0');
  f.seekg(0);
  f.read(buf.data(), len);

  ticks_.clear();
  ticks_.reserve(static_cast<std::size_t>(len) / 28);

  const char* p = buf.data();
  const char* const end = p + buf.size();

  // Skip header line using SIMD-accelerated memchr.
  if (const auto* nl = static_cast<const char*>(std::memchr(p, '\n', static_cast<std::size_t>(end - p)))) {
    p = nl + 1;
  } else {
    return false;
  }

  while (p < end) {
    while (p < end && (*p == '\r' || *p == '\n' || *p == ' ')) ++p;
    if (p >= end) break;

    const auto* nl = static_cast<const char*>(
        std::memchr(p, '\n', static_cast<std::size_t>(end - p)));
    const char* const line_end = nl ? nl : end;
    const char* const r_end =
        (line_end > p && *(line_end - 1) == '\r') ? (line_end - 1) : line_end;
    const std::size_t line_len = static_cast<std::size_t>(r_end - p);

    const auto* c1 = static_cast<const char*>(std::memchr(p, ',', line_len));
    if (c1 && c1 + 1 < r_end) {
      const auto* c2 = static_cast<const char*>(
          std::memchr(c1 + 1, ',', static_cast<std::size_t>(r_end - (c1 + 1))));
      if (c2) {
        core::Nanos ts = 0;
        core::Price px = 0;
        if (parse_i64_exact(p, c1, ts) && parse_i64_exact(c2 + 1, r_end, px)) {
          auto& t = ticks_.emplace_back();
          t.at_ns = ts;
          t.base.assign(c1 + 1, static_cast<std::size_t>(c2 - (c1 + 1)));
          t.mark_micro = px;
          t.bid_micro = px;
          t.ask_micro = px;
        }
      }
    }
    p = (line_end < end) ? (line_end + 1) : end;
  }

  if (!std::is_sorted(ticks_.begin(), ticks_.end(),
                      [](const auto& a, const auto& b) { return a.at_ns < b.at_ns; })) {
    std::sort(ticks_.begin(), ticks_.end(),
              [](const auto& a, const auto& b) { return a.at_ns < b.at_ns; });
  }
  return !ticks_.empty();
}

}  // namespace quicktrade::backtest
