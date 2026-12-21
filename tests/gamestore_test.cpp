#include "store/GameStore.h"

#include <doctest.h>

#include <atomic>
#include <filesystem>
#include <format>
#include <fstream>
#include <set>
#include <thread>
#include <vector>

#include "store/Database.h"
#include "support/TestEnv.h"

using namespace mira;
namespace fs = std::filesystem;

namespace {
fs::path TempFile(const char* name) {
  const fs::path dir = test::TestsRoot();
  fs::create_directories(dir);
  const fs::path file = dir / name;
  for (const char* suffix : {"", "-wal", "-shm", ".bak"}) fs::remove(file.string() + suffix);
  return file;
}

model::Game MakeGame(const std::string& id, const std::string& name) {
  model::Game game;
  game.id = id;
  game.name = name;
  game.install_path = "/games/" + id;
  game.status = model::GameStatus::Ready;
  return game;
}
}  // namespace

TEST_CASE("games are added, saved with their nested fields, updated under lock and reloaded") {
  const fs::path file = TempFile("games-crud.db");
  store::GameStore store(file);
  store.Load();
  {  // NextId disambiguates collisions so ids stay readable
    CHECK(store.NextId("Celeste") == "celeste");
    REQUIRE(store.Upsert(MakeGame("celeste", "Celeste")).has_value());
    CHECK(store.NextId("Celeste") == "celeste-2");
  }
  {  // a Snapshot keeps the library as it was when taken
    const auto before = store.Snapshot();
    REQUIRE(before->size() == 1);
    REQUIRE(store.Update("celeste", [](model::Game& game) { game.name = "Changed"; }).has_value());
    REQUIRE(store.Upsert(MakeGame("extra", "Extra")).has_value());
    CHECK(before->size() == 1);
    CHECK(before->front().name == "Celeste");
    CHECK(store.Snapshot()->size() == 2);
    CHECK(store.Find("celeste")->name == "Changed");
    REQUIRE(store.Update("celeste", [](model::Game& game) { game.name = "Celeste"; }).has_value());
    REQUIRE(store.Remove("extra").has_value());
  }
  {  // games round-trip through the database, including nested fields

    model::Game game = MakeGame("hollow", "Hollow Knight");
    game.candidates.push_back({"Celeste.exe", model::Platform::Windows, 4.5, true});
    game.env["FOO"] = "bar";
    game.overrides["scan.max_depth"] = 8;
    game.library_link = "/games/RPG/Hollow";
    game.folder_tag = "RPG";
    REQUIRE(store.Upsert(game).has_value());

    store::GameStore reloaded(file);
    reloaded.Load();
    auto found = reloaded.Find("hollow");
    REQUIRE(found.has_value());
    CHECK(found->name == "Hollow Knight");
    CHECK(found->candidates.size() == 1);
    CHECK(found->candidates[0].chosen);
    CHECK(found->env.at("FOO") == "bar");
    CHECK(found->overrides.value("scan.max_depth", 0) == 8);
    CHECK(found->library_link == "/games/RPG/Hollow");
    CHECK(found->folder_tag == "RPG");
  }
  {  // Update mutates under lock and reports the saved result
    REQUIRE(store.Upsert(MakeGame("balatro", "Balatro")).has_value());

    auto result = store.Update("balatro", [](model::Game& game) {
      game.reviewed = true;
      game.play_seconds += 60;
    });
    REQUIRE(result.has_value());
    CHECK(result->reviewed);
    CHECK(result->play_seconds == 60);

    auto missing = store.Update("no-such-id", [](model::Game&) {});
    CHECK_FALSE(missing.has_value());
  }
  {  // UpdateMany saves every changed game and skips unknown or unchanged ones
    REQUIRE(store.Upsert(MakeGame("celeste", "Celeste")).has_value());
    REQUIRE(store.Upsert(MakeGame("hades", "Hades")).has_value());
    REQUIRE(store.Upsert(MakeGame("tunic", "Tunic")).has_value());

    auto result = store.UpdateMany({"celeste", "hades", "no-such-id"}, [](model::Game& game) {
      if (game.id == "hades") return false;
      game.tags.push_back("hidden");
      return true;
    });
    REQUIRE(result.has_value());
    REQUIRE(result->size() == 1);
    CHECK(result->front().id == "celeste");

    store::GameStore reloaded(file);
    reloaded.Load();
    CHECK(reloaded.Find("celeste")->tags == std::vector<std::string>{"hidden"});
    CHECK(reloaded.Find("hades")->tags.empty());
    CHECK(reloaded.Find("tunic")->tags.empty());
  }
}

