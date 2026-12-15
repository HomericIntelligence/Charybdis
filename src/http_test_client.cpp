#include "charybdis/http_test_client.hpp"

#include "charybdis/subject_filter.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <httplib.h>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <random>
#include <regex>
#include <stdexcept>
#include <string>
#include <thread>

namespace charybdis {

namespace {

/// Outcome of one wire attempt. `transient == true` means no usable reply
/// (connection-level failure) — the retry envelope may try again. A size
/// abort is a concrete server reply and is never transient.
struct WireResult {
  bool transient{false};
  bool too_large{false};
  int status{0};
  std::string body;
};

nlohmann::json parse_body(const WireResult& wire) {
  if (wire.too_large) {
    return {{"error", "response_too_large"}};
  }
  try {
    return nlohmann::json::parse(wire.body);
  } catch (...) {
    return {{"raw", wire.body}};
  }
}

/// Perform `method path` with a streaming body cap. The content receiver
/// aborts the download once the cumulative byte count would exceed
/// `HttpTestClient::kMaxBodyBytes`, so at most the cap plus one receive
/// chunk is ever buffered (issue #140). A declared `Content-Length` above
/// the cap aborts before the body is read at all.
WireResult stream_request(httplib::Client& client, const std::string& method,
                          const std::string& path, const std::string& body,
                          const std::string& content_type) {
  httplib::Request req;
  req.method = method;
  req.path = path;
  if (!body.empty()) {
    req.body = body;
    req.set_header("Content-Type", content_type);
  }

  WireResult out;
  req.response_handler = [&out](const httplib::Response& res) {
    if (res.has_header("Content-Length") &&
        res.get_header_value_u64("Content-Length") > HttpTestClient::kMaxBodyBytes) {
      out.too_large = true;
      return false;  // abort before reading any body bytes
    }
    return true;
  };
  req.content_receiver = [&out](const char* data, size_t len, uint64_t /*offset*/,
                                uint64_t /*total*/) {
    if (out.body.size() + len > HttpTestClient::kMaxBodyBytes) {
      out.too_large = true;
      return false;  // httplib reports Error::Canceled and tears down the transfer
    }
    out.body.append(data, len);
    return true;
  };

  httplib::Response res;
  auto err = httplib::Error::Success;
  const bool ok = client.send(req, res, err);
  out.status = res.status > 0 ? res.status : 0;
  // A size abort surfaces as !ok / Error::Canceled but the status line was
  // already parsed — it is a definitive reply, not a transient failure.
  out.transient = !ok && !out.too_large;
  if (out.too_large) {
    out.body.clear();  // release whatever was buffered before the abort
  }
  (void)err;
  return out;
}

/// Extracts the optional string `subject` field from a queue-starve body.
/// Returns the empty string when the field is absent or not a string.
std::string queue_starve_subject(const nlohmann::json& body) {
  if (body.is_object()) {
    const auto subject_it = body.find("subject");
    if (subject_it != body.end() && subject_it->is_string()) {
      return subject_it->get<std::string>();
    }
  }
  return {};
}

/// Choke-point guard for queue-starve injection (issue #179): every
/// queue-starve POST through this client must carry an explicit
/// test-namespaced subject. A body-less request stalls ALL pull consumers —
/// precisely the production-leak risk the filter exists to prevent — so an
/// absent or empty subject is refused outright.
void enforce_queue_starve_subject(const std::string& subject) {
  if (subject.empty()) {
    throw SubjectFilterViolation(
        "Charybdis subject filter: queue-starve POST requires an explicit "
        "'subject' field; a body-less request stalls ALL pull consumers");
  }
  require_subject_allowed("queue-starve", subject);
}

/// Thread-local jitter source. Avoids per-call construction of a Mersenne
/// twister and avoids a global mutex on the RNG.
double jitter_factor() {
  static thread_local std::mt19937 rng{std::random_device{}()};
  std::uniform_real_distribution<double> dist(0.5, 1.5);
  return dist(rng);
}

}  // namespace

// ── CircuitBreaker (private, header-free) ────────────────────────────────────
//
// Three-state breaker: CLOSED → OPEN (after `failure_threshold` consecutive
// failures) → HALF_OPEN (after `open_duration_ms` has elapsed since opening).
// In HALF_OPEN a single probe is permitted; on success we count it and close
// after `success_threshold` consecutive HALF_OPEN successes, on failure we
// re-open. With `failure_threshold == 0` the breaker is disabled and every
// call is allowed (matching pre-#39 behaviour).
struct HttpTestClient::CircuitBreaker {
  explicit CircuitBreaker(CircuitBreakerConfig cfg) : cfg_(cfg) {}

