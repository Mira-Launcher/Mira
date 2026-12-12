#include "gog/Gog.h"

#include <doctest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>

#include "api/EventBus.h"
#include "config/Config.h"
#include "core/Paths.h"
#include "gog/GogImporter.h"
#include "gog/GogSource.h"
#include "store/GameStore.h"
#include "support/LiveServer.h"
#include "support/TestEnv.h"

using namespace mira;
namespace fs = std::filesystem;

namespace {

// A stand-in for the real `gogdl`, pointed at by gog.gogdl_bin --
// mirrors epic_test.cpp's WriteFakeLegendary (real executable, real
// fork/exec/pipe, not a mocked subprocess layer). Unlike Legendary, gogdl
// itself owns writing its --auth-config-path token file -- the fake here
// does the same, so gog::AccessToken's read-back path is exercised for
// real, not assumed.
void WriteFakeGogdl(const fs::path& path, const std::string& auth_success_body,
                    const std::string& import_body) {
  fs::create_directories(path.parent_path());
  std::ofstream out(path);
  out << "#!/bin/sh\n"
      // Global "--auth-config-path <path>" always comes first (RunGogdl's
      // own convention) -- except VersionOf's own "--version" probe,
      // which calls the binary directly with no wrapper args at all, so
      // this only shifts when that flag is actually present.
      << "if [ \"$1\" = \"--auth-config-path\" ]; then\n"
      << "  auth_path=\"$2\"\n"
      << "  shift 2\n"
      << "fi\n"
      << "case \"$1\" in\n"
      << "  auth)\n"
      << "    if [ \"$2\" = \"--code\" ]; then\n"
      << "      if [ \"$3\" = \"bad-code\" ]; then printf '{\"error\": true}\\n'; exit 0; fi\n"
      << "    fi\n"
      // Both a fresh `--code` login and a bare refresh call end up here --
      // real gogdl rewrites the token file (with a fresh loginTime) either
      // way, which is what makes AccessToken's refresh-by-invoking-auth
      // trick work.
      << "    printf '%s' '" << auth_success_body << "' > \"$auth_path\"\n"
      << "    cat \"$auth_path\"\n"
      << "    ;;\n"
      << "  import) printf '%s\\n' '" << import_body << "' ;;\n"
      << "  download) ;;\n"
      << "  --version) printf 'gogdl version 1.3.0\\n' ;;\n"
      << "esac\n"
      << "exit 0\n";
  out.close();
  fs::permissions(path, fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec);
}

// gogdl nests the fields one level down, keyed by client_id (see Gog.cpp's ReadAuthConfig).
constexpr const char* kFreshToken =
    R"({"46899977096215655": {"access_token": "tok", "refresh_token": "ref", )"
    R"("expires_in": 3600, "loginTime": 9999999999}})";

struct Fixture : test::TestEnv {
  explicit Fixture(const char* name) : TestEnv(name) {}

  void UseFakeGogdl(const std::string& auth_success_body = kFreshToken,
                    const std::string& import_body = R"({"title": "A GOG Game"})") {
    const fs::path bin = dir / "gogdl";
    WriteFakeGogdl(bin, auth_success_body, import_body);
    REQUIRE(config.Set("gog.gogdl_bin", bin.string()));
  }
};

}  // namespace