TEST_CASE("hidden store titles survive a reload, and only store games leave one behind") {
  const fs::path file = TempFile("games-hidden-titles.db");
  store::GameStore store(file);
  store.Load();
  model::Game store_game = MakeGame("gog-12", "Store Game");
  store_game.source = "gog";
  store_game.source_ref = "12";
  store_game.tags = {"hidden"};
  model::Game local = MakeGame("celeste", "Celeste");
  local.tags = {"hidden"};
  REQUIRE(store.Upsert(store_game).has_value());
  REQUIRE(store.Upsert(local).has_value());
  REQUIRE(store.SetTitlesHidden({"epic-abc"}, true).has_value());
  REQUIRE(store.RemoveMany({"gog-12", "celeste"}).has_value());

  store::GameStore reloaded(file);
  reloaded.Load();
  CHECK(reloaded.HiddenTitles() == std::set<std::string>{"epic-abc", "gog-12"});
  // A removed local game stays hidden by its id, which a re-download still names.
  CHECK(reloaded.IsHiddenKey("celeste"));
  // A program named in Latin-1, as some old zips extract, saves and can be removed.
  model::Game latin = MakeGame("pokemon", "Pokemon");
  latin.candidates.push_back({"Pok\xE9mon.exe", model::Platform::Windows, 1.0, true});
  CHECK(reloaded.Upsert(latin).has_value());
  CHECK(reloaded.RemoveMany({"pokemon"}).has_value());
  CHECK(reloaded.HiddenKeys().contains("celeste"));
}

TEST_CASE("a finished session is counted once and outlives its game") {
  store::GameStore store(TempFile("games-sessions.db"));
  store.Load();
  REQUIRE(store.Upsert(MakeGame("celeste", "Celeste")).has_value());
  const store::PlaySession session{
      .game_id = "celeste", .started_at = 100, .ended_at = 160, .duration_seconds = 60};
  for (int i = 0; i < 2; ++i) {
    REQUIRE(store.FinishSession(session, [](model::Game& game) { game.play_seconds += 60; })
                .has_value());
  }
  CHECK(store.Sessions("celeste", 10).size() == 1);
  REQUIRE(store.Remove("celeste").has_value());
  CHECK_FALSE(store.Find("celeste").has_value());
  CHECK_FALSE(store.Remove("celeste").has_value());  // an unknown id is an error
  CHECK(store.NextId("Celeste") == "celeste-2");     // a new game doesn't take its history
  REQUIRE(store.Upsert(MakeGame("celeste", "Celeste")).has_value());
  CHECK(store.Sessions("celeste", 10).size() == 1);
  CHECK(store.Find("celeste")->play_seconds == 60);
}

