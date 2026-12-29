#include "quicktrade/control/session_controller.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <type_traits>
#include <unordered_map>

#include "quicktrade/account/account.h"
#include "quicktrade/account/challenge_rules.h"
#include "quicktrade/app/preflight.h"
#include "quicktrade/app/sim_runner.h"
#include "quicktrade/app/state_machine.h"
#include "quicktrade/core/clock.h"
#include "quicktrade/core/decimal.h"
#include "quicktrade/core/event_bus.h"
#include "quicktrade/core/sim_clock.h"
#include "quicktrade/core/ulid.h"
#include "quicktrade/exec/order_manager.h"
#include "quicktrade/log/logger.h"
#include "quicktrade/persist/journal.h"
#include "quicktrade/risk/kill_switch.h"
#include "quicktrade/risk/leverage_cap.h"
#include "quicktrade/risk/rate_limiter.h"
#include "quicktrade/risk/risk_engine.h"
#include "quicktrade/risk/sizing_policy.h"
#include "quicktrade/risk/trailing_stop.h"
#include "quicktrade/sim/exchange_simulator.h"
#include "quicktrade/strategy/market_snapshot.h"
#include "quicktrade/strategy/strategy.h"

#ifdef QUICKTRADE_HAS_HYPERLIQUID
#include "quicktrade/venue/http_transport.h"
#include "quicktrade/venue/hyperliquid_crypto.h"
#include "quicktrade/venue/hyperliquid_executor.h"
#include "quicktrade/venue/hyperliquid_session.h"
#include "quicktrade/venue/ws_client.h"
#endif

