#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "quicktrade/app/state_machine.h"
#include "quicktrade/config/config.h"
#include "quicktrade/core/clock.h"
#include "quicktrade/core/types.h"
#include "quicktrade/strategy/strategy.h"
#include "quicktrade/venue/http_transport.h"
#include "quicktrade/venue/hyperliquid_session.h"
#include "quicktrade/venue/ws_client.h"

namespace quicktrade::venue {

struct HyperliquidPaperConfig {
  bool mainnet{true};         // public read-only Hyperliquid Mainnet feed by default (zero keys!)
  bool warmup_candles{true};  // pre-warm strategy PriceRing from recent real 1m candles (no trading)
  int warmup_bars{260};       // >= 250 so range_mr & adaptive Bollinger windows warm immediately
  int max_ticks{0};           // 0 = run until stop_req or kill-switch trip
  int ws_wait_slice_ms{100};
  int ws_poll_slice_ms{100};
  int ws_reconnect_min_ms{500};
  int ws_reconnect_max_ms{8000};
  std::uint64_t seed{7};      // simulator RNG seed for deterministic slippage/fees
  std::vector<std::string> assets;
  std::string strategy_name{"adaptive"};
  std::string params_path;
  std::string journal_path{":memory:"};
};

struct HyperliquidPaperSummary {
  bool ok{false};
  std::string error;
  std::string display_strategy_name;
  std::string feed_url;
  app::AppState final_state{app::AppState::Halted};
  bool kill_switch_armed{false};
  std::string kill_reason;
  std::uint64_t ticks_processed{0};
  int warmup_candles_loaded{0};
  int orders_sent{0};
  int fills{0};
  int closes{0};
  int wins{0};
  int losses{0};
  int breakeven_moves{0};
  std::uint64_t ws_reconnects{0};
  int blind_transitions{0};
  int blind_recoveries{0};
  core::Money initial_equity_micro{0};
  core::Money final_equity_micro{0};
  core::Money max_drawdown_micro{0};
};

// Zero-key live paper-trading engine: streams real Hyperliquid public WebSocket allMids ticks
// (Mainnet by default) straight into QuickTrade's full Strategy -> RiskEngine -> HMAC OrderManager
// -> ExchangeSimulator pipeline with zero private keys and zero /exchange order submissions.
// Supports 1.2R breakeven/trailing stops, Open Heat, Drawdown Throttle, BLIND feed-loss protection,
// risk-gated manual terminal orders, single-position closes, and instant KillSwitch flatten.
class HyperliquidPaperSession {
 public:
  using StrategyFactory = std::function<std::unique_ptr<strategy::Strategy>(
      std::string_view name, std::string_view params_path, std::string_view asset_base)>;

  HyperliquidPaperSession(config::RuntimeConfig runtime_cfg,
                          HyperliquidPaperConfig paper_cfg,
                          HttpTransport& http,
                          WsTransport& ws_transport,
                          core::Clock& clock,
                          HyperliquidSessionCallbacks callbacks = {});

  void set_strategy_factory(StrategyFactory factory) {
    strategy_factory_ = std::move(factory);
  }

  HyperliquidPaperSummary run(const std::atomic<bool>& stop_req,
                              const std::atomic<bool>& kill_req,
                              const std::function<std::string()>& kill_reason_fn = nullptr);

 private:
  config::RuntimeConfig runtime_cfg_;
  HyperliquidPaperConfig paper_cfg_;
  HttpTransport& http_;
  WsTransport& ws_transport_;
  core::Clock& clock_;
  HyperliquidSessionCallbacks callbacks_;
  StrategyFactory strategy_factory_;
};

}  // namespace quicktrade::venue
