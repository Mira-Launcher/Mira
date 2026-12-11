#include <doctest.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <json.hpp>
#include <limits>
#include <sstream>

#include "config/Config.h"
#include "config/Resolver.h"
#include "config/Schema.h"
#include "support/TestEnv.h"

using namespace mira::config;
namespace fs = std::filesystem;

TEST_CASE("The schema's entries are well-formed, grouped, apply by game and validate") {
  // Every entry is well-formed.
  {
    // Guards the registry itself: a key with no label or an invalid default
    // would silently produce a broken settings UI, so this is checked
    // mechanically rather than by review. A doc may be empty when the label
    // says it all.
    for (const Entry& entry : Schema::Instance().Entries()) {
      INFO("key: ", entry.key);
      CHECK_FALSE(entry.label.empty());
      CHECK_FALSE(entry.category.empty());
      CHECK_FALSE(entry.group_label.empty());
      CHECK_FALSE(Schema::Instance().Validate(entry.key, entry.default_value).has_value());
      if (!entry.constraint.option_labels.empty())
        CHECK(entry.constraint.option_labels.size() == entry.constraint.one_of.size());
      // Only a game's own settings can apply to some games and not others.
      if (entry.scope == Scope::Global) CHECK(entry.applies.Empty());
    }
  }

  // An item's settings sit together, so a screen can show them under one row.
  {
    std::vector<std::string> done;
    std::string current;
    for (const Entry& entry : Schema::Instance().Entries()) {
      const std::string item =
          entry.item.empty()
              ? ""
              : entry.category + "/" + std::to_string(entry.group) + "/" + entry.item;
      if (item == current) continue;
      INFO("key: ", entry.key);
      if (!item.empty()) CHECK_FALSE(std::ranges::contains(done, item));
      if (!current.empty()) done.push_back(current);
      current = item;
    }
    CHECK_FALSE(done.empty());
  }

  // A setting for some games applies by the game's source, platform and runner.
  {
    const Schema& schema = Schema::Instance();
    const Applies& launch_mode = schema.Find("steam.launch_mode")->applies;
    CHECK(launch_mode.Matches("steam", "windows", ""));
    CHECK_FALSE(launch_mode.Matches("gog", "windows", ""));
    const Applies& overlay = schema.Find("epic.eos_overlay")->applies;
    CHECK(overlay.Matches("epic", "windows", "proton:latest"));
    CHECK_FALSE(overlay.Matches("epic", "native", ""));
    CHECK_FALSE(schema.Find("metadata.steam_appid")->applies.Matches("steam", "windows", ""));
    CHECK(schema.Find("metadata.steam_appid")->applies.Matches("gog", "native", ""));
    const Applies by_runner{.runners = {"emulator"}};
    CHECK(by_runner.Matches("mgba", "native", "emulator:mgba"));
    CHECK_FALSE(by_runner.Matches("", "windows", "proton:latest"));
    CHECK(schema.Find("launch.gamemode")->applies.Matches("anything", "native", "wine:system"));
  }

  // Every setting under a source's row on the Sources page belongs to that source.
  {
    int rows = 0;
    for (const Entry& entry : Schema::Instance().Entries()) {
      if (entry.category != "Sources" || entry.item.empty()) continue;
      INFO("key: ", entry.key);
      CHECK(entry.source == entry.item);
      ++rows;
    }
    CHECK(rows > 0);
    CHECK(Schema::Instance().Find("runner_sources.comet.repo")->source == "gog");
    CHECK(Schema::Instance().Find("runner_sources.proton_ge.repo")->source.empty());
  }

  // Validate rejects bad values with a reason.
  {
    const Schema& schema = Schema::Instance();
    CHECK_FALSE(schema.Validate("downloads.speed_limit_mb", 5000).has_value());
    CHECK(schema.Validate("downloads.speed_limit_mb", -1).has_value());
    CHECK(schema.Validate("downloads.speed_limit_mb", "not a number").has_value());
    CHECK(schema.Validate("scan.delay_s", std::numeric_limits<double>::quiet_NaN()).has_value());
    CHECK(schema.Validate("prefix_naming", "not_a_real_option").has_value());
    CHECK(schema.Validate("nonexistent.key", 1).has_value());
  }
}

