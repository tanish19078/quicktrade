#include "quicktrade/control/control_runner.h"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <thread>
#include <vector>

#include "quicktrade/control/dashboard_html.h"
#include "quicktrade/control/http_server.h"
#include "quicktrade/control/session_controller.h"

namespace quicktrade::control {

namespace {

std::atomic<bool> g_control_stop{false};

void handle_control_signal(int /*sig*/) {
  g_control_stop.store(true, std::memory_order_release);
}

bool env_truthy(const char* name) {
  const char* v = std::getenv(name);
  if (!v) return false;
  const std::string s(v);
  return s == "1" || s == "true" || s == "TRUE" || s == "yes" || s == "YES";
}

std::filesystem::path discover_web_root(const std::string& explicit_dir) {
  std::error_code ec;
  if (!explicit_dir.empty()) {
    std::filesystem::path p(explicit_dir);
    if (std::filesystem::is_directory(p, ec)) {
      return std::filesystem::weakly_canonical(p, ec);
    }
    return {};
  }
  const std::vector<std::filesystem::path> candidates = {
      "adapters/control/web",
      "../adapters/control/web",
      "../../adapters/control/web",
  };
  for (const auto& c : candidates) {
    if (std::filesystem::is_regular_file(c / "index.html", ec) && !ec) {
      return std::filesystem::weakly_canonical(c, ec);
    }
  }
  return {};
}

}  // namespace

ControlRunner::ControlRunner(config::RuntimeConfig cfg, Config rc)
    : cfg_(std::move(cfg)), rc_(std::move(rc)) {}

int ControlRunner::run() {
  const bool allow_mainnet = rc_.allow_mainnet || env_truthy("QUICKTRADE_ALLOW_MAINNET");
  const auto web_root = discover_web_root(rc_.web_dir);
  SessionController controller(cfg_, allow_mainnet);
  if (!web_root.empty()) {
    controller.set_web_root(web_root);
  }

  LocalHttpServer server(rc_.bind_addr, rc_.port, [&](const HttpRequest& req) {
    return controller.handle_request(req, kDashboardHtml);
  });
  if (!server.start()) {
    std::cerr << "ERROR: failed to bind control server on " << rc_.bind_addr << ":"
              << rc_.port << "\n";
    return 1;
  }

  g_control_stop.store(false, std::memory_order_release);
  std::signal(SIGINT, handle_control_signal);
  std::signal(SIGTERM, handle_control_signal);

  std::cout << "--- quicktrade control plane ---\n"
            << "terminal:  http://" << server.bind_addr() << ":" << server.bound_port() << "/\n"
            << "web root:  " << (web_root.empty() ? "embedded fallback" : web_root.string()) << "\n"
            << "mainnet:   " << (allow_mainnet ? "UNLOCKED (explicit opt-in)" : "LOCKED (testnet-first)") << "\n"
            << "press Ctrl+C to stop cleanly.\n"
            << std::flush;

  while (!g_control_stop.load(std::memory_order_acquire)) {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }

  std::cout << "\nshutting down control server & active sessions...\n";
  server.stop();
  controller.stop_session();
  return 0;
}

}  // namespace quicktrade::control
