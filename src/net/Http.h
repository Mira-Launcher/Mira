#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "core/Result.h"

// HTTP through libcurl in mirad's own process. Requests share one connection pool, so a burst
// to the same host reuses its connections (and HTTP/2 streams) instead of a TLS handshake each.
// The pool and its thread start with the first request and stop after a minute with none.
namespace mira::net {

struct FormField {
  std::string name{};
  std::string value{};
  std::string filename{};  // sent as a file when set
};

struct Request {
  std::string url{};
  std::string method = "GET";          // GET, HEAD, POST, PUT, DELETE
  std::vector<std::string> headers{};  // "Name: value"
  std::string body{};                  // POST/PUT
  std::vector<FormField> form{};       // multipart, sent as is
  std::chrono::seconds timeout{30};    // whole transfer; 0 = no limit
  std::chrono::seconds connect_timeout{10};
  std::uintmax_t max_bytes = 0;  // 0 = no cap
  // An answer of 400 or above is an error, its body only in the message (curl -f).
  bool fail_on_error = false;
  bool follow = true;
  bool headers_only = false;  // stops once the answer's headers are in, whatever the method
  bool compressed = true;     // ask for gzip/brotli; off for files saved as they are
  // file:// URLs (an Endpoint override, Lutris's art); off for addresses a store handed out.
  bool allow_file = true;
  // Retried after a dropped connection, a timeout, 408, 429 or 5xx, until `retry_for` has passed.
  // A host that answered 429 isn't asked again before its Retry-After (else a minute) passes:
  // a request that can't wait that long fails without being sent.
  int retries = 0;
  std::chrono::seconds retry_for{30};
  // Aborts a transfer slower than 1 KB/s for this long; 0 = never.
  std::chrono::seconds stall_after{0};
  // Saved here instead of into Response::body; a retry continues from what's on disk.
  std::filesystem::path out{};
  std::filesystem::path cookie_jar{};  // read before and written after
  // Connects to this socket instead of the URL's host, which then only names the Host header.
  std::filesystem::path unix_socket{};
  // A GET kept on disk (see HttpCache.h): an answer this young is returned without asking, an
  // older one is revalidated, and when the request fails the stored one stands in. 0 = off.
  std::chrono::seconds cache_for{0};
  std::string user{};  // with `password`, HTTP's basic sign-in; none when both are empty
  std::string password{};
  std::filesystem::path ca_file{};  // trusted instead of the system's certificates
  // A connection holds every certificate it trusts, some 600 KB for the system's. `want_signer`
  // fills Response::signer and closes the connection with the answer; the next requests to the host
  // trust only that, as `trust`, and keep theirs in under 200 KB. Err certificate_untrusted when
  // the host has changed to another signer.
  bool want_signer = false;
  std::string trust{};
  // Called as the body starts to arrive (not an error's), on the transfer's thread.
  std::function<void()> on_start{};
};

struct Response {
  long status = 0;         // 0 for file://
  std::string body{};      // empty when saved to Request::out
  std::string url{};       // after redirects
  std::string redirect{};  // where a not-followed redirect points
  std::vector<std::pair<std::string, std::string>> headers{};  // last answer's, names lowercase

  std::string signer{};  // PEM, see Request::want_signer; empty when it can't be told

  std::string Header(std::string_view name) const;
};

// Err codes: "certificate_untrusted" (see Request::trust), "fetch_failed" (no answer, or a status
// Request::fail_on_error rejects), "too_large", "disk_full", "save_failed".
Result<Response> Fetch(const Request& request);

// All of them at once over the shared pool, answers in the same order.
std::vector<Result<Response>> FetchAll(const std::vector<Request>& requests);

using Params = std::vector<std::pair<std::string, std::string>>;

// "a=1&b=x%20y": names and values percent-encoded, for a query or a form body.
std::string Encode(const Params& params);

// `url` with `params` added as its query.
std::string WithQuery(const std::string& url, const Params& params);

// Tests: answers a request before it reaches the network; nullopt lets it through.
using Fake = std::function<std::optional<Result<Response>>(const Request&)>;
void SetFake(Fake fake);

}  // namespace mira::net