TEST_CASE("a removed game takes back what the user set on it when it's added again") {
  const fs::path dir = test::TempDir("gamestore-kept");
  const fs::path prefix = dir / "prefixes" / "epic-abc";
  fs::create_directories(prefix);
  test::Touch(dir / "AGame" / "Picked.exe");
  test::Touch(dir / "AGame" / "Store.exe");
  store::GameStore store(dir / "games.db");
  store.Load();

  model::Game game = MakeGame("epic-abc", "My Name");
  game.source = "epic";
  game.source_ref = "abc";
  game.install_path = (dir / "AGame").string();
  game.exe_path = "Picked.exe";
  game.runner_ref = "wine:custom";
  game.data_dir = prefix.string();
  game.overrides = {{"launch.gamemode", true}};
  game.launch = {{"options", {{{"name", "Safe mode"}}}}};
  game.tags = {"favorite", "Rpg", "hidden"};
  REQUIRE(store.Upsert(game).has_value());
  REQUIRE(store.Remove("epic-abc").has_value());
  CHECK(store.KeptDataDir("epic-abc") == prefix.string());
  // A prefix another removed game kept too isn't this one's to delete.
  model::Game sibling = MakeGame("epic-def", "Sibling");
  sibling.data_dir = prefix.string();
  REQUIRE(store.Upsert(sibling).has_value());
  REQUIRE(store.Remove("epic-def").has_value());
  CHECK(store.KeptDataDir("epic-abc").empty());
  REQUIRE(store.ForgetRemoved("epic-def", false).has_value());
  CHECK(store.KeptDataDir("epic-abc") == prefix.string());

  // As a store import adds it back: its own name, exe and a new prefix path.
  model::Game found = MakeGame("epic-abc", "A Game");
  found.source = "epic";
  found.source_ref = "abc";
  found.install_path = (dir / "AGame").string();
  found.exe_path = "Store.exe";
  found.data_dir = (dir / "prefixes" / "new").string();
  REQUIRE(store.Upsert(found).has_value());
  const model::Game back = *store.Find("epic-abc");
  CHECK(back.name == "My Name");
  CHECK(back.exe_path == "Picked.exe");
  CHECK(back.runner_ref == "wine:custom");
  CHECK(back.data_dir == prefix.string());
  CHECK(back.overrides == game.overrides);
  CHECK(back.launch == game.launch);
  // Its title stayed hidden while removed, so it comes back hidden too.
  CHECK(std::set(back.tags.begin(), back.tags.end()) ==
        std::set<std::string>{"favorite", "Rpg", "hidden"});

  // A picked exe that's gone isn't put back, and a forgotten game keeps nothing.
  fs::remove(dir / "AGame" / "Picked.exe");
  REQUIRE(store.Remove("epic-abc").has_value());
  REQUIRE(store.Upsert(found).has_value());
  CHECK(store.Find("epic-abc")->exe_path == "Store.exe");
  CHECK(store.Find("epic-abc")->name == "My Name");
  REQUIRE(store.Remove("epic-abc", /*forget=*/true).has_value());
  CHECK(store.KeptDataDir("epic-abc").empty());
  REQUIRE(store.Upsert(found).has_value());
  CHECK(store.Find("epic-abc")->name == "A Game");
  CHECK(store.Find("epic-abc")->overrides.empty());
}

TEST_CASE("a game found again where a removed one was gets the removed one's id") {
  store::GameStore store(TempFile("games-kept-ids.db"));
  store.Load();
  model::Game celeste = MakeGame("celeste", "Celeste");
  celeste.exe_path = "Celeste.exe";
  model::Game appimage = MakeGame("tool", "Tool");
  appimage.install_path = "/games/Apps";
  appimage.exe_path = "Tool.AppImage";
  REQUIRE(store.Upsert(celeste).has_value());
  REQUIRE(store.Upsert(appimage).has_value());
  REQUIRE(store.RemoveMany({"celeste", "tool"}).has_value());

  CHECK(store.NextId("Celeste Classic", "/games/celeste") == "celeste");
  CHECK(store.NextId("Tool Box", "/games/Apps", "Tool.AppImage") == "tool");
  // Another program in the same folder is another game, and another folder of the same name
  // doesn't take the removed one's id, and with it its settings.
  CHECK(store.NextId("Tool Box", "/games/Apps", "Other.AppImage") == "tool-box");
  CHECK(store.NextId("Celeste", "/games/other") == "celeste-2");
  REQUIRE(store.Upsert(MakeGame("celeste", "Celeste")).has_value());
  CHECK(store.NextId("Celeste Classic", "/games/celeste") == "celeste-classic");
}