TEST_CASE(
    "gogdl sign-in is detected, rejects a bad code, takes a pasted URL and refreshes an expired "
    "token") {
  Fixture fixture("gog-sign-in");
  fixture.UseFakeGogdl();
  {  // DetectGog honours the gog.gogdl_bin override
    const runner::ToolStatus status = gog::DetectGog(fixture.config);
    CHECK(status.installed);
    CHECK(status.source == "override");
    CHECK(status.path == (fixture.dir / "gogdl").string());
  }
  {  // Login fails when gogdl reports {"error": true} despite exiting 0
    // `gogdl auth --code <bogus>` prints {"error": true} but
    // still exits 0 -- same exit-code lie Legendary has, and the same fix
    // (verify via a real status read-back, not the exit code).
    const Result<void> result = gog::Login(fixture.config, "bad-code");
    REQUIRE_FALSE(result);
    CHECK(result.error().code == "login_failed");
    CHECK_FALSE(gog::Status(fixture.config).authenticated);
  }
  {  // Login pulls the code out of a pasted redirect URL
    // The fake rejects exactly "bad-code", so a failure proves the bare code
    // (and not the whole URL) reached gogdl.
    const Result<void> result =
        gog::Login(fixture.config,
                   "  https://embed.gog.com/on_login_success?origin=client&code=bad-code&x=1\n");
    REQUIRE_FALSE(result);
    CHECK(result.error().code == "login_failed");
    CHECK(gog::Login(fixture.config,
                     "https://embed.gog.com/on_login_success?origin=client&code=good-code"));
  }
  {  // AccessToken refreshes an expired token by re-invoking gogdl auth
    // Write an already-expired token file directly, bypassing gogdl -- this
    // is the state Mira finds on a real second run after the token's
    // expires_in has elapsed.
    std::ofstream expired(gog::AuthConfigPath(fixture.config));
    expired << R"({"46899977096215655": {"access_token": "stale", "refresh_token": "ref", )"
               R"("expires_in": 60, "loginTime": 0}})";
    expired.close();

    const Result<std::string> token = gog::AccessToken(fixture.config);
    REQUIRE(token);
    CHECK(*token == "tok");  // the fake's refresh path writes this, not "stale"
  }
}

TEST_CASE(
    "GogImporter provisions a title, and scans install_root by folder name, id or the info file") {
  Fixture fixture("gog-import");
  // One line: the fake prints it as is.
  const std::string imported_body =
      R"({"title": "A GOG Game", "tasks": [{"category": "game", "type": "FileTask", )"
      R"("isPrimary": true, "path": "Game.exe"}]})";
  fixture.UseFakeGogdl(kFreshToken, imported_body);
  gog::GogImporter importer(fixture.config, fixture.games, fixture.events);
  {  // ImportPath tags and provisions a title
    const Result<model::Game> imported =
        importer.ImportPath("555", fixture.dir / "installed" / "555");
    REQUIRE(imported);
    CHECK(imported->name == "A GOG Game");
    CHECK(imported->source == "gog");
    CHECK(imported->source_ref == "555");
    CHECK(imported->data_dir == (fixture.dir / "prefixes" / "a-gog-game").string());

    const auto game = fixture.games.Find("gog-555");
    REQUIRE(game);
    CHECK(game->name == "A GOG Game");

    // Importing it again keeps a rename, a game set native and a program picked by hand.
    const fs::path dir = fixture.dir / "installed" / "555";
    fs::create_directories(dir);
    std::ofstream(dir / "Mine.exe") << "";
    REQUIRE(fixture.games.Update("gog-555", [](model::Game& g) {
      g.name = "Mine";
      g.platform = model::Platform::Native;
      g.exe_path = "Mine.exe";
    }));
    REQUIRE(importer.ImportPath("555", dir, /*refresh=*/true));  // as after an update
    CHECK(fixture.games.Find("gog-555")->name == "Mine");
    CHECK(fixture.games.Find("gog-555")->platform == model::Platform::Native);
    CHECK(fixture.games.Find("gog-555")->exe_path == "Mine.exe");
  }
  {  // Import scans install_root's subdirectories, and reads the id from goggame-<id>.info
    const fs::path root = fixture.dir / "install_root";
    fs::create_directories(root / "Alpha");
    std::ofstream(root / "Alpha" / "goggame-123.info") << "{}";
    fs::create_directories(root / "Beta");
    std::ofstream(root / "Beta" / "goggame-456.info") << "{}";
    fs::create_directories(root / "789" / "Gamma");  // install.folder_naming "id"
    std::ofstream(root / "789" / "Gamma" / "goggame-789.info") << "{}";
    fs::create_directories(root / "Hollow Knight" / "Hollow Knight_Data");  // named by its title
    std::ofstream(root / "Hollow Knight" / "goggame-1328670078.info") << "{}";
    fs::create_directories(root / "Downloading");  // no goggame-*.info yet: skipped
    REQUIRE(fixture.config.Set("gog.install_root", root.string()));

    const Result<library::ImportSummary> summary = importer.Import();
    REQUIRE(summary);
    CHECK(summary->added == 4);
    CHECK(fixture.games.All().size() == 5);
    CHECK(gog::FindGameDir(fixture.config, "789") == root / "789" / "Gamma");

    CHECK(gog::FindGameDir(fixture.config, "1328670078") == root / "Hollow Knight");

    const auto game = fixture.games.Find("gog-1328670078");
    REQUIRE(game);
    CHECK(game->install_path == (root / "Hollow Knight").string());
  }
}