namespace {
fs::path TempFile(const char* name) {
  const fs::path dir = mira::test::TestsRoot();
  fs::create_directories(dir);
  return dir / name;
}

std::int64_t DefaultSpeedLimit() {
  return Schema::Instance().Find("downloads.speed_limit_mb")->default_value.get<std::int64_t>();
}
// The stamped backup Load kept as <file><suffix>.<time>, or an empty path; `remove` deletes them.
fs::path Backup(const fs::path& file, const std::string& suffix, bool remove = false) {
  const std::string start = file.filename().string() + suffix + ".";
  std::error_code ec;
  for (const auto& entry : fs::directory_iterator(file.parent_path(), ec)) {
    if (!entry.path().filename().string().starts_with(start)) continue;
    if (!remove) return entry.path();
    fs::remove(entry.path(), ec);
  }
  return {};
}

std::string ReadText(const fs::path& file) {
  std::ifstream in(file);
  return {std::istreambuf_iterator<char>(in), {}};
}
}  // namespace

TEST_CASE(
    "Settings keep only what was set, reject bad values, protect the file and split the frontend") {
  const fs::path file = TempFile("settings-lifecycle.toml");
  const fs::path frontend_file = file.parent_path() / "frontend.toml";
  fs::remove(file);
  fs::remove(frontend_file);
  Config config(file);
  config.Load();
  CHECK(fs::exists(file));
  CHECK(config.GetInt("downloads.speed_limit_mb") == DefaultSpeedLimit());
  CHECK(ReadText(file).find("speed_limit_mb") == std::string::npos);

  // A value set to what is the default today stays set, and is kept across a reload.
  REQUIRE(config.Set("downloads.speed_limit_mb", DefaultSpeedLimit()).has_value());
  REQUIRE(config.Patch({{"scan", {{"max_depth", 7}}}}).has_value());
  Config reloaded(file);
  reloaded.Load();
  CHECK(reloaded.GetInt("scan.max_depth") == 7);
  CHECK(ReadText(file).find("speed_limit_mb") != std::string::npos);

  // Taking a value back, by reset or by a null, removes it and the table it leaves empty.
  REQUIRE(config.Reset("downloads.speed_limit_mb").has_value());
  REQUIRE(config.Patch({{"scan", {{"max_depth", nullptr}}}}).has_value());
  const std::string text = ReadText(file);
  CHECK(text.find("speed_limit_mb") == std::string::npos);
  CHECK(text.find("[downloads]") == std::string::npos);
  CHECK(config.GetInt("scan.max_depth") ==
        Schema::Instance().Find("scan.max_depth")->default_value.get<std::int64_t>());

  // Rejects an invalid value or an unknown key and changes nothing, and takes valid patches.
  const auto before = config.GetInt("downloads.speed_limit_mb");
  auto bad = config.Set("downloads.speed_limit_mb", -5);
  CHECK_FALSE(bad.has_value());
  CHECK_FALSE(config.Patch({{"downloads", {{"speed_limit_mb", 9000}, {"speed_limit_mbs", 1}}}})
                  .has_value());
  CHECK(config.GetInt("downloads.speed_limit_mb") == before);
  // A real setting's dotted name is not a nested table: saved, it would be a stray key.
  CHECK_FALSE(config.Patch({{"downloads.speed_limit_mb", 9000}}).has_value());
  CHECK_FALSE(config.Patch({{"tags", {{"folders.x", 1}}}}).has_value());
  CHECK(ReadText(file).find("speed_limit_mb") == std::string::npos);
  CHECK(config.Patch({{"downloads", {{"speed_limit_mb", 9000}}}, {"other_folders", {"/a", "/b"}}})
            .has_value());
  CHECK(config.Patch(nlohmann::json::object()).has_value());

  // The file stays owner-only.
  const auto owner_only = fs::perms::owner_read | fs::perms::owner_write;
  fs::permissions(file, fs::perms::all);  // a save puts it back
  CHECK(config.Set("downloads.speed_limit_mb", 9000).has_value());
  CHECK(fs::status(file).permissions() == owner_only);
  fs::permissions(file, fs::perms::owner_read | fs::perms::owner_write |
                            fs::perms::others_read);  // and so does loading
  Config(file).Load();
  CHECK(fs::status(file).permissions() == owner_only);

  // Frontend settings live in their own file, never leaking into settings.toml.
  REQUIRE(
      config.Patch({{"frontend", {{"theme", "dark"}}}, {"downloads", {{"speed_limit_mb", 9000}}}})
          .has_value());

  CHECK(fs::exists(frontend_file));
  std::ifstream backend(file);
  std::string backend_text((std::istreambuf_iterator<char>(backend)),
                           std::istreambuf_iterator<char>());
  CHECK(backend_text.find("frontend") == std::string::npos);

  Config split(file);
  split.Load();
  CHECK(split.GetInt("downloads.speed_limit_mb") == 9000);
  CHECK(split.FrontendSettings().value("theme", "") == "dark");

  // Game overrides layer above the config file above defaults.
  REQUIRE(config.Set("launch.log_max_mb", 6).has_value());

  Resolver no_override(config, nlohmann::json::object());
  CHECK(no_override.GetInt("launch.log_max_mb") == 6);
  CHECK(no_override.Resolve("launch.log_max_mb").layer == Layer::ConfigFile);

  Resolver with_override(config, nlohmann::json{{"launch.log_max_mb", 10}});
  CHECK(with_override.GetInt("launch.log_max_mb") == 10);
  CHECK(with_override.Resolve("launch.log_max_mb").layer == Layer::Game);

  // Daemon-only keys must not be overridable per game, even if a game
  // document somehow carries one.
  Resolver bogus(config, nlohmann::json{{"other_folders", nlohmann::json::array({"/tmp"})}});
  CHECK_FALSE(Resolver::IsOverridable("other_folders"));
  CHECK(bogus.Resolve("other_folders").layer != Layer::Game);
}

