#pragma once

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "quicktrade/core/types.h"

namespace quicktrade::strategy {

// Double-mapped (mirrored) contiguous ring buffer of fixed-point marks paired with
// a power-of-2 prefix-sum ring for branchless O(1) exact integer SMA, ATR, Kaufman
// Efficiency Ratio, and lazy on-demand cancellation-free __int128 rolling variance.
class PriceRing {
 public:
  explicit PriceRing(std::size_t cap = 500) { reset_capacity(cap); }

  void reset_capacity(std::size_t cap) {
    if (cap == 0) cap = 1;
    if (cap == cap_) return;
    const std::size_t keep = std::min(size_, cap);
    std::vector<core::Price> saved(keep);
    if (keep > 0) {
      const core::Price* cur = data() + (size_ - keep);
      std::copy_n(cur, keep, saved.data());
    }
    // Power-of-2 prefix ring strictly larger than cap so prefix_[total_pushes - n]
    // remains valid for all n <= cap without O(N) fallback or wrap branches.
    const std::size_t ring_cap = std::bit_ceil(cap + 1);
    buf_.assign(cap * 2, 0);
    prefix_.assign(ring_cap, PrefixPair{});
    psq_.clear();
    cap_ = cap;
    mask_ = ring_cap - 1;
    size_ = 0;
    head_ = 0;
    cum_sum_ = 0;
    cum_abs_ = 0;
    cum_sq_ = 0;
    track_variance_ = false;
    origin_ = 0;
    last_price_ = 0;
    total_pushes_ = 0;
    for (core::Price p : saved) push(p);
  }

  void push(core::Price p) noexcept {
    if (total_pushes_ == 0) [[unlikely]] {
      origin_ = p;
      last_price_ = p;
    }
    const std::uint64_t diff = static_cast<std::uint64_t>(
        p >= last_price_ ? (p - last_price_) : (last_price_ - p));
    cum_sum_ += static_cast<std::uint64_t>(p);
    cum_abs_ += diff;
    last_price_ = p;
    ++total_pushes_;

    const std::size_t pidx = static_cast<std::size_t>(total_pushes_) & mask_;
    prefix_[pidx] = PrefixPair{cum_sum_, cum_abs_};
    if (track_variance_) {
      const __int128 delta = static_cast<__int128>(p) - static_cast<__int128>(origin_);
      cum_sq_ += static_cast<unsigned __int128>(delta * delta);
      psq_[pidx] = cum_sq_;
    }

    const std::size_t slot = (size_ < cap_) ? size_ : head_;
    buf_[slot] = p;
    buf_[slot + cap_] = p;

    if (size_ < cap_) [[unlikely]] {
      ++size_;
    } else {
      ++head_;
      if (head_ == cap_) [[unlikely]] head_ = 0;
    }
  }

  std::size_t size() const noexcept { return size_; }
  std::size_t capacity() const noexcept { return cap_; }
  bool empty() const noexcept { return size_ == 0; }
  std::uint64_t total_pushes() const noexcept { return total_pushes_; }
  core::Price last_price() const noexcept { return last_price_; }

  const core::Price* data() const noexcept {
    return buf_.data() + (size_ < cap_ ? 0 : head_);
  }

  core::Price operator[](std::size_t i) const noexcept { return data()[i]; }

  std::span<const core::Price> span() const noexcept { return {data(), size_}; }

  std::span<const core::Price> span_last(std::size_t n) const noexcept {
    return {data() + (size_ - n), n};
  }

  // O(1) exact integer sum of the last `n` marks (branchless power-of-2 mask).
  std::int64_t sum_last(std::size_t n) const noexcept {
    if (n == 0) return 0;
    const std::size_t k = n <= size_ ? n : size_;
    return static_cast<std::int64_t>(
        cum_sum_ - prefix_[static_cast<std::size_t>(total_pushes_ - k) & mask_].sum);
  }

  // O(1) exact integer sum of |p[i] - p[i-1]| over the last `n` steps (requires size() >= n + 1).
  std::int64_t abs_diff_sum_last(std::size_t n) const noexcept {
    if (n == 0 || size_ <= n) return 0;
    return static_cast<std::int64_t>(
        cum_abs_ - prefix_[static_cast<std::size_t>(total_pushes_ - n) & mask_].abs_diff);
  }