namespace quicktrade::control {

namespace {

std::string env_or_empty(const char* name) {
  const char* v = std::getenv(name);
  return v ? std::string(v) : std::string{};
}

double micro_to_usd(core::Money m) noexcept {
  return static_cast<double>(m) / static_cast<double>(core::kMicroPerUnit);
}

constexpr std::size_t kMaxSessionAssets = 16;
constexpr int kMaxConcurrentCompute = 2;

bool is_safe_asset_symbol(std::string_view sym) {
  if (sym.empty() || sym.size() > 24) return false;
  for (char c : sym) {
    const unsigned char uc = static_cast<unsigned char>(c);
    if (!std::isalnum(uc) && c != ':' && c != '_' && c != '-') return false;
  }
  return true;
}

std::optional<core::Price> parse_json_price_micro(const nlohmann::json& j, const char* key) {
  if (!j.contains(key) || j[key].is_null()) return std::nullopt;
  const auto& v = j[key];
  if (v.is_string()) {
    auto r = core::parse_price_micro(v.get<std::string>());
    return r.has_value() ? std::optional<core::Price>{*r} : std::nullopt;
  }
  if (v.is_number()) {
    const double d = v.get<double>();
    if (!std::isfinite(d) || d < 0.0 || d > 1e11) return std::nullopt;
    return static_cast<core::Price>(std::llround(d * static_cast<double>(core::kMicroPerUnit)));
  }
  return std::nullopt;
}

std::optional<core::Qty> parse_json_qty_nano(const nlohmann::json& j, const char* key) {
  if (!j.contains(key) || j[key].is_null()) return 0;
  const auto& v = j[key];
  if (v.is_string()) {
    const std::string s = v.get<std::string>();
    if (s.empty() || s == "0") return 0;
    auto r = core::parse_qty_nano(s);
    return r.has_value() ? std::optional<core::Qty>{*r} : std::nullopt;
  }
  if (v.is_number()) {
    const double d = v.get<double>();
    if (!std::isfinite(d) || d < 0.0 || d > 1e8) return std::nullopt;
    return static_cast<core::Qty>(std::llround(d * static_cast<double>(core::kNanoPerUnit)));
  }
  return std::nullopt;
}

std::optional<schemas::v1::IntentV1> parse_manual_intent_json(const nlohmann::json& params,
                                                              std::string& err_out) {
  if (!params.is_object()) {
    err_out = "order body must be a JSON object";
    return std::nullopt;
  }
  const std::string raw_asset = params.value("asset", std::string{});
  std::string asset = raw_asset;
  while (!asset.empty() && std::isspace(static_cast<unsigned char>(asset.front()))) asset.erase(0, 1);
  while (!asset.empty() && std::isspace(static_cast<unsigned char>(asset.back()))) asset.pop_back();
  if (!is_safe_asset_symbol(asset)) {
    err_out = "invalid asset symbol";
    return std::nullopt;
  }
  std::string side = params.value("side", std::string{});
  for (char& c : side) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  if (side != "long" && side != "short" && side != "buy" && side != "sell") {
    err_out = "side must be 'long' or 'short'";
    return std::nullopt;
  }
  const bool is_long = (side == "long" || side == "buy");

  const auto entry = parse_json_price_micro(params, "entry_usd");
  if (!entry.has_value() || *entry <= 0) {
    err_out = "entry_usd must be a positive number";
    return std::nullopt;
  }
  const auto stop = parse_json_price_micro(params, "stop_usd");
  if (!stop.has_value() || *stop <= 0) {
    err_out = "stop_usd must be a positive protective stop price";
    return std::nullopt;
  }
  std::optional<core::Price> tp;
  if (params.contains("tp_usd") && !params["tp_usd"].is_null()) {
    const auto parsed_tp = parse_json_price_micro(params, "tp_usd");
    if (!parsed_tp.has_value()) {
      err_out = "invalid tp_usd value";
      return std::nullopt;
    }
    if (*parsed_tp > 0) tp = *parsed_tp;
  }
  const auto qty = parse_json_qty_nano(params, "qty");
  if (!qty.has_value() || *qty < 0) {
    err_out = "qty must be non-negative (0 = auto RiskEngine sizing)";
    return std::nullopt;
  }

  schemas::v1::IntentV1 intent;
  intent.strategy_name = "manual_terminal";
  intent.kind = is_long ? schemas::v1::IntentKindV1::OpenLong : schemas::v1::IntentKindV1::OpenShort;
  intent.asset_base = std::move(asset);
  intent.quantity_nano = *qty;
  intent.suggested_entry_price_micro = *entry;
  intent.stop_loss_price_micro = *stop;
  intent.take_profit_price_micro = tp;
  return intent;
}

std::optional<std::string_view> query_param(std::string_view query, std::string_view key) {
  std::size_t pos = 0;
  while (pos <= query.size()) {
    const std::size_t amp = query.find('&', pos);
    const std::string_view pair =
        (amp == std::string_view::npos) ? query.substr(pos) : query.substr(pos, amp - pos);
    const std::size_t eq = pair.find('=');
    if (eq != std::string_view::npos && pair.substr(0, eq) == key) {
      return pair.substr(eq + 1);
    }
    if (amp == std::string_view::npos) break;
    pos = amp + 1;
  }
  return std::nullopt;
}

struct ComputeSlotGuard {
  std::atomic<int>& counter;
  bool acquired{false};
  ComputeSlotGuard(std::atomic<int>& c, int max_slots) noexcept : counter(c) {
    int cur = counter.load(std::memory_order_acquire);
    while (cur < max_slots) {
      if (counter.compare_exchange_weak(cur, cur + 1, std::memory_order_acq_rel)) {
        acquired = true;
        break;
      }
    }
  }
  ~ComputeSlotGuard() {
    if (acquired) counter.fetch_sub(1, std::memory_order_release);
  }
  ComputeSlotGuard(const ComputeSlotGuard&) = delete;
  ComputeSlotGuard& operator=(const ComputeSlotGuard&) = delete;
};

std::vector<std::string> resolve_assets(const StartSessionRequest& req) {
  std::vector<std::string> out;
  auto append_csv = [&](std::string_view csv) {
    for (auto& sym : app::SimRunner::parse_asset_list(csv)) {
      if (out.size() >= kMaxSessionAssets) break;
      if (!is_safe_asset_symbol(sym)) continue;
      if (std::find(out.begin(), out.end(), sym) == out.end()) {
        out.push_back(std::move(sym));
      }
    }
  };
  if (!req.assets.empty()) {
    for (const auto& a : req.assets) append_csv(a);
  } else {
    append_csv(req.asset);
  }
  if (out.empty()) out.push_back("BTC");
  return out;
}

std::string join_csv(const std::vector<std::string>& items) {
  std::string out;
  for (std::size_t i = 0; i < items.size(); ++i) {
    if (i > 0) out.push_back(',');
    out.append(items[i]);
  }
  return out;
}

}  // namespace

SessionController::SessionController(config::RuntimeConfig cfg, bool allow_mainnet)
    : cfg_(std::move(cfg)), allow_mainnet_(allow_mainnet) {
  tel_.initial_equity_micro = cfg_.rules.initial_balance;
  tel_.equity_micro = cfg_.rules.initial_balance;
  tel_.balance_micro = cfg_.rules.initial_balance;
  tel_.hwm_micro = cfg_.rules.initial_balance;
  tel_.free_margin_micro = cfg_.rules.initial_balance;
  tel_.daily_limit_micro = cfg_.rules.max_daily_loss;
  tel_.overall_limit_micro = cfg_.rules.max_overall_dd;
  tel_.daily_headroom_micro = cfg_.rules.max_daily_loss;
  tel_.overall_headroom_micro = cfg_.rules.max_overall_dd;
  if (cfg_.limits.max_portfolio_open_risk_bps > 0) {
    tel_.open_heat_cap_micro = static_cast<core::Money>(
        (static_cast<__int128>(cfg_.rules.max_overall_dd) *
         cfg_.limits.max_portfolio_open_risk_bps) /
        10000);
  }
  push_event_("info", "Control plane ready (loopback-only)");
}

SessionController::~SessionController() { stop_session(); }

std::string SessionController::resolve_params_path_(std::string_view strategy_name) const {
  for (const auto& s : cfg_.strategies) {
    if (s.name == strategy_name ||
        (strategy_name == "donchian" && s.name == "donchian_breakout")) {
      return s.params_path;
    }
  }
  return {};
}

void SessionController::push_event_(std::string level, std::string msg) {
  core::SystemClock wall;
  std::lock_guard<std::mutex> lock(state_mu_);
  tel_.recent_events.push_front({wall.now_s(), std::move(level), std::move(msg)});
  if (tel_.recent_events.size() > 40) {
    tel_.recent_events.pop_back();
  }
  ++telemetry_version_;
}

void SessionController::record_equity_point_(std::uint64_t tick,
                                             core::Money equity_micro,
                                             core::Price px_micro) {
  tel_.equity_history.push_back(
      {tick, micro_to_usd(equity_micro), micro_to_usd(px_micro)});
  if (tel_.equity_history.size() > 240) {
    tel_.equity_history.pop_front();
  }
}

void SessionController::reject_pending_manual_actions_(std::string_view msg) {
  std::deque<std::shared_ptr<PendingManualAction>> leftover;
  {
    std::lock_guard<std::mutex> lk(manual_mu_);
    leftover.swap(manual_queue_);
  }
  for (auto& act : leftover) {
    act->finish({{"ok", false}, {"outcome", "reject"}, {"error", std::string(msg)}});
  }
}

std::vector<std::shared_ptr<SessionController::PendingManualAction>>
SessionController::drain_manual_actions_() {
  std::vector<std::shared_ptr<PendingManualAction>> out;
  std::lock_guard<std::mutex> lk(manual_mu_);
  if (manual_queue_.empty()) return out;
  out.reserve(manual_queue_.size());
  while (!manual_queue_.empty()) {
    out.push_back(std::move(manual_queue_.front()));
    manual_queue_.pop_front();
  }
  return out;
}

core::Result<bool> SessionController::start_session(const StartSessionRequest& req) {
  std::lock_guard<std::mutex> lock(lifecycle_mu_);
  if (running_.load(std::memory_order_acquire)) {
    return core::make_error(core::Error::Code::StateError,
                            "a session is already running; stop it first");
  }
  if (worker_.joinable()) {
    worker_.join();
  }

  if (req.mode != "sim" && req.mode != "hyperliquid") {
    return core::make_error(core::Error::Code::ParseError,
                            "invalid mode: expected 'sim' or 'hyperliquid'");
  }
  if (req.mainnet && !allow_mainnet_) {
    return core::make_error(
        core::Error::Code::StateError,
        "mainnet blocked: restart server with --mainnet --i-understand-mainnet or "
        "QUICKTRADE_ALLOW_MAINNET=1");
  }

  const std::string params_path = resolve_params_path_(req.strategy);
  auto probe = strategy::load_strategy(req.strategy, params_path);
  if (!probe) {
    return core::make_error(core::Error::Code::ConfigError,
                            "unknown or invalid strategy: " + req.strategy);
  }

  std::string priv_hex;
  if (req.mode == "hyperliquid") {
#ifdef QUICKTRADE_HAS_HYPERLIQUID
    priv_hex = env_or_empty("HYPERLIQUID_PRIVATE_KEY");
    if (priv_hex.empty()) {
      return core::make_error(
          core::Error::Code::ConfigError,
          "HYPERLIQUID_PRIVATE_KEY env var not set (use Sim mode or set key for Hyperliquid)");
    }
    auto signer_check = venue::HyperliquidSigner::from_hex_key(priv_hex);
    if (!signer_check.has_value()) {
      return core::make_error(core::Error::Code::ParseError,
                              "invalid HYPERLIQUID_PRIVATE_KEY: " + signer_check.error().message);
    }
#else
    return core::make_error(core::Error::Code::ConfigError,
                            "Hyperliquid support was not compiled into this binary");
#endif
  }

  const auto coins = resolve_assets(req);
  const std::string coins_csv = join_csv(coins);
  const int max_per_asset = std::max(100, 200'000 / static_cast<int>(coins.size()));
  const int n_ticks = std::clamp(req.ticks, 100, std::min(100'000, max_per_asset));

  {
    std::lock_guard<std::mutex> sl(state_mu_);
    tel_ = Telemetry{};
    tel_.mode = req.mode;
    tel_.strategy = probe->name();
    tel_.asset = coins_csv;
    tel_.assets = coins;
    tel_.dry_run = req.dry_run;
    tel_.mainnet = req.mainnet;
    tel_.app_state = "STARTING";
    tel_.total_ticks =
        (req.mode == "sim") ? static_cast<std::uint64_t>(n_ticks) * coins.size() : 0;
    ++telemetry_version_;
  }

  stop_req_.store(false, std::memory_order_release);
  kill_req_.store(false, std::memory_order_release);
  running_.store(true, std::memory_order_release);

  push_event_("info", "Starting " + req.mode + " session (" + probe->name() + " on " +
                          coins_csv +
                          (req.mode == "hyperliquid" ? (req.dry_run ? ", DRY-RUN" : ", LIVE") : "") +
                          ")");

  if (req.mode == "sim") {
    worker_ = std::thread([this, req, params_path] { run_sim_loop_(req, params_path); });
  } else {
#ifdef QUICKTRADE_HAS_HYPERLIQUID
    worker_ = std::thread([this, req, params_path, priv = std::move(priv_hex)]() mutable {
      run_hl_loop_(req, params_path, std::move(priv));
    });
#endif
  }
  return true;
}

void SessionController::stop_session() {
  std::lock_guard<std::mutex> lock(lifecycle_mu_);
  stop_req_.store(true, std::memory_order_release);
  if (worker_.joinable()) {
    worker_.join();
  }
  running_.store(false, std::memory_order_release);
}

void SessionController::kill_and_flatten(std::string reason) {
  {
    std::lock_guard<std::mutex> sl(state_mu_);
    tel_.kill_switch_armed = true;
    tel_.kill_reason = reason;
    ++telemetry_version_;
  }
  push_event_("error", "EMERGENCY KILL-SWITCH triggered (" + reason + ")");
  kill_req_.store(true, std::memory_order_release);
}

void SessionController::run_sim_loop_(StartSessionRequest req, std::string params_path) {
  const auto coins = resolve_assets(req);
  const int max_per_asset = std::max(100, 200'000 / static_cast<int>(coins.size()));
  const int n_ticks = std::clamp(req.ticks, 100, std::min(100'000, max_per_asset));
  const int batch_sz =
      std::clamp(req.ticks_per_step, 1, 2000) * static_cast<int>(coins.size());
  const int delay_ms = std::clamp(req.step_delay_ms, 0, 1000);
  auto ticks = app::SimRunner::make_multi_asset_ticks(n_ticks, req.seed, coins);

  const core::Nanos start_ns = ticks.front().at_ns;
  core::SimClock clock{start_ns};
  core::EventBus bus;
  core::Ulid ulid{req.seed ^ 0xA5A5A5A5ULL};

  account::ChallengeRules rules;
  rules.initial_balance = cfg_.rules.initial_balance;
  rules.profit_target_abs = cfg_.rules.profit_target;
  rules.max_overall_dd_abs = cfg_.rules.max_overall_dd;
  rules.max_daily_loss_abs = cfg_.rules.max_daily_loss;
  rules.drawdown_type = "static";

  persist::Journal journal(":memory:");
  journal.begin_batch();
  account::Account account(/*thread_safe=*/false);

  app::StateMachine sm;
  sm.transition(app::AppState::Reconciling);

  risk::RateLimiter rate(cfg_.limits.normal_rate_per_min,
                         cfg_.limits.reserved_rate_per_min, clock);
  risk::LeverageCap lev(cfg_.limits.max_leverage_btc_eth,
                        cfg_.limits.max_leverage_other_crypto);
  risk::SizingPolicy sizing(risk::SizingPolicy::Caps{
      .max_risk_per_trade_bps = cfg_.limits.max_risk_per_trade_bps,
      .max_daily_headroom_use_bps = cfg_.limits.max_daily_headroom_use_bps,
      .max_overall_headroom_use_bps = cfg_.limits.max_overall_headroom_use_bps,
      .drawdown_throttle_start_bps = cfg_.limits.drawdown_throttle_start_bps,
      .drawdown_min_scale_bps = cfg_.limits.drawdown_min_scale_bps,
  });
  risk::KillSwitch kill(
      risk::KillSwitch::Tunables{
          .floating_loss_trip_bps = cfg_.limits.floating_loss_trip_bps,
          .daily_loss_trip_bps = cfg_.limits.daily_loss_trip_bps,
          .ws_blind_mode_after_ms = cfg_.limits.ws_blind_mode_after_ms,
      },
      clock);

  sim::SimConfig sim_cfg{
      .seed = req.seed,
      .taker_fee_bps = 8,
      .slippage_bps = 5,
      .starting_balance = rules.initial_balance,
      .honor_brackets = true,
      .publish_snapshots = false,
      .thread_safe = false,
      .breakeven_trigger_r_bps = cfg_.limits.breakeven_trigger_r_bps,
      .trail_distance_r_bps = cfg_.limits.trail_distance_r_bps,
      .funding_interval_s = cfg_.limits.funding_interval_s,
      .funding_rate_ppm = cfg_.limits.funding_rate_ppm,
  };
  sim::ExchangeSimulator simulator(sim_cfg, account, bus, clock);

  const std::string secret =
      cfg_.hmac_secret.empty() ? "control-sim-secret" : cfg_.hmac_secret;
  risk::RiskEngine engine(account, rules, sm, kill, rate, lev, sizing, ulid, clock, secret,
                          {.max_slippage_bps = cfg_.limits.slippage_buffer_bps,
                           .command_ttl_ms = 5000,
                           .round_trip_cost_bps = cfg_.limits.round_trip_cost_bps,
                           .max_open_positions = cfg_.limits.max_open_positions,
                           .max_portfolio_open_risk_bps = cfg_.limits.max_portfolio_open_risk_bps,
                           .loss_streak_trigger = cfg_.limits.loss_streak_trigger,
                           .loss_streak_cooldown_s = cfg_.limits.loss_streak_cooldown_s});
  engine.set_daily_snapshot(account.equity());
  exec::OrderManager order_manager(simulator, journal, sm, clock, secret);

  std::unordered_map<std::string, std::unique_ptr<strategy::Strategy>> strategies;
  for (const auto& coin : coins) {
    auto s = strategy::load_strategy(req.strategy, params_path, coin);
    if (!s) {
      sm.transition(app::AppState::Halted);
      std::lock_guard<std::mutex> sl(state_mu_);
      tel_.app_state = "HALTED";
      tel_.error_msg = "failed to load strategy for " + coin;
      ++telemetry_version_;
      running_.store(false, std::memory_order_release);
      return;
    }
    strategies.emplace(coin, std::move(s));
  }

  std::map<std::string, core::Price> latest_prices;
  for (const auto& t : ticks) {
    if (latest_prices.size() == coins.size()) break;
    latest_prices.try_emplace(t.base, t.mark_micro);
  }

  sm.transition(app::AppState::Live);
  {
    std::lock_guard<std::mutex> sl(state_mu_);
    tel_.app_state = "LIVE";
    tel_.initial_equity_micro = account.equity();
    tel_.equity_micro = account.equity();
    tel_.balance_micro = account.balance();
    tel_.hwm_micro = account.high_water_mark();
    tel_.asset_prices_micro = latest_prices;
    record_equity_point_(0, account.equity(), ticks.front().mark_micro);
    ++telemetry_version_;
  }
  push_event_("ok", "Sim session LIVE (" + join_csv(coins) + ", $" +
                        core::format_money_micro(account.equity()) + ")");

  strategy::MarketSnapshot snap;
  std::int64_t next_day_ns = core::Clock::next_utc_midnight_ns(start_ns);
  int orders_sent = 0;

  auto publish_telemetry = [&](std::size_t idx, core::Price last_px) {
    const auto asnap = account.snapshot();
    const auto positions = account.open_positions();
    const core::Price primary_px =
        latest_prices.count(coins.front()) ? latest_prices[coins.front()] : last_px;
    const core::Money overall_hr =
        std::max<core::Money>(asnap.equity - rules.dd_floor_from(asnap.high_water_mark), 0);
    const core::Money daily_hr =
        std::max<core::Money>(asnap.equity - rules.daily_floor_from(engine.daily_snapshot()), 0);
    const core::Money heat_cap =
        cfg_.limits.max_portfolio_open_risk_bps > 0
            ? static_cast<core::Money>(
                  (static_cast<__int128>(overall_hr) * cfg_.limits.max_portfolio_open_risk_bps) /
                  10000)
            : 0;
    const int throttle_bps =
        sizing.drawdown_throttle_scale_bps(rules.max_overall_dd_abs, overall_hr);
    const core::Nanos now_ns = clock.now_ns();

    std::lock_guard<std::mutex> sl(state_mu_);
    tel_.app_state = app::to_string(sm.state());
    tel_.kill_switch_armed = kill.armed();
    if (kill.armed()) tel_.kill_reason = kill.reason();
    tel_.ticks = idx;
    tel_.orders_sent = orders_sent;
    tel_.fills = simulator.fills_emitted();
    tel_.closes = simulator.closes_emitted();
    tel_.wins = simulator.wins_emitted();
    tel_.losses = simulator.losses_emitted();
    tel_.breakeven_moves = simulator.breakeven_moves();
    tel_.equity_micro = asnap.equity;
    tel_.balance_micro = asnap.balance;
    tel_.hwm_micro = asnap.high_water_mark;
    tel_.max_dd_micro = simulator.max_drawdown();
    tel_.free_margin_micro = asnap.free_margin;
    tel_.exposure_notional_micro = asnap.total_exposure_notional;
    tel_.daily_limit_micro = rules.max_daily_loss_abs;
    tel_.overall_limit_micro = rules.max_overall_dd_abs;
    tel_.daily_headroom_micro = daily_hr;
    tel_.overall_headroom_micro = overall_hr;
    tel_.open_heat_micro = asnap.total_open_risk_micro;
    tel_.open_heat_cap_micro = heat_cap;
    tel_.drawdown_throttle_bps = throttle_bps;
    tel_.consecutive_losses = engine.consecutive_losses();
    tel_.cooldown_remaining_s = engine.cooldown_remaining_s(now_ns);
    tel_.last_price_micro = primary_px;
    tel_.asset_prices_micro = latest_prices;
    tel_.open_positions.clear();
    for (const auto& p : positions) {
      const bool be_armed =
          p.stop_price > 0 && ((p.side == core::PositionSide::Long && p.stop_price >= p.entry_price) ||
                               (p.side == core::PositionSide::Short && p.stop_price <= p.entry_price));
      tel_.open_positions.push_back({p.asset.base, std::string(core::to_string(p.side)),
                                     p.quantity, p.entry_price, p.mark_price, p.unrealized_pnl,
                                     p.stop_price, 0, be_armed, 0, p.open_heat_micro()});
    }
    record_equity_point_(idx, asnap.equity, primary_px);
    ++telemetry_version_;
  };

  auto drain_sim_manual_actions = [&]() {
    auto pending = drain_manual_actions_();
    if (pending.empty()) return;
    for (auto& act : pending) {
      if (act->type == PendingManualAction::Type::ClosePosition) {
        const auto rep = order_manager.close_position(account, act->close_asset);
        const std::string status_s = nlohmann::json(rep.status).get<std::string>();
        const bool ok = (rep.status == schemas::v1::ExecutionStatusV1::Filled ||
                         rep.status == schemas::v1::ExecutionStatusV1::PartiallyFilled ||
                         rep.status == schemas::v1::ExecutionStatusV1::Accepted);
        push_event_(ok ? "ok" : "warn",
                    "Manual close " + act->close_asset + " -> " + status_s +
                        (rep.detail.empty() ? "" : " (" + rep.detail + ")"));
        act->finish({
            {"ok", ok},
            {"outcome", ok ? "closed" : "reject"},
            {"reason", status_s},
            {"exec_status", status_s},
            {"detail", rep.detail},
            {"asset", act->close_asset},
            {"qty", core::format_qty_nano(rep.filled_quantity_nano)},
            {"avg_fill_usd", micro_to_usd(rep.average_fill_price_micro)},
        });
      } else {
        auto intent = std::move(act->intent);
        if (intent.intent_uuid.empty()) intent.intent_uuid = ulid.next();
        intent.emitted_at_ns = clock.now_ns();
        const auto decision = engine.evaluate(intent);
        const std::string out_s = nlohmann::json(decision.outcome).get<std::string>();
        const std::string rsn_s = nlohmann::json(decision.reason).get<std::string>();
        if (decision.outcome == schemas::v1::RiskOutcomeV1::Reject ||
            !decision.command.has_value()) {
          push_event_("warn", "Manual order rejected (" + intent.asset_base + "): " + rsn_s);
          act->finish({
              {"ok", false},
              {"outcome", out_s},
              {"reason", rsn_s},
              {"detail", decision.detail},
              {"asset", intent.asset_base},
          });
        } else {
          ++orders_sent;
          const auto& cmd = *decision.command;
          const auto rep = order_manager.execute(cmd);
          const std::string status_s = nlohmann::json(rep.status).get<std::string>();
          const bool ok = (rep.status == schemas::v1::ExecutionStatusV1::Filled ||
                           rep.status == schemas::v1::ExecutionStatusV1::PartiallyFilled ||
                           rep.status == schemas::v1::ExecutionStatusV1::Accepted);
          push_event_(ok ? "ok" : "warn",
                      "Manual " + cmd.position_side + " " + cmd.asset_base + " qty=" +
                          core::format_qty_nano(cmd.quantity_nano) + " -> " + status_s);
          act->finish({
              {"ok", ok},
              {"outcome", out_s},
              {"reason", rsn_s},
              {"exec_status", status_s},
              {"detail", rep.detail},
              {"asset", cmd.asset_base},
              {"side", cmd.position_side},
              {"qty", core::format_qty_nano(rep.filled_quantity_nano > 0 ? rep.filled_quantity_nano
                                                                         : cmd.quantity_nano)},
              {"avg_fill_usd", micro_to_usd(rep.average_fill_price_micro > 0
                                                ? rep.average_fill_price_micro
                                                : cmd.entry_limit_price_micro)},
          });
        }
      }
    }
  };

  std::size_t idx = 0;
  while (idx < ticks.size() && !stop_req_.load(std::memory_order_acquire)) {
    const std::size_t batch_end = std::min(ticks.size(), idx + static_cast<std::size_t>(batch_sz));
    bool tripped = false;

    for (; idx < batch_end; ++idx) {
      if (kill_req_.load(std::memory_order_acquire)) {
        kill.force_arm(schemas::v1::KillSwitchReasonV1::ManualHalt, "ui_emergency_kill");
        sm.transition(app::AppState::Flattening);
        order_manager.flatten_all(account);
        sm.transition(app::AppState::Halted);
        push_event_("error", "Flattened all positions -> HALTED");
        tripped = true;
        break;
      }

      drain_sim_manual_actions();

      const auto& t = ticks[idx];
      clock.set(t.at_ns);
      if (simulator.tick(t)) {
        bus.drain([&](core::Event& ev) {
          std::visit(
              [&](auto&& e) {
                using T = std::decay_t<decltype(e)>;
                if constexpr (std::is_same_v<T, schemas::v1::FillV1>) {
                  if (const auto sit = strategies.find(e.asset_base); sit != strategies.end()) {
                    sit->second->on_fill(e);
                  }
                } else if constexpr (std::is_same_v<T, schemas::v1::PositionUpdateV1>) {
                  if (const auto sit = strategies.find(e.asset_base); sit != strategies.end()) {
                    sit->second->on_position(e);
                  }
                  if (e.quantity_nano == 0 && e.realized_pnl_micro != 0) {
                    engine.record_trade_outcome(e.realized_pnl_micro > 0, e.at_ns);
                  }
                }
              },
              ev);
        });
      }

      latest_prices[t.base] = t.mark_micro;
      auto& st = snap.asset(t.base);
      st.push(t.mark_micro, t.at_ns);
      st.bid = t.mark_micro;
      st.ask = t.mark_micro;

      const auto m = account.fast_metrics();
      snap.at_ns = t.at_ns;
      snap.equity = m.equity;
      snap.overall_headroom =
          std::max<core::Money>(m.equity - rules.dd_floor_from(m.high_water_mark), 0);
      snap.daily_headroom =
          std::max<core::Money>(m.equity - rules.daily_floor_from(engine.daily_snapshot()), 0);

      if (t.at_ns >= next_day_ns) {
        engine.set_daily_snapshot(m.equity);
        next_day_ns = core::Clock::next_utc_midnight_ns(t.at_ns);
      }

      auto trip = kill.check_floating_values(m.equity, m.high_water_mark, rules);
      if (!trip) trip = kill.check_daily_values(m.equity, rules, engine.daily_snapshot());
      if (trip) {
        sm.transition(app::AppState::Flattening);
        order_manager.flatten_all(account);
        sm.transition(app::AppState::Halted);
        push_event_("error", "KillSwitch tripped (" + trip->detail + ") -> HALTED");
        tripped = true;
        break;
      }

      const auto sit = strategies.find(t.base);
      if (sit != strategies.end() && !account.has_open_position(t.base)) {
        if (auto intent = sit->second->on_market(snap)) {
          if (intent->intent_uuid.empty()) intent->intent_uuid = ulid.next();
          auto d = engine.evaluate(*intent);
          if (d.outcome != schemas::v1::RiskOutcomeV1::Reject && d.command.has_value()) {
            ++orders_sent;
            order_manager.execute(*d.command);
          }
        }
      }
    }

    const core::Price last_px = ticks[idx > 0 ? idx - 1 : 0].mark_micro;
    publish_telemetry(idx, last_px);
    if (tripped) break;
    if (delay_ms > 0 && idx < ticks.size() && !stop_req_.load(std::memory_order_acquire)) {
      std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
    }
  }

  journal.commit_batch();
  for (auto& [_, strat] : strategies) {
    strat->on_shutdown();
  }
  publish_telemetry(idx, ticks[idx > 0 ? idx - 1 : 0].mark_micro);
  push_event_("info", "Sim session finished (" + std::to_string(idx) + " ticks, state=" +
                          app::to_string(sm.state()) + ")");
  running_.store(false, std::memory_order_release);
  reject_pending_manual_actions_("session ended before manual action executed");
}

#ifdef QUICKTRADE_HAS_HYPERLIQUID
void SessionController::run_hl_loop_(StartSessionRequest req,
                                     std::string params_path,
                                     std::string priv_hex) {
  struct RunningResetGuard {
    SessionController& self;
    ~RunningResetGuard() {
      self.running_.store(false, std::memory_order_release);
      self.reject_pending_manual_actions_("session ended before manual action executed");
    }
  } running_guard{*this};

  try {
    auto signer = venue::HyperliquidSigner::from_hex_key(priv_hex);
    if (!signer.has_value()) {
      push_event_("error", "Invalid private key: " + signer.error().message);
      std::lock_guard<std::mutex> sl(state_mu_);
      tel_.app_state = "HALTED";
      tel_.error_msg = signer.error().message;
      ++telemetry_version_;
      return;
    }

    venue::CurlHttpTransport http;
    venue::TlsWsTransport ws;
    core::SystemClock clock;

    venue::HyperliquidSessionConfig scfg;
    scfg.mainnet = req.mainnet;
    scfg.allow_mainnet = allow_mainnet_;
    scfg.dry_run = req.dry_run;
    scfg.use_ws = true;
    scfg.reconcile_ms = 10000;
    scfg.account_address = env_or_empty("HYPERLIQUID_ACCOUNT_ADDRESS");
    scfg.vault_address = env_or_empty("HYPERLIQUID_VAULT_ADDRESS");
    scfg.assets = resolve_assets(req);
    scfg.strategy_name = req.strategy;
    scfg.params_path = std::move(params_path);

    venue::HyperliquidSessionCallbacks cbs;
    cbs.on_event = [this](std::string_view level, std::string_view msg) {
      push_event_(std::string(level), std::string(msg));
    };
    cbs.drain_manual_actions = [this](std::vector<venue::HyperliquidManualAction>& out) {
      auto pending = drain_manual_actions_();
      for (auto& act : pending) {
        venue::HyperliquidManualAction ha;
        ha.type = (act->type == PendingManualAction::Type::ClosePosition)
                      ? venue::HyperliquidManualAction::Type::ClosePosition
                      : venue::HyperliquidManualAction::Type::SubmitIntent;
        ha.intent = act->intent;
        ha.close_asset = act->close_asset;
        ha.complete = [act](venue::HyperliquidManualResult r) {
          act->finish({
              {"ok", r.ok},
              {"outcome", std::move(r.outcome)},
              {"reason", std::move(r.reason)},
              {"exec_status", std::move(r.exec_status)},
              {"detail", std::move(r.detail)},
              {"asset", act->type == PendingManualAction::Type::ClosePosition
                            ? act->close_asset
                            : act->intent.asset_base},
              {"qty", core::format_qty_nano(r.qty_nano)},
              {"avg_fill_usd", micro_to_usd(r.avg_fill_micro)},
          });
        };
        out.push_back(std::move(ha));
      }
    };
    cbs.on_telemetry = [this](const venue::HyperliquidSessionSnapshot& s) {
      std::lock_guard<std::mutex> sl(state_mu_);
      tel_.app_state = app::to_string(s.app_state);
      tel_.kill_switch_armed =
          s.kill_switch_armed || kill_req_.load(std::memory_order_acquire);
      if (s.kill_switch_armed && !s.kill_reason.empty()) tel_.kill_reason = s.kill_reason;
      tel_.ws_connected = s.ws_connected;
      tel_.ws_reconnects = s.ws_reconnects;
      tel_.ticks = s.ticks;
      tel_.orders_sent = s.orders_sent;
      tel_.fills = s.fills;
      tel_.breakeven_moves = s.stops_amended;
      if (tel_.initial_equity_micro == 0 && s.equity_micro > 0) {
        tel_.initial_equity_micro = s.equity_micro;
      }
      tel_.equity_micro = s.equity_micro;
      tel_.balance_micro = s.balance_micro;
      tel_.hwm_micro = s.hwm_micro;
      tel_.max_dd_micro = std::max(tel_.max_dd_micro, s.hwm_micro - s.equity_micro);
      tel_.free_margin_micro = s.free_margin_micro;
      tel_.exposure_notional_micro = s.exposure_notional_micro;
      tel_.daily_limit_micro = s.daily_limit_micro;
      tel_.overall_limit_micro = s.overall_limit_micro;
      tel_.daily_headroom_micro = s.daily_headroom_micro;
      tel_.overall_headroom_micro = s.overall_headroom_micro;
      tel_.open_heat_micro = s.open_heat_micro;
      tel_.open_heat_cap_micro = s.open_heat_cap_micro;
      tel_.drawdown_throttle_bps = s.drawdown_throttle_bps;
      tel_.consecutive_losses = s.consecutive_losses;
      tel_.cooldown_remaining_s = s.cooldown_remaining_s;
      tel_.last_price_micro = s.primary_price_micro;
      tel_.asset_prices_micro = s.asset_prices_micro;
      std::unordered_map<std::string, const risk::TrailingStopTracker::TrackState*> trail_map;
      for (const auto& ts : s.trailing_stops) {
        trail_map.emplace(ts.asset_base, &ts);
      }
      tel_.open_positions.clear();
      for (const auto& p : s.open_positions) {
        core::Price stop_px = p.stop_price;
        core::Price best_mk = 0;
        bool be_armed = false;
        std::uint64_t sl_oid = 0;
        if (const auto tit = trail_map.find(p.asset.base); tit != trail_map.end()) {
          if (tit->second->current_stop_micro > 0) stop_px = tit->second->current_stop_micro;
          best_mk = tit->second->best_mark_micro;
          be_armed = tit->second->breakeven_armed;
          sl_oid = tit->second->sl_oid;
        }
        tel_.open_positions.push_back({p.asset.base, std::string(core::to_string(p.side)),
                                       p.quantity, p.entry_price, p.mark_price, p.unrealized_pnl,
                                       stop_px, best_mk, be_armed, sl_oid, p.open_heat_micro()});
      }
      if (s.equity_micro > 0 || s.primary_price_micro > 0) {
        record_equity_point_(s.ticks, s.equity_micro, s.primary_price_micro);
      }
      ++telemetry_version_;
    };

    venue::HyperliquidSession session(cfg_, std::move(scfg), std::move(*signer), http, &ws, clock,
                                      std::move(cbs));
    const auto summary = session.run(stop_req_, kill_req_, [this]() {
      std::lock_guard<std::mutex> sl(state_mu_);
      return tel_.kill_reason;
    });

    if (!summary.ok && !summary.error.empty()) {
      std::lock_guard<std::mutex> sl(state_mu_);
      tel_.app_state = "HALTED";
      tel_.error_msg = summary.error;
      ++telemetry_version_;
    }
  } catch (const std::exception& e) {
    QUICKTRADE_LOG_ERROR("Hyperliquid session terminated with exception: {}", e.what());
    push_event_("error", std::string("Session exception: ") + e.what());
    std::lock_guard<std::mutex> sl(state_mu_);
    tel_.app_state = "HALTED";
    tel_.error_msg = e.what();
    ++telemetry_version_;
  }
}
#endif

nlohmann::json SessionController::build_status_json_locked_(bool is_running) const {
  nlohmann::json pos_arr = nlohmann::json::array();
  for (const auto& p : tel_.open_positions) {
    pos_arr.push_back({
        {"asset", p.asset},
        {"side", p.side},
        {"qty", core::format_qty_nano(p.qty_nano)},
        {"entry_usd", micro_to_usd(p.entry_micro)},
        {"mark_usd", micro_to_usd(p.mark_micro)},
        {"upnl_usd", micro_to_usd(p.upnl_micro)},
        {"stop_usd", micro_to_usd(p.stop_micro)},
        {"best_mark_usd", micro_to_usd(p.best_mark_micro)},
        {"breakeven_armed", p.breakeven_armed},
        {"sl_oid", p.sl_oid},
        {"open_heat_usd", micro_to_usd(p.open_heat_micro)},
    });
  }
  nlohmann::json hist = nlohmann::json::array();
  for (const auto& pt : tel_.equity_history) {
    hist.push_back({{"t", pt.tick}, {"eq", pt.equity_usd}, {"px", pt.price_usd}});
  }
  nlohmann::json evs = nlohmann::json::array();
  for (const auto& e : tel_.recent_events) {
    evs.push_back({{"ts", e.ts_s}, {"level", e.level}, {"msg", e.msg}});
  }
  nlohmann::json px_map = nlohmann::json::object();
  for (const auto& [sym, px] : tel_.asset_prices_micro) {
    px_map[sym] = micro_to_usd(px);
  }
  return {
      {"ok", true},
      {"running", is_running},
      {"mode", tel_.mode},
      {"strategy", tel_.strategy},
      {"asset", tel_.asset},
      {"assets", tel_.assets},
      {"asset_prices", std::move(px_map)},
      {"dry_run", tel_.dry_run},
      {"mainnet", tel_.mainnet},
      {"mainnet_allowed", allow_mainnet_},
      {"app_state", tel_.app_state},
      {"kill_switch_armed", tel_.kill_switch_armed},
      {"kill_reason", tel_.kill_reason},
      {"ws_connected", tel_.ws_connected},
      {"ws_reconnects", tel_.ws_reconnects},
      {"ticks", tel_.ticks},
      {"total_ticks", tel_.total_ticks},
      {"orders_sent", tel_.orders_sent},
      {"fills", tel_.fills},
      {"closes", tel_.closes},
      {"wins", tel_.wins},
      {"losses", tel_.losses},
      {"breakeven_moves", tel_.breakeven_moves},
      {"initial_equity_usd", micro_to_usd(tel_.initial_equity_micro)},
      {"equity_usd", micro_to_usd(tel_.equity_micro)},
      {"balance_usd", micro_to_usd(tel_.balance_micro)},
      {"hwm_usd", micro_to_usd(tel_.hwm_micro)},
      {"max_dd_usd", micro_to_usd(tel_.max_dd_micro)},
      {"net_pnl_usd", micro_to_usd(tel_.equity_micro - tel_.initial_equity_micro)},
      {"free_margin_usd", micro_to_usd(tel_.free_margin_micro)},
      {"exposure_notional_usd", micro_to_usd(tel_.exposure_notional_micro)},
      {"daily_headroom_usd", micro_to_usd(tel_.daily_headroom_micro)},
      {"overall_headroom_usd", micro_to_usd(tel_.overall_headroom_micro)},
      {"daily_limit_usd", micro_to_usd(tel_.daily_limit_micro)},
      {"overall_limit_usd", micro_to_usd(tel_.overall_limit_micro)},
      {"floating_loss_trip_bps", cfg_.limits.floating_loss_trip_bps},
      {"daily_loss_trip_bps", cfg_.limits.daily_loss_trip_bps},
      {"open_heat_usd", micro_to_usd(tel_.open_heat_micro)},
      {"open_heat_cap_usd", micro_to_usd(tel_.open_heat_cap_micro)},
      {"drawdown_throttle_bps", tel_.drawdown_throttle_bps},
      {"consecutive_losses", tel_.consecutive_losses},
      {"cooldown_remaining_s", tel_.cooldown_remaining_s},
      {"last_price_usd", micro_to_usd(tel_.last_price_micro)},
      {"error", tel_.error_msg},
      {"open_positions", std::move(pos_arr)},
      {"equity_history", std::move(hist)},
      {"recent_events", std::move(evs)},
  };
}

nlohmann::json SessionController::status_json() const {
  std::lock_guard<std::mutex> sl(state_mu_);
  return build_status_json_locked_(running_.load(std::memory_order_acquire));
}

std::string SessionController::status_json_string() const {
  return status_json_with_etag().first;
}

std::pair<std::string, std::string> SessionController::status_json_with_etag() const {
  std::lock_guard<std::mutex> sl(state_mu_);
  const bool cur_running = running_.load(std::memory_order_acquire);
  if (cached_status_version_ != telemetry_version_ || cached_status_running_ != cur_running) {
    cached_status_json_ = build_status_json_locked_(cur_running).dump();
    cached_status_version_ = telemetry_version_;
    cached_status_running_ = cur_running;
  }
  std::string etag =
      "\"v" + std::to_string(cached_status_version_) + "-" + (cur_running ? "1" : "0") + "\"";
  return {cached_status_json_, std::move(etag)};
}

nlohmann::json SessionController::strategies_json() const {
  nlohmann::json arr = nlohmann::json::array();
  for (const auto& s : cfg_.strategies) {
    arr.push_back({{"name", s.name}, {"params_path", s.params_path}, {"enabled", s.enabled}});
  }
#ifdef QUICKTRADE_HAS_HYPERLIQUID
  const bool hl_compiled = true;
#else
  const bool hl_compiled = false;
#endif
  return {
      {"ok", true},
      {"strategies", std::move(arr)},
      {"hyperliquid_compiled", hl_compiled},
      {"hyperliquid_key_configured", !env_or_empty("HYPERLIQUID_PRIVATE_KEY").empty()},
      {"mainnet_allowed", allow_mainnet_},
      {"rules",
       {
           {"initial_balance_usd", micro_to_usd(cfg_.rules.initial_balance)},
           {"profit_target_usd", micro_to_usd(cfg_.rules.profit_target)},
           {"max_overall_dd_usd", micro_to_usd(cfg_.rules.max_overall_dd)},
           {"max_daily_loss_usd", micro_to_usd(cfg_.rules.max_daily_loss)},
       }},
      {"limits",
       {
           {"max_risk_per_trade_bps", cfg_.limits.max_risk_per_trade_bps},
           {"max_daily_headroom_use_bps", cfg_.limits.max_daily_headroom_use_bps},
           {"max_overall_headroom_use_bps", cfg_.limits.max_overall_headroom_use_bps},
           {"floating_loss_trip_bps", cfg_.limits.floating_loss_trip_bps},
           {"daily_loss_trip_bps", cfg_.limits.daily_loss_trip_bps},
           {"max_leverage_btc_eth", cfg_.limits.max_leverage_btc_eth},
           {"max_leverage_other_crypto", cfg_.limits.max_leverage_other_crypto},
           {"round_trip_cost_bps", cfg_.limits.round_trip_cost_bps},
           {"breakeven_trigger_r_bps", cfg_.limits.breakeven_trigger_r_bps},
           {"trail_distance_r_bps", cfg_.limits.trail_distance_r_bps},
           {"drawdown_throttle_start_bps", cfg_.limits.drawdown_throttle_start_bps},
           {"drawdown_min_scale_bps", cfg_.limits.drawdown_min_scale_bps},
           {"max_open_positions", cfg_.limits.max_open_positions},
           {"max_portfolio_open_risk_bps", cfg_.limits.max_portfolio_open_risk_bps},
           {"loss_streak_trigger", cfg_.limits.loss_streak_trigger},
           {"loss_streak_cooldown_s", cfg_.limits.loss_streak_cooldown_s},
           {"funding_interval_s", cfg_.limits.funding_interval_s},
           {"funding_rate_ppm", cfg_.limits.funding_rate_ppm},
       }},
  };
}

nlohmann::json SessionController::journal_json(std::size_t limit) const {
  const std::size_t clamped_limit = std::clamp<std::size_t>(limit, 1, 200);
  const std::string& path = cfg_.paths.journal_path;
  std::error_code ec;
  if (path.empty() || path == ":memory:" || !std::filesystem::exists(path, ec) || ec) {
    return {
        {"ok", true},
        {"exists", false},
        {"path", path},
        {"recovery",
         {
             {"max_hwm_usd", 0.0},
             {"daily_reset_today", false},
             {"last_daily_reset_usd", 0.0},
             {"unresolved_intents", 0},
             {"total_trades", 0},
             {"wins", 0},
             {"losses", 0},
             {"consecutive_losses", 0},
             {"realized_pnl_usd", 0.0},
             {"fees_usd", 0.0},
             {"kill_switch_trips", 0},
             {"reconcile_divergences", 0},
         }},
        {"trailing_stops", nlohmann::json::array()},
        {"events", nlohmann::json::array()},
    };
  }

  try {
    core::SystemClock wall;
    const core::Nanos now_ns = wall.now_ns();
    persist::Journal journal(path, /*read_only=*/true);
    const auto rec = journal.reconstruct_state(now_ns);
    risk::TrailingStopTracker trail;
    if (auto blob = journal.get_strategy_state("trailing_stops"); blob.has_value()) {
      (void)trail.deserialize_json(*blob);
    }
    nlohmann::json tracked = nlohmann::json::array();
    for (const auto& [_, st] : trail.all()) {
      tracked.push_back({
          {"asset", st.asset_base},
          {"side", st.side == core::PositionSide::Long ? "long" : "short"},
          {"qty", core::format_qty_nano(st.quantity_nano)},
          {"entry_usd", micro_to_usd(st.entry_price_micro)},
          {"stop_usd", micro_to_usd(st.current_stop_micro)},
          {"best_mark_usd", micro_to_usd(st.best_mark_micro)},
          {"breakeven_armed", st.breakeven_armed},
          {"sl_oid", st.sl_oid},
      });
    }
    nlohmann::json events = nlohmann::json::array();
    for (const auto& ev : journal.tail(clamped_limit)) {
      events.push_back({
          {"id", ev.id},
          {"ts_s", ev.at_ns / 1'000'000'000LL},
          {"kind", ev.kind},
          {"payload", ev.payload},
      });
    }
    return {
        {"ok", true},
        {"exists", true},
        {"path", path},
        {"recovery",
         {
             {"max_hwm_usd", micro_to_usd(rec.max_hwm_micro)},
             {"daily_reset_today", rec.daily_reset_matches_utc_day(now_ns)},
             {"last_daily_reset_usd",
              rec.last_daily_reset.has_value() ? micro_to_usd(rec.last_daily_reset->equity) : 0.0},
             {"unresolved_intents", rec.unresolved_intents.size()},
             {"total_trades", rec.total_trades},
             {"wins", rec.wins},
             {"losses", rec.losses},
             {"consecutive_losses", rec.consecutive_losses},
             {"realized_pnl_usd", micro_to_usd(rec.total_realized_pnl_micro)},
             {"fees_usd", micro_to_usd(rec.total_fees_micro)},
             {"kill_switch_trips", rec.kill_switch_trips},
             {"reconcile_divergences", rec.reconcile_divergences},
         }},
        {"trailing_stops", std::move(tracked)},
        {"events", std::move(events)},
    };
  } catch (const std::exception& e) {
    return {{"ok", false}, {"error", std::string("journal read failed: ") + e.what()}};
  }
}

nlohmann::json SessionController::run_backtest(const nlohmann::json& params) const {
  using Clock = std::chrono::steady_clock;
  const auto t0 = Clock::now();

  std::string strategy_req = "all";
  std::string source = "synthetic";
  std::string interval = "15m";
  int hours = 168;
  int ticks_n = 2000;
  int wf_folds = 4;
  int funding_ppm = cfg_.limits.funding_rate_ppm;
  std::uint64_t seed = 7;
  StartSessionRequest asset_helper;
  asset_helper.asset = "BTC";

  try {
    strategy_req = params.value("strategy", std::string("all"));
    source = params.value("source", std::string("synthetic"));
    interval = params.value("interval", std::string("15m"));
    hours = std::clamp(params.value("hours", 168), 6, 504);
    ticks_n = params.value("ticks", 2000);
    wf_folds = std::clamp(params.value("walk_forward", 4), 1, 8);
    funding_ppm = std::clamp(params.value("funding_ppm", cfg_.limits.funding_rate_ppm), -500, 500);
    if (params.contains("seed")) {
      if (!params["seed"].is_number_integer() && !params["seed"].is_number_unsigned()) {
        return {{"ok", false}, {"error", "seed must be an integer"}};
      }
      const auto s_signed = params["seed"].get<std::int64_t>();
      seed = s_signed > 0 ? static_cast<std::uint64_t>(s_signed) : 7ULL;
    }
    asset_helper.asset = params.value("asset", std::string("BTC"));
    if (params.contains("assets")) {
      if (params["assets"].is_string()) {
        asset_helper.asset = params["assets"].get<std::string>();
      } else if (params["assets"].is_array()) {
        for (const auto& item : params["assets"]) {
          if (item.is_string()) asset_helper.assets.push_back(item.get<std::string>());
        }
      } else {
        return {{"ok", false}, {"error", "assets must be a CSV string or array of strings"}};
      }
    }
  } catch (const std::exception& e) {
    return {{"ok", false}, {"error", std::string("invalid backtest parameters: ") + e.what()}};
  }

  if (source != "synthetic" && source != "mainnet" && source != "testnet") {
    return {{"ok", false}, {"error", "invalid source: expected 'synthetic', 'mainnet', or 'testnet'"}};
  }
  if (source != "synthetic") {
    const bool valid_iv = (interval == "1m" || interval == "3m" || interval == "5m" ||
                           interval == "15m" || interval == "30m" || interval == "1h" ||
                           interval == "4h");
    if (!valid_iv) {
      return {{"ok", false},
              {"error", "invalid interval: expected 1m, 3m, 5m, 15m, 30m, 1h, or 4h"}};
    }
  }

  auto coins = resolve_assets(asset_helper);
  if (source != "synthetic" && coins.size() > 6) {
    coins.resize(6);
  }
  const int max_per_asset = std::max(400, 40'000 / static_cast<int>(coins.size()));
  ticks_n = std::clamp(ticks_n, 400, std::min(20'000, max_per_asset));

  std::vector<std::pair<std::string, std::string>> targets;
  if (strategy_req == "all") {
    for (const auto& s : cfg_.strategies) {
      targets.emplace_back(s.name, s.params_path);
    }
    if (targets.empty()) {
      targets.emplace_back("adaptive", "");
    }
  } else {
    const std::string pp = resolve_params_path_(strategy_req);
    auto probe = strategy::load_strategy(strategy_req, pp);
    if (!probe) {
      return {{"ok", false}, {"error", "unknown or invalid strategy: " + strategy_req}};
    }
    targets.emplace_back(strategy_req, pp);
  }

  std::vector<schemas::v1::TickV1> ticks;
  if (source == "synthetic") {
    ticks = app::SimRunner::make_multi_asset_ticks(ticks_n, seed, coins);
  } else {
#ifdef QUICKTRADE_HAS_HYPERLIQUID
    venue::CurlHttpTransport http;
    core::SystemClock wall;
    const std::int64_t end_ms = wall.now_ms();
    const std::int64_t start_ms = end_ms - static_cast<std::int64_t>(hours) * 3600LL * 1000LL;
    const bool use_mainnet = (source == "mainnet");
    for (const auto& coin : coins) {
      auto cres = venue::HyperliquidExecutor::fetch_candles(http, coin, interval, start_ms, end_ms,
                                                            use_mainnet, /*timeout_ms=*/12000);
      if (!cres.has_value()) {
        return {{"ok", false},
                {"error", "Hyperliquid candle fetch failed for " + coin + ": " +
                              cres.error().message}};
      }
      ticks.reserve(ticks.size() + cres->size());
      for (const auto& c : *cres) {
        if (c.close_micro <= 0) continue;
        schemas::v1::TickV1 tk;
        tk.at_ns = c.close_ms * 1'000'000LL;
        tk.base = coin;
        tk.mark_micro = c.close_micro;
        tk.bid_micro = c.close_micro;
        tk.ask_micro = c.close_micro;
        ticks.push_back(std::move(tk));
      }
    }
    if (ticks.size() < 40) {
      return {{"ok", false}, {"error", "insufficient Hyperliquid candles returned for backtest"}};
    }
    std::sort(ticks.begin(), ticks.end(), [](const schemas::v1::TickV1& a, const schemas::v1::TickV1& b) {
      if (a.at_ns != b.at_ns) return a.at_ns < b.at_ns;
      return a.base < b.base;
    });
#else
    return {{"ok", false}, {"error", "Hyperliquid support not compiled for live candle backtest"}};
#endif
  }

  nlohmann::json rows = nlohmann::json::array();
  for (const auto& [sname, spath] : targets) {
    app::SimRunner::Config rcfg;
    rcfg.strategy_name = sname;
    rcfg.params_path = spath;
    rcfg.journal_path = ":memory:";
    rcfg.assets = coins;
    rcfg.funding_rate_ppm = funding_ppm;
    rcfg.close_at_end = true;
    rcfg.parallel_walk_forward = true;

    app::SimRunner runner(cfg_, rcfg);
    bool ok = true;
    const auto sum = runner.run_ticks(ticks, &ok);

    nlohmann::json row = {
        {"strategy", sum.strategy.empty() ? sname : sum.strategy},
        {"ok", ok},
        {"ticks", sum.ticks},
        {"net_pnl_usd", micro_to_usd(sum.net_pnl_micro())},
        {"net_return_pct", sum.net_return_pct()},
        {"max_dd_usd", micro_to_usd(sum.max_drawdown_micro)},
        {"max_dd_pct", sum.max_drawdown_pct()},
        {"sharpe", sum.sharpe_per_trade()},
        {"sortino", sum.sortino_per_trade()},
        {"profit_factor", sum.profit_factor()},
        {"win_rate_pct", sum.win_rate() * 100.0},
        {"trades", sum.closes},
        {"wins", sum.wins},
        {"losses", sum.losses},
        {"breakeven_moves", sum.breakeven_moves},
        {"trail_updates", sum.trail_updates},
        {"fees_usd", micro_to_usd(sum.total_fees_micro)},
        {"funding_usd", micro_to_usd(sum.total_funding_micro)},
        {"halted", sum.kill_switch_tripped},
        {"final_state", sum.final_state},
    };

    if (wf_folds >= 2) {
      bool wf_ok = true;
      const auto wf = runner.run_walk_forward(ticks, wf_folds, &wf_ok);
      nlohmann::json folds_arr = nlohmann::json::array();
      for (std::size_t fi = 0; fi < wf.folds.size(); ++fi) {
        const auto& f = wf.folds[fi];
        folds_arr.push_back({
            {"fold", fi + 1},
            {"net_pnl_usd", micro_to_usd(f.net_pnl_micro())},
            {"max_dd_usd", micro_to_usd(f.max_drawdown_micro)},
            {"trades", f.closes},
            {"win_rate_pct", f.win_rate() * 100.0},
            {"profit_factor", f.profit_factor()},
            {"halted", f.kill_switch_tripped},
        });
      }
      row["walk_forward"] = {
          {"folds_requested", wf.folds_requested},
          {"folds_survived", wf.folds_survived},
          {"profitable_folds", wf.profitable_folds},
          {"survival_rate_pct", wf.survival_rate() * 100.0},
          {"consistency_rate_pct", wf.consistency_rate() * 100.0},
          {"total_net_pnl_usd", micro_to_usd(wf.total_net_pnl_micro)},
          {"worst_fold_dd_usd", micro_to_usd(wf.worst_fold_dd_micro)},
          {"avg_profit_factor", wf.avg_profit_factor},
          {"folds", std::move(folds_arr)},
      };
    }
    rows.push_back(std::move(row));
  }

  const double elapsed_ms =
      static_cast<double>(
          std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - t0).count()) /
      1000.0;
  return {
      {"ok", true},
      {"elapsed_ms", elapsed_ms},
      {"source", source},
      {"interval", source == "synthetic" ? "30s" : interval},
      {"hours", source == "synthetic" ? 0 : hours},
      {"assets", coins},
      {"ticks", ticks.size()},
      {"walk_forward", wf_folds},
      {"funding_ppm", funding_ppm},
      {"seed", seed},
      {"results", std::move(rows)},
  };
}

nlohmann::json SessionController::preview_risk(const nlohmann::json& params) const {
  std::string err;
  auto parsed = parse_manual_intent_json(params, err);
  if (!parsed.has_value()) {
    return {{"ok", false}, {"error", err}};
  }
  auto intent = std::move(*parsed);

  Telemetry snap_tel;
  bool is_running = false;
  {
    std::lock_guard<std::mutex> sl(state_mu_);
    snap_tel = tel_;
    is_running = running_.load(std::memory_order_acquire);
  }

  core::SystemClock wall;
  const core::Nanos now_ns = wall.now_ns();
  core::Ulid ulid{static_cast<std::uint64_t>(now_ns)};

  account::Account mirror(/*thread_safe=*/false);
  const core::Money eq =
      snap_tel.equity_micro > 0 ? snap_tel.equity_micro : cfg_.rules.initial_balance;
  const core::Money hwm = std::max(eq, snap_tel.hwm_micro);
  core::Money total_upnl = 0;
  for (const auto& p : snap_tel.open_positions) total_upnl += p.upnl_micro;
  mirror.apply_account_update(eq - total_upnl, total_upnl, 0, 0, hwm);
  for (const auto& p : snap_tel.open_positions) {
    account::Position pos;
    pos.id = core::PositionId{"preview-" + p.asset};
    pos.asset = core::Asset{p.asset};
    pos.side = (p.side == "short") ? core::PositionSide::Short : core::PositionSide::Long;
    pos.quantity = p.qty_nano;
    pos.entry_price = p.entry_micro;
    pos.mark_price = p.mark_micro > 0 ? p.mark_micro : p.entry_micro;
    pos.unrealized_pnl = p.upnl_micro;
    pos.stop_price = p.stop_micro;
    mirror.upsert_position(std::move(pos));
  }

  account::ChallengeRules rules;
  rules.initial_balance =
      snap_tel.initial_equity_micro > 0 ? snap_tel.initial_equity_micro : cfg_.rules.initial_balance;
  rules.profit_target_abs = cfg_.rules.profit_target;
  rules.max_overall_dd_abs =
      snap_tel.overall_limit_micro > 0 ? snap_tel.overall_limit_micro : cfg_.rules.max_overall_dd;
  rules.max_daily_loss_abs =
      snap_tel.daily_limit_micro > 0 ? snap_tel.daily_limit_micro : cfg_.rules.max_daily_loss;
  rules.drawdown_type = "static";

  app::StateMachine sm;
  sm.transition(app::AppState::Reconciling);
  sm.transition(app::AppState::Live);
  if (is_running) {
    if (snap_tel.app_state == "BLIND") sm.transition(app::AppState::Blind);
    else if (snap_tel.app_state == "FLATTENING") sm.transition(app::AppState::Flattening);
    else if (snap_tel.app_state == "HALTED") sm.transition(app::AppState::Halted);
  }

  risk::RateLimiter rate(cfg_.limits.normal_rate_per_min, cfg_.limits.reserved_rate_per_min, wall);
  risk::LeverageCap lev(cfg_.limits.max_leverage_btc_eth, cfg_.limits.max_leverage_other_crypto);
  risk::SizingPolicy sizing(risk::SizingPolicy::Caps{
      .max_risk_per_trade_bps = cfg_.limits.max_risk_per_trade_bps,
      .max_daily_headroom_use_bps = cfg_.limits.max_daily_headroom_use_bps,
      .max_overall_headroom_use_bps = cfg_.limits.max_overall_headroom_use_bps,
      .drawdown_throttle_start_bps = cfg_.limits.drawdown_throttle_start_bps,
      .drawdown_min_scale_bps = cfg_.limits.drawdown_min_scale_bps,
  });
  risk::KillSwitch kill(
      risk::KillSwitch::Tunables{
          .floating_loss_trip_bps = cfg_.limits.floating_loss_trip_bps,
          .daily_loss_trip_bps = cfg_.limits.daily_loss_trip_bps,
          .ws_blind_mode_after_ms = cfg_.limits.ws_blind_mode_after_ms,
      },
      wall);
  if (is_running && snap_tel.kill_switch_armed) {
    kill.force_arm(schemas::v1::KillSwitchReasonV1::ManualHalt, snap_tel.kill_reason);
  }

  risk::RiskEngine engine(mirror, rules, sm, kill, rate, lev, sizing, ulid, wall, "preview-secret",
                          {.max_slippage_bps = cfg_.limits.slippage_buffer_bps,
                           .command_ttl_ms = 5000,
                           .round_trip_cost_bps = cfg_.limits.round_trip_cost_bps,
                           .max_open_positions = cfg_.limits.max_open_positions,
                           .max_portfolio_open_risk_bps = cfg_.limits.max_portfolio_open_risk_bps,
                           .loss_streak_trigger = cfg_.limits.loss_streak_trigger,
                           .loss_streak_cooldown_s = cfg_.limits.loss_streak_cooldown_s});
  // Derive daily_snapshot consistent with current daily_headroom.
  const core::Money daily_hr =
      snap_tel.daily_headroom_micro > 0 ? snap_tel.daily_headroom_micro : rules.max_daily_loss_abs;
  const core::Money daily_used = std::max<core::Money>(0, rules.max_daily_loss_abs - daily_hr);
  engine.set_daily_snapshot(eq + daily_used);
  if (is_running && snap_tel.consecutive_losses > 0 && snap_tel.cooldown_remaining_s > 0) {
    const core::Nanos synth_loss_ns =
        now_ns - static_cast<core::Nanos>(
                     std::max<std::int64_t>(0, cfg_.limits.loss_streak_cooldown_s -
                                                   snap_tel.cooldown_remaining_s)) *
                     1'000'000'000LL;
    engine.restore_loss_streak(snap_tel.consecutive_losses, synth_loss_ns);
  }

  intent.intent_uuid = ulid.next();
  intent.emitted_at_ns = now_ns;
  const auto decision = engine.evaluate(intent);

  const auto asnap = mirror.snapshot();
  const core::Money overall_hr =
      std::max<core::Money>(asnap.equity - rules.dd_floor_from(asnap.high_water_mark), 0);
  const core::Money heat_cap =
      cfg_.limits.max_portfolio_open_risk_bps > 0
          ? static_cast<core::Money>(
                (static_cast<__int128>(overall_hr) * cfg_.limits.max_portfolio_open_risk_bps) /
                10000)
          : 0;
  const int throttle_bps =
      sizing.drawdown_throttle_scale_bps(rules.max_overall_dd_abs, overall_hr);

  const core::Qty approved_qty =
      decision.command.has_value() ? decision.command->quantity_nano : 0;
  const core::Money notional =
      approved_qty > 0 ? core::notional(intent.suggested_entry_price_micro, approved_qty) : 0;
  const core::Price stop_px = intent.stop_loss_price_micro.value_or(0);
  const core::Price gap =
      intent.suggested_entry_price_micro > stop_px
          ? (intent.suggested_entry_price_micro - stop_px)
          : (stop_px - intent.suggested_entry_price_micro);
  const core::Money new_heat = (approved_qty > 0 && gap > 0) ? core::notional(gap, approved_qty) : 0;
  const bool is_long = (intent.kind == schemas::v1::IntentKindV1::OpenLong);
  const core::Price be_offset =
      (cfg_.limits.breakeven_trigger_r_bps > 0 && gap > 0)
          ? static_cast<core::Price>(
                (static_cast<__int128>(gap) * cfg_.limits.breakeven_trigger_r_bps) / 10000)
          : 0;
  const core::Price fee_pad =
      (cfg_.limits.round_trip_cost_bps > 0)
          ? static_cast<core::Price>((static_cast<__int128>(intent.suggested_entry_price_micro) *
                                      cfg_.limits.round_trip_cost_bps) /
                                     10000)
          : 0;
  const core::Price be_trigger_px =
      be_offset > 0 ? (is_long ? intent.suggested_entry_price_micro + be_offset
                               : std::max<core::Price>(1, intent.suggested_entry_price_micro - be_offset))
                    : 0;
  const core::Price be_stop_px =
      is_long ? (intent.suggested_entry_price_micro + fee_pad)
              : std::max<core::Price>(1, intent.suggested_entry_price_micro - fee_pad);

  return {
      {"ok", true},
      {"session_running", is_running},
      {"outcome", nlohmann::json(decision.outcome).get<std::string>()},
      {"reason", nlohmann::json(decision.reason).get<std::string>()},
      {"detail", decision.detail},
      {"asset", intent.asset_base},
      {"side", is_long ? "long" : "short"},
      {"approved_qty", core::format_qty_nano(approved_qty)},
      {"notional_usd", micro_to_usd(notional)},
      {"effective_leverage", eq > 0 ? (micro_to_usd(notional) / micro_to_usd(eq)) : 0.0},
      {"max_leverage", lev.max_for(core::Asset{intent.asset_base})},
      {"risk_usd", micro_to_usd(new_heat)},
      {"open_heat_before_usd", micro_to_usd(asnap.total_open_risk_micro)},
      {"open_heat_after_usd", micro_to_usd(asnap.total_open_risk_micro + new_heat)},
      {"open_heat_cap_usd", micro_to_usd(heat_cap)},
      {"drawdown_throttle_bps", throttle_bps},
      {"breakeven_trigger_usd", micro_to_usd(be_trigger_px)},
      {"breakeven_stop_usd", micro_to_usd(be_stop_px)},
  };
}

nlohmann::json SessionController::submit_manual_order(const nlohmann::json& params) {
  std::string err;
  auto parsed = parse_manual_intent_json(params, err);
  if (!parsed.has_value()) {
    return {{"ok", false}, {"http_status", 400}, {"error", err}};
  }
  if (!running_.load(std::memory_order_acquire)) {
    return {{"ok", false},
            {"http_status", 409},
            {"error", "no active session running; start a Sim or Hyperliquid session first"}};
  }

  auto act = std::make_shared<PendingManualAction>();
  act->type = PendingManualAction::Type::SubmitIntent;
  act->intent = std::move(*parsed);
  {
    std::lock_guard<std::mutex> lk(manual_mu_);
    if (!running_.load(std::memory_order_acquire)) {
      return {{"ok", false}, {"http_status", 409}, {"error", "session is no longer running"}};
    }
    if (manual_queue_.size() >= 16) {
      return {{"ok", false}, {"http_status", 429}, {"error", "manual order queue full"}};
    }
    manual_queue_.push_back(act);
  }

  std::unique_lock<std::mutex> ul(act->mu);
  if (!act->cv.wait_for(ul, std::chrono::seconds(5), [&] { return act->done; })) {
    return {{"ok", false},
            {"http_status", 503},
            {"error", "timed out waiting for session loop to process manual order"}};
  }
  return act->response;
}

nlohmann::json SessionController::close_single_position(const nlohmann::json& params) {
  if (!params.is_object()) {
    return {{"ok", false}, {"http_status", 400}, {"error", "close body must be a JSON object"}};
  }
  std::string asset = params.value("asset", std::string{});
  while (!asset.empty() && std::isspace(static_cast<unsigned char>(asset.front()))) asset.erase(0, 1);
  while (!asset.empty() && std::isspace(static_cast<unsigned char>(asset.back()))) asset.pop_back();
  if (!is_safe_asset_symbol(asset)) {
    return {{"ok", false}, {"http_status", 400}, {"error", "invalid asset symbol"}};
  }
  if (!running_.load(std::memory_order_acquire)) {
    return {{"ok", false}, {"http_status", 409}, {"error", "no active session running"}};
  }

  auto act = std::make_shared<PendingManualAction>();
  act->type = PendingManualAction::Type::ClosePosition;
  act->close_asset = std::move(asset);
  {
    std::lock_guard<std::mutex> lk(manual_mu_);
    if (!running_.load(std::memory_order_acquire)) {
      return {{"ok", false}, {"http_status", 409}, {"error", "session is no longer running"}};
    }
    if (manual_queue_.size() >= 16) {
      return {{"ok", false}, {"http_status", 429}, {"error", "manual action queue full"}};
    }
    manual_queue_.push_back(act);
  }

  std::unique_lock<std::mutex> ul(act->mu);
  if (!act->cv.wait_for(ul, std::chrono::seconds(5), [&] { return act->done; })) {
    return {{"ok", false},
            {"http_status", 503},
            {"error", "timed out waiting for session loop to close position"}};
  }
  return act->response;
}

nlohmann::json SessionController::run_quick_benchmark() const {
  using Clock = std::chrono::steady_clock;
  constexpr int kBenchTicks = 50'000;
  auto ticks = app::SimRunner::make_synthetic_ticks(kBenchTicks, 7);
  nlohmann::json rows = nlohmann::json::array();
  for (const auto& s : cfg_.strategies) {
    const auto t0 = Clock::now();
    app::SimRunner runner(cfg_, {.strategy_name = s.name,
                                 .params_path = s.params_path,
                                 .journal_path = ":memory:",
                                 .close_at_end = true});
    const auto sum = runner.run_ticks(ticks);
    const double ms =
        static_cast<double>(
            std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - t0).count()) /
        1000.0;
    const double tps_m = (ms > 0.0) ? ((static_cast<double>(kBenchTicks) / ms) / 1000.0) : 0.0;
    rows.push_back({
        {"strategy", s.name},
        {"ticks", kBenchTicks},
        {"ms", ms},
        {"m_ticks_per_sec", tps_m},
        {"ns_per_tick", (ms * 1e6) / kBenchTicks},
        {"trades", sum.intents_approved},
        {"net_pnl_usd", micro_to_usd(sum.net_pnl_micro())},
    });
  }
  return {{"ok", true}, {"results", std::move(rows)}};
}

nlohmann::json SessionController::run_hl_info_check(bool mainnet) const {
#ifdef QUICKTRADE_HAS_HYPERLIQUID
  venue::CurlHttpTransport http;
  auto info = venue::HyperliquidExecutor::fetch_public_market_info(http, mainnet);
  if (!info.has_value()) {
    return {{"ok", false}, {"error", info.error().message}};
  }
  nlohmann::json coins = nlohmann::json::array();
  for (const char* sym : {"BTC", "ETH", "SOL"}) {
    const auto mit = info->meta.find(sym);
    const auto pit = info->mids.find(sym);
    if (mit != info->meta.end() && pit != info->mids.end()) {
      coins.push_back({
          {"coin", sym},
          {"asset_id", mit->second.asset_index},
          {"sz_decimals", mit->second.sz_decimals},
          {"max_leverage", mit->second.max_leverage},
          {"mid_usd", micro_to_usd(pit->second)},
      });
    }
  }
  return {
      {"ok", true},
      {"network", mainnet ? "MAINNET" : "TESTNET"},
      {"endpoint", info->base_url + "/info"},
      {"universe_assets", info->meta.size()},
      {"live_mids", info->mids.size()},
      {"coins", std::move(coins)},
  };
#else
  (void)mainnet;
  return {{"ok", false}, {"error", "Hyperliquid support not compiled"}};
#endif
}

HttpReply SessionController::handle_request(const HttpRequest& req,
                                            std::string_view dashboard_html) {
  if (req.method == "GET" && req.path == "/api/status") {
    auto [body, etag] = status_json_with_etag();
    if (!req.if_none_match.empty() && req.if_none_match == etag) {
      return HttpReply::not_modified(std::move(etag));
    }
    return HttpReply::json(200, std::move(body), std::move(etag));
  }
  if (req.method == "GET" && req.path == "/api/strategies") {
    return HttpReply::json(200, strategies_json().dump());
  }
  if (req.method == "GET" && req.path == "/api/journal") {
    std::size_t limit = 80;
    if (const auto lv = query_param(req.query, "limit"); lv.has_value() && !lv->empty()) {
      std::size_t val = 0;
      for (char c : *lv) {
        if (!std::isdigit(static_cast<unsigned char>(c))) break;
        val = val * 10 + static_cast<std::size_t>(c - '0');
        if (val >= 200) {
          val = 200;
          break;
        }
      }
      if (val > 0) limit = val;
    }
    auto res = journal_json(limit);
    return HttpReply::json(res.value("ok", false) ? 200 : 500, res.dump());
  }
  if (req.method == "GET" && req.path == "/api/hl-check") {
    const auto net = query_param(req.query, "network");
    const bool use_mainnet = !(net.has_value() && *net == "testnet");
    auto res = run_hl_info_check(use_mainnet);
    return HttpReply::json(res.value("ok", false) ? 200 : 502, res.dump());
  }
  if (req.method == "POST" && req.path == "/api/bench") {
    ComputeSlotGuard slot(compute_in_flight_, kMaxConcurrentCompute);
    if (!slot.acquired) {
      return HttpReply::error(429, "compute queue busy; try again shortly");
    }
    return HttpReply::json(200, run_quick_benchmark().dump());
  }
  if (req.method == "POST" && req.path == "/api/backtest") {
    ComputeSlotGuard slot(compute_in_flight_, kMaxConcurrentCompute);
    if (!slot.acquired) {
      return HttpReply::error(429, "compute queue busy; try again shortly");
    }
    nlohmann::json params = nlohmann::json::object();
    if (!req.body.empty()) {
      try {
        params = nlohmann::json::parse(req.body);
        if (!params.is_object()) {
          return HttpReply::error(400, "backtest body must be a JSON object");
        }
      } catch (const std::exception& e) {
        return HttpReply::error(400, std::string("invalid JSON body: ") + e.what());
      }
    }
    auto res = run_backtest(params);
    return HttpReply::json(res.value("ok", false) ? 200 : 400, res.dump());
  }
  if (req.method == "POST" && req.path == "/api/start") {
    StartSessionRequest sreq;
    if (!req.body.empty()) {
      try {
        const auto j = nlohmann::json::parse(req.body);
        sreq.mode = j.value("mode", sreq.mode);
        sreq.strategy = j.value("strategy", sreq.strategy);
        sreq.asset = j.value("asset", sreq.asset);
        if (j.contains("assets") && j["assets"].is_array()) {
          for (const auto& item : j["assets"]) {
            if (item.is_string()) sreq.assets.push_back(item.get<std::string>());
          }
        }
        sreq.dry_run = j.value("dry_run", sreq.dry_run);
        sreq.mainnet = j.value("mainnet", sreq.mainnet);
        sreq.ticks = j.value("ticks", sreq.ticks);
        sreq.seed = j.value("seed", sreq.seed);
        sreq.ticks_per_step = j.value("ticks_per_step", sreq.ticks_per_step);
        sreq.step_delay_ms = j.value("step_delay_ms", sreq.step_delay_ms);
      } catch (const std::exception& e) {
        return HttpReply::error(400, std::string("invalid JSON body: ") + e.what());
      }
    }
    auto res = start_session(sreq);
    if (!res.has_value()) {
      const int code = (res.error().code == core::Error::Code::StateError) ? 403 : 400;
      return HttpReply::error(code, res.error().message);
    }
    return HttpReply::json(200, status_json_string());
  }
  if (req.method == "POST" && req.path == "/api/risk-preview") {
    nlohmann::json params = nlohmann::json::object();
    if (!req.body.empty()) {
      try {
        params = nlohmann::json::parse(req.body);
      } catch (const std::exception& e) {
        return HttpReply::error(400, std::string("invalid JSON body: ") + e.what());
      }
    }
    auto res = preview_risk(params);
    return HttpReply::json(res.value("ok", false) ? 200 : 400, res.dump());
  }
  if (req.method == "POST" && req.path == "/api/order") {
    nlohmann::json params = nlohmann::json::object();
    if (!req.body.empty()) {
      try {
        params = nlohmann::json::parse(req.body);
      } catch (const std::exception& e) {
        return HttpReply::error(400, std::string("invalid JSON body: ") + e.what());
      }
    }
    auto res = submit_manual_order(params);
    const int status_code = res.contains("http_status")
                                ? res["http_status"].get<int>()
                                : (res.value("ok", false) ? 200 : 422);
    res.erase("http_status");
    return HttpReply::json(status_code, res.dump());
  }
  if (req.method == "POST" && req.path == "/api/close") {
    nlohmann::json params = nlohmann::json::object();
    if (!req.body.empty()) {
      try {
        params = nlohmann::json::parse(req.body);
      } catch (const std::exception& e) {
        return HttpReply::error(400, std::string("invalid JSON body: ") + e.what());
      }
    }
    auto res = close_single_position(params);
    const int status_code = res.contains("http_status")
                                ? res["http_status"].get<int>()
                                : (res.value("ok", false) ? 200 : 422);
    res.erase("http_status");
    return HttpReply::json(status_code, res.dump());
  }
  if (req.method == "POST" && req.path == "/api/stop") {
    stop_session();
    return HttpReply::json(200, status_json_string());
  }
  if (req.method == "POST" && req.path == "/api/kill") {
    kill_and_flatten("ui_emergency_kill");
    return HttpReply::json(200, status_json_string());
  }
  if (req.method == "GET" && req.path.rfind("/api/", 0) != 0) {
    if (!web_root_.empty()) {
      if (auto asset = serve_static_asset(web_root_, req.path); asset.has_value()) {
        return std::move(*asset);
      }
    }
    if (req.path == "/" || req.path == "/index.html") {
      return HttpReply::html(200, std::string(dashboard_html));
    }
  }
  return HttpReply::error(404, "route not found: " + req.path);
}

}  // namespace quicktrade::control
