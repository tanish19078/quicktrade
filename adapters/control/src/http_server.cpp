#include "quicktrade/control/http_server.h"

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
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstring>
#include <fstream>
#include <iterator>
#include <mutex>

namespace quicktrade::control {

namespace {

constexpr std::size_t kMaxRequestBytes = 256 * 1024;       // 256 KiB safety cap
constexpr std::size_t kMaxStaticAssetBytes = 4 * 1024 * 1024;  // 4 MiB static asset cap

bool contains_ci(std::string_view haystack, std::string_view needle) {
  if (needle.empty() || haystack.size() < needle.size()) return false;
  for (std::size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
    bool match = true;
    for (std::size_t j = 0; j < needle.size(); ++j) {
      if (std::tolower(static_cast<unsigned char>(haystack[i + j])) !=
          std::tolower(static_cast<unsigned char>(needle[j]))) {
        match = false;
        break;
      }
    }
    if (match) return true;
  }
  return false;
}

std::optional<std::string> mime_type_for_extension(std::string ext) {
  for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  if (ext == ".html" || ext == ".htm") return "text/html; charset=utf-8";
  if (ext == ".css") return "text/css; charset=utf-8";
  if (ext == ".js" || ext == ".mjs") return "application/javascript; charset=utf-8";
  if (ext == ".json") return "application/json; charset=utf-8";
  if (ext == ".svg") return "image/svg+xml";
  if (ext == ".png") return "image/png";
  if (ext == ".ico") return "image/x-icon";
  if (ext == ".woff2") return "font/woff2";
  if (ext == ".txt") return "text/plain; charset=utf-8";
  return std::nullopt;
}

#ifdef _WIN32
using NativeSocket = SOCKET;
constexpr NativeSocket kInvalidSock = INVALID_SOCKET;

void ensure_sockets_init() {
  static std::once_flag once;
  std::call_once(once, []() {
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
  });
}

void close_sock(NativeSocket s) noexcept {
  if (s != INVALID_SOCKET) closesocket(s);
}
#else
using NativeSocket = int;
constexpr NativeSocket kInvalidSock = -1;

void ensure_sockets_init() {}

void close_sock(NativeSocket s) noexcept {
  if (s >= 0) ::close(s);
}
#endif

bool wait_readable(NativeSocket fd, int timeout_ms) {
#ifdef _WIN32
  WSAPOLLFD pfd{};
  pfd.fd = fd;
  pfd.events = POLLIN;
  const int rc = WSAPoll(&pfd, 1, timeout_ms);
  return rc > 0 && ((pfd.revents & (POLLIN | POLLHUP | POLLERR)) != 0);
#else
  struct pollfd pfd{};
  pfd.fd = fd;
  pfd.events = POLLIN;
  const int rc = ::poll(&pfd, 1, timeout_ms);
  return rc > 0 && ((pfd.revents & (POLLIN | POLLHUP | POLLERR)) != 0);
#endif
}

bool wait_writable(NativeSocket fd, int timeout_ms) {
#ifdef _WIN32
  WSAPOLLFD pfd{};
  pfd.fd = fd;
  pfd.events = POLLOUT;
  const int rc = WSAPoll(&pfd, 1, timeout_ms);
  return rc > 0 && ((pfd.revents & (POLLOUT | POLLHUP | POLLERR)) != 0);
#else
  struct pollfd pfd{};
  pfd.fd = fd;
  pfd.events = POLLOUT;
  const int rc = ::poll(&pfd, 1, timeout_ms);
  return rc > 0 && ((pfd.revents & (POLLOUT | POLLHUP | POLLERR)) != 0);
#endif
}

const char* status_phrase(int code) noexcept {
  switch (code) {
    case 200: return "OK";
    case 204: return "No Content";
    case 304: return "Not Modified";
    case 400: return "Bad Request";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 408: return "Request Timeout";
    case 409: return "Conflict";
    case 413: return "Payload Too Large";
    case 422: return "Unprocessable Entity";
    case 429: return "Too Many Requests";
    case 500: return "Internal Server Error";
    case 502: return "Bad Gateway";
    case 503: return "Service Unavailable";
    default: return "OK";
  }
}

std::string trim_lower(std::string_view sv) {
  while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) sv.remove_prefix(1);
  while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t')) sv.remove_suffix(1);
  std::string out(sv);
  for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return out;
}

bool is_loopback_host(std::string_view host) {
  if (host.empty()) return true;
  if (host.front() == '[') {
    const auto rb = host.find(']');
    if (rb == std::string_view::npos) return false;
    const std::string_view inner = host.substr(1, rb - 1);
    return inner == "::1";
  }
  const auto colon = host.find(':');
  const std::string_view name = (colon == std::string_view::npos) ? host : host.substr(0, colon);
  return name == "127.0.0.1" || name == "localhost";
}

bool is_loopback_origin(std::string_view origin) {
  if (origin.empty()) return true;
  constexpr std::string_view kPrefixes[] = {
      "http://127.0.0.1",
      "http://localhost",
      "http://[::1]",
  };
  for (std::string_view p : kPrefixes) {
    if (origin.size() >= p.size() && origin.substr(0, p.size()) == p) {
      if (origin.size() == p.size()) return true;
      const char next = origin[p.size()];
      if (next == ':' || next == '/') return true;
    }
  }
  return false;
}

bool iequals_prefix(std::string_view line, std::string_view key) {
  if (line.size() < key.size()) return false;
  for (std::size_t i = 0; i < key.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(line[i])) !=
        std::tolower(static_cast<unsigned char>(key[i]))) {
      return false;
    }
  }
  return true;
}

