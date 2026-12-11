#include <doctest.h>
#include <httplib.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <thread>

#include "core/Files.h"
#include "core/Paths.h"
#include "downloads/Links.h"
#include "downloads/Queue.h"
#include "downloads/Service.h"
#include "library/ArchiveExtractor.h"
#include "library/Drives.h"
#include "runner/Exec.h"
#include "support/TestEnv.h"
#include "support/WebServer.h"

using namespace mira;
using namespace mira::downloads;
using test::TempDir;
namespace fs = std::filesystem;

TEST_CASE("Links are told apart, and a host's address and a file's name are read") {
  CHECK(Classify("magnet:?xt=urn:btih:abc") == LinkKind::Torrent);
  CHECK(Classify("https://example.com/game.TORRENT") == LinkKind::Torrent);
  CHECK(IsWebLink("HTTPS://example.com/a"));
  CHECK(IsWebLink("magnet:?xt=urn:btih:abc"));
  CHECK_FALSE(IsWebLink("file:///etc/passwd"));
  CHECK(NameFromDisposition("attachment; filename*=UTF-8''My%20Game.zip") == "My Game.zip");
  CHECK(Classify("https://pixeldrain.com/u/abc123") == LinkKind::Host);
  CHECK(Classify("https://www.mediafire.com/file/abc/game.7z/file") == LinkKind::Host);
  CHECK(Classify("https://example.com/game.7z") == LinkKind::Direct);

  CHECK(MediaFireAddressIn(R"(<a href="https://download123.mediafire.com/x/game.7z">)") ==
        "https://download123.mediafire.com/x/game.7z");
  CHECK(MediaFireAddressIn("<a href=\"https://example.com/x\">").empty());
  CHECK(NameFromDisposition(R"(attachment; filename="Game Part 1.rar")") == "Game Part 1.rar");
  CHECK(NameFromDisposition("inline").empty());
}

TEST_CASE("A link that wraps another is read as the one it wraps") {
  // A URL lengthener's base64, a redirect page's percent-encoding, and one wrapped in the other.
  const std::string mediafire = "https://www.mediafire.com/file/abc/Celeste.zip/file";
  CHECK(Unwrapped("https://namitjain.com/lengthen?data=aHR0cHM6Ly93d3cubWVkaWFmaXJlLmNvbS9maWxlL2Fi"
                  "Yy9DZWxlc3RlLnppcC9maWxl") == mediafire);
  CHECK(Unwrapped("https://out.example/go?to=https%3A%2F%2Fwww.mediafire.com%2Ffile%2Fabc%2F"
                  "Celeste.zip%2Ffile") == mediafire);
  CHECK(Classify("https://out.example/go?x=1&to=https%3A%2F%2Fpixeldrain.com%2Fu%2Fabc") ==
        LinkKind::Host);
  // A file's own link, or one with nothing wrapped in it, is itself.
  const std::string file = "https://cdn.example/Celeste.zip?mirror=https%3A%2F%2Fother.example";
  CHECK(Unwrapped(file) == file);
  CHECK(Unwrapped("https://example.com/get?id=42") == "https://example.com/get?id=42");
  CHECK(HostOf("https://WWW.MediaFire.com/file/x") == "mediafire.com");
  CHECK(IsForwardingHost("www.bit.ly"));
  CHECK_FALSE(IsForwardingHost("mediafire.com"));

  // A shortener redirects to a wrapper around the file; both are followed to it.
  test::WebServer server;
  std::string base;
  server.routes.Get("/s/abc", [&](const httplib::Request&, httplib::Response& res) {
    std::string inner = base + "/Celeste.zip";
    for (std::size_t at; (at = inner.find_first_of(":/")) != std::string::npos;)
      inner.replace(at, 1, inner[at] == ':' ? "%3A" : "%2F");
    res.set_redirect(base + "/out?u=" + inner);
  });
  server.routes.Get("/out", [](const httplib::Request&, httplib::Response& res) {
    res.set_content("<html>leaving</html>", "text/html");
  });
  server.routes.Get("/Celeste.zip", [](const httplib::Request&, httplib::Response& res) {
    res.set_content("zipdata", "application/zip");
  });
  base = server.Start();
  CHECK(FinalAddress(base + "/s/abc") == base + "/Celeste.zip");
  const auto files = Resolve(base + "/s/abc");
  REQUIRE(files);
  REQUIRE(files->size() == 1);
  CHECK(files->front().url == base + "/Celeste.zip");
  CHECK(files->front().name == "Celeste.zip");
  CHECK(files->front().size == 7);
}

TEST_CASE("FindPassword picks the password that opens an archive") {
  const auto seven_zip = runner::SevenZip();
  if (!seven_zip) return;
  const fs::path dir = TempDir("find-password");
  const fs::path file = dir / "game.bin";
  std::ofstream(file) << "the game";
  const auto pack = [&](const std::string& name, std::vector<std::string> options) {
    Command command;
    command.argv = {*seven_zip, "a", "-bso0", (dir / name).string(), file.string()};
    command.argv.insert(command.argv.end(), options.begin(), options.end());
    REQUIRE(runner::RunAndWait(command)->exit_code == 0);
    return dir / name;
  };
  const std::vector<std::string> saved = {"wrong", "sekret"};

  CHECK(*library::FindPassword(pack("open.7z", {}), saved) == std::string());
  CHECK(*library::FindPassword(pack("files.7z", {"-psekret"}), saved) == std::string("sekret"));
  const fs::path names = pack("names.7z", {"-psekret", "-mhe=on"});
  CHECK(*library::FindPassword(names, saved) == std::string("sekret"));
  CHECK_FALSE(library::FindPassword(names, {"wrong"})->has_value());
}

TEST_CASE("Links leading out of an extracted archive are removed") {
  const fs::path dir = TempDir("escaping-links");
  fs::create_directories(dir / "a/b");
  std::ofstream(dir / "file") << "x";
  fs::create_symlink("file", dir / "inside");
  fs::create_symlink("/etc", dir / "absolute");
  fs::create_symlink("../..", dir / "a/b/root");
  fs::create_symlink("a/b/root/..", dir / "chain");
  fs::create_symlink("loop", dir / "loop");

  library::RemoveEscapingLinks(dir);

  const auto present = [&](const char* name) { return fs::is_symlink(dir / name); };
  CHECK(present("inside"));
  CHECK(present("a/b/root"));
  CHECK_FALSE(present("absolute"));
  CHECK_FALSE(present("chain"));
  CHECK_FALSE(present("loop"));
}

TEST_CASE("a file name from a server stays one path part") {
  CHECK(CleanFileName("../../.bashrc", "") == "bashrc");
  CHECK(CleanFileName("C:\\x\\game.7z", "") == "game.7z");
  CHECK(CleanFileName("..", "") == "download");
  CHECK(CleanFileName("", "https://a.example/files/My%20Game.7z?token=1") == "My Game.7z");
  CHECK(CleanFileName("", "https://a.example/") == "download");
}

TEST_CASE("A service's answer is read, and its file paths stay under the download") {
  CHECK(SafeRelativePath("Game/sub/setup.exe") == "Game/sub/setup.exe");
  CHECK(SafeRelativePath("../../etc/./passwd") == "etc/passwd");
  CHECK(SafeRelativePath("/abs\\..\\x.bin") == "abs/x.bin");
  CHECK(SafeRelativePath("..") == "download");

  const auto item = nlohmann::json::parse(R"({
    "download_state": "cached", "download_finished": true, "download_present": true, "progress": 1,
    "files": [{"id": 1, "name": "Game/setup.exe", "size": 5},
              {"id": 0, "name": "Game/data/a.bin", "size": 7}]})");
  const ServiceStatus ready = ParseTorBoxItem(item);
  CHECK(ready.ready);
  CHECK(ready.failure.empty());
  REQUIRE(ready.files.size() == 2);
  CHECK(ready.files[0].id == "1");
  CHECK(ready.files[0].path == "setup.exe");
  CHECK(ready.files[1].path == "data/a.bin");

  const ServiceStatus partial = ParseTorBoxItem(nlohmann::json::parse(
      R"({"download_state": "downloading", "download_finished": false, "progress": 0.25,
          "error": null})"));
  CHECK_FALSE(partial.ready);
  CHECK(partial.progress == 0.25);
  CHECK(partial.failure.empty());
  CHECK_FALSE(ParseTorBoxItem(nlohmann::json{{"download_state", "expired"}}).failure.empty());
}

