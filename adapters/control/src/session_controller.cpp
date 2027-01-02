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
#include "quicktrade/venue/hyperliquid_paper_session.h"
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
constexpr int kMaxConcurrentManual = 2;

bool is_safe_asset_symbol(std::string_view sym) {
  if (sym.empty() || sym.size() > 24) return false;
  for (char c : sym) {
    const unsigned char uc = static_cast<unsigned char>(c);
    if (!std::isalnum(uc) && c != ':' && c != '_' && c != '-') return false;
  }
  return true;
}

std::string normalize_hl_symbol(std::string_view raw, bool preserve_hl_case) {
  while (!raw.empty() && std::isspace(static_cast<unsigned char>(raw.front()))) raw.remove_prefix(1);
  while (!raw.empty() && std::isspace(static_cast<unsigned char>(raw.back()))) raw.remove_suffix(1);
  std::string s(raw);
  if (!preserve_hl_case) {
    for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
  }
  const auto colon = s.find(':');
  if (colon != std::string::npos && colon > 0) {
    for (std::size_t i = 0; i < colon; ++i) {
      s[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(s[i])));
    }
    for (std::size_t i = colon + 1; i < s.size(); ++i) {
      s[i] = static_cast<char>(std::toupper(static_cast<unsigned char>(s[i])));
    }
    return s;
  }
  if (s.size() >= 2 && s[0] == 'k') {
    for (std::size_t i = 1; i < s.size(); ++i) {
      s[i] = static_cast<char>(std::toupper(static_cast<unsigned char>(s[i])));
    }
    return s;
  }
  for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  return s;
}

// Parse exact positive fixed-point decimal (truncating fractional digits strictly down)
// from either a JSON string or JSON number literal (via exact decimal serialization, never float).
bool parse_exact_decimal_scaled(const nlohmann::json& v,
                                int scale_digits,
                                std::int64_t max_int_part,
                                std::int64_t& out_scaled,
                                bool& saw_nonzero_input) {
  saw_nonzero_input = false;
  std::string s;
  if (v.is_string()) {
    s = v.get<std::string>();
  } else if (v.is_number()) {
    s = v.dump();
  } else {
    return false;
  }
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(0, 1);
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
  if (s.empty() || s.front() == '-' || s.find('e') != std::string::npos ||
      s.find('E') != std::string::npos) {
    return false;
  }
  if (s.front() == '+') s.erase(0, 1);
  if (s.empty()) return false;

  std::int64_t ipart = 0;
  std::int64_t fpart = 0;
  int fdigits = 0;
  bool in_frac = false;
  bool has_digit = false;
  for (char c : s) {
    if (c == '.') {
      if (in_frac) return false;
      in_frac = true;
      continue;
    }
    if (!std::isdigit(static_cast<unsigned char>(c))) return false;
    has_digit = true;
    const int d = c - '0';
    if (d != 0) saw_nonzero_input = true;
    if (!in_frac) {
      if (ipart > (max_int_part - d) / 10) return false;
      ipart = ipart * 10 + d;
    } else if (fdigits < scale_digits) {
      fpart = fpart * 10 + d;
      ++fdigits;
    }
    // Extra fractional digits beyond scale_digits are truncated strictly DOWN.
  }
  if (!has_digit) return false;
  std::int64_t scale = 1;
  for (int i = 0; i < scale_digits; ++i) scale *= 10;
  while (fdigits < scale_digits) {
    fpart *= 10;
    ++fdigits;
  }
  out_scaled = ipart * scale + fpart;
  return true;
}