std::optional<std::size_t> extract_content_length(std::string_view headers, bool& overflow) {
  overflow = false;
  std::size_t pos = 0;
  while (pos < headers.size()) {
    const std::size_t eol = headers.find("\r\n", pos);
    const std::string_view line =
        (eol == std::string_view::npos) ? headers.substr(pos) : headers.substr(pos, eol - pos);
    if (iequals_prefix(line, "content-length:")) {
      std::string_view v = line.substr(15);
      while (!v.empty() && (v.front() == ' ' || v.front() == '\t')) v.remove_prefix(1);
      while (!v.empty() && (v.back() == ' ' || v.back() == '\t')) v.remove_suffix(1);
      if (v.empty()) return std::nullopt;
      std::size_t len = 0;
      for (char c : v) {
        if (!std::isdigit(static_cast<unsigned char>(c))) return std::nullopt;
        if (len > (kMaxRequestBytes / 10) + 1) {
          overflow = true;
          return kMaxRequestBytes + 1;
        }
        len = len * 10 + static_cast<std::size_t>(c - '0');
        if (len > kMaxRequestBytes) {
          overflow = true;
          return kMaxRequestBytes + 1;
        }
      }
      return len;
    }
    if (eol == std::string_view::npos) break;
    pos = eol + 2;
  }
  return 0;
}

}  // namespace

HttpReply HttpReply::error(int code, std::string_view msg) {
  nlohmann::json j = {{"ok", false}, {"error", std::string(msg)}};
  return HttpReply::json(code, j.dump());
}

