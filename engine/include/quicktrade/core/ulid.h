#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>

namespace quicktrade::core {

// Monotonic ULID generator. Thread-safe via lightweight atomic spinlock (zero
// OS mutex DLL call on uncontended hot path), SplitMix64 PRNG, cached millisecond
// prefix, and direct 40-bit integer lanes for zero-loop increment and encoding.
class Ulid {
 public:
  Ulid();
  explicit Ulid(std::uint64_t seed);

  std::string next();
  void next_batch(std::string* out, std::size_t count);

 private:
  std::uint64_t next_u64_() noexcept;
  void fill_random_() noexcept;

  std::atomic_flag lock_ = ATOMIC_FLAG_INIT;
  std::uint64_t rng_state_{0};
  std::uint64_t last_ts_ms_{0};
  std::uint64_t last_hi40_{0};
  std::uint64_t last_lo40_{0};
  char last_ts_prefix_[10]{};
};

}  // namespace quicktrade::core
