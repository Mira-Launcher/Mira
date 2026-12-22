// Mira's code rules that the compiler and clang-format don't check. A line that must break one
// carries `NOLINT(mira-<rule>): <reason>`, on it or in a comment on the line above.
#include <doctest.h>

#include <algorithm>
#include <filesystem>
#include <functional>
#include <regex>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "core/Files.h"

namespace fs = std::filesystem;

namespace {

struct Rule {
  std::string name;
  std::vector<std::string_view>
      needles;  // a line with none of these isn't matched: regexes are slow
  std::function<bool(const std::string& path)> applies;
  std::regex pattern;
  std::string message;
};

bool InTests(const std::string& p) {
  return (p.starts_with("tests/") || p.starts_with("frontend/tests/")) &&
         !p.starts_with("tests/support/");
}

const std::vector<Rule>& Rules() {
  static const std::vector<Rule> rules = {
      // gcc 13 and 14 (the release's and CI's) end the temporary before the loop runs; newer
      // compilers keep it alive. `*f()` counts whatever f returns: a shared_ptr looks like a
      // pointer.
      {"range-for-temporary",
       {"for ("},
       [](const std::string&) { return true; },
       std::regex(
           R"(\bfor\s*\([^;]*?[^:]:\s*(\*\s*[\w:.>-]+\(|[\w:.>-]+\((?:[^()]|\([^()]*\))*\)\s*(\[|\.(at|items|front|back|get)\b|\.value\(\))))"),
       "a range-for over part of a temporary dangles under gcc 14: keep it in a local first"},
      {"test-sleep",
       {"leep"},
       InTests,
       std::regex(R"(\b(sleep_for|sleep_until|usleep|QThread::m?sleep|QTest::qSleep)\s*\()"),
       "no fixed sleeps in tests: poll with a deadline (WaitUntil, WaitForEvent, AwaitJob)"},
      {"config-reset",
       {"config/reset"},
       [](const std::string& p) { return p.starts_with("tests/"); },
       std::regex(R"(/v1/config/reset(?!\?key=)["?])"),
       "a full config reset undoes test::Isolate: reset one key with ?key="},
      {"absence-by-timeout",
       {"WaitForEvent"},
       [](const std::string& p) { return p.starts_with("tests/"); },
       std::regex(
           R"((CHECK_FALSE|REQUIRE_FALSE)\s*\(\s*(test::)?WaitForEvent|!\s*(test::)?WaitForEvent\s*\()"),
       "check an event's absence in events().Since(0) once its either/or partner arrived"},
      {"own-temp-dir",
       {"temp_directory_path", "mkdtemp", "mkstemp"},
       InTests,
       std::regex(R"(\b(temp_directory_path|mkdtemp|mkstemp)\s*\()"),
       "use test::TempDir, which keeps socket paths short"},
      {"gui-test-isolation",
       {"#include"},
       [](const std::string& p) { return p.starts_with("frontend/tests/"); },
       std::regex(R"re(#include\s*[<"](.*LiveServer\.h|QLocalSocket|QProcess|httplib\.h))re"),
       "GUI tests stay pure UI logic: no socket, mirad or subprocess"},
  };
  return rules;
}

// "path:line: [rule] message" for each line of `text` that breaks a rule.
std::vector<std::string> Check(const std::string& path, const std::string& text) {
  std::vector<std::string> found;
  std::istringstream in(text);
  std::string line, previous;
  for (int number = 1; std::getline(in, line); ++number, previous = line) {
    for (const Rule& rule : Rules()) {
      if (std::ranges::none_of(rule.needles,
                               [&](std::string_view needle) { return line.contains(needle); }) ||
          !rule.applies(path) || !std::regex_search(line, rule.pattern))
        continue;
      const std::string marker = "NOLINT(mira-" + rule.name + ")";
      const bool above = previous.find(marker) != std::string::npos &&
                         previous.find_first_not_of(" \t") == previous.find("//");
      // A sleep in a `while (...)` loop polls a flag the test sets.
      const bool polls = rule.name == "test-sleep" &&
                         (line.find("while (") != std::string::npos ||
                          (previous.find("while (") != std::string::npos &&
                           previous.find_first_not_of(" \t") == previous.find("while (")));
      if (line.find(marker) == std::string::npos && !above && !polls)
        found.push_back(path + ":" + std::to_string(number) + ": [" + rule.name + "] " +
                        rule.message);
    }
  }
  return found;
}

std::string Read(const fs::path& path) {
  return mira::files::ReadFile(path).value_or("");
}

std::string Version(const std::string& text, const std::regex& pattern) {
  std::smatch match;
  return std::regex_search(text, match, pattern) ? match[1].str() : "";
}

}  // namespace