std::optional<HttpRequest> parse_http_request(std::string_view raw) {
  const std::size_t hdr_end = raw.find("\r\n\r\n");
  if (hdr_end == std::string_view::npos) return std::nullopt;

  const std::size_t line_end = raw.find("\r\n");
  if (line_end == std::string_view::npos || line_end == 0) return std::nullopt;

  const std::string_view req_line = raw.substr(0, line_end);
  const std::size_t sp1 = req_line.find(' ');
  if (sp1 == std::string_view::npos) return std::nullopt;
  const std::size_t sp2 = req_line.find(' ', sp1 + 1);
  if (sp2 == std::string_view::npos) return std::nullopt;

  HttpRequest req;
  req.method = std::string(req_line.substr(0, sp1));
  const std::string_view target = req_line.substr(sp1 + 1, sp2 - sp1 - 1);
  const std::size_t qpos = target.find('?');
  if (qpos == std::string_view::npos) {
    req.path = std::string(target);
  } else {
    req.path = std::string(target.substr(0, qpos));
    req.query = std::string(target.substr(qpos + 1));
  }

  const std::string_view hdr_block = raw.substr(line_end + 2, hdr_end - (line_end + 2));
  std::size_t hpos = 0;
  while (hpos < hdr_block.size()) {
    const std::size_t eol = hdr_block.find("\r\n", hpos);
    const std::string_view hline =
        (eol == std::string_view::npos) ? hdr_block.substr(hpos) : hdr_block.substr(hpos, eol - hpos);
    if (iequals_prefix(hline, "host:")) {
      req.host = trim_lower(hline.substr(5));
    } else if (iequals_prefix(hline, "origin:")) {
      req.origin = trim_lower(hline.substr(7));
    } else if (iequals_prefix(hline, "content-type:")) {
      req.content_type = trim_lower(hline.substr(13));
    } else if (iequals_prefix(hline, "x-quicktrade-client:")) {
      req.client_header = trim_lower(hline.substr(20));
    } else if (iequals_prefix(hline, "if-none-match:")) {
      std::string_view v = hline.substr(14);
      while (!v.empty() && (v.front() == ' ' || v.front() == '\t')) v.remove_prefix(1);
      while (!v.empty() && (v.back() == ' ' || v.back() == '\t')) v.remove_suffix(1);
      req.if_none_match = std::string(v);
    }
    if (eol == std::string_view::npos) break;
    hpos = eol + 2;
  }

  const std::size_t body_start = hdr_end + 4;
  if (body_start < raw.size()) {
    req.body = std::string(raw.substr(body_start));
  }
  return req;
}

std::optional<HttpReply> validate_loopback_security(const HttpRequest& req,
                                                    std::string_view bind_addr) {
  const bool loopback_bound =
      (bind_addr == "127.0.0.1" || bind_addr == "localhost" || bind_addr == "::1");
  if (loopback_bound && !is_loopback_host(req.host)) {
    return HttpReply::error(403, "forbidden Host header (loopback-only)");
  }
  if (!req.origin.empty() && !is_loopback_origin(req.origin)) {
    return HttpReply::error(403, "cross-origin request blocked");
  }
  if (req.method == "POST") {
    // Reject CORS-safelisted simple form/text content-types to prevent cross-origin CSRF.
    const bool simple_ct =
        req.content_type.rfind("text/plain", 0) == 0 ||
        req.content_type.rfind("application/x-www-form-urlencoded", 0) == 0 ||
        req.content_type.rfind("multipart/form-data", 0) == 0;
    if (simple_ct) {
      return HttpReply::error(403, "POST requires application/json Content-Type");
    }
    if (!req.origin.empty()) {
      const bool json_ct = req.content_type.rfind("application/json", 0) == 0;
      if (!json_ct && req.client_header.empty()) {
        return HttpReply::error(403, "browser POST requires application/json or X-QuickTrade-Client");
      }
    }
  }
  return std::nullopt;
}

std::string serialize_http_reply(const HttpReply& reply) {
  std::string out;
  out.reserve(reply.body.size() + 300);
  out += "HTTP/1.1 ";
  out += std::to_string(reply.status);
  out += ' ';
  out += status_phrase(reply.status);
  if (reply.status != 304 && reply.status != 204) {
    out += "\r\nContent-Type: ";
    out += reply.content_type;
    out += "\r\nContent-Length: ";
    out += std::to_string(reply.body.size());
  }
  if (!reply.etag.empty()) {
    out += "\r\nETag: ";
    out += reply.etag;
  }
  out += "\r\nCache-Control: no-store";
  out += "\r\nX-Content-Type-Options: nosniff";
  out += "\r\nConnection: close\r\n\r\n";
  if (reply.status != 304 && reply.status != 204) {
    out += reply.body;
  }
  return out;
}