TEST_CASE("a downloaded game keeps its links, and downloaded again it comes back as itself") {
  const fs::path file = TempFile("games-download-links.db");
  const fs::path games = test::TempDir("download-links-games");
  const std::vector<std::string> links = {"https://example.com/celeste.part1.rar",
                                          "https://example.com/celeste.part2.rar"};
  {
    store::GameStore store(file);
    store.Load();
    // Found by a scan in a folder inside the placed one.
    REQUIRE(store.NoteDownload((games / "Celeste").string(), links, "").has_value());
    model::Game celeste =
        MakeGame(store.NextId("Celeste", (games / "Celeste/Game").string()), "Celeste");
    celeste.install_path = (games / "Celeste/Game").string();
    celeste.tags = {"favorite"};
    REQUIRE(store.Upsert(celeste).has_value());
    CHECK(store.Find(celeste.id)->download_links == links);

    // A scan that got there before the download was noted.
    model::Game balatro = MakeGame("balatro", "Balatro");
    balatro.install_path = (games / "Balatro").string();
    REQUIRE(store.Upsert(balatro).has_value());
    REQUIRE(
        store.NoteDownload(balatro.install_path, {"https://example.com/b.zip"}, "").has_value());
    CHECK(store.Find("balatro")->download_links ==
          std::vector<std::string>{"https://example.com/b.zip"});

    REQUIRE(store.Remove(celeste.id).has_value());
    const std::vector<store::RemovedGame> removed = store.Removed();
    REQUIRE(removed.size() == 1);
    CHECK(removed[0].download_links == links);
  }
  // Downloaded again under another folder name: the game found there is the removed one.
  test::Touch(games / "Celeste (2)" / "Celeste.exe", "exe");
  store::GameStore store(file);
  store.Load();
  REQUIRE(store.NoteDownload((games / "Celeste (2)").string(), links, "celeste").has_value());
  const std::string again = (games / "Celeste (2)").string();
  CHECK(store.NextId("Celeste", again) == "celeste");
  model::Game found = MakeGame("celeste", "Celeste");
  found.install_path = again;
  REQUIRE(store.Upsert(found).has_value());
  CHECK(store.Find("celeste")->tags == std::vector<std::string>{"favorite"});
  CHECK(store.Find("celeste")->download_links == links);
  // Each download names one game: the next found there is a new one.
  CHECK(store.NextId("Celeste", again) == "celeste-2");
}

TEST_CASE("a download whose folder is gone before a game was found there is forgotten") {
  const fs::path file = TempFile("games-download-gone.db");
  const fs::path games = test::TempDir("download-gone-games");
  test::Touch(games / "Celeste" / "Celeste.exe", "exe");
  {
    store::GameStore store(file);
    store.Load();
    for (const char* name : {"Celeste", "Hades"})
      REQUIRE(store.NoteDownload((games / name).string(), {"https://example.com/g.zip"}, "")
                  .has_value());
  }
  // Hades's folder is gone (sorted elsewhere), so a game found there later is a plain one.
  store::GameStore store(file);
  store.Load();
  for (const char* id : {"celeste", "hades"}) {
    model::Game game = MakeGame(id, id);
    game.install_path = (games / (id == std::string("celeste") ? "Celeste" : "Hades")).string();
    REQUIRE(store.Upsert(game).has_value());
  }
  CHECK_FALSE(store.Find("celeste")->download_links.empty());
  CHECK(store.Find("hades")->download_links.empty());
}

namespace {

// Back to the games table and version from before `setup`, whose step adds columns, with the
// `confidence` a later one drops, and without the sources' `in_library` and the download links
// later ones add, and the playtime's account.
void Rewind(const fs::path& file, int version) {
  store::Database db;
  REQUIRE(db.Open(file).has_value());
  REQUIRE(db.Exec("ALTER TABLE store_playtime DROP COLUMN account").has_value());
  REQUIRE(db.Exec("ALTER TABLE games DROP COLUMN store_update").has_value());
  REQUIRE(db.Exec("ALTER TABLE games DROP COLUMN download_links").has_value());
  REQUIRE(db.Exec("DROP TABLE download_origins").has_value());
  REQUIRE(db.Exec("ALTER TABLE games DROP COLUMN setup").has_value());
  REQUIRE(db.Exec("ALTER TABLE sources DROP COLUMN in_library").has_value());
  REQUIRE(db.Exec("ALTER TABLE games ADD COLUMN confidence REAL NOT NULL DEFAULT 0").has_value());
  REQUIRE(
      db.Exec("ALTER TABLE games ADD COLUMN old_status TEXT NOT NULL DEFAULT 'ready'").has_value());
  REQUIRE(db.Exec("UPDATE games SET old_status = status").has_value());
  REQUIRE(db.Exec("ALTER TABLE games DROP COLUMN status").has_value());
  REQUIRE(db.Exec("ALTER TABLE games RENAME COLUMN old_status TO status").has_value());
  REQUIRE(db.Exec(std::format("PRAGMA user_version = {}", version)).has_value());
}

}  // namespace