TEST_CASE("The source tree keeps Mira's code rules") {
  const fs::path root = MIRA_SOURCE_DIR;
  std::vector<std::string> found;
  for (const char* top : {"src", "frontend", "tests"}) {
    for (const auto& entry : fs::recursive_directory_iterator(root / top)) {
      const std::string ext = entry.path().extension().string();
      if (!entry.is_regular_file() || (ext != ".cpp" && ext != ".h")) continue;
      const std::string path = fs::relative(entry.path(), root).string();
      if (path == "tests/house_rules_test.cpp") continue;  // its samples break every rule
      std::ranges::move(Check(path, Read(entry.path())), std::back_inserter(found));
    }
  }
  std::string report;
  for (const std::string& f : found) report += f + "\n";
  CHECK_MESSAGE(found.empty(), report);

  // A lane whose tasks outlive Services' `jobs` ends them on freed memory.
  const std::string services = Read(root / "src/api/Services.cpp");
  const std::size_t body = services.find("Services::~Services() {");
  REQUIRE(body != std::string::npos);
  const std::string destructor = services.substr(body, services.find("\n}", body) - body);
  const std::string header = Read(root / "src/api/Services.h");
  const std::regex lane(R"(\n  Lane (\w+)\{)");
  std::sregex_iterator at(header.begin(), header.end(), lane);
  CHECK(at != std::sregex_iterator());
  for (; at != std::sregex_iterator(); ++at)
    CHECK_MESSAGE(destructor.contains("&" + (*at)[1].str()),
                  "~Services doesn't stop the lane " << (*at)[1].str());

  // The version moves in all three places together.
  const std::string cmake =
      Version(Read(root / "CMakeLists.txt"), std::regex(R"(project\(mira\b[^)]*VERSION ([\d.]+))"));
  CHECK(!cmake.empty());
  CHECK(Version(Read(root / "packaging/PKGBUILD"), std::regex(R"(\npkgver=([\d.]+))")) == cmake);
  CHECK(Version(Read(root / "packaging/.SRCINFO"), std::regex(R"(pkgver = ([\d.]+))")) == cmake);
}

TEST_CASE("Each code rule flags what it guards against and lets near misses through") {
  const auto rules = [](const std::string& path, const std::string& text) {
    std::vector<std::string> names;
    for (const std::string& f : Check(path, text))
      names.push_back(f.substr(f.find('[') + 1, f.find(']') - f.find('[') - 1));
    return names;
  };
  using V = std::vector<std::string>;
  const std::string sleep = "std::this_thread::sleep_for(std::chrono::milliseconds(300));";

  CHECK(rules("tests/a.cpp", R"(for (auto& g : json::parse(body)["games"]) {})") ==
        V{"range-for-temporary"});
  CHECK(rules("src/a.cpp", "for (auto& [k, v] : json::parse(s).items()) {}") ==
        V{"range-for-temporary"});
  CHECK(rules("src/a.cpp", "for (const Game& game : *games.Snapshot()) {") ==
        V{"range-for-temporary"});
  CHECK(rules("src/a.cpp", R"(for (const auto& [id, v] : *cache.Field("tags")) {)") ==
        V{"range-for-temporary"});
  CHECK(rules("src/a.cpp", "for (const auto& x : s.List().value()) {") == V{"range-for-temporary"});
  CHECK(rules("src/a.cpp", "for (const Game& game : *library) {").empty());
  CHECK(rules("tests/a.cpp", "for (const json& p : json::parse(res->body)) x(p);").empty());
  CHECK(rules("tests/a.cpp", R"(for (auto& g : parsed["games"]) {})").empty());

  CHECK(rules("tests/a_test.cpp", sleep) == V{"test-sleep"});
  CHECK(rules("frontend/tests/a_test.cpp", "QTest::qSleep(50);") == V{"test-sleep"});
  CHECK(rules("tests/support/TestEnv.cpp", sleep).empty());
  CHECK(rules("tests/a_test.cpp", "while (!release) " + sleep).empty());
  CHECK(rules("tests/a_test.cpp", "while (!started)\n  " + sleep).empty());
  CHECK(rules("tests/a_test.cpp", "// NOLINT(mira-test-sleep): timing\n" + sleep).empty());
  CHECK(rules("tests/a_test.cpp", "// NOLINT(mira-test-sleep): timing\nx();\n" + sleep) ==
        V{"test-sleep"});
  CHECK(rules("tests/a_test.cpp", R"(Touch(p, "#!/bin/sh\nsleep 3\n");)").empty());

  CHECK(rules("tests/a.cpp", R"(client.Post("/v1/config/reset");)") == V{"config-reset"});
  CHECK(rules("tests/a.cpp", R"(client.Post("/v1/config/reset?key=scan.delay_s");)").empty());

  CHECK(rules("tests/a.cpp", R"(CHECK_FALSE(test::WaitForEvent(srv, "x"));)") ==
        V{"absence-by-timeout"});
  CHECK(rules("tests/a.cpp", R"(REQUIRE(!WaitForEvent(srv, "x"));)") == V{"absence-by-timeout"});
  CHECK(rules("tests/a.cpp", R"(REQUIRE(test::WaitForEvent(srv, "x"));)").empty());

  CHECK(rules("tests/a.cpp", R"(auto d = fs::temp_directory_path() / "x";)") == V{"own-temp-dir"});
  CHECK(rules("tests/support/TestEnv.cpp", "fs::temp_directory_path()").empty());

  CHECK(rules("frontend/tests/a_test.cpp", R"(#include "support/LiveServer.h")") ==
        V{"gui-test-isolation"});
  CHECK(rules("frontend/tests/a_test.cpp", "#include <QProcess>") == V{"gui-test-isolation"});
  CHECK(rules("tests/a_test.cpp", R"(#include "support/LiveServer.h")").empty());
}