std::optional<HttpReply> serve_static_asset(const std::filesystem::path& web_root,
                                            std::string_view req_path) {
  if (web_root.empty()) return std::nullopt;

  // Reject control characters, NUL bytes, backslashes, drive prefixes, and encoded traversal.
  for (char c : req_path) {
    const unsigned char uc = static_cast<unsigned char>(c);
    if (uc < 0x20 || uc == 0x7f || c == '\\' || c == ':') {
      return HttpReply::error(403, "forbidden asset path");
    }
  }
  if (req_path.empty() || req_path.front() != '/' ||
      req_path.find("..") != std::string_view::npos ||
      contains_ci(req_path, "%2e") || contains_ci(req_path, "%2f") ||
      contains_ci(req_path, "%5c") || contains_ci(req_path, "%00")) {
    return HttpReply::error(403, "forbidden asset path");
  }

  std::string_view rel_sv = (req_path == "/") ? std::string_view("index.html") : req_path.substr(1);
  if (rel_sv.empty() || rel_sv.back() == '/') {
    return HttpReply::error(403, "forbidden asset path");
  }

  std::filesystem::path rel_path;
  std::size_t pos = 0;
  while (pos < rel_sv.size()) {
    const std::size_t slash = rel_sv.find('/', pos);
    const std::string_view seg =
        (slash == std::string_view::npos) ? rel_sv.substr(pos) : rel_sv.substr(pos, slash - pos);
    if (seg.empty() || seg == "." || seg == "..") {
      return HttpReply::error(403, "forbidden asset path");
    }
    rel_path /= std::string(seg);
    if (slash == std::string_view::npos) break;
    pos = slash + 1;
  }

  const auto mime = mime_type_for_extension(rel_path.extension().string());
  if (!mime.has_value()) {
    return HttpReply::error(403, "disallowed static asset type");
  }

  std::error_code ec;
  const auto root_canon = std::filesystem::weakly_canonical(web_root, ec);
  if (ec || !std::filesystem::is_directory(root_canon, ec)) {
    return std::nullopt;
  }

  const auto raw_target = root_canon / rel_path;
  if (std::filesystem::is_symlink(raw_target, ec) && !ec) {
    return HttpReply::error(403, "symlink assets forbidden");
  }

  const auto candidate = std::filesystem::weakly_canonical(raw_target, ec);
  if (ec) {
    return HttpReply::error(403, "invalid asset path");
  }

  // Strictly enforce containment inside root_canon (also blocks parent directory symlink escapes).
  auto root_it = root_canon.begin();
  auto cand_it = candidate.begin();
  for (; root_it != root_canon.end(); ++root_it, ++cand_it) {
    if (cand_it == candidate.end() || *cand_it != *root_it) {
      return HttpReply::error(403, "path traversal blocked");
    }
  }
  if (cand_it == candidate.end()) {
    return HttpReply::error(403, "directory listing forbidden");
  }

  // Re-validate extension AFTER canonicalization so symlinks cannot change target type.
  const auto canon_mime = mime_type_for_extension(candidate.extension().string());
  if (!canon_mime.has_value()) {
    return HttpReply::error(403, "disallowed static asset type");
  }

  if (!std::filesystem::exists(candidate, ec) || ec) {
    return std::nullopt;
  }
  if (!std::filesystem::is_regular_file(candidate, ec) || ec) {
    return HttpReply::error(403, "asset is not a regular file");
  }

  const auto sz = std::filesystem::file_size(candidate, ec);
  if (ec || sz > kMaxStaticAssetBytes) {
    return HttpReply::error(413, "asset exceeds size limit");
  }

  std::ifstream in(candidate, std::ios::binary);
  if (!in.is_open()) {
    return std::nullopt;
  }
  std::string body(static_cast<std::size_t>(sz), '\0');
  if (sz > 0 && !in.read(body.data(), static_cast<std::streamsize>(sz))) {
    return HttpReply::error(500, "failed to read static asset");
  }
  return HttpReply::asset(200, *canon_mime, std::move(body));
}

