#include <doctest.h>

#include <regex>
#include <set>
#include <string>

#include "api/Server.h"
#include "core/Files.h"
#include "support/LiveServer.h"
#include "support/TestEnv.h"

using namespace mira;

namespace {

// "GET /v1/games/([^/]+)/log" and "GET /v1/games/{id}/log" both become "GET /v1/games/{}/log".
std::string Normalized(std::string route) {
  route = route.substr(0, route.find('?'));
  const std::regex group(R"(\([^()]*\))");
  for (std::string before; before != route;) {
    before = route;
    route = std::regex_replace(route, group, "{}");
  }
  route = std::regex_replace(route, std::regex(R"(\{[^}]*\})"), "{}");
  route = std::regex_replace(route, std::regex(R"(\{\}:\{\})"), "{}");
  while (route.size() > 1 && (route.back() == '/' || route.back() == ' ')) route.pop_back();
  return route;
}

}  // namespace

TEST_CASE("Every route mirad serves is in docs/api.md") {
  test::LiveServer server(test::TempDir("api-docs"));
  const auto doc = files::ReadFile(std::string(MIRA_SOURCE_DIR) + "/docs/api.md");
  REQUIRE(doc);
  const std::string& text = *doc;

  std::set<std::string> documented;
  const std::regex named("`((GET|POST|PATCH|PUT|DELETE) /v1[^`]*)`");
  for (auto it = std::sregex_iterator(text.begin(), text.end(), named);
       it != std::sregex_iterator(); ++it)
    documented.insert(Normalized((*it)[1].str().substr(0, (*it)[1].str().find('['))));  // `[?q]`

  const auto& routes = server.server().Routes();
  REQUIRE(routes.size() > 50);
  for (const std::string& route : routes) {
    if (route.find(" /v1") == std::string::npos) continue;
    CHECK_MESSAGE(documented.contains(Normalized(route)),
                  route << " is served but docs/api.md doesn't name it as `METHOD /v1/...`");
  }
}