TEST_CASE("The same file from two hosts is one file with mirrors") {
  const auto file = [](const char* url, const char* name, std::int64_t size) {
    return QueuedFile{.url = url,
                      .name = name,
                      .source = "",
                      .gid = "",
                      .status = {.state = "", .total = size, .done = 0, .speed = 0, .error = ""}};
  };
  const auto merged =
      MergeMirrors({file("https://a/x", "game.7z", 5), file("https://b/x", "game.7z", 5),
                    file("https://c/x", "game.7z", 0), file("https://a/x2", "game.7z", 5),
                    file("https://d/y", "game.7z", 9), file("https://e/z", "other.bin", 1)});
  REQUIRE(merged.size() == 4);
  CHECK(merged[0].mirrors == std::vector<std::string>{"https://b/x", "https://c/x"});
  CHECK(merged[1].name == "game (2).7z");  // same host as the first: another file
  CHECK(merged[2].name == "game (3).7z");
  CHECK(merged[3].name == "other.bin");
}

TEST_CASE(
    "Folder settings left empty live in the default Mira folder, and downloads guess names and "
    "read mounts") {
  test::TestEnv env("mira-folder-parts");
  const fs::path home = paths::Home() / "Mira";
  const fs::path drive = env.dir / "drive" / "Mira";
  REQUIRE(env.config.Set("mira_folders", nlohmann::json::array({"~/Mira", drive.string()})));
  REQUIRE(env.config.Set("default_mira_folder", drive.string()));
  for (const char* key : {"prefix_root", "gog.install_root", "emulators.roms_root"})
    REQUIRE(env.config.Reset(key));
  CHECK(env.config.GetPath("prefix_root") == drive / "prefixes");
  CHECK(env.config.GetPath("gog.install_root") == drive / "Games" / "GOG");
  CHECK(env.config.GetPath("emulators.roms_root") == drive / "Roms");
  // A GOG game installed while the home folder's Mira folder was the default is still GOG's.
  const std::vector<fs::path> gog = config::PathsOf(env.config, "gog.install_root");
  CHECK(std::ranges::contains(gog, home / "Games" / "GOG"));
  CHECK(std::ranges::contains(gog, drive / "Games" / "GOG"));

  const fs::path mine = env.dir / "my-gog";
  REQUIRE(env.config.Set("gog.install_root", mine.string()));
  CHECK(env.config.GetPath("gog.install_root") == mine);
  CHECK(config::PathsOf(env.config, "gog.install_root") == std::vector{mine});

  REQUIRE(env.config.Set("mira_folders", nlohmann::json::array({drive.string() + "/", "~/Mira"})));
  REQUIRE(env.config.Reset("default_mira_folder"));
  CHECK(config::DefaultMiraFolder(env.config) == home);
  REQUIRE(env.config.Set("default_mira_folder", drive.string()));
  CHECK(config::IsMiraFolder(env.config, drive));
  CHECK(config::DefaultMiraFolder(env.config) == drive);

  CHECK(GuessGameName("Some_Game.part01.rar") == "Some Game");
  CHECK(GuessGameName("Some.Game.7z.001") == "Some Game");
  CHECK(GuessGameName("Hollow_Knight_v1.5.78-GOG.zip") == "Hollow Knight");
  Queue queue(env.config, env.games, env.events);
  const auto elsewhere = queue.Add("", {"https://127.0.0.1:9/a.zip"}, "", "/nowhere");
  REQUIRE_FALSE(elsewhere);
  CHECK(elsewhere.error().code == "invalid_folder");

  const auto mounts = library::ParseMounts(
      "/dev/sda1 /mnt/My\\040Games ntfs3 rw,relatime 0 0\n/dev/sdb1 /mnt/old ext4 ro 0 0\n");
  REQUIRE(mounts.size() == 2);
  CHECK(mounts[0].path == "/mnt/My Games");
  CHECK_FALSE(mounts[0].read_only);
  CHECK(mounts[1].read_only);
}