TEST_CASE("GOG sign-in through mirad refuses a bad code and keeps a good one until sign-out") {
  const fs::path state = test::TempDir("gog-api-sign-in");
  test::LiveServer server(state);
  WriteFakeGogdl(state / "gogdl", kFreshToken, "{}");
  REQUIRE(server.MutableConfig().Set("gog.gogdl_bin", (state / "gogdl").string()));
  httplib::Client client = server.Client();
  const auto status = [&] {
    auto res = client.Get("/v1/stores/gog/status");
    REQUIRE(res != nullptr);
    REQUIRE(res->status == 200);
    return nlohmann::json::parse(res->body);
  };
  const auto sign_in = [&](const std::string& code) {
    auto res = client.Post("/v1/stores/gog/login", nlohmann::json{{"credential", code}}.dump(),
                           "application/json");
    REQUIRE(res != nullptr);
    return res->status;
  };

  const nlohmann::json before = status();
  CHECK(before["installed"].get<bool>());
  CHECK_FALSE(before["signed_in"].get<bool>());
  auto begun = client.Post("/v1/stores/gog/login/begin");
  REQUIRE(begun != nullptr);
  CHECK_FALSE(nlohmann::json::parse(begun->body)["url"].get<std::string>().empty());

  CHECK(sign_in("bad-code") == 400);
  CHECK_FALSE(status()["signed_in"].get<bool>());
  CHECK(sign_in("https://embed.gog.com/on_login_success?origin=client&code=good-code") == 200);
  CHECK(status()["signed_in"].get<bool>());

  auto out = client.Post("/v1/stores/gog/logout");
  REQUIRE(out != nullptr);
  CHECK(out->status == 200);
  CHECK_FALSE(status()["signed_in"].get<bool>());

  auto listed = client.Get("/v1/stores");
  REQUIRE(listed != nullptr);
  const nlohmann::json stores = nlohmann::json::parse(listed->body);
  CHECK(std::ranges::any_of(
      stores, [](const nlohmann::json& store) { return store.value("id", "") == "gog"; }));
  auto unknown = client.Get("/v1/stores/nope/status");
  REQUIRE(unknown != nullptr);
  CHECK(unknown->status == 404);
}

TEST_CASE("A GOG game is offered the main branch's newest build, never a beta's") {
  const nlohmann::json builds = nlohmann::json::parse(R"({"items": [
    {"build_id": "3", "version_name": "1.6 beta", "branch": "Public Beta"},
    {"build_id": "2", "version_name": "1.5", "branch": null},
    {"build_id": "1", "version_name": "1.4", "branch": null}]})");
  CHECK(gog::NewerBuild(builds, "1", "Celeste") == "Celeste 1.5");
  CHECK(gog::NewerBuild(builds, "2", "Celeste").empty());
  CHECK(gog::NewerBuild(builds, "3", "Celeste").empty());  // a beta: gogdl updates to main
  CHECK(gog::NewerBuild(builds, "9", "Celeste").empty());  // not listed: can't tell
}