  bool allow_call() {
    if (cfg_.failure_threshold <= 0) {
      return true;  // disabled
    }
    const std::lock_guard<std::mutex> lock(mu_);
    if (state_ == BreakerState::kOpen) {
      const auto now = std::chrono::steady_clock::now();
      const auto elapsed =
          std::chrono::duration_cast<std::chrono::milliseconds>(now - opened_at_).count();
      if (elapsed >= cfg_.open_duration_ms) {
        state_ = BreakerState::kHalfOpen;
        half_open_successes_ = 0;
        return true;  // single probe
      }
      return false;
    }
    return true;
  }

  void record_success() {
    if (cfg_.failure_threshold <= 0) {
      return;
    }
    const std::lock_guard<std::mutex> lock(mu_);
    if (state_ == BreakerState::kHalfOpen) {
      ++half_open_successes_;
      if (half_open_successes_ >= cfg_.success_threshold) {
        state_ = BreakerState::kClosed;
        consecutive_failures_ = 0;
        half_open_successes_ = 0;
      }
    } else {
      consecutive_failures_ = 0;
    }
  }

  void record_failure() {
    if (cfg_.failure_threshold <= 0) {
      return;
    }
    const std::lock_guard<std::mutex> lock(mu_);
    if (state_ == BreakerState::kHalfOpen) {
      // Probe failed — re-open with a fresh timer.
      state_ = BreakerState::kOpen;
      opened_at_ = std::chrono::steady_clock::now();
      half_open_successes_ = 0;
      return;
    }
    ++consecutive_failures_;
    if (consecutive_failures_ >= cfg_.failure_threshold) {
      state_ = BreakerState::kOpen;
      opened_at_ = std::chrono::steady_clock::now();
    }
  }

  [[nodiscard]] BreakerState state() const {
    const std::lock_guard<std::mutex> lock(mu_);
    return state_;
  }