LocalHttpServer::LocalHttpServer(std::string bind_addr, std::uint16_t port, Handler handler)
    : bind_addr_(std::move(bind_addr)), requested_port_(port), handler_(std::move(handler)) {
  ensure_sockets_init();
}

LocalHttpServer::~LocalHttpServer() { stop(); }

bool LocalHttpServer::start() {
  if (running_.load(std::memory_order_acquire)) return true;

  NativeSocket s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (s == kInvalidSock) return false;

  int one = 1;
  setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof(one));

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(requested_port_);
  if (inet_pton(AF_INET, bind_addr_.c_str(), &addr.sin_addr) != 1) {
    close_sock(s);
    return false;
  }

  if (::bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || ::listen(s, 32) != 0) {
    close_sock(s);
    return false;
  }

  sockaddr_in actual{};
  socklen_t alen = sizeof(actual);
  if (getsockname(s, reinterpret_cast<sockaddr*>(&actual), &alen) == 0) {
    bound_port_.store(ntohs(actual.sin_port), std::memory_order_release);
  } else {
    bound_port_.store(requested_port_, std::memory_order_release);
  }

  listen_fd_ = static_cast<std::intptr_t>(s);
  stop_.store(false, std::memory_order_release);
  running_.store(true, std::memory_order_release);
  constexpr std::size_t kWorkerCount = 8;
  workers_.reserve(kWorkerCount);
  for (std::size_t i = 0; i < kWorkerCount; ++i) {
    workers_.emplace_back([this] { worker_loop_(); });
  }
  accept_thread_ = std::thread([this] { serve_loop_(); });
  return true;
}

void LocalHttpServer::stop() {
  {
    std::lock_guard<std::mutex> lk(queue_mu_);
    stop_.store(true, std::memory_order_release);
  }
  if (accept_thread_.joinable()) {
    accept_thread_.join();
  }
  {
    std::lock_guard<std::mutex> lk(queue_mu_);
    stop_.store(true, std::memory_order_release);
  }
  queue_cv_.notify_all();
  for (auto& w : workers_) {
    if (w.joinable()) w.join();
  }
  workers_.clear();
  {
    std::lock_guard<std::mutex> lk(queue_mu_);
    while (!conn_queue_.empty()) {
      close_sock(static_cast<NativeSocket>(conn_queue_.front()));
      conn_queue_.pop_front();
    }
  }
  if (listen_fd_ != -1) {
    close_sock(static_cast<NativeSocket>(listen_fd_));
    listen_fd_ = -1;
  }
  running_.store(false, std::memory_order_release);
}

void LocalHttpServer::serve_loop_() {
  const auto lfd = static_cast<NativeSocket>(listen_fd_);
  constexpr std::size_t kMaxPendingConns = 64;
  while (!stop_.load(std::memory_order_acquire)) {
    if (!wait_readable(lfd, 50)) continue;
    sockaddr_in peer{};
    socklen_t plen = sizeof(peer);
    NativeSocket cfd = ::accept(lfd, reinterpret_cast<sockaddr*>(&peer), &plen);
    if (cfd == kInvalidSock) continue;
    {
      std::lock_guard<std::mutex> lk(queue_mu_);
      if (conn_queue_.size() >= kMaxPendingConns) {
        close_sock(cfd);
        continue;
      }
      conn_queue_.push_back(static_cast<std::intptr_t>(cfd));
    }
    queue_cv_.notify_one();
  }
}