TEST_CASE("A settings file that holds every default is cleaned once, keeping chosen values") {
  const Entry* pattern = Schema::Instance().Find("runner_sources.legendary.asset_pattern");
  REQUIRE(pattern != nullptr);
  REQUIRE_FALSE(pattern->old_defaults.empty());
  const fs::path file = TempFile("settings-old-default.toml");
  Backup(file, ".with-defaults", /*remove=*/true);
  std::ostringstream old_text;
  old_text << "[runner_sources.legendary]\nasset_pattern = " << pattern->old_defaults.front().dump()
           << "\nrepo = \"me/legendary-fork\"\n\n[downloads]\nspeed_limit_mb = "
           << DefaultSpeedLimit() << "\n";
  std::ofstream(file, std::ios::trunc) << old_text.str();

  Config config(file);
  config.Load();
  CHECK(config.GetString("runner_sources.legendary.asset_pattern") ==
        pattern->default_value.get<std::string>());
  CHECK(config.GetString("runner_sources.legendary.repo") == "me/legendary-fork");
  const std::string text = ReadText(file);
  CHECK(text.find("me/legendary-fork") != std::string::npos);
  CHECK(text.find("asset_pattern") == std::string::npos);
  CHECK(text.find("speed_limit_mb") == std::string::npos);
  CHECK(ReadText(Backup(file, ".with-defaults")) == old_text.str());

  // Once cleaned, an earlier default chosen on purpose stays.
  REQUIRE(config.Set("runner_sources.legendary.asset_pattern", pattern->old_defaults.front())
              .has_value());
  Config reloaded(file);
  reloaded.Load();
  CHECK(reloaded.Get("runner_sources.legendary.asset_pattern") == pattern->old_defaults.front());
}

