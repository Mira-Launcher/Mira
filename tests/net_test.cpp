#include <doctest.h>

#include <atomic>
#include <filesystem>
#include <format>
#include <mutex>
#include <set>

#include "core/Files.h"
#include "net/Http.h"
#include "support/TestEnv.h"
#include "support/WebServer.h"

namespace fs = std::filesystem;
using namespace mira;

TEST_CASE("A burst of requests to one server shares its connections") {
  test::WebServer server;
  std::mutex mutex;
  std::set<int> connections;  // by the client's port
  server.routes.Get("/item/(\\d+)", [&](const httplib::Request& req, httplib::Response& res) {
    const std::lock_guard lock(mutex);
    connections.insert(req.remote_port);
    res.set_content(req.matches[1].str(), "text/plain");
  });
  const std::string base = server.Start();
  std::vector<net::Request> requests(30);
  for (size_t i = 0; i < requests.size(); ++i) requests[i].url = std::format("{}/item/{}", base, i);
  const auto answers = net::FetchAll(requests);
  for (size_t i = 0; i < answers.size(); ++i) {
    REQUIRE(answers[i].has_value());
    CHECK(answers[i]->body == std::to_string(i));
  }
  CHECK(connections.size() <= 6);
  // Later requests reuse them too.
  REQUIRE(net::Fetch({.url = base + "/item/99"}).has_value());
  CHECK(connections.size() <= 6);
}

TEST_CASE(
    "A download continues where a dropped connection left it, retries a server error, keeps "
    "error pages out of the file, and stops at its cap") {
  test::TestEnv env("net");
  test::WebServer server;
  std::atomic<int> asked = 0;
  server.routes.Get("/flaky", [&](const httplib::Request&, httplib::Response& res) {
    if (++asked == 1) {
      res.status = 503;
      res.set_content("busy", "text/plain");
      return;
    }
    res.set_content("payload", "application/octet-stream");
  });
  server.routes.Get("/missing", [](const httplib::Request&, httplib::Response& res) {
    res.status = 404;
    res.set_content("not here", "text/plain");
  });
  server.routes.Get("/big", [](const httplib::Request&, httplib::Response& res) {
    res.set_content(std::string(4096, 'x'), "application/octet-stream");
  });
  // Drops the connection halfway the first time; the retry asks for the rest.
  const std::string whole(100000, 'w');
  std::atomic<int> dropped = 0;
  std::string range;
  server.routes.Get("/drops", [&](const httplib::Request& req, httplib::Response& res) {
    if (dropped++ == 0) {
      res.set_content_provider(whole.size(), "application/octet-stream",
                               [&](size_t offset, size_t, httplib::DataSink& sink) {
                                 if (offset >= whole.size() / 2) return false;
                                 sink.write(whole.data(), whole.size() / 2);
                                 return true;
                               });
      return;
    }
    range = req.get_header_value("Range");
    res.set_content(whole, "application/octet-stream");
  });
  const std::string base = server.Start();
  const fs::path file = env.dir / "out";

  net::Request drops{.url = base + "/drops", .fail_on_error = true, .retries = 2, .out = file};
  REQUIRE(net::Fetch(drops).has_value());
  CHECK(range == "bytes=50000-");
  CHECK(files::ReadFile(file) == whole);

  net::Request flaky{.url = base + "/flaky", .fail_on_error = true, .retries = 2, .out = file};
  REQUIRE(net::Fetch(flaky).has_value());
  CHECK(asked == 2);
  CHECK(files::ReadFile(file) == "payload");

  const auto missing =
      net::Fetch({.url = base + "/missing", .fail_on_error = true, .out = env.dir / "missing"});
  REQUIRE_FALSE(missing.has_value());
  CHECK(missing.error().message.contains("404"));
  CHECK(files::ReadFile(env.dir / "missing").value_or("") == "");

  const auto big = net::Fetch({.url = base + "/big", .max_bytes = 1000});
  REQUIRE_FALSE(big.has_value());
  CHECK(big.error().code == "too_large");
}

TEST_CASE("A server that answered 429 isn't asked again until it said to") {
  test::TestEnv env("net-429");
  test::WebServer server;
  std::atomic<int> asked = 0;
  server.routes.Get("/busy", [&](const httplib::Request&, httplib::Response& res) {
    ++asked;
    res.status = 429;
    res.set_header("Retry-After", "2");
  });
  const std::string url = server.Start() + "/busy";

  net::Request quick{.url = url, .retries = 2, .retry_for = std::chrono::seconds(1)};
  const auto first = net::Fetch(quick);
  REQUIRE(first.has_value());
  CHECK(first->status == 429);
  CHECK_FALSE(net::Fetch(quick).has_value());
  CHECK(asked == 1);  // its retries couldn't wait that long, nor could the second request

  net::Request patient{.url = url, .retries = 1, .retry_for = std::chrono::seconds(3)};
  const auto waited = net::Fetch(patient);
  REQUIRE(waited.has_value());
  CHECK(waited->status == 429);
  CHECK(asked == 2);  // waited out the 2 s, then asked once more
}

TEST_CASE("A cached answer is reused, revalidated once old, and kept when the request fails") {
  test::TestEnv env("net-cache");
  const fs::path folder = fs::path(std::getenv("XDG_CACHE_HOME")) / "mira" / "http";
  const auto age = [&] {
    for (const auto& entry : fs::directory_iterator(folder))
      fs::last_write_time(entry.path(), fs::file_time_type::clock::now() - std::chrono::hours(1));
  };
  int asked = 0;
  std::string if_none_match;
  bool offline = false;
  net::SetFake([&](const net::Request& request) -> std::optional<Result<net::Response>> {
    ++asked;
    if (offline) return Err("fetch_failed", "offline");
    for (const std::string& header : request.headers) {
      if (header.starts_with("If-None-Match: ")) if_none_match = header.substr(15);
    }
    if (!if_none_match.empty()) return net::Response{.status = 304, .url = request.url};
    return net::Response{
        .status = 200, .body = "list", .url = request.url, .headers = {{"etag", "\"v1\""}}};
  });
  const net::Request request{.url = "https://example.test/list",
                             .cache_for = std::chrono::minutes(10)};
  CHECK(net::Fetch(request)->body == "list");
  CHECK(net::Fetch(request)->body == "list");
  CHECK(asked == 1);  // the second came from disk

  age();
  const auto revalidated = net::Fetch(request);
  REQUIRE(revalidated.has_value());
  CHECK(revalidated->body == "list");
  CHECK(if_none_match == "\"v1\"");
  CHECK(asked == 2);
  CHECK(net::Fetch(request)->body == "list");
  CHECK(asked == 2);  // the 304 made it current again

  age();
  offline = true;
  CHECK(net::Fetch(request)->body == "list");  // an old answer stands in for a failed request
  net::SetFake({});
}