 private:
  CircuitBreakerConfig cfg_;
  mutable std::mutex mu_;
  BreakerState state_{BreakerState::kClosed};
  int consecutive_failures_{0};
  int half_open_successes_{0};
  std::chrono::steady_clock::time_point opened_at_;
};

// ── Port parsing (exposed in namespace detail for unit tests, #138) ─────────

namespace detail {

int parse_port(const std::string& port_str) {
  try {
    return std::stoi(port_str);
    // NOLINTNEXTLINE(bugprone-empty-catch) — catch rethrows, not empty
  } catch (const std::invalid_argument& e) {
    // Unreachable from the constructor's (\d+) capture — see header invariant (#138).
    throw std::runtime_error("HttpTestClient: invalid port '" + port_str + "': " + e.what());
    // NOLINTNEXTLINE(bugprone-empty-catch) — catch rethrows, not empty
  } catch (const std::out_of_range& e) {
    throw std::runtime_error("HttpTestClient: port out of range '" + port_str + "': " + e.what());
  }
}

}  // namespace detail

// NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init,hicpp-member-init)
HttpTestClient::HttpTestClient(const std::string& base_url, RetryPolicy retry,
                               CircuitBreakerConfig breaker_cfg, TimeoutConfig timeouts)
    : retry_(retry), timeouts_(timeouts), cb_(std::make_unique<CircuitBreaker>(breaker_cfg)) {
  if (timeouts_.connection_timeout_sec < 0) {
    throw std::runtime_error("HttpTestClient: connection_timeout_sec must be >= 0, got " +
                             std::to_string(timeouts_.connection_timeout_sec));
  }
  if (timeouts_.read_timeout_sec < 0) {
    throw std::runtime_error("HttpTestClient: read_timeout_sec must be >= 0, got " +
                             std::to_string(timeouts_.read_timeout_sec));
  }
  // Parse "http://host:port" into host and port
  const std::regex url_re(R"(https?://([^:]+):(\d+))");
  // NOLINTNEXTLINE(misc-const-correctness) — mutated as regex_match output parameter
  std::smatch match = {};
  if (std::regex_match(base_url, match, url_re)) {
    host_ = match[1].str();
    port_ = detail::parse_port(match[2].str());
    if (port_ < 1 || port_ > 65535) {
      throw std::runtime_error("HttpTestClient: port out of valid range [1,65535]: " +
                               match[2].str());
    }
  } else {
    host_ = "localhost";
    port_ = 8080;
  }
  client_ = std::make_unique<httplib::Client>(host_, port_);
  client_->set_connection_timeout(timeouts_.connection_timeout_sec);
  client_->set_read_timeout(timeouts_.read_timeout_sec);
}

HttpTestClient::~HttpTestClient() = default;

/// Apply the retry-with-backoff envelope around an httplib call.
/// `func` must be invocable and return a `WireResult`. A `transient` result
/// (connection-level failure) is the signal that triggers retry. Any
/// concrete response — including 4xx/5xx and size aborts — is returned to
/// the caller unchanged. Defined as a private static member so it can refer
/// to the private `CircuitBreaker` type.
template <typename Fn>
HttpTestClient::Response HttpTestClient::run_with_retry(const RetryPolicy& policy,
                                                        CircuitBreaker& breaker, Fn func) {
  const int total = std::max(1, policy.max_retries + 1);
  for (int attempt = 0; attempt < total; ++attempt) {
    if (!breaker.allow_call()) {
      // Circuit is OPEN — short-circuit without touching the wire.
      return {0, {}};
    }

    auto wire = func();
    if (!wire.transient) {
      breaker.record_success();
      return {wire.status, parse_body(wire)};
    }

    breaker.record_failure();

    if (attempt == total - 1) {
      break;  // no sleep after the final attempt
    }
    // Exponential backoff with jitter: min(base * mult^attempt, cap) * U(0.5, 1.5).
    auto delay = static_cast<double>(policy.base_delay_ms);
    for (int i = 0; i < attempt; ++i) {
      delay *= policy.backoff_mult;
    }
    delay = std::min(delay, static_cast<double>(policy.max_delay_ms));
    delay *= jitter_factor();
    std::this_thread::sleep_for(std::chrono::milliseconds{static_cast<int>(delay)});
  }
  return {0, {}};
}

// NOLINTNEXTLINE(readability-convert-member-functions-to-static)
HttpTestClient::Response HttpTestClient::get(const std::string& path) {
  return run_with_retry(retry_, *cb_,
                        [&] { return stream_request(*client_, "GET", path, {}, {}); });
}

HttpTestClient::Response HttpTestClient::post(const std::string& path, const nlohmann::json& body) {
  // Machine-enforced subject filter (issue #179): the queue-starve gate runs
  // before any retry/breaker/network logic, so no caller of this client can
  // bypass it — enforcement is not merely caller-opt-in.
  if (path == "/v1/chaos/queue-starve") {
    enforce_queue_starve_subject(queue_starve_subject(body));
  }
  return post_raw(path, body.dump(), "application/json");
}

// NOLINTNEXTLINE(readability-convert-member-functions-to-static)
HttpTestClient::Response HttpTestClient::del(const std::string& path) {
  return run_with_retry(retry_, *cb_,
                        [&] { return stream_request(*client_, "DELETE", path, {}, {}); });
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters,readability-convert-member-functions-to-static)
HttpTestClient::Response HttpTestClient::post_raw(const std::string& path, const std::string& body,
                                                  const std::string& content_type) {
  // Same gate as `post` (issue #179): `post_raw` must not be a bypass. A raw
  // body that does not parse as a JSON object with a non-empty subject is
  // refused — malformed payloads carry no explicit subject to validate.
  if (path == "/v1/chaos/queue-starve") {
    try {
      enforce_queue_starve_subject(queue_starve_subject(nlohmann::json::parse(body)));
    } catch (const nlohmann::json::parse_error&) {
      // Convert, not swallow: a malformed body carries no explicit subject.
      throw SubjectFilterViolation(
          "Charybdis subject filter: queue-starve raw POST body is not valid "
          "JSON; an explicit 'subject' field is required");
    }
  }
  return run_with_retry(retry_, *cb_,
                        [&] { return stream_request(*client_, "POST", path, body, content_type); });
}

bool HttpTestClient::is_healthy() {
  auto [status, body] = get("/v1/health");
  return status == 200 && body.value("status", "") == "ok";
}

HttpTestClient::BreakerState HttpTestClient::test_breaker_state() const { return cb_->state(); }

}  // namespace charybdis
