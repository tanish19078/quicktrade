#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace quicktrade::control {

struct HttpRequest {
  std::string method;        // "GET", "POST", "OPTIONS"
  std::string path;          // "/api/status" (query string stripped)
  std::string query;
  std::string body;
  std::string host;          // lowercased Host header (DNS rebinding guard)
  std::string origin;        // lowercased Origin header (CSRF guard)
  std::string content_type;  // lowercased Content-Type header
  std::string client_header; // X-QuickTrade-Client header if present
  std::string if_none_match; // raw If-None-Match header for conditional GET 304
};

struct HttpReply {
  int status{200};
  std::string content_type{"application/json; charset=utf-8"};
  std::string body;
  std::string etag;

  static HttpReply json(int code, std::string payload, std::string etag = {}) {
    return {code, "application/json; charset=utf-8", std::move(payload), std::move(etag)};
  }
  static HttpReply html(int code, std::string payload) {
    return {code, "text/html; charset=utf-8", std::move(payload), {}};
  }
  static HttpReply asset(int code, std::string content_type, std::string payload) {
    return {code, std::move(content_type), std::move(payload), {}};
  }
  static HttpReply not_modified(std::string etag) {
    return {304, "application/json; charset=utf-8", {}, std::move(etag)};
  }
  static HttpReply error(int code, std::string_view msg);
};

// Pure HTTP/1.1 request parser and response serializer (zero network I/O, unit-testable).
std::optional<HttpRequest> parse_http_request(std::string_view raw);
std::string serialize_http_reply(const HttpReply& reply);

// Validate loopback Host (anti-DNS-rebinding), Origin (anti-CSRF), and POST Content-Type.
// Returns 403 HttpReply when blocked, or std::nullopt when request passes security checks.
std::optional<HttpReply> validate_loopback_security(const HttpRequest& req,
                                                    std::string_view bind_addr);

// Strict static asset loader confined to web_root.
// Returns 200 with MIME type if file exists inside web_root, 403 on path traversal or
// disallowed file extension, or std::nullopt if a safe path does not exist on disk.
std::optional<HttpReply> serve_static_asset(const std::filesystem::path& web_root,
                                            std::string_view req_path);

// Minimal, zero-dependency, loopback-first HTTP/1.1 server for the local control plane.
// Supports ephemeral port 0 (actual bound port available via bound_port()).
class LocalHttpServer {
 public:
  using Handler = std::function<HttpReply(const HttpRequest&)>;

  LocalHttpServer(std::string bind_addr, std::uint16_t port, Handler handler);
  ~LocalHttpServer();

  LocalHttpServer(const LocalHttpServer&) = delete;
  LocalHttpServer& operator=(const LocalHttpServer&) = delete;

  bool start();
  void stop();

  bool is_running() const noexcept { return running_.load(std::memory_order_acquire); }
  std::uint16_t bound_port() const noexcept { return bound_port_.load(std::memory_order_acquire); }
  const std::string& bind_addr() const noexcept { return bind_addr_; }

 private:
  void serve_loop_();
  void worker_loop_();
  void handle_client_(std::intptr_t client_fd);

  std::string bind_addr_;
  std::uint16_t requested_port_{8080};
  Handler handler_;
  std::intptr_t listen_fd_{-1};
  std::atomic<bool> stop_{false};
  std::atomic<bool> running_{false};
  std::atomic<std::uint16_t> bound_port_{0};
  std::thread accept_thread_;
  std::mutex queue_mu_;
  std::condition_variable queue_cv_;
  std::deque<std::intptr_t> conn_queue_;
  std::vector<std::thread> workers_;
};

}  // namespace quicktrade::control
