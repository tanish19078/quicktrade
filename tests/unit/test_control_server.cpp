#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

#include "quicktrade/config/config.h"
#include "quicktrade/control/dashboard_html.h"
#include "quicktrade/control/http_server.h"
#include "quicktrade/control/session_controller.h"
#include "quicktrade/persist/journal.h"

namespace {

using namespace quicktrade;
using namespace quicktrade::control;

config::RuntimeConfig make_test_config() {
  config::RuntimeConfig cfg;
  cfg.rules.initial_balance = core::usdc(5000);
  cfg.rules.profit_target = core::usdc(500);
  cfg.rules.max_overall_dd = core::usdc(300);
  cfg.rules.max_daily_loss = core::usdc(200);
  cfg.strategies = {
      {.name = "adaptive", .params_path = "", .enabled = true},
      {.name = "ma_cross", .params_path = "", .enabled = false},
  };
  return cfg;
}

std::string raw_tcp_get(std::uint16_t port, const std::string& path) {
#ifdef _WIN32
  SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (s == INVALID_SOCKET) return {};
#else
  int s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (s < 0) return {};
#endif
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
  if (::connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
#ifdef _WIN32
    closesocket(s);
#else
    ::close(s);
#endif
    return {};
  }
  const std::string req =
      "GET " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
  ::send(s, req.data(), static_cast<int>(req.size()), 0);
  std::string out;
  char buf[4096];
  while (true) {
    const int n = static_cast<int>(::recv(s, buf, sizeof(buf), 0));
    if (n <= 0) break;
    out.append(buf, static_cast<std::size_t>(n));
  }
#ifdef _WIN32
  closesocket(s);
#else
  ::close(s);
#endif
  return out;
}

TEST(ControlHttpTest, ParsesRequestsAndSerializesReplies) {
  auto r1 = parse_http_request(
      "GET /api/status?foo=1 HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
  ASSERT_TRUE(r1.has_value());
  EXPECT_EQ(r1->method, "GET");
  EXPECT_EQ(r1->path, "/api/status");
  EXPECT_EQ(r1->query, "foo=1");
  EXPECT_TRUE(r1->body.empty());

  auto r2 = parse_http_request(
      "POST /api/start HTTP/1.1\r\nContent-Length: 14\r\n\r\n{\"mode\":\"sim\"}");
  ASSERT_TRUE(r2.has_value());
  EXPECT_EQ(r2->method, "POST");
  EXPECT_EQ(r2->path, "/api/start");
  EXPECT_EQ(r2->body, R"({"mode":"sim"})");

  EXPECT_FALSE(parse_http_request("INCOMPLETE").has_value());

  const std::string wire = serialize_http_reply(HttpReply::json(200, R"({"ok":true})"));
  EXPECT_NE(wire.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
  EXPECT_NE(wire.find("Content-Length: 11\r\n"), std::string::npos);
  EXPECT_NE(wire.find("Cache-Control: no-store\r\n"), std::string::npos);
  EXPECT_TRUE(wire.ends_with(R"({"ok":true})"));
}

TEST(ControlApiTest, ServesDashboardStrategiesAndBlocksMainnetWithoutOptIn) {
  SessionController ctrl(make_test_config(), /*allow_mainnet=*/false);

  const auto root = ctrl.handle_request({"GET", "/", "", ""}, kDashboardHtml);
  EXPECT_EQ(root.status, 200);
  EXPECT_NE(root.content_type.find("text/html"), std::string::npos);
  EXPECT_NE(root.body.find("QuickTrade"), std::string::npos);

  const auto strats = ctrl.handle_request({"GET", "/api/strategies", "", ""}, kDashboardHtml);
  EXPECT_EQ(strats.status, 200);
  const auto sj = nlohmann::json::parse(strats.body);
  EXPECT_TRUE(sj["ok"].get<bool>());
  EXPECT_FALSE(sj["mainnet_allowed"].get<bool>());
  ASSERT_EQ(sj["strategies"].size(), 2u);

  // Mainnet MUST be blocked when server was not launched with explicit opt-in.
  const auto blocked = ctrl.handle_request(
      {"POST", "/api/start", "", R"({"mode":"hyperliquid","mainnet":true,"strategy":"adaptive"})"},
      kDashboardHtml);
  EXPECT_EQ(blocked.status, 403);
  EXPECT_FALSE(nlohmann::json::parse(blocked.body)["ok"].get<bool>());

  // Invalid strategy rejected with 400.
  const auto bad_strat = ctrl.handle_request(
      {"POST", "/api/start", "", R"({"mode":"sim","strategy":"does_not_exist"})"},
      kDashboardHtml);
  EXPECT_EQ(bad_strat.status, 400);

  // Unknown route -> 404.
  EXPECT_EQ(ctrl.handle_request({"GET", "/api/nope", "", ""}, kDashboardHtml).status, 404);
}

TEST(ControlApiTest, StartsRunsKillsAndBenchmarksSimSession) {
  SessionController ctrl(make_test_config(), /*allow_mainnet=*/false);

  // 1. Fast sim run to completion.
  const auto started = ctrl.handle_request(
      {"POST", "/api/start", "",
       R"({"mode":"sim","strategy":"adaptive","ticks":600,"ticks_per_step":100,"step_delay_ms":0})"},
      kDashboardHtml);
  ASSERT_EQ(started.status, 200);

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (ctrl.is_running() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  EXPECT_FALSE(ctrl.is_running());

  const auto st = ctrl.status_json();
  EXPECT_EQ(st["ticks"].get<std::uint64_t>(), 600u);
  EXPECT_EQ(st["app_state"].get<std::string>(), "LIVE");
  EXPECT_FALSE(st["equity_history"].empty());

  // 2. Start paced sim session and fire EMERGENCY KILL & FLATTEN.
  const auto started2 = ctrl.handle_request(
      {"POST", "/api/start", "",
       R"({"mode":"sim","strategy":"ma_cross","ticks":5000,"ticks_per_step":25,"step_delay_ms":20})"},
      kDashboardHtml);
  ASSERT_EQ(started2.status, 200);
  std::this_thread::sleep_for(std::chrono::milliseconds(30));

  const auto killed = ctrl.handle_request({"POST", "/api/kill", "", "{}"}, kDashboardHtml);
  EXPECT_EQ(killed.status, 200);

  const auto kdeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (ctrl.is_running() && std::chrono::steady_clock::now() < kdeadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  const auto after_kill = ctrl.status_json();
  EXPECT_TRUE(after_kill["kill_switch_armed"].get<bool>());
  EXPECT_EQ(after_kill["app_state"].get<std::string>(), "HALTED");

  // 3. On-demand quick benchmark endpoint.
  const auto bench = ctrl.handle_request({"POST", "/api/bench", "", "{}"}, kDashboardHtml);
  EXPECT_EQ(bench.status, 200);
  const auto bj = nlohmann::json::parse(bench.body);
  EXPECT_TRUE(bj["ok"].get<bool>());
  ASSERT_EQ(bj["results"].size(), 2u);
  EXPECT_GT(bj["results"][0]["m_ticks_per_sec"].get<double>(), 0.0);
}

TEST(ControlApiTest, RunsMultiAssetPortfolioSimulationAndReportsPerCoinPrices) {
  SessionController ctrl(make_test_config(), /*allow_mainnet=*/false);

  const auto started = ctrl.handle_request(
      {"POST", "/api/start", "",
       R"({"mode":"sim","strategy":"adaptive","assets":["BTC","ETH","SOL"],"ticks":400,"ticks_per_step":100,"step_delay_ms":0})"},
      kDashboardHtml);
  ASSERT_EQ(started.status, 200);

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (ctrl.is_running() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  EXPECT_FALSE(ctrl.is_running());

  const auto st = ctrl.status_json();
  EXPECT_EQ(st["asset"].get<std::string>(), "BTC,ETH,SOL");
  ASSERT_EQ(st["assets"].size(), 3u);
  EXPECT_EQ(st["ticks"].get<std::uint64_t>(), 1200u);
  ASSERT_TRUE(st["asset_prices"].is_object());
  EXPECT_GT(st["asset_prices"]["BTC"].get<double>(), 1000.0);
  EXPECT_GT(st["asset_prices"]["ETH"].get<double>(), 100.0);
  EXPECT_GT(st["asset_prices"]["SOL"].get<double>(), 10.0);
}

TEST(ControlServerTest, RealLoopbackTcpRoundTripOnEphemeralPort) {
  SessionController ctrl(make_test_config(), /*allow_mainnet=*/false);
  LocalHttpServer server("127.0.0.1", 0, [&](const HttpRequest& req) {
    return ctrl.handle_request(req, kDashboardHtml);
  });
  ASSERT_TRUE(server.start());
  ASSERT_GT(server.bound_port(), 0u);

  const std::string resp = raw_tcp_get(server.bound_port(), "/api/status");
  server.stop();

  EXPECT_NE(resp.find("HTTP/1.1 200 OK"), std::string::npos);
  const std::size_t sep = resp.find("\r\n\r\n");
  ASSERT_NE(sep, std::string::npos);
  const auto body = nlohmann::json::parse(resp.substr(sep + 4));
  EXPECT_TRUE(body["ok"].get<bool>());
  EXPECT_EQ(body["app_state"].get<std::string>(), "IDLE");
}

TEST(ControlServerTest, ConcurrentRequestsDoNotBlockEmergencyKill) {
  std::atomic<bool> slow_entered{false};
  LocalHttpServer server("127.0.0.1", 0, [&](const HttpRequest& req) -> HttpReply {
    if (req.path == "/api/slow") {
      slow_entered.store(true, std::memory_order_release);
      std::this_thread::sleep_for(std::chrono::milliseconds(250));
      return HttpReply::json(200, R"({"ok":true,"route":"slow"})");
    }
    if (req.path == "/api/kill") {
      return HttpReply::json(200, R"({"ok":true,"route":"kill"})");
    }
    return HttpReply::error(404, "not found");
  });
  ASSERT_TRUE(server.start());
  const std::uint16_t port = server.bound_port();

  std::string slow_resp;
  std::thread slow_client([&] { slow_resp = raw_tcp_get(port, "/api/slow"); });
  struct JoinGuard {
    std::thread& t;
    ~JoinGuard() {
      if (t.joinable()) t.join();
    }
  } join_guard{slow_client};

  const auto wait_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (!slow_entered.load(std::memory_order_acquire) &&
         std::chrono::steady_clock::now() < wait_deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  ASSERT_TRUE(slow_entered.load(std::memory_order_acquire));

  const auto t0 = std::chrono::steady_clock::now();
  const std::string kill_resp = raw_tcp_get(port, "/api/kill");
  const auto kill_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
          .count();

  slow_client.join();
  server.stop();

  EXPECT_NE(kill_resp.find(R"("route":"kill")"), std::string::npos);
  EXPECT_NE(slow_resp.find(R"("route":"slow")"), std::string::npos);
  EXPECT_LT(kill_ms, 150) << "emergency kill must not be blocked by slow requests (" << kill_ms
                          << " ms)";
}

TEST(ControlStaticAssetTest, ServesValidAssetsAndBlocksTraversalAndDisallowedTypes) {
  const auto tmp_dir =
      std::filesystem::temp_directory_path() / "quicktrade_test_web_assets_unit";
  std::error_code ec;
  std::filesystem::remove_all(tmp_dir, ec);
  std::filesystem::create_directories(tmp_dir / "js", ec);
  {
    std::ofstream f(tmp_dir / "index.html");
    f << "<!doctype html><title>QT Terminal</title>";
  }
  {
    std::ofstream f(tmp_dir / "app.css");
    f << "body{background:#000;}";
  }
  {
    std::ofstream f(tmp_dir / "js" / "app.js");
    f << "export const ok = true;";
  }
  {
    std::ofstream f(tmp_dir / "secret.env");
    f << "HYPERLIQUID_PRIVATE_KEY=deadbeef";
  }

  // Valid assets resolve with strict MIME types.
  auto r_root = serve_static_asset(tmp_dir, "/");
  ASSERT_TRUE(r_root.has_value());
  EXPECT_EQ(r_root->status, 200);
  EXPECT_NE(r_root->content_type.find("text/html"), std::string::npos);
  EXPECT_NE(r_root->body.find("QT Terminal"), std::string::npos);

  auto r_css = serve_static_asset(tmp_dir, "/app.css");
  ASSERT_TRUE(r_css.has_value());
  EXPECT_EQ(r_css->status, 200);
  EXPECT_NE(r_css->content_type.find("text/css"), std::string::npos);

  auto r_js = serve_static_asset(tmp_dir, "/js/app.js");
  ASSERT_TRUE(r_js.has_value());
  EXPECT_EQ(r_js->status, 200);
  EXPECT_NE(r_js->content_type.find("application/javascript"), std::string::npos);

  // Non-existent safe file returns nullopt (so router returns 404).
  auto r_missing = serve_static_asset(tmp_dir, "/js/missing.js");
  EXPECT_FALSE(r_missing.has_value());

  // Path traversal, encoded traversal, backslashes, and disallowed extensions -> 403.
  for (const char* bad : {"/../secret.txt", "/js/../../etc/passwd", "/%2e%2e/app.css",
                          "/js\\app.js", "/secret.env", "/C:/Windows/win.ini"}) {
    auto r_bad = serve_static_asset(tmp_dir, bad);
    ASSERT_TRUE(r_bad.has_value()) << "expected 403 for " << bad;
    EXPECT_EQ(r_bad->status, 403) << "expected 403 for " << bad;
  }

  // SessionController serves web_root when configured and falls back cleanly on missing route.
  SessionController ctrl(make_test_config(), /*allow_mainnet=*/false);
  ctrl.set_web_root(tmp_dir);
  const auto served_root = ctrl.handle_request({"GET", "/", "", ""}, kDashboardHtml);
  EXPECT_EQ(served_root.status, 200);
  EXPECT_NE(served_root.body.find("QT Terminal"), std::string::npos);
  const auto served_bad = ctrl.handle_request({"GET", "/../secret.env", "", ""}, kDashboardHtml);
  EXPECT_EQ(served_bad.status, 403);

  std::filesystem::remove_all(tmp_dir, ec);
}

TEST(ControlApiTest, ExposesRiskTelemetryJournalAndBacktestEndpoints) {
  const auto tmp_db =
      std::filesystem::temp_directory_path() / "quicktrade_test_control_journal.db";
  std::error_code ec;
  std::filesystem::remove(tmp_db, ec);
  {
    persist::Journal j(tmp_db.string());
    j.write_snapshot({1'700'000'000'000'000'000LL, core::usdc(5050), 0, 0, core::usdc(5050),
                      core::usdc(5100), "checkpoint"});
    j.write_event(1'700'000'001'000'000'000LL, "order_submitted", R"({"asset":"BTC"})");
  }

  auto cfg = make_test_config();
  cfg.paths.journal_path = tmp_db.string();
  cfg.limits.max_portfolio_open_risk_bps = 2000;
  cfg.limits.drawdown_throttle_start_bps = 3000;
  cfg.limits.drawdown_min_scale_bps = 2500;

  SessionController ctrl(cfg, /*allow_mainnet=*/false);

  // Extended /api/status risk fields + /api/strategies rules/limits.
  const auto st = ctrl.status_json();
  EXPECT_DOUBLE_EQ(st["daily_limit_usd"].get<double>(), 200.0);
  EXPECT_DOUBLE_EQ(st["overall_limit_usd"].get<double>(), 300.0);
  EXPECT_DOUBLE_EQ(st["open_heat_cap_usd"].get<double>(), 60.0);
  EXPECT_EQ(st["drawdown_throttle_bps"].get<int>(), 10000);

  const auto sj = ctrl.strategies_json();
  EXPECT_DOUBLE_EQ(sj["rules"]["max_overall_dd_usd"].get<double>(), 300.0);
  EXPECT_EQ(sj["limits"]["max_portfolio_open_risk_bps"].get<int>(), 2000);

  // GET /api/journal reads WAL recovery + tail events cleanly.
  const auto jrep = ctrl.handle_request({"GET", "/api/journal", "limit=20", ""}, kDashboardHtml);
  ASSERT_EQ(jrep.status, 200);
  const auto jj = nlohmann::json::parse(jrep.body);
  EXPECT_TRUE(jj["ok"].get<bool>());
  EXPECT_TRUE(jj["exists"].get<bool>());
  EXPECT_DOUBLE_EQ(jj["recovery"]["max_hwm_usd"].get<double>(), 5100.0);
  ASSERT_FALSE(jj["events"].empty());

  // POST /api/backtest runs parallel walk-forward comparison.
  const auto btrep = ctrl.handle_request(
      {"POST", "/api/backtest", "",
       R"({"strategy":"all","assets":"BTC","ticks":600,"walk_forward":2,"funding_ppm":13,"seed":7})"},
      kDashboardHtml);
  ASSERT_EQ(btrep.status, 200);
  const auto btj = nlohmann::json::parse(btrep.body);
  EXPECT_TRUE(btj["ok"].get<bool>());
  ASSERT_EQ(btj["results"].size(), 2u);
  EXPECT_EQ(btj["results"][0]["walk_forward"]["folds"].size(), 2u);

  // Invalid backtest strategy returns 400.
  const auto bad_bt = ctrl.handle_request(
      {"POST", "/api/backtest", "", R"({"strategy":"nonexistent"})"}, kDashboardHtml);
  EXPECT_EQ(bad_bt.status, 400);

  std::filesystem::remove(tmp_db, ec);
}

TEST(ControlStaticAssetTest, ServesRealTerminalWebBundleOverLoopbackTcp) {
  std::filesystem::path web_dir;
  std::error_code ec;
  for (const char* cand : {"adapters/control/web", "../adapters/control/web",
                           "../../adapters/control/web", "../../../adapters/control/web"}) {
    if (std::filesystem::is_regular_file(std::filesystem::path(cand) / "index.html", ec) && !ec) {
      web_dir = std::filesystem::weakly_canonical(cand, ec);
      break;
    }
  }
  ASSERT_FALSE(web_dir.empty()) << "could not locate adapters/control/web directory";

  SessionController ctrl(make_test_config(), /*allow_mainnet=*/false);
  ctrl.set_web_root(web_dir);
  LocalHttpServer server("127.0.0.1", 0, [&](const HttpRequest& req) {
    return ctrl.handle_request(req, kDashboardHtml);
  });
  ASSERT_TRUE(server.start());
  const std::uint16_t port = server.bound_port();

  const std::string html = raw_tcp_get(port, "/");
  const std::string css = raw_tcp_get(port, "/app.css");
  const std::string app_js = raw_tcp_get(port, "/js/app.js");
  const std::string feed_js = raw_tcp_get(port, "/js/feed.js");
  const std::string mkt_js = raw_tcp_get(port, "/js/panels-market.js");
  const std::string trav = raw_tcp_get(port, "/../../CMakeLists.txt");
  server.stop();

  EXPECT_NE(html.find("HTTP/1.1 200 OK"), std::string::npos);
  EXPECT_NE(html.find("QuickTrade Terminal"), std::string::npos);
  EXPECT_NE(css.find("text/css"), std::string::npos);
  EXPECT_NE(app_js.find("application/javascript"), std::string::npos);
  EXPECT_NE(feed_js.find("wss://api.hyperliquid.xyz/ws"), std::string::npos);
  EXPECT_NE(mkt_js.find("initMarketPlane"), std::string::npos);
  EXPECT_NE(trav.find("HTTP/1.1 403 Forbidden"), std::string::npos);
}

TEST(ControlHttpTest, EnforcesLoopbackHostAndAntiCsrfOriginChecks) {
  // Valid loopback request passes.
  auto good = parse_http_request(
      "POST /api/kill HTTP/1.1\r\nHost: 127.0.0.1:8080\r\nOrigin: http://127.0.0.1:8080\r\n"
      "Content-Type: application/json\r\nContent-Length: 2\r\n\r\n{}");
  ASSERT_TRUE(good.has_value());
  EXPECT_FALSE(validate_loopback_security(*good, "127.0.0.1").has_value());

  // DNS rebinding Host rejected with 403.
  auto rebind = parse_http_request("GET /api/journal HTTP/1.1\r\nHost: evil.example.com\r\n\r\n");
  ASSERT_TRUE(rebind.has_value());
  auto rebind_err = validate_loopback_security(*rebind, "127.0.0.1");
  ASSERT_TRUE(rebind_err.has_value());
  EXPECT_EQ(rebind_err->status, 403);

  // Cross-origin CSRF simple POST (text/plain or foreign Origin) rejected with 403.
  auto csrf = parse_http_request(
      "POST /api/kill HTTP/1.1\r\nHost: 127.0.0.1:8080\r\nOrigin: https://evil.com\r\n"
      "Content-Type: text/plain\r\nContent-Length: 2\r\n\r\n{}");
  ASSERT_TRUE(csrf.has_value());
  auto csrf_err = validate_loopback_security(*csrf, "127.0.0.1");
  ASSERT_TRUE(csrf_err.has_value());
  EXPECT_EQ(csrf_err->status, 403);

  // Prefix spoofing Origin (http://localhost.evil.com) rejected with 403.
  auto spoof = parse_http_request(
      "POST /api/start HTTP/1.1\r\nHost: localhost:8080\r\nOrigin: http://localhost.evil.com\r\n"
      "Content-Type: application/json\r\nContent-Length: 2\r\n\r\n{}");
  ASSERT_TRUE(spoof.has_value());
  auto spoof_err = validate_loopback_security(*spoof, "127.0.0.1");
  ASSERT_TRUE(spoof_err.has_value());
  EXPECT_EQ(spoof_err->status, 403);

  // CORS-safelisted text/plain POST without Origin also rejected.
  auto simple_post = parse_http_request(
      "POST /api/start HTTP/1.1\r\nHost: 127.0.0.1:8080\r\nContent-Type: text/plain\r\n\r\n{}");
  ASSERT_TRUE(simple_post.has_value());
  auto ct_err = validate_loopback_security(*simple_post, "127.0.0.1");
  ASSERT_TRUE(ct_err.has_value());
  EXPECT_EQ(ct_err->status, 403);
}

TEST(ControlApiTest, SanitizesBacktestInputsAndHandlesTypeErrorsAs400) {
  SessionController ctrl(make_test_config(), /*allow_mainnet=*/false);

  // Type error returns HTTP 400 (not 500).
  const auto bad_type = ctrl.handle_request(
      {"POST", "/api/backtest", "", R"({"ticks":"not-a-number","walk_forward":2})"},
      kDashboardHtml);
  EXPECT_EQ(bad_type.status, 400);

  // Malicious/HTML asset tags are sanitized out and single non-BTC asset runs cleanly.
  const auto sol_bt = ctrl.handle_request(
      {"POST", "/api/backtest", "",
       R"({"strategy":"adaptive","assets":"SOL,<img src=x onerror=alert(1)>","ticks":500,"walk_forward":2})"},
      kDashboardHtml);
  ASSERT_EQ(sol_bt.status, 200);
  const auto j = nlohmann::json::parse(sol_bt.body);
  ASSERT_EQ(j["assets"].size(), 1u);
  EXPECT_EQ(j["assets"][0].get<std::string>(), "SOL");
  EXPECT_EQ(j["source"].get<std::string>(), "synthetic");

  // Invalid backtest source / interval rejected cleanly with 400.
  EXPECT_EQ(ctrl.handle_request({"POST", "/api/backtest", "", R"({"source":"mars"})"}, kDashboardHtml)
                .status,
            400);
  EXPECT_EQ(ctrl.handle_request(
                    {"POST", "/api/backtest", "", R"({"source":"mainnet","interval":"99y"})"},
                    kDashboardHtml)
                .status,
            400);

  // GET /api/status supports ETag / If-None-Match -> 304 Not Modified.
  const auto first = ctrl.handle_request({"GET", "/api/status", "", ""}, kDashboardHtml);
  ASSERT_EQ(first.status, 200);
  ASSERT_FALSE(first.etag.empty());

  HttpRequest cond{"GET", "/api/status", "", ""};
  cond.if_none_match = first.etag;
  const auto cached = ctrl.handle_request(cond, kDashboardHtml);
  EXPECT_EQ(cached.status, 304);
  EXPECT_TRUE(cached.body.empty());
  EXPECT_EQ(cached.etag, first.etag);
  const std::string wire304 = serialize_http_reply(cached);
  EXPECT_NE(wire304.find("HTTP/1.1 304 Not Modified"), std::string::npos);
  EXPECT_NE(wire304.find("ETag: " + first.etag), std::string::npos);
}

TEST(ControlApiTest, PreTradeRiskPreviewAndRiskGatedManualOrderLifecycle) {
  auto cfg = make_test_config();
  cfg.limits.breakeven_trigger_r_bps = 12000;
  cfg.limits.max_portfolio_open_risk_bps = 2000;
  SessionController ctrl(cfg, /*allow_mainnet=*/false);

  // 1. Pre-trade preview: valid auto-sized long approves with 1.2R breakeven above entry.
  const auto prev_ok = ctrl.handle_request(
      {"POST", "/api/risk-preview", "",
       R"({"asset":"BTC","side":"long","entry_usd":60000,"stop_usd":59000,"qty":0})"},
      kDashboardHtml);
  ASSERT_EQ(prev_ok.status, 200);
  const auto pj = nlohmann::json::parse(prev_ok.body);
  EXPECT_TRUE(pj["ok"].get<bool>());
  EXPECT_EQ(pj["outcome"].get<std::string>(), "approve");
  EXPECT_GT(pj["notional_usd"].get<double>(), 0.0);
  EXPECT_GT(pj["breakeven_trigger_usd"].get<double>(), 60000.0);

  // 2. Pre-trade preview: wrong-side stop geometry rejected by real C++ RiskEngine.
  const auto prev_bad = ctrl.handle_request(
      {"POST", "/api/risk-preview", "",
       R"({"asset":"BTC","side":"long","entry_usd":60000,"stop_usd":61000,"qty":0})"},
      kDashboardHtml);
  ASSERT_EQ(prev_bad.status, 200);
  EXPECT_EQ(nlohmann::json::parse(prev_bad.body)["outcome"].get<std::string>(), "reject");

  // 2b. Wrong-side TP, tiny sub-nano qty (must NOT escalate to auto-size), and non-string asset -> 400.
  EXPECT_EQ(ctrl.handle_request(
                    {"POST", "/api/risk-preview", "",
                     R"({"asset":"BTC","side":"long","entry_usd":"60000","stop_usd":"59000","tp_usd":"59500","qty":"0"})"},
                    kDashboardHtml)
                .status,
            400);
  EXPECT_EQ(ctrl.handle_request(
                    {"POST", "/api/risk-preview", "",
                     R"({"asset":"BTC","side":"long","entry_usd":"60000","stop_usd":"59000","qty":"0.0000000001"})"},
                    kDashboardHtml)
                .status,
            400);
  EXPECT_EQ(ctrl.handle_request(
                    {"POST", "/api/risk-preview", "",
                     R"({"asset":123,"side":"long","entry_usd":"60000","stop_usd":"59000"})"},
                    kDashboardHtml)
                .status,
            400);

  // 2c. Distinct SessionController instances emit distinct boot-nonce ETags (restart safety).
  SessionController ctrl2(cfg, /*allow_mainnet=*/false);
  EXPECT_NE(ctrl.status_json_with_etag().second, ctrl2.status_json_with_etag().second);

  // 3. Manual order when idle returns 409 Conflict.
  const auto idle_ord = ctrl.handle_request(
      {"POST", "/api/order", "",
       R"({"asset":"BTC","side":"long","entry_usd":60000,"stop_usd":59000,"qty":0})"},
      kDashboardHtml);
  EXPECT_EQ(idle_ord.status, 409);

  // 4. Start paced sim session -> submit risk-gated manual LONG -> verify open -> verify stacking blocked -> close single position.
  const auto started = ctrl.handle_request(
      {"POST", "/api/start", "",
       R"({"mode":"sim","strategy":"ma_cross","asset":"BTC","ticks":6000,"ticks_per_step":10,"step_delay_ms":15})"},
      kDashboardHtml);
  ASSERT_EQ(started.status, 200);

  // Wait until at least 1 tick has published a live price.
  double live_px = 0.0;
  const auto wait_px = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (live_px <= 0.0 && std::chrono::steady_clock::now() < wait_px) {
    live_px = ctrl.status_json()["last_price_usd"].get<double>();
    if (live_px <= 0.0) std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  ASSERT_GT(live_px, 1000.0);

  // Unmarketable Sim IOC order (entry 20% below live mark) must be rejected without filling.
  const nlohmann::json bad_ioc_req = {
      {"asset", "BTC"},
      {"side", "long"},
      {"entry_usd", live_px * 0.80},
      {"stop_usd", live_px * 0.78},
      {"qty", 0},
  };
  const auto bad_ioc_rep =
      ctrl.handle_request({"POST", "/api/order", "", bad_ioc_req.dump()}, kDashboardHtml);
  EXPECT_EQ(bad_ioc_rep.status, 422);
  EXPECT_EQ(nlohmann::json::parse(bad_ioc_rep.body)["reason"].get<std::string>(), "unfilled_ioc");

  // Marketable Sim IOC LONG (2% limit cushion prevents slow-runner drift flakes; re-anchored to live_mark).
  const nlohmann::json ord_req = {
      {"asset", "BTC"},
      {"side", "long"},
      {"entry_usd", live_px * 1.02},
      {"stop_usd", live_px * 0.96},
      {"tp_usd", live_px * 1.08},
      {"qty", 0},
  };
  const auto ord_rep =
      ctrl.handle_request({"POST", "/api/order", "", ord_req.dump()}, kDashboardHtml);
  ASSERT_EQ(ord_rep.status, 200) << ord_rep.body;
  const auto oj = nlohmann::json::parse(ord_rep.body);
  EXPECT_TRUE(oj["ok"].get<bool>());
  EXPECT_EQ(oj["exec_status"].get<std::string>(), "filled");

  // Duplicate position on BTC rejected by RiskEngine single-position guard.
  const auto dup_rep =
      ctrl.handle_request({"POST", "/api/order", "", ord_req.dump()}, kDashboardHtml);
  EXPECT_EQ(dup_rep.status, 422);
  EXPECT_EQ(nlohmann::json::parse(dup_rep.body)["outcome"].get<std::string>(), "reject");

  // Unsubscribed coin ("SOL" while session runs on "BTC") rejected with 422.
  const auto other_rep = ctrl.handle_request(
      {"POST", "/api/order", "",
       R"({"asset":"SOL","side":"long","entry_usd":"150","stop_usd":"140","qty":"0"})"},
      kDashboardHtml);
  EXPECT_EQ(other_rep.status, 422);
  EXPECT_EQ(nlohmann::json::parse(other_rep.body)["outcome"].get<std::string>(), "reject");

  // Single-position close closes BTC cleanly while keeping session LIVE.
  const auto close_rep =
      ctrl.handle_request({"POST", "/api/close", "", R"({"asset":"BTC"})"}, kDashboardHtml);
  ASSERT_EQ(close_rep.status, 200) << close_rep.body;
  EXPECT_TRUE(nlohmann::json::parse(close_rep.body)["ok"].get<bool>());
  EXPECT_TRUE(ctrl.is_running());

  ctrl.stop_session();
}

TEST(ControlApiTest, PaperModeValidatesStrategyAndRespectsLiveMainnetGuard) {
  SessionController ctrl(make_test_config(), /*allow_mainnet=*/false);

  // Unknown strategy rejected with 400 (without needing HYPERLIQUID_PRIVATE_KEY).
  const auto bad_strat = ctrl.handle_request(
      {"POST", "/api/start", "",
       R"({"mode":"paper","strategy":"no_such_strat","asset":"BTC","paper_mainnet":true})"},
      kDashboardHtml);
  EXPECT_EQ(bad_strat.status, 400);
  EXPECT_EQ(bad_strat.body.find("HYPERLIQUID_PRIVATE_KEY"), std::string::npos);

  // Attempting to pass real-money mainnet:true while allow_mainnet=false is STILL blocked with 403.
  const auto blocked_mainnet = ctrl.handle_request(
      {"POST", "/api/start", "",
       R"({"mode":"paper","strategy":"adaptive","asset":"BTC","mainnet":true})"},
      kDashboardHtml);
  EXPECT_EQ(blocked_mainnet.status, 403);

  // Unknown mode rejected with 400 mentioning 'paper'.
  const auto bad_mode = ctrl.handle_request(
      {"POST", "/api/start", "", R"({"mode":"bogus"})"}, kDashboardHtml);
  EXPECT_EQ(bad_mode.status, 400);
  EXPECT_NE(bad_mode.body.find("paper"), std::string::npos);
}

}  // namespace
