#include "quicktrade/venue/hyperliquid_paper_session.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <map>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "quicktrade/account/account.h"
#include "quicktrade/account/challenge_rules.h"
#include "quicktrade/app/state_machine.h"
#include "quicktrade/core/decimal.h"
#include "quicktrade/core/event_bus.h"
#include "quicktrade/core/ulid.h"
#include "quicktrade/exec/order_manager.h"
#include "quicktrade/log/logger.h"
#include "quicktrade/persist/journal.h"
#include "quicktrade/risk/kill_switch.h"
#include "quicktrade/risk/leverage_cap.h"
#include "quicktrade/risk/rate_limiter.h"
#include "quicktrade/risk/risk_engine.h"
#include "quicktrade/risk/sizing_policy.h"
#include "quicktrade/sim/exchange_simulator.h"
#include "quicktrade/strategy/market_snapshot.h"
#include "quicktrade/venue/hyperliquid_executor.h"
#include "quicktrade/venue/hyperliquid_ws_feed.h"

namespace quicktrade::venue {

namespace {

std::string join_csv_coins(const std::vector<std::string>& coins) {
  std::string out;
  for (std::size_t i = 0; i < coins.size(); ++i) {
    if (i > 0) out.push_back(',');
    out.append(coins[i]);
  }
  return out;
}

}  // namespace

HyperliquidPaperSession::HyperliquidPaperSession(config::RuntimeConfig runtime_cfg,
                                                 HyperliquidPaperConfig paper_cfg,
                                                 HttpTransport& http,
                                                 WsTransport& ws_transport,
                                                 core::Clock& clock,
                                                 HyperliquidSessionCallbacks callbacks)
    : runtime_cfg_(std::move(runtime_cfg)),
      paper_cfg_(std::move(paper_cfg)),
      http_(http),
      ws_transport_(ws_transport),
      clock_(clock),
      callbacks_(std::move(callbacks)) {}

HyperliquidPaperSummary HyperliquidPaperSession::run(
    const std::atomic<bool>& stop_req,
    const std::atomic<bool>& kill_req,
    const std::function<std::string()>& kill_reason_fn) {
  HyperliquidPaperSummary summary;

  auto emit_event = [&](std::string_view level, std::string_view msg) {
    if (callbacks_.on_event) callbacks_.on_event(level, msg);
  };

  std::vector<std::string> coins;
  coins.reserve(paper_cfg_.assets.size());
  for (const auto& raw : paper_cfg_.assets) {
    if (raw.empty()) continue;
    if (std::find(coins.begin(), coins.end(), raw) == coins.end()) {
      coins.push_back(raw);
    }
  }
  if (coins.empty()) coins.push_back("BTC");
  const std::string coins_csv = join_csv_coins(coins);

  const auto default_entry = std::find_if(
      runtime_cfg_.strategies.begin(), runtime_cfg_.strategies.end(),
      [](const auto& s) { return s.enabled; });
  const std::string strat_name =
      !paper_cfg_.strategy_name.empty()
          ? paper_cfg_.strategy_name
          : (default_entry != runtime_cfg_.strategies.end() ? default_entry->name : "adaptive");
  std::string params_path = paper_cfg_.params_path;
  if (params_path.empty()) {
    for (const auto& s : runtime_cfg_.strategies) {
      if (s.name == strat_name || (strat_name == "donchian" && s.name == "donchian_breakout")) {
        params_path = s.params_path;
        break;
      }
    }
  }

  std::unordered_map<std::string, std::unique_ptr<strategy::Strategy>> strategies;
  for (const auto& coin : coins) {
    std::unique_ptr<strategy::Strategy> s =
        strategy_factory_ ? strategy_factory_(strat_name, params_path, coin)
                          : strategy::load_strategy(strat_name, params_path, coin);
    if (!s) {
      summary.error = "failed to load strategy '" + strat_name + "' for " + coin;
      summary.final_state = app::AppState::Halted;
      emit_event("error", summary.error);
      return summary;
    }
    if (summary.display_strategy_name.empty()) {
      summary.display_strategy_name = s->name();
    }
    strategies.emplace(coin, std::move(s));
  }

  // 1. Read-only public market check (ZERO private keys, ZERO /exchange access).
  auto pub_info =
      HyperliquidExecutor::fetch_public_market_info(http_, paper_cfg_.mainnet, /*timeout_ms=*/6000);
  if (!pub_info.has_value()) {
    summary.error = "public Hyperliquid /info fetch failed: " + pub_info.error().message;
    summary.final_state = app::AppState::Halted;
    emit_event("error", summary.error);
    return summary;
  }

  std::map<std::string, core::Price> latest_prices;
  for (const auto& coin : coins) {
    const auto pit = pub_info->mids.find(coin);
    if (pit == pub_info->mids.end() || pit->second <= 0) {
      summary.error = "asset '" + coin + "' not found in Hyperliquid " +
                      std::string(paper_cfg_.mainnet ? "MAINNET" : "TESTNET") + " live mids";
      summary.final_state = app::AppState::Halted;
      emit_event("error", summary.error);
      return summary;
    }
    latest_prices[coin] = pit->second;
  }

  // 2. Initialize local simulator, risk engine, order manager, and WAL journal.
  const core::Nanos boot_ns = clock_.now_ns();
  core::EventBus sim_bus;
  core::Ulid ulid{paper_cfg_.seed ^ static_cast<std::uint64_t>(boot_ns)};

  account::ChallengeRules rules;
  rules.initial_balance = runtime_cfg_.rules.initial_balance;
  rules.profit_target_abs = runtime_cfg_.rules.profit_target;
  rules.max_overall_dd_abs = runtime_cfg_.rules.max_overall_dd;
  rules.max_daily_loss_abs = runtime_cfg_.rules.max_daily_loss;
  rules.drawdown_type = "static";

  const std::string jpath =
      paper_cfg_.journal_path.empty() ? std::string(":memory:") : paper_cfg_.journal_path;
  persist::Journal journal(jpath);
  account::Account account(/*thread_safe=*/false);

  app::StateMachine sm;
  sm.transition(app::AppState::Reconciling);

  risk::RateLimiter rate(runtime_cfg_.limits.normal_rate_per_min,
                         runtime_cfg_.limits.reserved_rate_per_min, clock_);
  risk::LeverageCap lev(runtime_cfg_.limits.max_leverage_btc_eth,
                        runtime_cfg_.limits.max_leverage_other_crypto);
  risk::SizingPolicy sizing(risk::SizingPolicy::Caps{
      .max_risk_per_trade_bps = runtime_cfg_.limits.max_risk_per_trade_bps,
      .max_daily_headroom_use_bps = runtime_cfg_.limits.max_daily_headroom_use_bps,
      .max_overall_headroom_use_bps = runtime_cfg_.limits.max_overall_headroom_use_bps,
      .drawdown_throttle_start_bps = runtime_cfg_.limits.drawdown_throttle_start_bps,
      .drawdown_min_scale_bps = runtime_cfg_.limits.drawdown_min_scale_bps,
  });
  risk::KillSwitch kill(
      risk::KillSwitch::Tunables{
          .floating_loss_trip_bps = runtime_cfg_.limits.floating_loss_trip_bps,
          .daily_loss_trip_bps = runtime_cfg_.limits.daily_loss_trip_bps,
          .ws_blind_mode_after_ms = runtime_cfg_.limits.ws_blind_mode_after_ms,
      },
      clock_);

  sim::SimConfig sim_cfg{
      .seed = paper_cfg_.seed,
      .taker_fee_bps = 8,
      .slippage_bps = 5,
      .starting_balance = rules.initial_balance,
      .honor_brackets = true,
      .publish_snapshots = false,
      .thread_safe = false,
      .breakeven_trigger_r_bps = runtime_cfg_.limits.breakeven_trigger_r_bps,
      .trail_distance_r_bps = runtime_cfg_.limits.trail_distance_r_bps,
      .funding_interval_s = runtime_cfg_.limits.funding_interval_s,
      .funding_rate_ppm = runtime_cfg_.limits.funding_rate_ppm,
  };
  sim::ExchangeSimulator simulator(sim_cfg, account, sim_bus, clock_);

  const std::string secret =
      runtime_cfg_.hmac_secret.empty() ? ("paper-session-" + ulid.next()) : runtime_cfg_.hmac_secret;
  risk::RiskEngine engine(account, rules, sm, kill, rate, lev, sizing, ulid, clock_, secret,
                          {.max_slippage_bps = runtime_cfg_.limits.slippage_buffer_bps,
                           .command_ttl_ms = 5000,
                           .round_trip_cost_bps = runtime_cfg_.limits.round_trip_cost_bps,
                           .max_open_positions = runtime_cfg_.limits.max_open_positions,
                           .max_portfolio_open_risk_bps =
                               runtime_cfg_.limits.max_portfolio_open_risk_bps,
                           .loss_streak_trigger = runtime_cfg_.limits.loss_streak_trigger,
                           .loss_streak_cooldown_s = runtime_cfg_.limits.loss_streak_cooldown_s});
  engine.set_daily_snapshot(account.equity());
  exec::OrderManager order_manager(simulator, journal, sm, clock_, secret);

  summary.initial_equity_micro = account.equity();
  {
    const auto as = account.snapshot();
    journal.write_snapshot({boot_ns, as.balance, as.unrealized_pnl, as.isolated_margin, as.equity,
                            as.high_water_mark, "daily_reset"});
  }

  // Seed simulator marks with boot mids.
  for (const auto& [coin, px] : latest_prices) {
    schemas::v1::TickV1 seed_tick;
    seed_tick.at_ns = boot_ns;
    seed_tick.base = coin;
    seed_tick.mark_micro = px;
    seed_tick.bid_micro = px;
    seed_tick.ask_micro = px;
    (void)simulator.tick(seed_tick);
  }

  // 3. Optional real historical 1m candle warmup into MarketSnapshot (no trading during warmup).
  strategy::MarketSnapshot snap;
  if (paper_cfg_.warmup_candles && paper_cfg_.warmup_bars > 0) {
    const std::int64_t end_ms = clock_.now_ms();
    const std::int64_t start_ms =
        end_ms - static_cast<std::int64_t>(std::clamp(paper_cfg_.warmup_bars, 20, 500)) * 60'000LL;
    for (const auto& coin : coins) {
      if (stop_req.load(std::memory_order_acquire) || kill_req.load(std::memory_order_acquire)) {
        break;
      }
      auto cres = HyperliquidExecutor::fetch_candles(http_, coin, "1m", start_ms, end_ms,
                                                     paper_cfg_.mainnet, /*timeout_ms=*/5000);
      if (cres.has_value() && !cres->empty()) {
        auto& st = snap.asset(coin);
        core::Price newest_px = 0;
        core::Nanos newest_ns = 0;
        for (const auto& c : *cres) {
          if (c.close_micro <= 0 || c.close_ms <= 0) continue;
          const core::Nanos c_ns = c.close_ms * 1'000'000LL;
          st.push(c.close_micro, c_ns);
          st.bid = c.close_micro;
          st.ask = c.close_micro;
          newest_px = c.close_micro;
          newest_ns = c_ns;
          ++summary.warmup_candles_loaded;
        }
        if (newest_px > 0) {
          latest_prices[coin] = newest_px;
          schemas::v1::TickV1 warm_tick;
          warm_tick.at_ns = std::max(boot_ns, newest_ns);
          warm_tick.base = coin;
          warm_tick.mark_micro = newest_px;
          warm_tick.bid_micro = newest_px;
          warm_tick.ask_micro = newest_px;
          (void)simulator.tick(warm_tick);
        }
      } else if (!cres.has_value()) {
        QUICKTRADE_LOG_WARN("paper warmup candle fetch skipped for {}: {}", coin,
                            cres.error().message);
      }
    }
    if (summary.warmup_candles_loaded > 0) {
      emit_event("info", "Warmed strategy PriceRing with " +
                             std::to_string(summary.warmup_candles_loaded) +
                             " real " + std::string(paper_cfg_.mainnet ? "MAINNET" : "TESTNET") +
                             " 1m candles");
    }
  }

  // Stay in RECONCILING until WebSocket connects and delivers the first live tick so no manual
  // or strategy entries can execute at stale pre-WS prices.
  core::Price last_primary_px = latest_prices[coins.front()];
  std::uint64_t ticks_processed = 0;
  int orders_sent = 0;
  bool halted = false;
  core::Nanos last_good_tick_ns = clock_.now_ns();
  bool saw_tick_since_connect = false;
  core::Nanos next_day_ns = core::Clock::next_utc_midnight_ns(last_good_tick_ns);

  auto drain_sim_bus = [&]() {
    sim_bus.drain([&](core::Event& ev) {
      std::visit(
          [&](auto&& e) {
            using T = std::decay_t<decltype(e)>;
            if constexpr (std::is_same_v<T, schemas::v1::FillV1>) {
              if (const auto sit = strategies.find(e.asset_base); sit != strategies.end()) {
                sit->second->on_fill(e);
              }
              emit_event("ok", "Paper fill: " + e.side + " " + e.asset_base + " " +
                                   core::format_qty_nano(e.quantity_nano) + " @ $" +
                                   core::format_price_micro(e.price_micro));
            } else if constexpr (std::is_same_v<T, schemas::v1::PositionUpdateV1>) {
              if (const auto sit = strategies.find(e.asset_base); sit != strategies.end()) {
                sit->second->on_position(e);
              }
              if (e.quantity_nano == 0 && e.realized_pnl_micro != 0) {
                engine.record_trade_outcome(e.realized_pnl_micro > 0, e.at_ns);
                journal.record_trade_outcome({
                    .asset_base = e.asset_base,
                    .side = e.position_side,
                    .realized_pnl_micro = e.realized_pnl_micro,
                    .fee_micro = 0,
                    .exit_reason = "paper_close",
                    .at_ns = e.at_ns,
                });
              }
            }
          },
          ev);
    });
  };

  auto emit_telemetry = [&](bool ws_up, std::uint64_t reconnects) {
    if (!callbacks_.on_telemetry) return;
    const auto asnap = account.snapshot();
    const core::Money overall_hr =
        std::max<core::Money>(asnap.equity - rules.dd_floor_from(asnap.high_water_mark), 0);
    const core::Money daily_hr =
        std::max<core::Money>(asnap.equity - rules.daily_floor_from(engine.daily_snapshot()), 0);
    const core::Money heat_cap =
        runtime_cfg_.limits.max_portfolio_open_risk_bps > 0
            ? static_cast<core::Money>(
                  (static_cast<__int128>(overall_hr) *
                   runtime_cfg_.limits.max_portfolio_open_risk_bps) /
                  10000)
            : 0;
    HyperliquidSessionSnapshot out;
    out.app_state = sm.state();
    out.kill_switch_armed = kill.armed();
    out.kill_reason = kill.armed() ? kill.reason() : std::string{};
    out.ws_connected = ws_up;
    out.ws_reconnects = reconnects;
    out.ticks = ticks_processed;
    out.orders_sent = orders_sent;
    out.fills = simulator.fills_emitted();
    out.closes = simulator.closes_emitted();
    out.wins = simulator.wins_emitted();
    out.losses = simulator.losses_emitted();
    out.stops_amended = simulator.breakeven_moves();
    out.equity_micro = asnap.equity;
    out.balance_micro = asnap.balance;
    out.hwm_micro = asnap.high_water_mark;
    out.max_dd_micro = simulator.max_drawdown();
    out.free_margin_micro = asnap.free_margin;
    out.exposure_notional_micro = asnap.total_exposure_notional;
    out.daily_limit_micro = rules.max_daily_loss_abs;
    out.overall_limit_micro = rules.max_overall_dd_abs;
    out.daily_headroom_micro = daily_hr;
    out.overall_headroom_micro = overall_hr;
    out.open_heat_micro = asnap.total_open_risk_micro;
    out.open_heat_cap_micro = heat_cap;
    out.drawdown_throttle_bps =
        sizing.drawdown_throttle_scale_bps(rules.max_overall_dd_abs, overall_hr);
    out.consecutive_losses = engine.consecutive_losses();
    out.cooldown_remaining_s = engine.cooldown_remaining_s(clock_.now_ns());
    out.primary_price_micro =
        latest_prices.count(coins.front()) ? latest_prices[coins.front()] : last_primary_px;
    out.asset_prices_micro = latest_prices;
    out.open_positions = account.open_positions();
    callbacks_.on_telemetry(out);
  };

  auto trigger_manual_kill = [&]() -> bool {
    if (halted) return true;
    if (!kill_req.load(std::memory_order_acquire)) return false;
    std::string reason = kill_reason_fn ? kill_reason_fn() : std::string{};
    if (reason.empty()) reason = "manual_halt";
    kill.force_arm(schemas::v1::KillSwitchReasonV1::ManualHalt, reason);
    journal.write_event(clock_.now_ns(), "kill_switch_trip",
                        nlohmann::json{{"detail", reason}}.dump());
    sm.transition(app::AppState::Flattening);
    order_manager.flatten_all(account);
    drain_sim_bus();
    sm.transition(app::AppState::Halted);
    emit_event("error", "Paper emergency kill (" + reason + ") -> HALTED");
    halted = true;
    return true;
  };

  auto process_manual_actions = [&]() -> bool {
    if (!callbacks_.drain_manual_actions) return false;
    std::vector<HyperliquidManualAction> actions;
    callbacks_.drain_manual_actions(actions);
    if (actions.empty()) return false;

    bool did_work = false;
    for (auto& act : actions) {
      struct CompleteGuard {
        std::function<void(HyperliquidManualResult)>& fn;
        bool completed{false};
        ~CompleteGuard() {
          if (!completed && fn) {
            fn(HyperliquidManualResult{
                .ok = false,
                .outcome = "error",
                .reason = "aborted",
                .detail = "paper session aborted manual action",
            });
          }
        }
      } cguard{act.complete, false};

      if (act.try_begin && !act.try_begin()) {
        cguard.completed = true;
        continue;
      }
      if (trigger_manual_kill()) {
        cguard.completed = true;
        if (act.complete) {
          act.complete(HyperliquidManualResult{
              .ok = false,
              .outcome = "reject",
              .reason = "kill_switch_armed",
              .detail = "emergency kill triggered",
          });
        }
        continue;
      }
      if (stop_req.load(std::memory_order_acquire)) {
        cguard.completed = true;
        if (act.complete) {
          act.complete(HyperliquidManualResult{
              .ok = false,
              .outcome = "reject",
              .reason = "state_not_live",
              .detail = "session stopping",
          });
        }
        continue;
      }

      did_work = true;
      HyperliquidManualResult res;
      if (act.type == HyperliquidManualAction::Type::ClosePosition) {
        const auto rep = order_manager.close_position(account, act.close_asset);
        drain_sim_bus();
        res.exec_status = nlohmann::json(rep.status).get<std::string>();
        res.detail = rep.detail;
        res.qty_nano = rep.filled_quantity_nano;
        res.avg_fill_micro = rep.average_fill_price_micro;
        res.ok = (rep.status == schemas::v1::ExecutionStatusV1::Filled ||
                  rep.status == schemas::v1::ExecutionStatusV1::PartiallyFilled ||
                  rep.status == schemas::v1::ExecutionStatusV1::Accepted);
        res.outcome = res.ok ? "closed" : "reject";
        res.reason = res.exec_status;
      } else {
        auto intent = std::move(act.intent);
        const auto mkit = latest_prices.find(intent.asset_base);
        if (strategies.find(intent.asset_base) == strategies.end() || mkit == latest_prices.end() ||
            mkit->second <= 0) {
          res.ok = false;
          res.outcome = "reject";
          res.reason = "invalid_intent";
          res.detail = "asset '" + intent.asset_base + "' not in active paper universe (" +
                       coins_csv + ")";
          emit_event("warn", "Paper manual order rejected: " + res.detail);
        } else {
          const core::Price live_mark = mkit->second;
          const bool is_long = (intent.kind == schemas::v1::IntentKindV1::OpenLong);
          const core::Price stop_px = intent.stop_loss_price_micro.value_or(0);
          const std::int64_t slip_bps = std::max(0, runtime_cfg_.limits.slippage_buffer_bps);
          const core::Price ioc_limit = is_long
              ? static_cast<core::Price>(
                    (static_cast<__int128>(intent.suggested_entry_price_micro) *
                     (10000 + slip_bps)) /
                    10000)
              : static_cast<core::Price>(
                    (static_cast<__int128>(intent.suggested_entry_price_micro) *
                     std::max<std::int64_t>(1, 10000 - slip_bps)) /
                    10000);
          const bool stop_ok =
              stop_px > 0 && (is_long ? (stop_px < live_mark) : (stop_px > live_mark));
          const bool tp_ok =
              !intent.take_profit_price_micro.has_value() ||
              (is_long ? (*intent.take_profit_price_micro > live_mark)
                       : (*intent.take_profit_price_micro < live_mark));
          const bool ioc_marketable =
              is_long ? (live_mark <= ioc_limit) : (live_mark >= ioc_limit);
          if (!stop_ok) {
            res.ok = false;
            res.outcome = "reject";
            res.reason = "invalid_stop_geometry";
            res.detail = "stop $" + core::format_price_micro(stop_px) +
                         " must lie on loss side of live mark $" +
                         core::format_price_micro(live_mark);
            emit_event("warn", "Paper manual order rejected: " + res.detail);
          } else if (!tp_ok) {
            res.ok = false;
            res.outcome = "reject";
            res.reason = "invalid_intent";
            res.detail = "take-profit already crossed live mark $" +
                         core::format_price_micro(live_mark);
            emit_event("warn", "Paper manual order rejected: " + res.detail);
          } else if (!ioc_marketable) {
            res.ok = false;
            res.outcome = "reject";
            res.reason = "unfilled_ioc";
            res.detail = "live mark $" + core::format_price_micro(live_mark) +
                         " outside IOC limit $" + core::format_price_micro(ioc_limit);
            emit_event("warn", "Paper manual order unfilled IOC: " + res.detail);
          } else {
            // Re-anchor entry to live_mark so RiskEngine enforces exact Risk Budget, Open Heat,
            // and LeverageCap at the actual ExchangeSimulator fill price (Long & Short parity).
            intent.suggested_entry_price_micro = live_mark;
            if (intent.intent_uuid.empty()) intent.intent_uuid = ulid.next();
            if (intent.strategy_name.empty()) intent.strategy_name = "manual_terminal";
            intent.emitted_at_ns = clock_.now_ns();
            const auto decision = engine.evaluate(intent);
            res.outcome = nlohmann::json(decision.outcome).get<std::string>();
            res.reason = nlohmann::json(decision.reason).get<std::string>();
            res.detail = decision.detail;
            if (decision.outcome == schemas::v1::RiskOutcomeV1::Reject ||
                !decision.command.has_value()) {
              res.ok = false;
              emit_event("warn", "Paper manual order rejected (" + intent.asset_base + "): " +
                                     res.reason);
            } else {
              ++orders_sent;
              const auto& cmd = *decision.command;
              const auto rep = order_manager.execute(cmd);
              drain_sim_bus();
              res.exec_status = nlohmann::json(rep.status).get<std::string>();
              res.detail = rep.detail;
              res.qty_nano =
                  rep.filled_quantity_nano > 0 ? rep.filled_quantity_nano : cmd.quantity_nano;
              res.avg_fill_micro = rep.average_fill_price_micro > 0 ? rep.average_fill_price_micro
                                                                    : cmd.entry_limit_price_micro;
              res.ok = (rep.status == schemas::v1::ExecutionStatusV1::Filled ||
                        rep.status == schemas::v1::ExecutionStatusV1::PartiallyFilled ||
                        rep.status == schemas::v1::ExecutionStatusV1::Accepted);
              if (!res.ok) res.reason = res.exec_status;
            }
          }
        }
      }
      cguard.completed = true;
      if (act.complete) act.complete(std::move(res));
    }
    return did_work;
  };

  // 4. Start public read-only Hyperliquid WebSocket feed (allMids only, zero private keys).
  core::EventBus ws_bus;
  HyperliquidWsConfig wcfg;
  wcfg.mainnet = paper_cfg_.mainnet;
  wcfg.asset_filters = coins;
  wcfg.user_address.clear();  // public market feed only
  wcfg.poll_slice_ms = std::max(1, paper_cfg_.ws_poll_slice_ms);
  wcfg.reconnect_min_ms = std::max(1, paper_cfg_.ws_reconnect_min_ms);
  wcfg.reconnect_max_ms = std::max(wcfg.reconnect_min_ms, paper_cfg_.ws_reconnect_max_ms);

  HyperliquidWsFeed feed(wcfg, ws_transport_, ws_bus, clock_);
  summary.feed_url = feed.url();

  const bool aborted_before_ws =
      stop_req.load(std::memory_order_acquire) || kill_req.load(std::memory_order_acquire);
  if (!aborted_before_ws) {
    feed.start();
    emit_telemetry(false, 0);
    emit_event("ok", "Paper LIVE on " +
                         std::string(paper_cfg_.mainnet ? "HL MAINNET" : "HL TESTNET") +
                         " public WS (" + coins_csv + ", $" +
                         core::format_money_micro(account.equity()) + ", ZERO real funds)");
  } else if (kill_req.load(std::memory_order_acquire)) {
    (void)trigger_manual_kill();
  }

  bool ws_connected = false;
  const int wait_slice_ms = std::max(1, paper_cfg_.ws_wait_slice_ms);

  while (!halted && !stop_req.load(std::memory_order_acquire) &&
         (paper_cfg_.max_ticks <= 0 ||
          ticks_processed < static_cast<std::uint64_t>(paper_cfg_.max_ticks))) {
    if (trigger_manual_kill()) break;

    bool batch_dirty = process_manual_actions();
    if (halted) break;

    ws_bus.wait_and_drain(
        [&](core::Event& ev) {
          if (halted ||
              (paper_cfg_.max_ticks > 0 &&
               ticks_processed >= static_cast<std::uint64_t>(paper_cfg_.max_ticks))) {
            return;
          }
          if (trigger_manual_kill()) return;

          std::visit(
              [&](auto&& e) {
                using T = std::decay_t<decltype(e)>;
                if constexpr (std::is_same_v<T, schemas::v1::WsStatusV1>) {
                  ws_connected = e.connected;
                  saw_tick_since_connect = false;
                  batch_dirty = true;
                  if (!e.connected && sm.state() == app::AppState::Live) {
                    sm.transition(app::AppState::Blind);
                    ++summary.blind_transitions;
                    emit_event("warn", "Paper WS disconnected -> BLIND");
                  } else if (e.connected) {
                    emit_event("ok", "Paper WS connected (" + feed.url() + ")");
                  }
                } else if constexpr (std::is_same_v<T, schemas::v1::TickV1>) {
                  if (strategies.find(e.base) == strategies.end()) return;
                  last_good_tick_ns = e.at_ns;
                  saw_tick_since_connect = true;
                  latest_prices[e.base] = e.mark_micro;
                  if (e.base == coins.front()) last_primary_px = e.mark_micro;
                  ++ticks_processed;
                  batch_dirty = true;

                  if (ws_connected && saw_tick_since_connect) {
                    if (sm.state() == app::AppState::Reconciling) {
                      sm.transition(app::AppState::Live);
                      emit_event("ok", "Paper WS live ticks active -> LIVE");
                    } else if (sm.state() == app::AppState::Blind) {
                      sm.transition(app::AppState::Live);
                      ++summary.blind_recoveries;
                      emit_event("ok", "Paper WS ticks resumed -> recovered BLIND -> LIVE");
                    }
                  }

                  if (simulator.tick(e)) {
                    drain_sim_bus();
                  }

                  auto& st = snap.asset(e.base);
                  st.push(e.mark_micro, e.at_ns);
                  st.bid = e.mark_micro;
                  st.ask = e.mark_micro;
                  snap.current = &st;
                  snap.current_base = e.base;

                  const auto m = account.fast_metrics();
                  snap.at_ns = e.at_ns;
                  snap.equity = m.equity;
                  snap.overall_headroom = std::max<core::Money>(
                      m.equity - rules.dd_floor_from(m.high_water_mark), 0);
                  snap.daily_headroom = std::max<core::Money>(
                      m.equity - rules.daily_floor_from(engine.daily_snapshot()), 0);

                  if (e.at_ns >= next_day_ns) {
                    engine.set_daily_snapshot(m.equity);
                    next_day_ns = core::Clock::next_utc_midnight_ns(e.at_ns);
                    const auto as = account.snapshot();
                    journal.write_snapshot({e.at_ns, as.balance, as.unrealized_pnl,
                                            as.isolated_margin, as.equity, as.high_water_mark,
                                            "daily_reset"});
                  }

                  auto trip = kill.check_floating_values(m.equity, m.high_water_mark, rules);
                  if (!trip) trip = kill.check_daily_values(m.equity, rules, engine.daily_snapshot());
                  if (trip) {
                    journal.write_event(trip->at_ns, "kill_switch_trip",
                                        nlohmann::json{{"detail", trip->detail}}.dump());
                    sm.transition(app::AppState::Flattening);
                    order_manager.flatten_all(account);
                    drain_sim_bus();
                    sm.transition(app::AppState::Halted);
                    emit_event("error", "Paper KillSwitch tripped (" + trip->detail + ") -> HALTED");
                    halted = true;
                    return;
                  }

                  const auto sit = strategies.find(e.base);
                  if (sit != strategies.end() && sm.allows_new_entries() &&
                      !account.has_open_position(e.base)) {
                    if (auto intent = sit->second->on_market(snap)) {
                      if (intent->intent_uuid.empty()) intent->intent_uuid = ulid.next();
                      auto d = engine.evaluate(*intent);
                      if (d.outcome != schemas::v1::RiskOutcomeV1::Reject &&
                          d.command.has_value()) {
                        ++orders_sent;
                        order_manager.execute(*d.command);
                        drain_sim_bus();
                      }
                    }
                  }
                }
              },
              ev);
        },
        std::chrono::milliseconds(wait_slice_ms));

    if (batch_dirty) {
      emit_telemetry(ws_connected, feed.reconnects());
    }
    if (halted || trigger_manual_kill()) break;

    const core::Nanos now_ns = clock_.now_ns();
    const core::Nanos silence_ms = (now_ns - last_good_tick_ns) / 1'000'000LL;
    if (silence_ms >= runtime_cfg_.limits.ws_blind_mode_after_ms &&
        sm.state() == app::AppState::Live) {
      sm.transition(app::AppState::Blind);
      ++summary.blind_transitions;
      emit_event("warn",
                 "Paper WS silent for " + std::to_string(silence_ms) + " ms -> BLIND");
      emit_telemetry(ws_connected, feed.reconnects());
    }
  }

  feed.stop();
  for (auto& [_, strat] : strategies) {
    strat->on_shutdown();
  }
  {
    const auto as = account.snapshot();
    journal.write_snapshot({clock_.now_ns(), as.balance, as.unrealized_pnl, as.isolated_margin,
                            as.equity, as.high_water_mark, "checkpoint"});
  }
  emit_telemetry(false, feed.reconnects());
  emit_event("info", "Paper session stopped (state=" +
                         std::string(app::to_string(sm.state())) + ")");

  summary.ok = true;
  summary.final_state = sm.state();
  summary.kill_switch_armed = kill.armed();
  summary.kill_reason = kill.armed() ? kill.reason() : std::string{};
  summary.ticks_processed = ticks_processed;
  summary.orders_sent = orders_sent;
  summary.fills = simulator.fills_emitted();
  summary.closes = simulator.closes_emitted();
  summary.wins = simulator.wins_emitted();
  summary.losses = simulator.losses_emitted();
  summary.breakeven_moves = simulator.breakeven_moves();
  summary.ws_reconnects = feed.reconnects();
  summary.final_equity_micro = account.equity();
  summary.max_drawdown_micro = simulator.max_drawdown();
  return summary;
}

}  // namespace quicktrade::venue
