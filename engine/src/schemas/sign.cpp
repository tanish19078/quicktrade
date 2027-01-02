#include "quicktrade/schemas/sign.h"

#include <cstdint>
#include <cstring>

#if defined(__AVX2__)
#include <immintrin.h>
#endif

#include "quicktrade/core/sha256.h"

namespace quicktrade::schemas {

namespace {

alignas(64) constexpr char kDigits200[200] = {
    '0','0','0','1','0','2','0','3','0','4','0','5','0','6','0','7','0','8','0','9',
    '1','0','1','1','1','2','1','3','1','4','1','5','1','6','1','7','1','8','1','9',
    '2','0','2','1','2','2','2','3','2','4','2','5','2','6','2','7','2','8','2','9',
    '3','0','3','1','3','2','3','3','3','4','3','5','3','6','3','7','3','8','3','9',
    '4','0','4','1','4','2','4','3','4','4','4','5','4','6','4','7','4','8','4','9',
    '5','0','5','1','5','2','5','3','5','4','5','5','5','6','5','7','5','8','5','9',
    '6','0','6','1','6','2','6','3','6','4','6','5','6','6','6','7','6','8','6','9',
    '7','0','7','1','7','2','7','3','7','4','7','5','7','6','7','7','7','8','7','9',
    '8','0','8','1','8','2','8','3','8','4','8','5','8','6','8','7','8','8','8','9',
    '9','0','9','1','9','2','9','3','9','4','9','5','9','6','9','7','9','8','9','9',
};

inline char* write_i64_fast(char* dst, std::int64_t val) noexcept {
  if (val == 0) {
    *dst++ = '0';
    return dst;
  }
  std::uint64_t u;
  if (val < 0) {
    *dst++ = '-';
    u = 0ULL - static_cast<std::uint64_t>(val);
  } else {
    u = static_cast<std::uint64_t>(val);
  }
  char tmp[24];
  char* p = tmp + sizeof(tmp);
  while (u >= 100) {
    const std::uint64_t q = u / 100;
    const std::uint64_t r = (u - q * 100) * 2;
    u = q;
    p -= 2;
    p[0] = kDigits200[r];
    p[1] = kDigits200[r + 1];
  }
  if (u >= 10) {
    const std::uint64_t r = u * 2;
    p -= 2;
    p[0] = kDigits200[r];
    p[1] = kDigits200[r + 1];
  } else {
    *--p = static_cast<char>('0' + u);
  }
  const std::size_t n = static_cast<std::size_t>((tmp + sizeof(tmp)) - p);
  std::memcpy(dst, p, n);
  return dst + n;
}

template <std::size_t N>
inline char* write_kv_sv(char* p, const char (&key_eq)[N], std::string_view val) noexcept {
  constexpr std::size_t kLen = N - 1;
  std::memcpy(p, key_eq, kLen);
  p += kLen;
  if (!val.empty()) {
    std::memcpy(p, val.data(), val.size());
    p += val.size();
  }
  *p++ = '\n';
  return p;
}

template <std::size_t N>
inline char* write_kv_i64(char* p, const char (&key_eq)[N], std::int64_t val) noexcept {
  constexpr std::size_t kLen = N - 1;
  std::memcpy(p, key_eq, kLen);
  p += kLen;
  p = write_i64_fast(p, val);
  *p++ = '\n';
  return p;
}

inline std::size_t max_canonical_bytes(const v1::OrderCommandV1& c) noexcept {
  // Exact fixed key+sep+newline overhead = 246 bytes; 9 int64 values <= 9 * 20 = 180 bytes.
  constexpr std::size_t kFixedAndIntsUpper = 448;
  return kFixedAndIntsUpper + c.command_uuid.size() + c.intent_uuid.size() +
         c.order_group_id.size() + c.entry_intent_id.size() +
         (c.stop_intent_id ? c.stop_intent_id->size() : 0) +
         (c.tp_intent_id ? c.tp_intent_id->size() : 0) + c.asset_base.size() +
         c.entry_side.size() + c.position_side.size();
}

// Writes exact canonical format into `dst` (caller ensures capacity >= max_canonical_bytes(c)).
// Fixed field order. Any change here MUST bump kVersion.
inline std::size_t format_canonical_raw(char* dst, const v1::OrderCommandV1& c) noexcept {
  char* p = dst;
  p = write_kv_i64(p, "v=", static_cast<std::int64_t>(c.v));
  p = write_kv_sv(p, "command_uuid=", c.command_uuid);
  p = write_kv_sv(p, "intent_uuid=", c.intent_uuid);
  p = write_kv_sv(p, "order_group_id=", c.order_group_id);
  p = write_kv_sv(p, "entry_intent_id=", c.entry_intent_id);
  p = write_kv_sv(p, "stop_intent_id=",
                  c.stop_intent_id ? std::string_view{*c.stop_intent_id} : std::string_view{});
  p = write_kv_sv(p, "tp_intent_id=",
                  c.tp_intent_id ? std::string_view{*c.tp_intent_id} : std::string_view{});
  p = write_kv_sv(p, "asset_base=", c.asset_base);
  p = write_kv_sv(p, "entry_side=", c.entry_side);
  p = write_kv_sv(p, "position_side=", c.position_side);
  p = write_kv_i64(p, "qty_nano=", static_cast<std::int64_t>(c.quantity_nano));
  p = write_kv_i64(p, "entry_limit_price=",
                   static_cast<std::int64_t>(c.entry_limit_price_micro));
  p = write_kv_i64(p, "stop_trigger=",
                   static_cast<std::int64_t>(c.stop_trigger_price_micro.value_or(0)));
  p = write_kv_i64(p, "tp_price=", static_cast<std::int64_t>(c.tp_price_micro.value_or(0)));
  p = write_kv_i64(p, "expected_delta=",
                   static_cast<std::int64_t>(c.expected_position_delta_micro));
  p = write_kv_i64(p, "max_slippage_bps=", static_cast<std::int64_t>(c.max_slippage_bps));
  p = write_kv_i64(p, "issued_at_ns=", static_cast<std::int64_t>(c.issued_at_ns));
  p = write_kv_i64(p, "expires_at_ns=", static_cast<std::int64_t>(c.expires_at_ns));
  return static_cast<std::size_t>(p - dst);
}

template <typename Fn>
inline void with_canonical_view(const v1::OrderCommandV1& c, Fn&& fn) {
  constexpr std::size_t kStackCap = 1024;
  const std::size_t bound = max_canonical_bytes(c);
  if (bound <= kStackCap) [[likely]] {
    alignas(16) char stack[kStackCap];
    const std::size_t n = format_canonical_raw(stack, c);
    fn(std::string_view{stack, n});
    return;
  }
  std::string heap(bound, '\0');
  const std::size_t n = format_canonical_raw(heap.data(), c);
  fn(std::string_view{heap.data(), n});
}

inline bool ct_equal_64(const char a[64], const char b[64]) noexcept {
#if defined(__AVX2__)
  const __m256i x0 = _mm256_xor_si256(
      _mm256_loadu_si256(reinterpret_cast<const __m256i*>(a)),
      _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b)));
  const __m256i x1 = _mm256_xor_si256(
      _mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + 32)),
      _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b + 32)));
  return _mm256_testz_si256(_mm256_or_si256(x0, x1), _mm256_or_si256(x0, x1)) != 0;