TEST_CASE("Loading drops what no setting reads, keeping the file as it was") {
  const fs::path file = TempFile("settings-removed.toml");
  fs::remove(file);
  Backup(file, ".with-removed-settings", /*remove=*/true);
  {
    Config config(file);
    config.Load();
    REQUIRE(config.Set("downloads.speed_limit_mb", 9000).has_value());
  }
  std::string text = ReadText(file);
  REQUIRE(text.find("[downloads]\n") != std::string::npos);
  text.insert(text.find("[downloads]\n") + 12, "old_knob = 1\n");
  text.insert(text.find("[downloads]"),
              "prefix_provider = \"x\"\n\n[frontend]\ntile_width = 180\n\n");
  std::ofstream(file, std::ios::trunc) << text;

  Config config(file);
  config.Load();
  CHECK(config.GetInt("downloads.speed_limit_mb") == 9000);
  const std::string saved = ReadText(file);
  CHECK(saved.find("speed_limit_mb = 9000") != std::string::npos);
  for (const char* gone : {"old_knob", "prefix_provider", "tile_width", "[frontend]"})
    CHECK(saved.find(gone) == std::string::npos);
  CHECK(ReadText(Backup(file, ".with-removed-settings")) == text);
  CHECK(std::ranges::contains(config.LoadProblems(), "downloads.old_knob: no such setting"));

  // A value of the wrong kind goes back to its default, backed up once and written back.
  Backup(file, ".with-invalid-settings", /*remove=*/true);
  std::ofstream(file, std::ios::trunc) << "[downloads]\nspeed_limit_mb = \"soon\"\n";
  Config reset(file);
  reset.Load();
  CHECK(reset.GetInt("downloads.speed_limit_mb") == DefaultSpeedLimit());
  REQUIRE(reset.LoadProblems().size() == 1);
  CHECK(reset.LoadProblems()[0].starts_with("downloads.speed_limit_mb: "));
  CHECK(ReadText(file).find("soon") == std::string::npos);
  CHECK(ReadText(Backup(file, ".with-invalid-settings")).find("soon") != std::string::npos);
}

TEST_CASE("Renamed settings keep their values under the new names, keeping the file as it was") {
  const fs::path file = TempFile("settings-renamed.toml");
  Backup(file, ".with-renamed-settings", /*remove=*/true);
  const std::string old_text =
      "mira_folders = [\"/srv/one/Mira\", \"~/Mira\"]\n"
      "library_roots = [\"/srv/one/Mira/Games\", \"~/Mira/Applications\", \"/srv/elsewhere\"]\n\n"
      "[gog]\nfolder_naming = \"id\"\n\n[metadata]\ndisabled = true\n\n[scan]\ndebounce_ms = "
      "1500\n";
  std::ofstream(file, std::ios::trunc) << old_text;

  Config config(file);
  config.Load();
  CHECK(config.GetStringArray("other_folders") == std::vector<std::string>{"/srv/elsewhere"});
  CHECK(LibraryRootTexts(config) ==
        std::vector<std::string>{"/srv/one/Mira/Games", "/srv/one/Mira/Applications",
                                 "~/Mira/Games", "~/Mira/Applications", "/srv/elsewhere"});
  CHECK(config.GetString("install.folder_naming") == "id");
  CHECK_FALSE(config.GetBool("metadata.fetch"));
  CHECK(config.GetDouble("scan.delay_s") == doctest::Approx(1.5));
  const std::string text = ReadText(file);
  for (const char* gone : {"library_roots", "[gog]", "disabled", "debounce_ms"})
    CHECK(text.find(gone) == std::string::npos);
  CHECK(ReadText(Backup(file, ".with-renamed-settings")) == old_text);

  // Fetching that was on, and roots that were only the Mira folders', leave nothing set.
  std::ofstream(file, std::ios::trunc)
      << "library_roots = [\"~/Mira/Games\", \"~/Mira/Applications/\"]\n[metadata]\ndisabled = "
         "false\n";
  Config plain(file);
  plain.Load();
  CHECK(plain.GetBool("metadata.fetch"));
  CHECK(plain.GetStringArray("other_folders").empty());
  CHECK(ReadText(file).find("[metadata]") == std::string::npos);
}

TEST_CASE("every dependency names another setting and a value it can hold") {
  const Schema& schema = Schema::Instance();
  int dependent = 0;
  for (const Entry& entry : schema.Entries()) {
    if (entry.depends_on.Empty()) continue;
    INFO("key: ", entry.key);
    ++dependent;
    const Entry* on = schema.Find(entry.depends_on.key);
    REQUIRE(on != nullptr);
    CHECK(on->key != entry.key);
    if (!entry.depends_on.value.is_null())
      CHECK_FALSE(schema.Validate(on->key, entry.depends_on.value).has_value());
    // A per-game setting can't hang on one a game can't set itself.
    if (entry.scope != Scope::Global) CHECK(on->scope != Scope::Global);
  }
  CHECK(dependent > 0);
  const DependsOn on{.key = "x"};
  CHECK(on.Met(true));
  CHECK(on.Met("script.sh"));
  CHECK_FALSE(on.Met(false));
  CHECK_FALSE(on.Met(""));
  CHECK_FALSE(on.Met(0));
  const DependsOn steam{.key = "x", .value = "steam"};
  CHECK(steam.Met("steam"));
  CHECK_FALSE(steam.Met("direct"));
}