  // Exact integer sum and n^2 * variance numerator (n * sum_sq - sum_delta^2) over
  // the last `n` marks with zero floating-point divisions.
  struct VarianceParts {
    std::int64_t sum{0};
    unsigned __int128 var_n2_num{0};
  };

  VarianceParts variance_parts_last(std::size_t n) const noexcept {
    VarianceParts vp;
    if (n <= 1 || size_ < n) return vp;
    if (!track_variance_) [[unlikely]] ensure_variance_();
    const std::size_t idx = static_cast<std::size_t>(total_pushes_ - n) & mask_;
    vp.sum = static_cast<std::int64_t>(cum_sum_ - prefix_[idx].sum);
    const unsigned __int128 sum_sq = cum_sq_ - psq_[idx];
    const __int128 sum_delta =
        static_cast<__int128>(vp.sum) -
        static_cast<__int128>(n) * static_cast<__int128>(origin_);
    const unsigned __int128 n_sum_sq = static_cast<unsigned __int128>(n) * sum_sq;
    const unsigned __int128 sq_sum =
        static_cast<unsigned __int128>(sum_delta * sum_delta);
    vp.var_n2_num = (n_sum_sq > sq_sum) ? (n_sum_sq - sq_sum) : 0;
    return vp;
  }

  // O(1) population variance over the last `n` marks via shifted-origin __int128
  // sum of squares (zero catastrophic cancellation even at large price levels).
  double variance_last(std::size_t n) const noexcept {
    if (n <= 1 || size_ < n) return 0.0;
    const auto vp = variance_parts_last(n);
    if (vp.var_n2_num == 0) return 0.0;
    const double dn = static_cast<double>(n);
    return static_cast<double>(vp.var_n2_num) / (dn * dn);
  }

  // O(1) population standard deviation over the last `n` marks.
  double stdev_last(std::size_t n) const noexcept {
    return std::sqrt(variance_last(n));
  }

  // O(1) Kaufman Efficiency Ratio over the last `n` steps: |net move| / path length in [0, 1].
  double efficiency_ratio(std::size_t n) const noexcept {
    if (n == 0 || size_ <= n) return 0.0;
    const core::Price* d = data();
    const core::Price net = last_price_ - d[size_ - 1 - n];
    const std::int64_t abs_net = net >= 0 ? net : -net;
    const std::int64_t path = abs_diff_sum_last(n);
    return path > 0 ? static_cast<double>(abs_net) / static_cast<double>(path) : 0.0;
  }

  // Zero-division exact integer ER threshold checks (ER * 10000 >= / <= bps).
  bool efficiency_at_least(std::size_t n, int min_bps) const noexcept {
    if (min_bps <= 0) return true;
    if (n == 0 || size_ <= n) return false;
    const core::Price* d = data();
    const core::Price net = last_price_ - d[size_ - 1 - n];
    const std::int64_t abs_net = net >= 0 ? net : -net;
    const std::int64_t path = abs_diff_sum_last(n);
    return path > 0 &&
           static_cast<__int128>(abs_net) * 10000 >=
               static_cast<__int128>(path) * static_cast<__int128>(min_bps);
  }

  bool efficiency_at_most(std::size_t n, int max_bps) const noexcept {
    if (max_bps >= 10000) return true;
    if (n == 0 || size_ <= n) return true;
    const core::Price* d = data();
    const core::Price net = last_price_ - d[size_ - 1 - n];
    const std::int64_t abs_net = net >= 0 ? net : -net;
    const std::int64_t path = abs_diff_sum_last(n);
    return path <= 0 ||
           static_cast<__int128>(abs_net) * 10000 <=
               static_cast<__int128>(path) * static_cast<__int128>(max_bps);
  }