TEST_CASE("an older library is brought up to date: not-set-up statuses, tag casing, candidates") {
  const fs::path file = TempFile("games-older.db");
  {
    store::GameStore store(file);
    store.Load();
    for (const char* id : {"bad", "waiting", "fine", "gone"})
      REQUIRE(store.Upsert(MakeGame(id, id)).has_value());
    model::Game tagged = MakeGame("celeste", "Celeste");
    tagged.tags = {"rpg", "Rpg", "open world", "eSports", "favorite"};
    REQUIRE(store.Upsert(tagged).has_value());
    model::Game sure = MakeGame("sure", "Sure");
    sure.exe_path = "Celeste.exe";
    sure.reviewed = true;
    sure.candidates = {{.rel_path = "Celeste.exe", .chosen = true}, {.rel_path = "Setup.exe"}};
    REQUIRE(store.Upsert(sure).has_value());
    model::Game unsure = MakeGame("hades", "Hades");
    unsure.exe_path = "Hades.exe";
    unsure.candidates = {{.rel_path = "Hades.exe", .chosen = true}, {.rel_path = "Setup.exe"}};
    REQUIRE(store.Upsert(unsure).has_value());
  }
  Rewind(file, 6);  // from before the oldest step
  {
    store::Database db;
    REQUIRE(db.Open(file).has_value());
    REQUIRE(db.Exec("UPDATE games SET status = CASE id WHEN 'bad' THEN 'broken' WHEN 'waiting' "
                    "THEN 'needs_install' WHEN 'gone' THEN 'missing' ELSE 'ready' END")
                .has_value());
    // Tags as older writes left them: one game's in several cases, another's spelled otherwise.
    REQUIRE(db.Exec("DELETE FROM game_tags").has_value());
    REQUIRE(db.Exec("INSERT INTO game_tags(game_id, position, tag) VALUES ('celeste', 0, 'rpg'), "
                    "('celeste', 1, 'Rpg'), ('celeste', 2, 'open world'), ('celeste', 3, "
                    "'eSports'), ('celeste', 4, 'favorite'), ('fine', 0, 'RPG'), ('fine', 1, "
                    "'Hidden')")
                .has_value());
  }
  store::GameStore store(file);
  store.Load();
  CHECK(model::WaitsFor(*store.Find("bad"), model::SetupStep::Failed));
  CHECK(model::WaitsFor(*store.Find("waiting"), model::SetupStep::Install));
  CHECK(store.Find("fine")->status == model::GameStatus::Ready);
  CHECK(store.Find("gone")->status == model::GameStatus::Missing);

  // Tags are cased as Steam's, then spelled one way across the library (on a tie, as sorted
  // first), merging those that only differed in case; a meaning tag is lowercase whatever its case.
  CHECK(store.Find("celeste")->tags ==
        std::vector<std::string>{"RPG", "Open World", "eSports", "favorite"});
  CHECK(store.Find("fine")->tags == std::vector<std::string>{"RPG", "hidden"});
  CHECK(store::IsHidden(*store.Find("fine")));

  // Only the chosen program of a confirmed game's candidates is kept.
  REQUIRE(store.Find("sure")->candidates.size() == 1);
  CHECK(store.Find("sure")->candidates.front().rel_path == "Celeste.exe");
  CHECK(store.Find("hades")->candidates.size() == 2);
}

TEST_CASE("a damaged database is set aside and the library comes back from its backup") {
  const fs::path file = TempFile("games-damaged.db");
  {
    store::GameStore store(file);
    store.Load();
    REQUIRE(store.Upsert(MakeGame("celeste", "Celeste")).has_value());
  }
  store::GameStore(file).Load();  // backs up the library with celeste in it
  {
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out << "not a database";
  }
  store::GameStore store(file);
  store.Load();
  CHECK(store.Find("celeste").has_value());
  CHECK(fs::exists(file.string() + ".bad"));
  CHECK(store.Upsert(MakeGame("hades", "Hades")).has_value());
  fs::remove(file.string() + ".bad");

  // A backup that can't be restored either is set aside, not backed up over with an empty library.
  for (const std::string& damaged : {file.string(), file.string() + ".bak"}) {
    std::ofstream out(damaged, std::ios::binary | std::ios::trunc);
    out << "not a database";
  }
  store::GameStore empty(file);
  empty.Load();
  CHECK_FALSE(empty.Find("celeste").has_value());
  CHECK(fs::exists(file.string() + ".bak.bad"));
  for (const char* suffix : {".bad", ".bad.2", ".bak.bad"}) fs::remove(file.string() + suffix);
}