TEST_CASE(
    "A restarted download extracts what is on disk, and a failed extraction downloads again") {
  test::TestEnv env("downloads-extracting");
  const auto shm = test::OtherDiskDir("downloads-extracting");
  if (!test::Has(shm.has_value(), "/dev/shm")) return;
  const bool have_7z = test::Has(runner::FindOnPath("7z").has_value(), "7z");
  const auto work = [&](const std::string& id) { return *shm / ".mira-downloads" / id; };
  const auto saved = [&](const char* id, const char* name) {
    return nlohmann::json{{"id", id},
                          {"name", name},
                          {"folder", shm->string()},
                          {"state", "extracting"},
                          {"links", nlohmann::json::array()}};
  };
  nlohmann::json items = nlohmann::json::array();
  // Moved on before the restart: nothing left to extract.
  items.push_back(saved("gone", "Gone"));
  // Loose files, and the Mira folder on another disk than the work folder.
  items.push_back(saved("loose", "Loose Pack"));
  test::Touch(work("loose") / "a.bin", "a");
  test::Touch(work("loose") / "b.bin", "b");
  if (have_7z) {
    const auto pack = [&](const fs::path& archive, const std::vector<fs::path>& from) {
      Command pack;
      pack.argv = {"7z", "a", archive.string()};
      for (const fs::path& path : from) pack.argv.push_back(path.string());
      REQUIRE(runner::RunAndWait(pack)->exit_code == 0);
    };
    items.push_back(saved("bad", "Bad"));
    test::Touch(work("bad") / "bad.zip", "not an archive at all");
    // A torrent's pieces were checked, so its failed extraction keeps the files.
    items.push_back(saved("torrent", "Torrent"));
    items.back()["links"] = nlohmann::json::array({"magnet:?xt=urn:btih:0123456789abcdef"});
    test::Touch(work("torrent") / "bad.zip", "not an archive at all");
    // A locked archive waits for its password.
    items.push_back(saved("locked", "Locked"));
    const fs::path secret = test::TempDir("downloads-locked-src");
    test::Touch(secret / "secret.txt", "inside");
    REQUIRE(fs::create_directories(work("locked")));
    {
      Command lock;
      lock.argv = {"7z", "a", "-psesame", (work("locked") / "locked.7z").string(),
                   (secret / "secret.txt").string()};
      REQUIRE(runner::RunAndWait(lock)->exit_code == 0);
    }
    // A loose file named like one in the archive is kept beside it.
    items.push_back(saved("same", "Same Name"));
    const fs::path src = test::TempDir("downloads-same-src");
    test::Touch(src / "x.txt", "inside");
    REQUIRE(fs::create_directories(work("same")));
    pack(work("same") / "x.zip", {src / "x.txt"});
    test::Touch(work("same") / "x.txt", "loose");
    // An archive of the game's folder, with a release's .nfo beside it, is that folder.
    items.push_back(saved("nested", "Pine Hollow"));
    // Packed twice under its name, too.
    const fs::path game = test::TempDir("downloads-nested-src") / "Pine Hollow";
    test::Touch(game / "Pine Hollow" / "game.exe", "MZ");
    REQUIRE(fs::create_directories(work("nested")));
    pack(work("nested") / "pine.zip", {game});
    test::Touch(work("nested") / "release.nfo", "nfo");
    // A service's zip of a release's single archive is extracted through to the game; one with
    // anything beside that archive is left as it came out.
    const fs::path wrapped = test::TempDir("downloads-wrapped-src");
    test::Touch(wrapped / "Hollow Knight" / "hollow_knight.exe", "MZ");
    pack(wrapped / "release.7z", {wrapped / "Hollow Knight"});
    test::Touch(wrapped / "readme.txt", "read me");
    items.push_back(saved("wrapped", "Hollow Knight"));
    REQUIRE(fs::create_directories(work("wrapped")));
    pack(work("wrapped") / "wrapped.zip", {wrapped / "release.7z"});
    items.push_back(saved("beside", "Balatro"));
    REQUIRE(fs::create_directories(work("beside")));
    pack(work("beside") / "beside.zip", {wrapped / "release.7z", wrapped / "readme.txt"});
    // A PC game's disc is opened like an archive; a console's stays whole for its emulator.
    {
      const fs::path pc = test::TempDir("downloads-pc-disc");
      test::Touch(pc / "SETUP.EXE", "MZ");
      test::Touch(pc / "AUTORUN.INF", "[autorun]");
      test::Touch(pc / "DATA" / "GAME.CAB", "cab");
      items.push_back(saved("pc_disc", "Celeste"));
      REQUIRE(fs::create_directories(work("pc_disc")));
      test::WriteIso(work("pc_disc") / "celeste.iso", pc);
      const fs::path console = test::TempDir("downloads-console-disc");
      test::Touch(console / "SYSTEM.CNF", "BOOT2 = cdrom0:\\SLUS_000.00;1");
      test::Touch(console / "SLUS_000.00", "elf");
      items.push_back(saved("console_disc", "Satisfactory"));
      REQUIRE(fs::create_directories(work("console_disc")));
      test::WriteIso(work("console_disc") / "console.iso", console);
    }
    // Placed just before the restart: only its archive is left to keep.
    items.push_back(saved("placed", "Placed"));
    test::Touch(work("placed") / "placed.zip", "not opened again");
    test::Touch(work("placed") / ".placed", "");
  }
  REQUIRE(env.games.SetSecret("downloads.queue", items.dump()));
  // An archive kept from an earlier download of the same name stays.
  REQUIRE(env.config.Set("downloads.keep_archives", true));
  const fs::path kept = paths::Home() / "Mira" / "Archives" / "Same Name";
  test::Touch(kept / "x.zip", "earlier");

  const fs::path games = env.dir / "Games";
  REQUIRE(env.config.Set("other_folders", nlohmann::json::array({games.string()})));
  Queue queue(env.config, env.games, env.events);
  queue.Start();
  const auto state = [&](const std::string& id) -> std::string {
    for (const auto& item : queue.List())
      if (item["id"] == id) return item["state"];
    return "";
  };
  const fs::path home = paths::Home() / "Mira";
  CHECK(state("gone").empty());
  CHECK(test::WaitUntil([&] { return state("loose") == "done"; }));
  CHECK(fs::exists(home / "Loose Pack" / "a.bin"));
  CHECK(fs::exists(home / "Loose Pack" / "b.bin"));
  if (!have_7z) return;
  CHECK(test::WaitUntil([&] { return state("bad") == "failed" && state("same") == "done"; }));
  CHECK_FALSE(fs::exists(work("bad")));
  CHECK(test::WaitUntil([&] { return state("torrent") == "failed"; }));
  CHECK(fs::exists(work("torrent") / "bad.zip"));
  CHECK(test::WaitUntil([&] { return state("locked") == "password"; }));
  // Extracting, a download can't be removed; a wrong password asks again, the right one opens it.
  REQUIRE(queue.SubmitPassword("locked", "wrong").has_value());
  const auto busy = queue.Remove("locked");
  REQUIRE_FALSE(busy.has_value());
  CHECK(busy.error().code == "download_busy");
  CHECK(test::WaitUntil([&] {
    const auto item = queue.Get("locked");
    return item && (*item)["state"] == "password" && item->contains("error") &&
           (*item)["error"]["code"] == "wrong_password";
  }));
  REQUIRE(queue.SubmitPassword("locked", "sesame").has_value());
  CHECK(test::WaitUntil([&] { return state("locked") == "done"; }));
  CHECK(fs::exists(home / "Locked" / "secret.txt"));
  size_t files = 0;
  for (const auto& entry : fs::recursive_directory_iterator(home / "Same Name"))
    files += entry.is_regular_file();
  CHECK(files == 2);
  CHECK(files::ReadFile(kept / "x.zip") == "earlier");
  CHECK(test::WaitUntil([&] { return state("nested") == "done"; }));
  CHECK(fs::exists(games / "Pine Hollow" / "game.exe"));
  CHECK(fs::exists(games / "Pine Hollow" / "release.nfo"));
  CHECK(test::WaitUntil([&] { return state("wrapped") == "done" && state("beside") == "done"; }));
  CHECK(fs::exists(games / "Hollow Knight" / "hollow_knight.exe"));
  CHECK(fs::exists(home / "Balatro" / "release.7z"));
  CHECK(fs::exists(home / "Balatro" / "readme.txt"));
  CHECK(test::WaitUntil(
      [&] { return state("pc_disc") == "done" && state("console_disc") == "done"; }));
  CHECK(files::ReadFile(games / "Celeste" / "DATA" / "GAME.CAB") == "cab");
  CHECK(fs::exists(games / "Celeste" / "SETUP.EXE"));
  CHECK(fs::exists(home / "console.iso"));
  CHECK(test::WaitUntil([&] { return state("placed") == "done"; }));
  CHECK_FALSE(fs::exists(games / "Placed"));
  CHECK(fs::exists(home / "Archives" / "Placed" / "placed.zip"));
  CHECK_FALSE(fs::exists(work("placed")));
  CHECK(std::distance(fs::directory_iterator(kept), fs::directory_iterator()) == 2);
}