std::optional<schemas::v1::IntentV1> parse_manual_intent_json(const nlohmann::json& params,
                                                              std::string& err_out) {
  if (!params.is_object()) {
    err_out = "order body must be a JSON object";
    return std::nullopt;
  }
  if (!params.contains("asset") || !params["asset"].is_string()) {
    err_out = "asset must be a string symbol";
    return std::nullopt;
  }
  const std::string asset = normalize_hl_symbol(params["asset"].get<std::string>(), true);
  if (!is_safe_asset_symbol(asset)) {
    err_out = "invalid asset symbol";
    return std::nullopt;
  }
  if (!params.contains("side") || !params["side"].is_string()) {
    err_out = "side must be 'long' or 'short'";
    return std::nullopt;
  }
  std::string side = params["side"].get<std::string>();
  for (char& c : side) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  if (side != "long" && side != "short" && side != "buy" && side != "sell") {
    err_out = "side must be 'long' or 'short'";
    return std::nullopt;
  }
  const bool is_long = (side == "long" || side == "buy");

  if (!params.contains("entry_usd") || params["entry_usd"].is_null()) {
    err_out = "entry_usd is required";
    return std::nullopt;
  }
  std::int64_t entry_micro = 0;
  bool entry_nz = false;
  if (!parse_exact_decimal_scaled(params["entry_usd"], 6, 1'000'000'000LL, entry_micro, entry_nz) ||
      entry_micro <= 0) {
    err_out = "entry_usd must be a positive fixed-point decimal";
    return std::nullopt;
  }

  if (!params.contains("stop_usd") || params["stop_usd"].is_null()) {
    err_out = "stop_usd is required";
    return std::nullopt;
  }
  std::int64_t stop_micro = 0;
  bool stop_nz = false;
  if (!parse_exact_decimal_scaled(params["stop_usd"], 6, 1'000'000'000LL, stop_micro, stop_nz) ||
      stop_micro <= 0) {
    err_out = "stop_usd must be a positive fixed-point protective stop price";
    return std::nullopt;
  }

  std::optional<core::Price> tp;
  if (params.contains("tp_usd") && !params["tp_usd"].is_null()) {
    if (!(params["tp_usd"].is_string() && params["tp_usd"].get<std::string>().empty())) {
      std::int64_t tp_micro = 0;
      bool tp_nz = false;
      if (!parse_exact_decimal_scaled(params["tp_usd"], 6, 1'000'000'000LL, tp_micro, tp_nz)) {
        err_out = "invalid tp_usd fixed-point decimal";
        return std::nullopt;
      }
      if (tp_nz && tp_micro <= 0) {
        err_out = "tp_usd too small";
        return std::nullopt;
      }
      if (tp_micro > 0) {
        const bool valid_tp = is_long ? (tp_micro > entry_micro) : (tp_micro < entry_micro);
        if (!valid_tp) {
          err_out = is_long ? "long tp_usd must be strictly above entry_usd"
                            : "short tp_usd must be strictly below entry_usd";
          return std::nullopt;
        }
        tp = tp_micro;
      }
    }
  }

  core::Qty qty_nano = 0;
  if (params.contains("qty") && !params["qty"].is_null()) {
    if (!(params["qty"].is_string() && params["qty"].get<std::string>().empty())) {
      std::int64_t parsed_qty = 0;
      bool qty_nz = false;
      if (!parse_exact_decimal_scaled(params["qty"], 9, 1'000'000'000LL, parsed_qty, qty_nz)) {
        err_out = "qty must be a non-negative fixed-point decimal (0 = auto RiskEngine sizing)";
        return std::nullopt;
      }
      // Never escalate a tiny positive qty that truncated to 0 into full auto-sizing!
      if (qty_nz && parsed_qty == 0) {
        err_out = "qty is below minimum nano-unit precision (refusing to auto-size)";
        return std::nullopt;
      }
      qty_nano = parsed_qty;
    }
  }

  schemas::v1::IntentV1 intent;
  intent.strategy_name = "manual_terminal";
  intent.kind = is_long ? schemas::v1::IntentKindV1::OpenLong : schemas::v1::IntentKindV1::OpenShort;
  intent.asset_base = asset;
  intent.quantity_nano = qty_nano;
  intent.suggested_entry_price_micro = entry_micro;
  intent.stop_loss_price_micro = stop_micro;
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

std::vector<std::string> resolve_assets(const StartSessionRequest& req,
                                        bool preserve_hl_case = false) {
  std::vector<std::string> out;
  auto append_csv = [&](std::string_view csv) {
    std::size_t pos = 0;
    while (pos <= csv.size()) {
      const std::size_t comma = csv.find(',', pos);
      const std::string_view tok =
          (comma == std::string_view::npos) ? csv.substr(pos) : csv.substr(pos, comma - pos);
      std::string sym = normalize_hl_symbol(tok, preserve_hl_case);
      if (out.size() < kMaxSessionAssets && is_safe_asset_symbol(sym)) {
        if (std::find(out.begin(), out.end(), sym) == out.end()) {
          out.push_back(std::move(sym));
        }
      }
      if (comma == std::string_view::npos) break;
      pos = comma + 1;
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
  core::SystemClock wall;
  core::Ulid boot_ulid{static_cast<std::uint64_t>(wall.now_ns()) ^
                       reinterpret_cast<std::uintptr_t>(this)};
  boot_nonce_ = boot_ulid.next();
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

  if (req.mode != "sim" && req.mode != "paper" && req.mode != "hyperliquid") {
    return core::make_error(core::Error::Code::ParseError,
                            "invalid mode: expected 'sim', 'paper', or 'hyperliquid'");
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

  if (req.mode == "paper") {
#ifndef QUICKTRADE_HAS_HYPERLIQUID
    return core::make_error(core::Error::Code::ConfigError,
                            "Hyperliquid support was not compiled into this binary");
#endif
  }

  std::string priv_hex;
  if (req.mode == "hyperliquid") {
#ifdef QUICKTRADE_HAS_HYPERLIQUID
    priv_hex = env_or_empty("HYPERLIQUID_PRIVATE_KEY");
    if (priv_hex.empty()) {
      return core::make_error(
          core::Error::Code::ConfigError,
          "HYPERLIQUID_PRIVATE_KEY env var not set (use Sim/Paper mode or set key for Hyperliquid)");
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

  const auto coins = resolve_assets(req, /*preserve_hl_case=*/req.mode != "sim");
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
    tel_.dry_run = (req.mode == "paper") ? true : req.dry_run;
    tel_.mainnet = (req.mode == "hyperliquid") ? req.mainnet : false;
    tel_.paper_mainnet = req.paper_mainnet;
    tel_.app_state = "STARTING";
    tel_.total_ticks =
        (req.mode == "sim") ? static_cast<std::uint64_t>(n_ticks) * coins.size() : 0;
    ++telemetry_version_;
  }

  stop_req_.store(false, std::memory_order_release);
  kill_req_.store(false, std::memory_order_release);
  running_.store(true, std::memory_order_release);

  const std::string mode_badge =
      (req.mode == "hyperliquid")
          ? (req.dry_run ? ", DRY-RUN" : ", LIVE")
          : (req.mode == "paper"
                 ? (req.paper_mainnet ? ", HL MAINNET FEED · ZERO KEYS"
                                      : ", HL TESTNET FEED · ZERO KEYS")
                 : "");
  push_event_("info", "Starting " + req.mode + " session (" + probe->name() + " on " +
                          coins_csv + mode_badge + ")");

  if (req.mode == "sim") {
    worker_ = std::thread([this, req, params_path] { run_sim_loop_(req, params_path); });
  } else if (req.mode == "paper") {
#ifdef QUICKTRADE_HAS_HYPERLIQUID
    worker_ = std::thread([this, req, params_path] { run_paper_loop_(req, params_path); });
#endif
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
  struct SimRunningGuard {
    SessionController& self;
    ~SimRunningGuard() {
      {
        std::lock_guard<std::mutex> lk(self.manual_mu_);
        self.running_.store(false, std::memory_order_release);
      }
      self.reject_pending_manual_actions_("session ended before manual action executed");
    }
  } running_guard{*this};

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

  auto drain_sim_bus = [&]() {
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
  };

  auto drain_sim_manual_actions = [&]() -> bool {
    auto pending = drain_manual_actions_();
    if (pending.empty()) return false;
    bool ran_any = false;
    for (auto& act : pending) {
      struct FinishGuard {
        std::shared_ptr<PendingManualAction>& a;
        ~FinishGuard() {
          a->finish({{"ok", false}, {"outcome", "error"}, {"error", "manual action aborted"}});
        }
      } fguard{act};

      if (!act->try_begin()) continue;
      if (kill_req_.load(std::memory_order_acquire)) {
        act->finish({{"ok", false},
                     {"outcome", "reject"},
                     {"reason", "kill_switch_armed"},
                     {"detail", "emergency kill triggered"}});
        continue;
      }
      if (stop_req_.load(std::memory_order_acquire)) {
        act->finish({{"ok", false},
                     {"outcome", "reject"},
                     {"reason", "state_not_live"},
                     {"detail", "session stopping"}});
        continue;
      }
      ran_any = true;
      if (act->type == PendingManualAction::Type::ClosePosition) {
        const auto rep = order_manager.close_position(account, act->close_asset);
        drain_sim_bus();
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
        const auto mkit = latest_prices.find(intent.asset_base);
        if (strategies.find(intent.asset_base) == strategies.end() || mkit == latest_prices.end() ||
            mkit->second <= 0) {
          const std::string msg = "asset '" + intent.asset_base +
                                  "' is not in active sim universe (" + join_csv(coins) + ")";
          push_event_("warn", "Manual order rejected: " + msg);
          act->finish({
              {"ok", false},
              {"outcome", "reject"},
              {"reason", "invalid_intent"},
              {"detail", msg},
              {"asset", intent.asset_base},
          });
          continue;
        }
        const core::Price live_mark = mkit->second;
        const bool is_long = (intent.kind == schemas::v1::IntentKindV1::OpenLong);
        const core::Price stop_px = intent.stop_loss_price_micro.value_or(0);
        const std::int64_t slip_bps = std::max(0, cfg_.limits.slippage_buffer_bps);
        const core::Price ioc_limit = is_long
            ? static_cast<core::Price>(
                  (static_cast<__int128>(intent.suggested_entry_price_micro) *
                   (10000 + slip_bps)) /
                  10000)
            : static_cast<core::Price>(
                  (static_cast<__int128>(intent.suggested_entry_price_micro) *
                   std::max<std::int64_t>(1, 10000 - slip_bps)) /
                  10000);
        if (!(stop_px > 0 && (is_long ? (stop_px < live_mark) : (stop_px > live_mark)))) {
          const std::string msg = "stop $" + core::format_price_micro(stop_px) +
                                  " must lie on loss side of sim mark $" +
                                  core::format_price_micro(live_mark);
          push_event_("warn", "Manual order rejected: " + msg);
          act->finish({{"ok", false},
                       {"outcome", "reject"},
                       {"reason", "invalid_stop_geometry"},
                       {"detail", msg},
                       {"asset", intent.asset_base}});
          continue;
        }
        if (intent.take_profit_price_micro.has_value() &&
            !(is_long ? (*intent.take_profit_price_micro > live_mark)
                      : (*intent.take_profit_price_micro < live_mark))) {
          const std::string msg =
              "take-profit already crossed sim mark $" + core::format_price_micro(live_mark);
          push_event_("warn", "Manual order rejected: " + msg);
          act->finish({{"ok", false},
                       {"outcome", "reject"},
                       {"reason", "invalid_intent"},
                       {"detail", msg},
                       {"asset", intent.asset_base}});
          continue;
        }
        if (!(is_long ? (live_mark <= ioc_limit) : (live_mark >= ioc_limit))) {
          const std::string msg = "sim mark $" + core::format_price_micro(live_mark) +
                                  " outside IOC limit $" + core::format_price_micro(ioc_limit);
          push_event_("warn", "Manual order unfilled IOC: " + msg);
          act->finish({{"ok", false},
                       {"outcome", "reject"},
                       {"reason", "unfilled_ioc"},
                       {"detail", msg},
                       {"asset", intent.asset_base}});
          continue;
        }
        intent.suggested_entry_price_micro = live_mark;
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
          drain_sim_bus();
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
              {"reason", ok ? rsn_s : status_s},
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
    return ran_any;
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
        drain_sim_bus();
      }

      latest_prices[t.base] = t.mark_micro;
      auto& st = snap.asset(t.base);
      st.push(t.mark_micro, t.at_ns);
      st.bid = t.mark_micro;
      st.ask = t.mark_micro;
      snap.current = &st;
      snap.current_base = t.base;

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
            drain_sim_bus();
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
}

#ifdef QUICKTRADE_HAS_HYPERLIQUID
void SessionController::run_paper_loop_(StartSessionRequest req, std::string params_path) {
  struct RunningResetGuard {
    SessionController& self;
    ~RunningResetGuard() {
      {
        std::lock_guard<std::mutex> lk(self.manual_mu_);
        self.running_.store(false, std::memory_order_release);
      }
      self.reject_pending_manual_actions_("session ended before manual action executed");
    }
  } running_guard{*this};

  try {
    venue::CurlHttpTransport http;
    venue::TlsWsTransport ws;
    core::SystemClock clock;

    venue::HyperliquidPaperConfig pcfg;
    pcfg.mainnet = req.paper_mainnet;
    pcfg.warmup_candles = req.warmup_candles;
    pcfg.seed = req.seed;
    pcfg.assets = resolve_assets(req, /*preserve_hl_case=*/true);
    pcfg.strategy_name = req.strategy;
    pcfg.params_path = std::move(params_path);
    pcfg.journal_path = ":memory:";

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
        ha.try_begin = [act]() { return act->try_begin(); };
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
      tel_.closes = s.closes;
      tel_.wins = s.wins;
      tel_.losses = s.losses;
      tel_.breakeven_moves = s.stops_amended;
      if (tel_.initial_equity_micro == 0 && s.equity_micro > 0) {
        tel_.initial_equity_micro = s.equity_micro;
      }
      tel_.equity_micro = s.equity_micro;
      tel_.balance_micro = s.balance_micro;
      tel_.hwm_micro = s.hwm_micro;
      tel_.max_dd_micro = std::max(tel_.max_dd_micro, s.max_dd_micro);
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
      tel_.open_positions.clear();
      for (const auto& p : s.open_positions) {
        const bool be_armed =
            p.stop_price > 0 &&
            ((p.side == core::PositionSide::Long && p.stop_price >= p.entry_price) ||
             (p.side == core::PositionSide::Short && p.stop_price <= p.entry_price));
        tel_.open_positions.push_back({p.asset.base, std::string(core::to_string(p.side)),
                                       p.quantity, p.entry_price, p.mark_price, p.unrealized_pnl,
                                       p.stop_price, 0, be_armed, 0, p.open_heat_micro()});
      }
      if (s.equity_micro > 0 || s.primary_price_micro > 0) {
        record_equity_point_(s.ticks, s.equity_micro, s.primary_price_micro);
      }
      ++telemetry_version_;
    };

    venue::HyperliquidPaperSession session(cfg_, std::move(pcfg), http, ws, clock, std::move(cbs));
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
    QUICKTRADE_LOG_ERROR("Hyperliquid paper session terminated with exception: {}", e.what());
    push_event_("error", std::string("Paper session exception: ") + e.what());
    std::lock_guard<std::mutex> sl(state_mu_);
    tel_.app_state = "HALTED";
    tel_.error_msg = e.what();
    ++telemetry_version_;
  }
}

void SessionController::run_hl_loop_(StartSessionRequest req,
                                     std::string params_path,
                                     std::string priv_hex) {
  struct RunningResetGuard {
    SessionController& self;
    ~RunningResetGuard() {
      {
        std::lock_guard<std::mutex> lk(self.manual_mu_);
        self.running_.store(false, std::memory_order_release);
      }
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
    scfg.assets = resolve_assets(req, /*preserve_hl_case=*/true);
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
        ha.try_begin = [act]() { return act->try_begin(); };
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
      {"paper_mainnet", tel_.paper_mainnet},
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
  std::string etag = "\"" + boot_nonce_ + "-v" + std::to_string(cached_status_version_) + "-" +
                     (cur_running ? "1" : "0") + "\"";
  return {cached_status_json_, std::move(etag)};
}

HttpReply SessionController::status_http_reply(std::string_view if_none_match) const {
  std::lock_guard<std::mutex> sl(state_mu_);
  const bool cur_running = running_.load(std::memory_order_acquire);
  std::string etag = "\"" + boot_nonce_ + "-v" + std::to_string(telemetry_version_) + "-" +
                     (cur_running ? "1" : "0") + "\"";
  if (!if_none_match.empty() && if_none_match == etag) {
    return HttpReply::not_modified(std::move(etag));
  }
  if (cached_status_version_ != telemetry_version_ || cached_status_running_ != cur_running) {
    cached_status_json_ = build_status_json_locked_(cur_running).dump();
    cached_status_version_ = telemetry_version_;
    cached_status_running_ = cur_running;
  }
  return HttpReply::json(200, cached_status_json_, std::move(etag));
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

  auto coins = resolve_assets(asset_helper, /*preserve_hl_case=*/source != "synthetic");
  if (source != "synthetic" && coins.size() > 6) {
    coins.resize(6);
  }
  if (source != "synthetic") {
    // Bound candle count & HTTP calls per timeframe so live fetch never exceeds ~25k ticks or 20s.
    const int max_hours_for_iv = (interval == "1m")   ? 48
                                 : (interval == "3m") ? 120
                                 : (interval == "5m") ? 200
                                                      : 504;
    hours = std::clamp(hours, 6, max_hours_for_iv);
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
    const auto fetch_deadline = Clock::now() + std::chrono::seconds(20);
    constexpr std::size_t kMaxLiveBacktestTicks = 25'000;
    for (const auto& coin : coins) {
      if (Clock::now() >= fetch_deadline) {
        return {{"ok", false}, {"error", "Hyperliquid candle fetch exceeded 20s deadline"}};
      }
      auto cres = venue::HyperliquidExecutor::fetch_candles(http, coin, interval, start_ms, end_ms,
                                                            use_mainnet, /*timeout_ms=*/6000);
      if (!cres.has_value()) {
        return {{"ok", false},
                {"error", "Hyperliquid candle fetch failed for " + coin + ": " +
                              cres.error().message}};
      }
      std::size_t added_for_coin = 0;
      ticks.reserve(std::min(kMaxLiveBacktestTicks, ticks.size() + cres->size()));
      for (const auto& c : *cres) {
        if (c.close_micro <= 0 || c.close_ms <= 0) continue;
        if (ticks.size() >= kMaxLiveBacktestTicks) break;
        schemas::v1::TickV1 tk;
        tk.at_ns = c.close_ms * 1'000'000LL;
        tk.base = coin;
        tk.mark_micro = c.close_micro;
        tk.bid_micro = c.close_micro;
        tk.ask_micro = c.close_micro;
        ticks.push_back(std::move(tk));
        ++added_for_coin;
      }
      if (added_for_coin < 10) {
        return {{"ok", false},
                {"error", "insufficient Hyperliquid candles returned for coin '" + coin + "' (" +
                              std::to_string(added_for_coin) + ")"}};
      }
    }
    if (ticks.size() < 40) {
      return {{"ok", false}, {"error", "insufficient Hyperliquid candles returned for backtest"}};
    }
    std::sort(ticks.begin(), ticks.end(), [](const schemas::v1::TickV1& a, const schemas::v1::TickV1& b) {
      if (a.at_ns != b.at_ns) return a.at_ns < b.at_ns;
      return a.base < b.base;
    });
    const std::size_t min_bars_per_fold = std::max<std::size_t>(20, coins.size() * 20);
    const int max_meaningful_folds =
        static_cast<int>(std::max<std::size_t>(1, ticks.size() / min_bars_per_fold));
    wf_folds = std::min(wf_folds, max_meaningful_folds);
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
  // Preserve exact free_margin & isolated margin from live telemetry snapshot.
  const core::Money balance =
      is_running ? snap_tel.balance_micro : (eq - total_upnl);
  const core::Money iso_margin =
      is_running ? std::max<core::Money>(0, eq - balance - total_upnl) : 0;
  const core::Money cross_margin =
      is_running ? std::max<core::Money>(0, eq - iso_margin - snap_tel.free_margin_micro) : 0;
  mirror.apply_account_update(balance, total_upnl, iso_margin, cross_margin, hwm);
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
  if (!is_running) {
    sm.transition(app::AppState::Reconciling);
    sm.transition(app::AppState::Live);
  } else {
    if (snap_tel.app_state == "RECONCILING") {
      sm.transition(app::AppState::Reconciling);
    } else if (snap_tel.app_state == "LIVE") {
      sm.transition(app::AppState::Reconciling);
      sm.transition(app::AppState::Live);
    } else if (snap_tel.app_state == "BLIND") {
      sm.transition(app::AppState::Reconciling);
      sm.transition(app::AppState::Live);
      sm.transition(app::AppState::Blind);
    } else if (snap_tel.app_state == "FLATTENING") {
      sm.transition(app::AppState::Reconciling);
      sm.transition(app::AppState::Live);
      sm.transition(app::AppState::Flattening);
    } else if (snap_tel.app_state == "HALTED") {
      sm.transition(app::AppState::Halted);
    }
    // "STARTING" remains in initial AppState::Starting (rejects entries).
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
  // Derive daily_snapshot consistent with current daily_headroom (preserving exhausted 0 headroom).
  const core::Money daily_hr =
      (!is_running && snap_tel.daily_limit_micro == 0)
          ? rules.max_daily_loss_abs
          : std::clamp<core::Money>(snap_tel.daily_headroom_micro, 0, rules.max_daily_loss_abs);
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
  auto decision = engine.evaluate(intent);
  if (is_running && decision.outcome != schemas::v1::RiskOutcomeV1::Reject) {
    const bool in_session_assets =
        std::find(snap_tel.assets.begin(), snap_tel.assets.end(), intent.asset_base) !=
        snap_tel.assets.end();
    if (!in_session_assets) {
      decision.outcome = schemas::v1::RiskOutcomeV1::Reject;
      decision.reason = schemas::v1::RiskReasonV1::InvalidIntent;
      decision.detail = "asset '" + intent.asset_base + "' not in active session universe (" +
                        snap_tel.asset + ")";
      decision.command.reset();
    }
  }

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
  ComputeSlotGuard manual_slot(manual_in_flight_, kMaxConcurrentManual);
  if (!manual_slot.acquired) {
    return {{"ok", false},
            {"http_status", 429},
            {"error", "another manual order/close is in flight; try again shortly"}};
  }

  auto act = std::make_shared<PendingManualAction>();
  act->type = PendingManualAction::Type::SubmitIntent;
  act->intent = std::move(*parsed);
  {
    std::lock_guard<std::mutex> lk(manual_mu_);
    if (!running_.load(std::memory_order_acquire)) {
      return {{"ok", false},
              {"http_status", 409},
              {"error", "no active session running; start a Sim or Hyperliquid session first"}};
    }
    if (manual_queue_.size() >= 8) {
      return {{"ok", false}, {"http_status", 429}, {"error", "manual order queue full"}};
    }
    manual_queue_.push_back(act);
  }

  std::unique_lock<std::mutex> ul(act->mu);
  act->cv.wait_for(ul, std::chrono::seconds(5),
                   [&] { return act->state == PendingManualAction::State::Done; });
  if (act->state == PendingManualAction::State::Done) {
    return act->response;
  }
  if (act->state == PendingManualAction::State::Pending) {
    // Atomically cancel before returning 503 so this stale order can NEVER execute later.
    act->state = PendingManualAction::State::Cancelled;
    ul.unlock();
    {
      std::lock_guard<std::mutex> lk(manual_mu_);
      manual_queue_.erase(std::remove(manual_queue_.begin(), manual_queue_.end(), act),
                          manual_queue_.end());
    }
    return {{"ok", false},
            {"http_status", 503},
            {"error", "timed out waiting for session loop (order cancelled, not submitted)"}};
  }
  // Already InFlight: wait briefly for execution result so caller gets truthful outcome.
  if (act->cv.wait_for(ul, std::chrono::seconds(6),
                       [&] { return act->state == PendingManualAction::State::Done; })) {
    return act->response;
  }
  return {{"ok", false},
          {"http_status", 503},
          {"error", "order still in flight at venue; check RISK/WAL status before retrying"}};
}

nlohmann::json SessionController::close_single_position(const nlohmann::json& params) {
  if (!params.is_object() || !params.contains("asset") || !params["asset"].is_string()) {
    return {{"ok", false}, {"http_status", 400}, {"error", "close body must contain string 'asset'"}};
  }
  std::string asset = normalize_hl_symbol(params["asset"].get<std::string>(), true);
  if (!is_safe_asset_symbol(asset)) {
    return {{"ok", false}, {"http_status", 400}, {"error", "invalid asset symbol"}};
  }
  ComputeSlotGuard manual_slot(manual_in_flight_, kMaxConcurrentManual);
  if (!manual_slot.acquired) {
    return {{"ok", false},
            {"http_status", 429},
            {"error", "another manual order/close is in flight; try again shortly"}};
  }

  auto act = std::make_shared<PendingManualAction>();
  act->type = PendingManualAction::Type::ClosePosition;
  act->close_asset = std::move(asset);
  {
    std::lock_guard<std::mutex> lk(manual_mu_);
    if (!running_.load(std::memory_order_acquire)) {
      return {{"ok", false}, {"http_status", 409}, {"error", "no active session running"}};
    }
    if (manual_queue_.size() >= 8) {
      return {{"ok", false}, {"http_status", 429}, {"error", "manual action queue full"}};
    }
    manual_queue_.push_back(act);
  }

  std::unique_lock<std::mutex> ul(act->mu);
  act->cv.wait_for(ul, std::chrono::seconds(5),
                   [&] { return act->state == PendingManualAction::State::Done; });
  if (act->state == PendingManualAction::State::Done) {
    return act->response;
  }
  if (act->state == PendingManualAction::State::Pending) {
    act->state = PendingManualAction::State::Cancelled;
    ul.unlock();
    {
      std::lock_guard<std::mutex> lk(manual_mu_);
      manual_queue_.erase(std::remove(manual_queue_.begin(), manual_queue_.end(), act),
                          manual_queue_.end());
    }
    return {{"ok", false},
            {"http_status", 503},
            {"error", "timed out waiting for session loop (close cancelled)"}};
  }
  if (act->cv.wait_for(ul, std::chrono::seconds(6),
                       [&] { return act->state == PendingManualAction::State::Done; })) {
    return act->response;
  }
  return {{"ok", false},
          {"http_status", 503},
          {"error", "close still in flight at venue; check RISK status"}};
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
    return status_http_reply(req.if_none_match);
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
        if (j.contains("assets")) {
          if (j["assets"].is_string()) {
            sreq.asset = j["assets"].get<std::string>();
          } else if (j["assets"].is_array()) {
            for (const auto& item : j["assets"]) {
              if (item.is_string()) sreq.assets.push_back(item.get<std::string>());
            }
          }
        }
        sreq.dry_run = j.value("dry_run", sreq.dry_run);
        sreq.mainnet = j.value("mainnet", sreq.mainnet);
        sreq.paper_mainnet = j.value("paper_mainnet", sreq.paper_mainnet);
        sreq.warmup_candles = j.value("warmup_candles", sreq.warmup_candles);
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