TEST_CASE("a damaged database that can't be set aside leaves the file and refuses writes") {
  const auto slurp = [](const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
  };
  const auto damage = [](const fs::path& path) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << "not a database";
  };

  SUBCASE("every .bad name is taken") {
    const fs::path file = TempFile("games-aside-full.db");
    damage(file);
    std::vector<std::string> taken = {file.string() + ".bad"};
    for (int n = 2; n < 1000; ++n) taken.push_back(std::format("{}.bad.{}", file.string(), n));
    for (const std::string& name : taken) std::ofstream(name) << "earlier";
    store::GameStore store(file);
    store.Load();
    auto stored = store.Upsert(MakeGame("celeste", "Celeste"));
    REQUIRE_FALSE(stored.has_value());
    CHECK(stored.error().code == "games_read_only");
    CHECK(slurp(file) == "not a database");
    for (const std::string& name : taken) fs::remove(name);
  }
}

TEST_CASE("a merge keeps what changed meanwhile and applies only the importer's edits") {
  store::GameStore store(TempFile("games-merge.db"));
  store.Load();
  model::Game game = MakeGame("celeste", "Celeste");
  game.tags = {"Keep", "Drop"};
  REQUIRE(store.Upsert(game).has_value());
  const model::Game base = *store.Find("celeste");

  // Meanwhile: renamed, one tag added.
  REQUIRE(store
              .Update("celeste",
                      [](model::Game& live) {
                        live.name = "Renamed";
                        live.tags.push_back("Live Tag");
                      })
              .has_value());

  // The importer: changes the exe, adds one tag, removes another.
  model::Game edited = base;
  edited.exe_path = "/games/celeste/new.exe";
  edited.tags = {"Keep", "Import Tag"};
  REQUIRE(store.Merge(base, edited).has_value());

  const model::Game stored = *store.Find("celeste");
  CHECK(stored.name == "Renamed");
  CHECK(stored.exe_path == "/games/celeste/new.exe");
  const std::set<std::string> tags(stored.tags.begin(), stored.tags.end());
  CHECK(tags == std::set<std::string>{"Keep", "Live Tag", "Import Tag"});
  CHECK(edited.name == "Renamed");
}

TEST_CASE("concurrent updates all save, and the file ends with every change") {
  // The API serves requests on several threads, and batch actions send one per game.
  const fs::path file = TempFile("games-concurrent.db");
  store::GameStore store(file);
  store.Load();
  constexpr int kGames = 8;
  for (int i = 0; i < kGames; ++i) {
    REQUIRE(store.Upsert(MakeGame("g" + std::to_string(i), "Game")).has_value());
  }

  std::atomic<int> failures = 0;
  std::vector<std::thread> threads;
  for (int i = 0; i < kGames; ++i) {
    threads.emplace_back([&store, &failures, i] {
      for (int round = 0; round < 10; ++round) {
        auto result = store.Update("g" + std::to_string(i),
                                   [](model::Game& game) { game.tags = {"favorite"}; });
        if (!result) ++failures;
      }
    });
  }
  for (std::thread& thread : threads) thread.join();
  CHECK(failures == 0);

  store::GameStore reloaded(file);
  reloaded.Load();
  for (int i = 0; i < kGames; ++i) {
    auto found = reloaded.Find("g" + std::to_string(i));
    REQUIRE(found.has_value());
    CHECK(found->tags == std::vector<std::string>{"favorite"});
  }
}