TEST_CASE("A store install takes the first mirror that works and goes into its own folder") {
  test::TestEnv env("downloads-into");
  if (!test::Has(runner::FindOnPath("aria2c").has_value(), "aria2c")) return;
  if (!test::Has(runner::FindOnPath("7z").has_value(), "7z")) return;
  const auto pack = [](const fs::path& folder, const fs::path& archive) {
    Command command;
    command.argv = {"7z", "a", archive.string(), (folder / "*").string()};
    REQUIRE(runner::RunAndWait(command)->exit_code == 0);
  };
  const fs::path src = TempDir("downloads-into-src");
  test::Touch(src / "v1" / "Celeste" / "Celeste.x86_64", "one");
  test::Touch(src / "v1" / "Celeste" / "old-only.dat", "kept");
  pack(src / "v1", src / "v1.zip");
  test::Touch(src / "v2" / "Celeste" / "Celeste.x86_64", "two");
  test::Touch(src / "v2" / "Celeste" / "Content" / "farewell.bin", "new");
  pack(src / "v2", src / "v2.zip");

  test::WebServer server;
  server.routes.Get("/page", [](const httplib::Request&, httplib::Response& res) {
    res.set_content("<html>a host's page</html>", "text/html");
  });
  server.routes.Get(R"(/(v\d)\.zip)", [&](const httplib::Request& req, httplib::Response& res) {
    res.set_content(*files::ReadFile(src / (req.matches[1].str() + ".zip")), "application/zip");
  });
  const std::string base = server.Start();

  Queue queue(env.config, env.games, env.events);
  queue.Start();
  const auto finished = [&](const nlohmann::json& added) {
    std::optional<nlohmann::json> last;
    test::WaitUntil(
        [&] {
          last = queue.Get(added["id"]);
          return last && ((*last)["state"] == "done" || (*last)["state"] == "failed");
        },
        std::chrono::seconds(30));
    return last.value_or(nlohmann::json::object());
  };
  const fs::path target = env.dir / "Itch" / "Celeste";

  // A page Mira can't read is passed over for the next link.
  const auto first = queue.AddInto("Celeste", {base + "/page", base + "/v1.zip"}, "itch-1", target);
  REQUIRE(first);
  const auto done = finished(*first);
  CHECK(done["state"] == "done");
  // Still lists the file it got.
  REQUIRE(done["files"].size() == 1);
  CHECK(done["files"][0]["name"] == "v1.zip");
  CHECK(files::ReadFile(target / "Celeste.x86_64") == "one");
  test::Touch(target / "saves" / "slot1.save", "progress");

  // An update goes over it: changed files replaced, the rest left as they were.
  const auto update = queue.AddInto("Celeste", {base + "/v2.zip"}, "itch-1", target);
  REQUIRE(update);
  CHECK(finished(*update)["state"] == "done");
  CHECK(files::ReadFile(target / "Celeste.x86_64") == "two");
  CHECK(files::ReadFile(target / "old-only.dat") == "kept");
  CHECK(files::ReadFile(target / "Content" / "farewell.bin") == "new");
  CHECK(files::ReadFile(target / "saves" / "slot1.save") == "progress");

  // No link works: the error names where it looked, and offers the game's page.
  const std::string page = "https://example.itch.io/celeste";
  const auto none =
      queue.AddInto("Celeste", {base + "/page"}, "itch-1", env.dir / "Itch" / "Other", page);
  REQUIRE(none);
  const nlohmann::json failed = finished(*none);
  CHECK(failed["state"] == "failed");
  CHECK(failed["error"]["code"] == "mirrors_failed");
  CHECK(failed["error"]["message"].get<std::string>().find("127.0.0.1") != std::string::npos);
  CHECK(failed["error"]["fix"] == nlohmann::json{{"kind", "link"}, {"target", page}});
}