#else
  std::uint64_t diff = 0;
  for (std::size_t i = 0; i < 64; i += 8) {
    std::uint64_t va, vb;
    std::memcpy(&va, a + i, 8);
    std::memcpy(&vb, b + i, 8);
    diff |= (va ^ vb);
  }
  return diff == 0;
#endif
}

}  // namespace

std::string canonical_for_hmac(const v1::OrderCommandV1& c) {
  std::string out(max_canonical_bytes(c), '\0');
  const std::size_t n = format_canonical_raw(out.data(), c);
  out.resize(n);
  return out;
}

void sign_in_place(v1::OrderCommandV1& cmd, std::string_view secret) {
  cmd.hmac_hex.resize(64);
  with_canonical_view(cmd, [&](std::string_view msg) {
    core::hmac_sha256_hex_buf(secret, msg, cmd.hmac_hex.data());
  });
}

void sign_in_place(v1::OrderCommandV1& cmd, const core::HmacSha256Key& key) {
  cmd.hmac_hex.resize(64);
  with_canonical_view(cmd, [&](std::string_view msg) {
    key.sign_hex_buf(msg, cmd.hmac_hex.data());
  });
}

v1::OrderCommandV1 sign(const v1::OrderCommandV1& cmd, std::string_view secret) {
  auto c = cmd;
  sign_in_place(c, secret);
  return c;
}

bool verify(const v1::OrderCommandV1& cmd, std::string_view secret) {
  if (cmd.hmac_hex.size() != 64) return false;
  alignas(32) char expected[64];
  with_canonical_view(cmd, [&](std::string_view msg) {
    core::hmac_sha256_hex_buf(secret, msg, expected);
  });
  return ct_equal_64(expected, cmd.hmac_hex.data());
}

bool verify(const v1::OrderCommandV1& cmd, const core::HmacSha256Key& key) {
  if (cmd.hmac_hex.size() != 64) return false;
  alignas(32) char expected[64];
  with_canonical_view(cmd, [&](std::string_view msg) {
    key.sign_hex_buf(msg, expected);
  });
  return ct_equal_64(expected, cmd.hmac_hex.data());
}

}  // namespace quicktrade::schemas
