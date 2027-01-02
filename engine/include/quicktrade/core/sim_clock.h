#pragma once

#include "quicktrade/core/clock.h"

namespace quicktrade::core {

// Manually-advanced logical clock for simulator-driven runs (--sim mode) where
// wall time is useless: a 2000-tick session must be able to cross UTC midnights
// and command TTLs deterministically. Single-threaded by construction: each
// SimRunner / walk-forward fold owns its own clock, so the hot path uses a
// plain integer instead of atomic fences.
class SimClock final : public Clock {
 public:
  explicit SimClock(std::int64_t initial_ns = 0) : ns_(initial_ns) {}
  std::int64_t now_ns() const override { return ns_; }
  void set(std::int64_t ns) { ns_ = ns; }
  void advance(std::int64_t delta_ns) { ns_ += delta_ns; }

 private:
  std::int64_t ns_;
};

}  // namespace quicktrade::core
