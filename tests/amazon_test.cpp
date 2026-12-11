#include <doctest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>

#include "amazon/AmazonImporter.h"
#include "amazon/AmazonSource.h"
#include "api/EventBus.h"
#include "config/Config.h"
#include "store/GameStore.h"
#include "support/TestEnv.h"

using namespace mira;
namespace fs = std::filesystem;

TEST_CASE("amazon: installed games launch from their fuel.json") {
  test::TestEnv env("amazon-import");
  const fs::path dir = env.dir;
  fs::create_directories(dir / "nile");
  fs::create_directories(dir / "games/Some Game");
  const test::EnvVar nile_config("NILE_CONFIG_PATH", dir.c_str());

  std::ofstream(dir / "nile/installed.json")
      << R"([{"id": "amzn1.adg.product.abc", "version": "1", "path": ")"
      << (dir / "games/Some Game").string() << R"("}])";
  std::ofstream(dir / "nile/library.json")
      << R"([{"id": "ent-1", "product": {"id": "amzn1.adg.product.abc", "title": "Some Game", "sku": "SKU1"}}])";
  std::ofstream(dir / "games/Some Game/fuel.json")
      << "{ // json5 comment\n \"SchemaVersion\": \"2\", \"Main\": {\"Command\": "
         "\"bin\\\\Game.exe\", "
         "\"Args\": [\"-fuel\"], \"WorkingSubdirOverride\": \"bin\"}}";

  amazon::AmazonImporter importer(env.config, env.games, env.events);
  const auto summary = importer.Import();
  REQUIRE(summary);
  CHECK(summary->added == 1);

  const auto game = env.games.Find("amazon-amzn1.adg.product.abc");
  REQUIRE(game);
  CHECK(game->name == "Some Game");
  CHECK(game->exe_path == "bin/Game.exe");
  CHECK(game->args == "-fuel");
  CHECK(game->working_dir == "bin");
  CHECK(game->env.at("AMAZON_GAMES_FUEL_ENTITLEMENT_ID") == "ent-1");
  CHECK(game->env.at("AMAZON_GAMES_FUEL_PRODUCT_SKU") == "SKU1");

  // What was set by hand survives the next import.
  REQUIRE(env.games
              .Update(game->id,
                      [](model::Game& edited) {
                        edited.name = "My Name";
                        edited.args = "-mine";
                        edited.platform = model::Platform::Native;
                      })
              .has_value());
  REQUIRE(importer.Import());
  const auto kept = env.games.Find(game->id);
  REQUIRE(kept);
  CHECK(kept->name == "My Name");
  CHECK(kept->args == "-mine");
  CHECK(kept->platform == model::Platform::Native);
}

TEST_CASE("amazon: an install moved by hand is listed so its row goes Missing, not uninstalled") {
  test::TestEnv env("amazon-moved");
  const fs::path dir = env.dir;
  fs::create_directories(dir / "nile");
  const test::EnvVar nile_config("NILE_CONFIG_PATH", dir.c_str());
  std::ofstream(dir / "nile/installed.json") << R"([{"id": "amzn1.adg.product.abc", "path": ")"
                                             << (dir / "games/Gone").string() << R"("}])";
  model::Game game;
  game.id = "amazon-amzn1.adg.product.abc";
  game.name = "Gone";
  game.source = "amazon";
  game.install_path = (dir / "games/Gone").string();
  REQUIRE(env.games.Upsert(game).has_value());

  amazon::AmazonImporter importer(env.config, env.games, env.events);
  const auto summary = importer.Import();
  REQUIRE(summary);
  CHECK(summary->listed.contains(game.id));
}

TEST_CASE("amazon: games nile lists with updates get the Update button, and lose it once current") {
  test::TestEnv env("amazon-updates");
  const fs::path bin = env.dir / "bin/nile";
  const fs::path updates = env.dir / "updates.json";
  fs::create_directories(bin.parent_path());
  std::ofstream(bin) << "#!/bin/sh\ncase \"$1\" in\n"
                     << "  auth) echo '{\"LoggedIn\": true}' ;;\n"
                     << "  list-updates) cat '" << updates.string() << "' ;;\n"
                     << "  *) echo 1.1.2 ;;\nesac\n";
  fs::permissions(bin, fs::perms::owner_all);
  REQUIRE(env.config.Set("amazon.nile_bin", bin.string()));
  env.games.UpdateSource("amazon", [](store::SourceState& state) { state.enabled = true; });
  model::Game game;
  game.id = "amazon-amzn1.adg.product.abc";
  game.name = "Some Game";
  game.source = "amazon";
  REQUIRE(env.games.Upsert(game).has_value());

  amazon::AmazonSource source;
  std::ofstream(updates) << R"(["amzn1.adg.product.abc"])";
  source.CheckUpdates(env.config, env.games, env.events);
  CHECK(env.games.Find(game.id)->store_update == "New version");
  std::ofstream(updates) << "[]";
  source.CheckUpdates(env.config, env.games, env.events);
  CHECK(env.games.Find(game.id)->store_update.empty());
}