TEST_CASE("Pixeldrain's daily limit is said up front, and file host links can go through TorBox") {
  using namespace std::chrono_literals;
  test::TestEnv env("downloads-hosts");
  if (!test::Has(runner::FindOnPath("aria2c").has_value(), "aria2c")) return;
  if (!test::Has(runner::FindOnPath("7z").has_value(), "7z")) return;
  const fs::path src = TempDir("downloads-hosts-src");
  test::Touch(src / "Balatro" / "Balatro.x86_64", "game");
  Command pack;
  pack.argv = {"7z", "a", (src / "game.zip").string(), (src / "Balatro").string()};
  REQUIRE(runner::RunAndWait(pack)->exit_code == 0);
  const std::string zip = *files::ReadFile(src / "game.zip");

  // Pixeldrain's API, with 10 bytes of today's allowance left, and TorBox's.
  test::WebServer server;
  const auto send_zip = [&](const httplib::Request&, httplib::Response& res) {
    res.set_content(zip, "application/zip");
  };
  server.routes.Get("/pd/file/abc/info", [&](const httplib::Request&, httplib::Response& res) {
    res.set_content(nlohmann::json{{"name", "game.zip"}, {"size", zip.size()}}.dump(),
                    "application/json");
  });
  std::atomic<bool> hold = false;  // Pixeldrain's file waits while set, keeping it downloading
  server.routes.Get("/pd/file/abc", [&](const httplib::Request& req, httplib::Response& res) {
    const auto give_up = std::chrono::steady_clock::now() + 10s;
    while (hold && std::chrono::steady_clock::now() < give_up) std::this_thread::sleep_for(10ms);
    send_zip(req, res);
  });
  server.routes.Get("/pd/misc/rate_limits", [&](const httplib::Request&, httplib::Response& res) {
    const nlohmann::json limits = {{"transfer_limit", 6000000000},
                                   {"transfer_limit_used", 6000000000 - 10}};
    res.set_content(limits.dump(), "application/json");
  });
  std::vector<std::string> torbox_asked;  // each link TorBox was asked for, "cached:" when only
                                          // if it had it ready
  std::string base;
  server.routes.Post(
      "/tb/webdl/createwebdownload", [&](const httplib::Request& req, httplib::Response& res) {
        const bool cached_only = req.has_param("add_only_if_cached");
        torbox_asked.push_back((cached_only ? "cached:" : "") + req.get_param_value("link"));
        const nlohmann::json answer =
            cached_only ? nlohmann::json{{"success", false}, {"error", "DOWNLOAD_NOT_CACHED"}}
                        : nlohmann::json{{"success", true}, {"data", {{"webdownload_id", 5}}}};
        res.set_content(answer.dump(), "application/json");
      });
  server.routes.Get("/tb/webdl/mylist", [&](const httplib::Request&, httplib::Response& res) {
    const nlohmann::json item = {
        {"download_finished", true},
        {"download_present", true},
        {"progress", 1},
        {"files", {{{"id", 0}, {"name", "game.zip"}, {"size", zip.size()}}}}};
    res.set_content(nlohmann::json{{"success", true}, {"data", item}}.dump(), "application/json");
  });
  server.routes.Get("/tb/webdl/requestdl", [&](const httplib::Request&, httplib::Response& res) {
    res.set_content(nlohmann::json{{"success", true}, {"data", base + "/tb-file/game.zip"}}.dump(),
                    "application/json");
  });
  server.routes.Get("/tb-file/game.zip", send_zip);
  base = server.Start();
  const test::EnvVar pixeldrain("MIRA_PIXELDRAIN_API_URL", (base + "/pd").c_str());
  const test::EnvVar torbox("MIRA_TORBOX_API_URL", (base + "/tb").c_str());
  const std::string link = "https://pixeldrain.com/u/abc";

  Queue queue(env.config, env.games, env.events);
  queue.Start();
  const auto add = [&](const char* folder) -> std::string {
    const auto added = queue.AddInto("Balatro", {link}, "itch-9", env.dir / folder);
    REQUIRE(added);
    return (*added)["id"];
  };
  const auto finish = [&](const std::string& id, const char* folder) {
    std::optional<nlohmann::json> last;
    test::WaitUntil(
        [&] {
          last = queue.Get(id);
          return last && ((*last)["state"] == "done" || (*last)["state"] == "failed");
        },
        30s);
    REQUIRE(last);
    CHECK((*last)["state"] == "done");
    CHECK(files::ReadFile(env.dir / folder / "Balatro.x86_64") == "game");
    return *last;
  };
  const auto install = [&](const char* folder) { return finish(add(folder), folder); };

  // Without TorBox the limit is said, with nothing to do about it but wait.
  auto done = install("a");
  CHECK(done["note"]["code"] == "host_daily_limit");
  CHECK_FALSE(done["note"].contains("fix"));
  CHECK(torbox_asked.empty());

  // With TorBox, TorBox is only asked whether it has the file ready, and the download can be sent
  // through it, which gets it without the limit.
  REQUIRE(env.config.Set("downloads.torbox_key", "key"));
  hold = true;
  const std::string id = add("b");
  std::optional<nlohmann::json> seen;
  test::WaitUntil(
      [&] {
        seen = queue.Get(id);
        return seen && seen->contains("note");
      },
      30s);
  REQUIRE(seen);
  REQUIRE(seen->contains("note"));
  CHECK((*seen)["note"]["fix"] ==
        nlohmann::json{{"kind", "download"}, {"target", id}, {"step", "service"}});
  CHECK(torbox_asked == std::vector<std::string>{"cached:" + link});
  REQUIRE(queue.UseService(id));
  hold = false;
  done = finish(id, "b");
  CHECK_FALSE(done.contains("note"));
  CHECK(torbox_asked.back() == link);
  CHECK(torbox_asked.size() == 2);

  // With the switch on, TorBox fetches it from the start.
  REQUIRE(env.config.Set("downloads.torbox_for_hosts", true));
  done = install("c");
  CHECK_FALSE(done.contains("note"));
  CHECK(torbox_asked.back() == link);
}