void LocalHttpServer::worker_loop_() {
  while (true) {
    std::intptr_t fd = -1;
    {
      std::unique_lock<std::mutex> lk(queue_mu_);
      queue_cv_.wait(lk, [this] {
        return stop_.load(std::memory_order_acquire) || !conn_queue_.empty();
      });
      if (stop_.load(std::memory_order_acquire)) break;
      if (conn_queue_.empty()) continue;
      fd = conn_queue_.front();
      conn_queue_.pop_front();
    }
    handle_client_(fd);
  }
}

void LocalHttpServer::handle_client_(std::intptr_t client_fd) {
  const auto cfd = static_cast<NativeSocket>(client_fd);
  int one = 1;
  setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof(one));

  std::string raw;
  raw.reserve(2048);
  char buf[4096];
  std::size_t hdr_end = std::string::npos;
  std::size_t expected_total = 0;
  bool payload_too_large = false;
  bool bad_content_length = false;
  bool read_timed_out = false;

  const auto read_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
  while (!stop_.load(std::memory_order_acquire)) {
    if (std::chrono::steady_clock::now() >= read_deadline) {
      read_timed_out = true;
      break;
    }
    if (!wait_readable(cfd, 100)) {
      continue;
    }
    const int n = static_cast<int>(::recv(cfd, buf, sizeof(buf), 0));
    if (n <= 0) break;
    if (raw.size() + static_cast<std::size_t>(n) > kMaxRequestBytes) {
      payload_too_large = true;
      break;
    }
    raw.append(buf, static_cast<std::size_t>(n));
    if (hdr_end == std::string::npos) {
      hdr_end = raw.find("\r\n\r\n");
      if (hdr_end != std::string::npos) {
        bool overflow = false;
        const auto cl = extract_content_length(std::string_view(raw.data(), hdr_end), overflow);
        if (!cl.has_value()) {
          bad_content_length = true;
          break;
        }
        if (overflow || *cl > kMaxRequestBytes || hdr_end + 4 + *cl > kMaxRequestBytes) {
          payload_too_large = true;
          break;
        }
        expected_total = hdr_end + 4 + *cl;
      }
    }
    if (hdr_end != std::string::npos && raw.size() >= expected_total) break;
  }

  HttpReply reply;
  if (payload_too_large) {
    reply = HttpReply::error(413, "request payload exceeds 256 KiB limit");
  } else if (bad_content_length) {
    reply = HttpReply::error(400, "invalid Content-Length header");
  } else if (read_timed_out) {
    reply = HttpReply::error(408, "request read timeout");
  } else if (stop_.load(std::memory_order_acquire)) {
    reply = HttpReply::error(503, "server shutting down");
  } else if (hdr_end == std::string::npos || raw.size() < expected_total) {
    reply = HttpReply::error(400, "incomplete HTTP request");
  } else if (auto req = parse_http_request(std::string_view(raw.data(), expected_total))) {
    if (auto sec_err = validate_loopback_security(*req, bind_addr_)) {
      reply = std::move(*sec_err);
    } else if (req->method == "OPTIONS") {
      reply = {204, "text/plain", ""};
    } else if (handler_) {
      try {
        reply = handler_(*req);
      } catch (const std::exception& e) {
        reply = HttpReply::error(500, e.what());
      }
    } else {
      reply = HttpReply::error(404, "no handler");
    }
  } else {
    reply = HttpReply::error(400, "malformed HTTP request");
  }

  const std::string wire = serialize_http_reply(reply);
  std::size_t sent = 0;
  const auto send_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (sent < wire.size() && !stop_.load(std::memory_order_acquire)) {
    if (std::chrono::steady_clock::now() >= send_deadline) break;
    if (!wait_writable(cfd, 100)) continue;
#ifdef MSG_NOSIGNAL
    constexpr int kFlags = MSG_NOSIGNAL;
#else
    constexpr int kFlags = 0;
#endif
    const int n = static_cast<int>(::send(cfd, wire.data() + sent,
                                          static_cast<int>(wire.size() - sent), kFlags));
    if (n <= 0) break;
    sent += static_cast<std::size_t>(n);
  }
  close_sock(cfd);
}

}  // namespace quicktrade::control
