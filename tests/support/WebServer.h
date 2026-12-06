#pragma once

#include <httplib.h>

#include <format>
#include <string>
#include <thread>

namespace mira::test {

// A web server on 127.0.0.1 standing in for a site: add routes to `routes`, then Start(). It stops
// when it goes out of scope, so a failed REQUIRE ends the test instead of aborting the run.
class WebServer {
 public:
  httplib::Server routes;

  // Serves the routes; returns the address, "http://127.0.0.1:<port>".
  std::string Start() {
    const int port = routes.bind_to_any_port("127.0.0.1");
    serving_ = std::jthread([this] { routes.listen_after_bind(); });
    return std::format("http://127.0.0.1:{}", port);
  }

  ~WebServer() { routes.stop(); }

 private:
  std::jthread serving_;
};

}  // namespace mira::test