  // Single-pass exact integer regime classification:
  //   +1 if ER >= high_bps, -1 if ER <= low_bps (or path <= 0), 0 in dead zone.
  int classify_efficiency(std::size_t n, int low_bps, int high_bps) const noexcept {
    if (n == 0 || size_ <= n) return 0;
    const core::Price* d = data();
    const core::Price net = last_price_ - d[size_ - 1 - n];
    const std::int64_t abs_net = net >= 0 ? net : -net;
    const std::int64_t path = abs_diff_sum_last(n);
    if (path <= 0) return (high_bps <= 0) ? 1 : -1;
    const __int128 scaled_net = static_cast<__int128>(abs_net) * 10000;
    if (scaled_net >= static_cast<__int128>(path) * static_cast<__int128>(high_bps)) {
      return 1;
    }
    if (scaled_net <= static_cast<__int128>(path) * static_cast<__int128>(low_bps)) {
      return -1;
    }
    return 0;
  }

 private:
  struct alignas(16) PrefixPair {
    std::uint64_t sum{0};
    std::uint64_t abs_diff{0};
  };

  void ensure_variance_() const noexcept {
    psq_.assign(mask_ + 1, 0);
    cum_sq_ = 0;
    const core::Price* d = data();
    const std::uint64_t base_seq = total_pushes_ - size_;
    psq_[static_cast<std::size_t>(base_seq) & mask_] = 0;
    for (std::size_t i = 0; i < size_; ++i) {
      const __int128 delta =
          static_cast<__int128>(d[i]) - static_cast<__int128>(origin_);
      cum_sq_ += static_cast<unsigned __int128>(delta * delta);
      psq_[static_cast<std::size_t>(base_seq + 1 + i) & mask_] = cum_sq_;
    }
    track_variance_ = true;
  }

  std::vector<core::Price> buf_;
  std::vector<PrefixPair> prefix_;
  mutable std::vector<unsigned __int128> psq_;
  std::size_t cap_{0};
  std::size_t mask_{0};
  std::size_t size_{0};
  std::size_t head_{0};
  std::uint64_t cum_sum_{0};
  std::uint64_t cum_abs_{0};
  mutable unsigned __int128 cum_sq_{0};
  mutable bool track_variance_{false};
  core::Price origin_{0};
  core::Price last_price_{0};
  std::uint64_t total_pushes_{0};
};

struct TransparentStringHash {
  using is_transparent = void;
  std::size_t operator()(std::string_view sv) const noexcept {
    return std::hash<std::string_view>{}(sv);
  }
};

struct MarketSnapshot {
  struct AssetState {
    core::Price mark{0};
    core::Price bid{0};
    core::Price ask{0};
    core::Nanos at_ns{0};
    PriceRing recent_marks{500};
    std::size_t window_size{500};

    void push(core::Price p, core::Nanos t) {
      if (recent_marks.capacity() != window_size) [[unlikely]] {
        recent_marks.reset_capacity(window_size);
      }
      mark = p;
      at_ns = t;
      recent_marks.push(p);
    }
  };

  std::unordered_map<std::string, AssetState, TransparentStringHash, std::equal_to<>> by_base;
  core::Money equity{0};
  core::Money daily_headroom{0};
  core::Money overall_headroom{0};
  core::Nanos at_ns{0};
  // Runner pins this to the AssetState for the tick currently being processed so
  // strategies skip hash lookup on the hot path.
  const AssetState* current{nullptr};
  std::string_view current_base{};

  // Zero-hash single-asset fast path with seamless fallback for multi-asset books.
  const AssetState* find_asset(std::string_view base) const noexcept {
    if (current && current_base == base) return current;
    if (by_base.size() == 1) {
      const auto& kv = *by_base.begin();
      return kv.first == base ? &kv.second : nullptr;
    }
    const auto it = by_base.find(base);
    return it != by_base.end() ? &it->second : nullptr;
  }

  AssetState& asset(std::string_view base) {
    if (by_base.size() == 1) {
      auto it = by_base.begin();
      if (it->first == base) return it->second;
    }
    auto it = by_base.find(base);
    if (it != by_base.end()) return it->second;
    return by_base.emplace(std::string(base), AssetState{}).first->second;
  }
};

}  // namespace quicktrade::strategy
