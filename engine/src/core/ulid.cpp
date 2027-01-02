#include "quicktrade/core/ulid.h"

#include <chrono>
#include <cstring>
#include <random>
#include <thread>

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
#include <immintrin.h>
#endif

namespace quicktrade::core {

namespace {
constexpr char kCrockford[32] = {
    '0','1','2','3','4','5','6','7','8','9','A','B','C','D','E','F',
    'G','H','J','K','M','N','P','Q','R','S','T','V','W','X','Y','Z',
};
constexpr std::uint64_t kMask40 = (1ULL << 40) - 1ULL;

inline void cpu_pause() noexcept {
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
  _mm_pause();
#endif
}

std::uint64_t now_ms() noexcept {
  using namespace std::chrono;
  return static_cast<std::uint64_t>(
      duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
}

inline void encode_ts_prefix(std::uint64_t ts_ms, char out[10]) noexcept {
  out[0] = kCrockford[(ts_ms >> 45) & 0x1F];
  out[1] = kCrockford[(ts_ms >> 40) & 0x1F];
  out[2] = kCrockford[(ts_ms >> 35) & 0x1F];
  out[3] = kCrockford[(ts_ms >> 30) & 0x1F];
  out[4] = kCrockford[(ts_ms >> 25) & 0x1F];
  out[5] = kCrockford[(ts_ms >> 20) & 0x1F];
  out[6] = kCrockford[(ts_ms >> 15) & 0x1F];
  out[7] = kCrockford[(ts_ms >> 10) & 0x1F];
  out[8] = kCrockford[(ts_ms >> 5) & 0x1F];
  out[9] = kCrockford[ts_ms & 0x1F];
}

inline void encode_rand_lanes(std::uint64_t hi40, std::uint64_t lo40,
                              char out[16]) noexcept {
  out[0] = kCrockford[(hi40 >> 35) & 0x1F];
  out[1] = kCrockford[(hi40 >> 30) & 0x1F];
  out[2] = kCrockford[(hi40 >> 25) & 0x1F];
  out[3] = kCrockford[(hi40 >> 20) & 0x1F];
  out[4] = kCrockford[(hi40 >> 15) & 0x1F];
  out[5] = kCrockford[(hi40 >> 10) & 0x1F];
  out[6] = kCrockford[(hi40 >> 5) & 0x1F];
  out[7] = kCrockford[hi40 & 0x1F];

  out[8] = kCrockford[(lo40 >> 35) & 0x1F];
  out[9] = kCrockford[(lo40 >> 30) & 0x1F];
  out[10] = kCrockford[(lo40 >> 25) & 0x1F];
  out[11] = kCrockford[(lo40 >> 20) & 0x1F];
  out[12] = kCrockford[(lo40 >> 15) & 0x1F];
  out[13] = kCrockford[(lo40 >> 10) & 0x1F];
  out[14] = kCrockford[(lo40 >> 5) & 0x1F];
  out[15] = kCrockford[lo40 & 0x1F];
}

struct SpinGuard {
  std::atomic_flag& flag;
  explicit SpinGuard(std::atomic_flag& f) noexcept : flag(f) {
    if (flag.test_and_set(std::memory_order_acquire)) [[unlikely]] {
      unsigned spins = 0;
      while (flag.test_and_set(std::memory_order_acquire)) {
        if (++spins < 64) cpu_pause();
        else std::this_thread::yield();
      }
    }
  }
  ~SpinGuard() noexcept { flag.clear(std::memory_order_release); }
  SpinGuard(const SpinGuard&) = delete;
  SpinGuard& operator=(const SpinGuard&) = delete;
};

}  // namespace

Ulid::Ulid() : Ulid((static_cast<std::uint64_t>(std::random_device{}()) << 32) ^
                    static_cast<std::uint64_t>(std::random_device{}())) {}

Ulid::Ulid(std::uint64_t seed) : rng_state_(seed ^ 0x9E3779B97F4A7C15ULL) {}

std::uint64_t Ulid::next_u64_() noexcept {
  rng_state_ += 0x9E3779B97F4A7C15ULL;
  std::uint64_t z = rng_state_;
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
  return z ^ (z >> 31);
}

void Ulid::fill_random_() noexcept {
  const std::uint64_t a = next_u64_();
  const std::uint64_t b = next_u64_();
  last_hi40_ = a & kMask40;
  last_lo40_ = ((a >> 40) | (b << 24)) & kMask40;
}

std::string Ulid::next() {
  std::string out;
  next_batch(&out, 1);
  return out;
}

void Ulid::next_batch(std::string* out, std::size_t count) {
  if (count == 0) return;

  char ts_prefix[10];
  std::uint64_t start_hi40 = 0;
  std::uint64_t start_lo40 = 0;
  bool fast_seq = false;

  {
    SpinGuard lock(lock_);
    const std::uint64_t ts = now_ms();
    const bool fresh_ms = (ts > last_ts_ms_);
    if (fresh_ms) [[unlikely]] {
      last_ts_ms_ = ts;
      encode_ts_prefix(ts, last_ts_prefix_);
      fill_random_();
      // Reserve [0 .. count-1] starting from the fresh random value if no 40-bit wrap.
      if (count <= 1 || last_lo40_ <= kMask40 - (count - 1)) [[likely]] {
        start_hi40 = last_hi40_;
        start_lo40 = last_lo40_;
        last_lo40_ += (count - 1);
        std::memcpy(ts_prefix, last_ts_prefix_, 10);
        fast_seq = true;
      } else {
        std::memcpy(ts_prefix, last_ts_prefix_, 10);
      }
    } else if (last_lo40_ <= kMask40 - count) [[likely]] {
      start_hi40 = last_hi40_;
      start_lo40 = last_lo40_ + 1;
      last_lo40_ += count;
      std::memcpy(ts_prefix, last_ts_prefix_, 10);
      fast_seq = true;
    } else {
      std::memcpy(ts_prefix, last_ts_prefix_, 10);
    }

    if (!fast_seq) [[unlikely]] {
      for (std::size_t k = 0; k < count; ++k) {
        if (k > 0 || !fresh_ms) {
          if (++last_lo40_ > kMask40) {
            last_lo40_ = 0;
            if (++last_hi40_ > kMask40) fill_random_();
          }
        }
        out[k].resize(26);
        char* dst = out[k].data();
        std::memcpy(dst, ts_prefix, 10);
        encode_rand_lanes(last_hi40_, last_lo40_, dst + 10);
      }
      return;
    }
  }

  for (std::size_t k = 0; k < count; ++k) {
    out[k].resize(26);
    char* dst = out[k].data();
    std::memcpy(dst, ts_prefix, 10);
    encode_rand_lanes(start_hi40, start_lo40 + k, dst + 10);
  }
}

}  // namespace quicktrade::core