TEST_CASE("remote save state round-trips per slot and is kept on a removal unless forgotten") {
  store::GameStore store(TempFile("games-remote-sync.db"));
  store.Load();
  REQUIRE(store.Upsert(MakeGame("celeste", "Celeste")).has_value());
  REQUIRE(store.Upsert(MakeGame("hades", "Hades")).has_value());
  const store::RemoteSync primary{.slot = "primary",
                                  .remote_id = "remote-1",
                                  .key = "key",
                                  .base = "rev-1",
                                  .base_files = R"([{"path":"save.dat"}])",
                                  .local_marker = "marker",
                                  .state = "synced",
                                  .pending = true,
                                  .checked_at = 10,
                                  .synced_at = 20,
                                  .error = "failed"};
  REQUIRE(store.SetRemoteSync("celeste", primary).has_value());
  REQUIRE(store.SetRemoteSync("celeste", {.slot = "mirror", .state = "synced"}).has_value());
  REQUIRE(store.SetRemoteSync("hades", primary).has_value());

  const auto read = store.RemoteSyncOf("celeste", "primary");
  REQUIRE(read.has_value());
  CHECK(read->remote_id == "remote-1");
  CHECK(read->key == "key");
  CHECK(read->base == "rev-1");
  CHECK(read->base_files == R"([{"path":"save.dat"}])");
  CHECK(read->local_marker == "marker");
  CHECK(read->state == "synced");
  CHECK(read->pending);
  CHECK(read->checked_at == 10);
  CHECK(read->synced_at == 20);
  CHECK(read->error == "failed");
  CHECK_FALSE(store.RemoteSyncOf("celeste", "unknown").has_value());

  CHECK(store.PendingRemoteSyncs("primary") == std::vector<std::string>{"celeste", "hades"});
  store::RemoteSync done = primary;
  done.pending = false;
  REQUIRE(store.SetRemoteSync("celeste", done).has_value());
  CHECK(store.PendingRemoteSyncs("primary") == std::vector<std::string>{"hades"});
  CHECK_FALSE(store.RemoteSyncOf("celeste", "primary")->pending);

  REQUIRE(store.Remove("celeste").has_value());
  CHECK(store.RemoteSyncOf("celeste", "primary").has_value());
  REQUIRE(store.Remove("hades", /*forget=*/true).has_value());
  CHECK_FALSE(store.RemoteSyncOf("hades", "primary").has_value());

  REQUIRE(store.ForgetRemoteSyncs("primary").has_value());
  CHECK_FALSE(store.RemoteSyncOf("celeste", "primary").has_value());
  CHECK(store.RemoteSyncOf("celeste", "mirror").has_value());
}

TEST_CASE("removing a Lutris game moved into Mira leaves its slug dropped until forgotten") {
  store::GameStore store(TempFile("games-lutris-dropped.db"));
  store.Load();
  model::Game game = MakeGame("moved", "Moved");
  game.source = "manual";
  game.source_ref = "lutris:some-slug";
  REQUIRE(store.Upsert(game).has_value());
  CHECK_FALSE(store.LutrisDropped("some-slug"));
  REQUIRE(store.Remove("moved").has_value());
  CHECK(store.LutrisDropped("some-slug"));
  REQUIRE(store.ForgetLutrisDropped("some-slug").has_value());
  CHECK_FALSE(store.LutrisDropped("some-slug"));
}

TEST_CASE("a cached statement can be nested, and the cache survives writes and reads") {
  store::Database db;
  REQUIRE(db.Open(TempFile("cached-statements.db")).has_value());
  REQUIRE(db.Exec("CREATE TABLE t(id INTEGER PRIMARY KEY, name TEXT)").has_value());
  for (std::int64_t i = 1; i <= 3; ++i)
    REQUIRE(
        db.RunCached("INSERT INTO t(id, name) VALUES(?, ?)", i, std::format("n{}", i)).has_value());

  constexpr std::string_view kAll = "SELECT id, name FROM t ORDER BY id";
  auto outer = db.Cached(kAll);
  REQUIRE(outer.has_value());
  REQUIRE(outer->Step().value());
  {
    auto inner = db.Cached(kAll);  // the cached one is busy: a one-off prepare
    REQUIRE(inner.has_value());
    int rows = 0;
    while (inner->Step().value()) ++rows;
    CHECK(rows == 3);
  }
  CHECK(outer->Int(0) == 1);
  CHECK(outer->Step().value());
  CHECK(outer->Text(1) == "n2");

  REQUIRE(
      db.RunCached("UPDATE t SET name = ? WHERE id = ?", "renamed", std::int64_t{3}).has_value());
  auto again = db.Cached("SELECT name FROM t WHERE id = ?");
  REQUIRE(again.has_value());
  REQUIRE(again->Bind(1, std::int64_t{3}).Step().value());
  CHECK(again->Text(0) == "renamed");
}