TEST_CASE("an unparseable settings file is quarantined, not fatal") {
  const fs::path file = TempFile("settings-corrupt.toml");
  {
    std::ofstream out(file);
    out << "this is not [ valid toml";
  }
  Config config(file);
  config.Load();  // must not throw or crash
  CHECK(config.GetInt("downloads.speed_limit_mb") ==
        DefaultSpeedLimit());  // falls back to defaults
  CHECK(fs::exists(file.string() + ".bad"));
  fs::remove(file.string() + ".bad");

  // With the last settings that loaded, those come back instead of defaults.
  {
    std::ofstream out(file);
    out << "this is not [ valid toml";
  }
  const std::string last_good = "[downloads]\nspeed_limit_mb = 1234\n";
  config.Load(last_good);
  CHECK(config.GetInt("downloads.speed_limit_mb") == 1234);
  CHECK(config.LoadedText() == last_good);
  fs::remove(file.string() + ".bad");
}

TEST_CASE("a hand edit is picked up, survives an app change, and a broken one changes nothing") {
  const fs::path file = TempFile("settings-hand-edit.toml");
  Config config(file);
  config.Load();
  const auto write = [&file](const std::string& text) {
    std::ofstream(file, std::ios::trunc) << text;
  };

  write("[downloads]\nspeed_limit_mb = 1234\n");
  auto changed = config.Reload();
  REQUIRE(changed.has_value());
  CHECK(*changed == std::vector<std::string>{"downloads.speed_limit_mb"});
  CHECK(config.GetInt("downloads.speed_limit_mb") == 1234);

  // An edit the watcher hasn't reported yet is merged, not saved over.
  write("[downloads]\nspeed_limit_mb = 4321\n");
  REQUIRE(config.Set("log.level", std::string("debug")).has_value());
  CHECK(config.GetInt("downloads.speed_limit_mb") == 4321);
  Config reread(file);
  reread.Load();
  CHECK(reread.GetInt("downloads.speed_limit_mb") == 4321);
  CHECK(reread.GetString("log.level") == "debug");

  // What it can't use is handed over once, the rest still applies.
  write("[downloads]\nspeed_limit_mb = \"soon\"\nold_knob = 1\n\n[log]\nlevel = \"debug\"\n");
  REQUIRE(config.Reload().has_value());
  CHECK(config.GetInt("downloads.speed_limit_mb") == 4321);
  CHECK(config.TakeEditProblems().size() == 2);
  CHECK(config.TakeEditProblems().empty());

  write("[downloads\nspeed_limit_mb = 1\n");
  auto broken = config.Reload();
  REQUIRE_FALSE(broken.has_value());
  CHECK_FALSE(broken.error().message.empty());
  CHECK(config.GetInt("downloads.speed_limit_mb") == 4321);
}

TEST_CASE("window state lives in its store, and frontend.toml keeps only what a person sets") {
  const fs::path file = TempFile("settings-ui-state.toml");
  const fs::path frontend = file.parent_path() / "frontend.toml";
  std::ofstream(frontend, std::ios::trunc) << "theme = 'dark'\n";
  nlohmann::json stored = {{"window_width", 900}};
  Config config(file);
  config.UseUiStateStore([&stored] { return stored; },
                         [&stored](const nlohmann::json& state) { stored = state; });
  config.Load();

  CHECK(config.FrontendSettings().value("theme", "") == "dark");
  CHECK(config.FrontendSettings().value("window_width", 0) == 900);

  REQUIRE(config.Patch(nlohmann::json{{"frontend", {{"window_width", 1200}, {"tile_radius", 8}}}})
              .has_value());
  CHECK(stored.value("window_width", 0) == 1200);
  std::ifstream in(frontend);
  const std::string text{std::istreambuf_iterator<char>(in), {}};
  CHECK(text.find("window_width") == std::string::npos);
  CHECK(text.find("tile_radius") != std::string::npos);
  fs::remove(frontend);
}
