#include <doctest.h>

#include "core/Paths.h"
#include "library/SafeFs.h"
#include "library/Scanner.h"
#include "support/TestEnv.h"

using namespace mira;
namespace fs = std::filesystem;
namespace safefs = library::safefs;

TEST_CASE("safefs refuses paths outside the roots, the roots, home and what another game holds") {
  test::TestEnv env("safe-fs-refuse");
  const fs::path root = env.dir / "games";
  test::Touch(root / "a" / "b" / "file");
  test::Touch(env.dir / "beside" / "keep");

  CHECK_FALSE(safefs::Delete(root, {root}));
  CHECK_FALSE(safefs::Delete(root, {root / "a"}));
  CHECK_FALSE(safefs::Delete(env.dir / "beside", {root}));
  CHECK_FALSE(safefs::Delete("games/a", {root}));  // not a full path
  CHECK_FALSE(safefs::Delete(paths::Home(), {paths::Home().parent_path()}));
  CHECK_FALSE(safefs::Delete(paths::UserDir(), {paths::UserDir().parent_path()}));
  CHECK_FALSE(safefs::Move(root / "a", root / "c", {env.dir / "beside"}));
  CHECK(fs::exists(env.dir / "beside" / "keep"));
  CHECK(fs::exists(root / "a" / "b" / "file"));

  // A folder holding another game's files stays.
  const safefs::Shared shared = {{root / "a" / "b", "\"Other\""}};
  const auto held = safefs::Delete(root / "a", {root}, shared);
  REQUIRE_FALSE(held);
  CHECK(held.error().message.find("Other") != std::string::npos);
  CHECK_FALSE(safefs::Move(root / "a", root / "moved", {root}, shared));
  CHECK(fs::exists(root / "a" / "b" / "file"));

  CHECK(safefs::Delete(root / "a", {root}));
  CHECK_FALSE(fs::exists(root / "a"));
}

TEST_CASE("safefs moves never overwrite, and across disks copy and check before removing") {
  test::TestEnv env("safe-fs-move");
  const fs::path from = env.dir / "from";
  test::Touch(from / "x" / "one", "1234");
  test::Touch(from / "two", "56");
  const fs::path taken = env.dir / "into" / "taken";
  test::Touch(taken / "keep");

  CHECK_FALSE(safefs::Move(from, taken, {env.dir / "into"}));
  CHECK(fs::exists(from / "two"));
  CHECK(fs::exists(taken / "keep"));

  const fs::path to = env.dir / "into" / "moved";
  REQUIRE(safefs::Move(from, to, {env.dir / "into"}));
  CHECK_FALSE(fs::exists(from));
  CHECK(fs::file_size(to / "x" / "one") == 4);

  if (const auto other_disk = test::OtherDiskDir("safe-fs-move-disk");
      test::Has(other_disk.has_value(), "a second disk")) {
    const fs::path across = *other_disk / "across";
    REQUIRE(safefs::Move(to, across, {*other_disk}));
    CHECK_FALSE(fs::exists(to));
    CHECK(fs::file_size(across / "x" / "one") == 4);
    CHECK(fs::file_size(across / "two") == 2);
    CHECK_FALSE(fs::exists(across.string() + ".mira-moving"));
    CHECK_FALSE(fs::exists(to.string() + ".mira-moved"));
  }
}

TEST_CASE("What a move cut short leaves is never imported as a game") {
  test::TestEnv env("safe-fs-leftovers");
  const fs::path root = env.dir / "Games";
  for (const char* name : {"Whole", "Half.mira-moving", "Old.mira-moved"})
    test::Touch(root / name / "game.exe");
  REQUIRE(env.config.Set("other_folders", nlohmann::json::array({root.string()})));
  library::Scanner scanner(env.config, env.games, env.events);
  CHECK(scanner.ScanRoot(root).added == 1);
}