TEST_CASE("A queued download is listed as a shared progress record") {
  test::TestEnv env("downloads-operation");
  Queue queue(env.config, env.games, env.events);
  REQUIRE(queue.AddInto("Celeste", {"https://example.com/a.zip"}, "itch-1",
                        env.dir / "Itch" / "Celeste"));
  const std::vector<Operation> running = queue.Running();
  REQUIRE(running.size() == 1);
  CHECK(running[0].kind == "download");
  CHECK(running[0].game_id == "itch-1");
  // Its own stage (resolving the link) shows as the shared "running".
  CHECK((running[0].state == "queued" || running[0].state == "running"));
  CHECK(running[0].unit == "bytes");
  CHECK(running[0].cancellable);
}

TEST_CASE("A download can be renamed and sent to another library folder, but not anywhere") {
  test::TestEnv env("downloads-edit");
  Queue queue(env.config, env.games, env.events);
  const auto added = queue.Add("", {"https://example.com/a.zip"}, "");
  REQUIRE(added);
  const std::string id = (*added)["id"];
  const fs::path games = env.dir / "Games";
  fs::create_directories(games / "Mine");
  REQUIRE(env.config.Set("other_folders", nlohmann::json::array({games.string()})));

  REQUIRE(queue.Edit(id, "Celeste", (games / "Mine").string()));
  const auto shown = queue.Get(id);
  REQUIRE(shown);
  CHECK((*shown)["name"] == "Celeste");
  CHECK((*shown)["destination"] == (games / "Mine").string());
  CHECK(queue.Edit(id, std::nullopt, "/etc").error().code == "invalid_destination");
  CHECK(queue.Edit(id, "  ", std::nullopt).error().code == "invalid_name");
  // Back to the usual.
  REQUIRE(queue.Edit(id, std::nullopt, ""));
  CHECK((*queue.Get(id))["destination"] == "");
}

TEST_CASE("Removing a game cancels its unfinished downloads") {
  test::TestEnv env("downloads-cancel");
  Queue queue(env.config, env.games, env.events);  // not started: downloads stay queued
  const auto mine = queue.AddInto("Celeste", {"https://example.com/a.zip"}, "itch-1",
                                  env.dir / "Itch" / "Celeste");
  const auto other =
      queue.AddInto("Hades", {"https://example.com/b.zip"}, "itch-2", env.dir / "Itch" / "Hades");
  REQUIRE(mine);
  REQUIRE(other);
  queue.CancelForGame("itch-1");
  CHECK_FALSE(queue.Get((*mine)["id"]));
  CHECK(queue.Get((*other)["id"]));
}
