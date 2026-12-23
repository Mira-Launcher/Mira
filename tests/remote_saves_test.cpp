#include <doctest.h>

#include <chrono>
#include <filesystem>
#include <format>
#include <future>
#include <map>

#include "config/Config.h"
#include "core/Files.h"
#include "saves/Backups.h"
#include "saves/remote/Apply.h"
#include "saves/remote/Rclone.h"
#include "saves/remote/RemoteConfig.h"
#include "saves/remote/RemoteSync.h"
#include "saves/remote/Revisions.h"
#include "support/LiveServer.h"
#include "support/TestEnv.h"

using namespace mira;
namespace fs = std::filesystem;

TEST_CASE("rclone counts from 1.76 and is found from the setting, then PATH, when new enough") {
  CHECK(saves::remote::NewEnough("rclone v1.76.0\n- os/version: linux"));
  CHECK(saves::remote::NewEnough("v1.77.2"));
  CHECK(saves::remote::NewEnough("v2.0.0"));
  CHECK_FALSE(saves::remote::NewEnough("v1.60.1-DEV"));
  CHECK_FALSE(saves::remote::NewEnough("v1.75.9"));
  CHECK_FALSE(saves::remote::NewEnough(""));
  CHECK_FALSE(saves::remote::NewEnough("rclone unknown"));

  const fs::path dir = test::TempDir("remote-saves-rclone");
  config::Config config(dir / "settings.toml");
  config.Load();
  test::Isolate(config);

  const fs::path fresh = dir / "fresh" / "rclone";
  test::Touch(fresh, "#!/bin/sh\necho 'rclone v1.76.0'\n", true);
  REQUIRE(config.Set("saves.rclone_bin", fresh.string()));
  const runner::ToolStatus found = saves::remote::DetectRclone(config);
  CHECK(found.installed);
  CHECK(found.source == "override");

  const fs::path old = dir / "old" / "rclone";
  test::Touch(old, "#!/bin/sh\necho 'rclone v1.60.1-DEV'\n", true);
  REQUIRE(config.Set("saves.rclone_bin", old.string()));
  CHECK_FALSE(saves::remote::DetectRclone(config).installed);

  REQUIRE(config.Set("saves.rclone_bin", ""));
  const test::PathPrepend path(dir / "old");
  CHECK_FALSE(saves::remote::DetectRclone(config).installed);
}

namespace {

using saves::remote::Revision;
using saves::remote::RevisionFile;

const std::string kSum(64, 'a');

// An rclone whose remote "box:" is a folder; with <dir>/offline present it can't be reached, with
// <dir>/nofiles no saves can be downloaded, with <dir>/hold an upload waits for it to go, and
// <dir>/meanwhile is a script run during a download.
void UseFakeRclone(config::Config& config, const fs::path& dir) {
  const fs::path script = dir / "bin" / "rclone";
  test::Touch(script,
              std::format(R"sh(#!/bin/sh
[ "$1" = "--version" ] && {{ echo 'rclone v1.76.0'; exit 0; }}
echo "$* [$RCLONE_CONFIG]" >> '{0}/calls'
case "$*" in *" obscure -") pw="$(cat)"; echo "obscured_${{#pw}}"; exit 0 ;; esac
[ -e '{0}/offline' ] && exit 5
at() {{ case "$1" in box:*|primary:*) echo "{0}/box/${{1#*:}}" ;; mirror:*) echo "{0}/mirror/${{1#*:}}" ;; *) echo "$1" ;; esac; }}
case "$*" in *--files-from-raw*--max-size*) exit 1 ;; esac  # as rclone does
case "$*" in *--files-from-raw*) [ -e '{0}/nofiles' ] && exit 5; [ -e '{0}/meanwhile' ] && . '{0}/meanwhile' ;; esac
[ "$1" = copy ] && case "$3" in box:*|primary:*) while [ -e '{0}/hold' ]; do sleep 0.05; done ;; esac
from="$(at "$2")"
case "$1" in
  copy)
    to="$(at "$3")"; [ -d "$from" ] || exit 3; mkdir -p "$to"
    if [ "$4" = "--include" ]; then
      shift 3; wanted=" "
      while [ "$1" = "--include" ]; do wanted="$wanted${{2#/}} "; shift 2; done
      for m in "$from"/*/manifest.json; do
        [ -f "$m" ] || continue
        name="$(basename "$(dirname "$m")")"
        case "$wanted" in *" */manifest.json "*|*" $name/manifest.json "*) ;; *) continue ;; esac
        mkdir -p "$to/$name"; cp "$m" "$to/$name/"
      done
    else cp -Rp "$from/." "$to/"; fi ;;
  copyto) to="$(at "$3")"; mkdir -p "$(dirname "$to")"; cp "$from" "$to" ;;
  deletefile) rm "$from" 2>/dev/null || exit 4 ;;
  purge) [ -d "$from" ] || exit 3; rm -r "$from" ;;
  lsf) [ -d "$from" ] || exit 3
    case "$*" in *--recursive*) cd "$from"; for d in */ */*/; do [ -d "$d" ] && echo "$d"; done; exit 0 ;; esac
    for d in "$from"/*/; do [ -d "$d" ] && echo "$(basename "$d")/"; done ;;
esac
)sh",
                          dir.string()),
              true);
  REQUIRE(config.Set("saves.rclone_bin", script.string()));
}

}  // namespace

TEST_CASE("a manifest from a remote is refused unless every path in it is safe") {
  const Revision good{.id = "r1", .files = {{"prefix_user", "Saves/a.sav", 3, 1, kSum}}};
  const auto parse = [&](const auto& change) {
    Revision revision = good;
    change(revision);
    return saves::remote::ParseManifest(saves::remote::ManifestJson(revision).dump(), "r1");
  };
  const auto read = parse([](Revision&) {});
  REQUIRE(read);
  CHECK(read->files == good.files);
  for (const char* path : {"../x", "/etc/passwd", "a/../../x", "a//b", "", "a/.", "a\nb"}) {
    CAPTURE(path);
    CHECK_FALSE(parse([&](Revision& r) { r.files[0].path = path; }));
  }
  CHECK_FALSE(parse([](Revision& r) { r.files[0].root = ".."; }));
  CHECK_FALSE(parse([](Revision& r) { r.files[0].sha256 = "none"; }));
  CHECK_FALSE(parse([](Revision& r) { r.id = "r2"; }));
  CHECK_FALSE(parse([](Revision& r) { r.parents = {"../r0"}; }));
  CHECK_FALSE(
      parse([](Revision& r) { r.files.push_back({"prefix_user", "saves/A.SAV", 3, 1, kSum}); }));
  CHECK_FALSE(parse(
      [](Revision& r) { r.files.push_back({"prefix_user", "Saves/a.sav/inner", 3, 1, kSum}); }));
  CHECK_FALSE(saves::remote::ParseManifest("not json", "r1"));
}

TEST_CASE("two uploads from one revision are two leaves, and only a single leaf is pruned under") {
  std::vector<Revision> all = {{.id = "a", .taken_at = 9},
                               {.id = "b", .parents = {"a"}, .taken_at = 2},
                               {.id = "c", .parents = {"b"}, .taken_at = 1}};
  REQUIRE(saves::remote::Leaves(all).size() == 1);
  CHECK(saves::remote::Leaves(all)[0].id == "c");
  CHECK(saves::remote::Prunable(all, 2) == std::vector<std::string>{"a"});
  CHECK(saves::remote::Prunable(all, 0) == std::vector<std::string>{"a", "b"});

  all.push_back({.id = "d", .parents = {"b"}, .taken_at = 3});
  CHECK(saves::remote::Leaves(all).size() == 2);
  CHECK(saves::remote::Prunable(all, 1).empty());
  all.push_back({.id = "e", .parents = {"c", "d"}, .taken_at = 4});
  CHECK(saves::remote::Leaves(all).size() == 1);
}

TEST_CASE("a revision goes to the remote and back, and a damaged or unfinished one is refused") {
  const fs::path dir = test::TempDir("remote-revisions");
  config::Config config(dir / "settings.toml");
  config.Load();
  test::Isolate(config);
  UseFakeRclone(config, dir);
  const test::EnvVar inherited("RCLONE_CONFIG", "/elsewhere");
  const saves::remote::Remote remote{
      .config_file = dir / "rclone.conf", .root = "box:", .ca_file = {}};

  auto none = saves::remote::ListRevisions(config, remote, "gog-1");
  REQUIRE(none);
  CHECK(none->empty());

  const fs::path staged = dir / "up";
  test::Touch(staged / "files/prefix_user/Saves/a b.sav", "save");
  const auto sums = saves::remote::Sha256({staged / "files/prefix_user/Saves/a b.sav"});
  REQUIRE(sums);
  const Revision revision{.id = saves::remote::NewRevisionId(1'800'000'000),
                          .device_name = "desk",
                          .files = {{"prefix_user", "Saves/a b.sav", 4, 1, (*sums)[0]}}};
  REQUIRE(saves::remote::UploadRevision(config, remote, "gog-1", revision, staged));
  test::Touch(dir / "box/mira-saves/v1/gog-1/unfinished/files/home/x", "half");

  const auto listed = saves::remote::ListRevisions(config, remote, "gog-1");
  REQUIRE(listed);
  REQUIRE(listed->size() == 1);
  CHECK(saves::remote::SameFiles((*listed)[0].files, revision.files));
  fs::create_directories(dir / "down");
  REQUIRE(saves::remote::DownloadRevision(config, remote, "gog-1", (*listed)[0], dir / "down"));
  CHECK(files::ReadFile(dir / "down/files/prefix_user/Saves/a b.sav") == "save");
  CHECK(files::ReadFile(dir / "calls")->find("/elsewhere") == std::string::npos);

  test::Touch(dir / "box/mira-saves/v1/gog-1" / revision.id / "files/prefix_user/Saves/a b.sav",
              "evil");
  fs::create_directories(dir / "bad");
  const auto damaged =
      saves::remote::DownloadRevision(config, remote, "gog-1", revision, dir / "bad");
  REQUIRE_FALSE(damaged);
  CHECK(damaged.error().code == "remote_damaged");

  REQUIRE(saves::remote::DeleteRevision(config, remote, "gog-1", revision.id));
  CHECK(saves::remote::ListRevisions(config, remote, "gog-1")->empty());
  CHECK_FALSE(saves::remote::ListRevisions(config, remote, "../gog-1"));
  test::Touch(dir / "offline");
  const auto offline = saves::remote::ListRevisions(config, remote, "gog-1");
  REQUIRE_FALSE(offline);
  CHECK(offline.error().code == "remote_offline");
}

TEST_CASE("a remote request is checked before anything is stored") {
  using Values = std::map<std::string, std::string>;
  const fs::path dir = test::TempDir("remote-config-check");
  test::Touch(dir / "key", "key");
  test::Touch(dir / "known_hosts", "host");
  const std::string key = (dir / "key").string();
  const std::string known = (dir / "known_hosts").string();
  const auto make = [](std::string provider, Values values, std::string folder = "saves") {
    return saves::remote::RemoteRequest{.slot = "primary",
                                        .provider = std::move(provider),
                                        .name = "Home",
                                        .folder = std::move(folder),
                                        .ca_file = {},
                                        .values = std::move(values)};
  };
  const auto with = [](Values base, const char* key, std::string value) {
    base[key] = std::move(value);
    return base;
  };
  const Values dav = {
      {"url", "https://dav.example.com/remote.php"}, {"user", "me"}, {"password", "secret"}};
  const Values sftp = {{"host", "nas.example.com"},
                       {"port", "2222"},
                       {"user", "me"},
                       {"key_file", key},
                       {"known_hosts_file", known}};
  const Values s3 = {{"endpoint", "https://s3.example.com"},
                     {"region", "eu"},
                     {"access_key_id", "AK"},
                     {"secret_access_key", "SK"}};

  CHECK(saves::remote::CheckRequest(make("webdav", dav)));
  CHECK(saves::remote::CheckRequest(make("sftp", sftp)));
  CHECK(saves::remote::CheckRequest(make("s3", s3, "bucket/saves")));
  CHECK(saves::remote::CheckRequest(make("webdav", with(dav, "url", "HTTPS://dav.example.com"))));

  CHECK_FALSE(
      saves::remote::CheckRequest(make("webdav", with(dav, "url", "http://dav.example.com"))));
  CHECK_FALSE(
      saves::remote::CheckRequest(make("webdav", with(dav, "url", "https://me@dav.example.com"))));
  CHECK_FALSE(saves::remote::CheckRequest(make("webdav", with(dav, "user", "me\nx"))));
  CHECK_FALSE(
      saves::remote::CheckRequest(make("webdav", with(dav, "no_check_certificate", "true"))));
  Values no_known = sftp;
  no_known.erase("known_hosts_file");
  CHECK_FALSE(saves::remote::CheckRequest(make("sftp", no_known)));
  CHECK_FALSE(saves::remote::CheckRequest(make("sftp", with(sftp, "host", "-oProxyCommand"))));
  CHECK_FALSE(
      saves::remote::CheckRequest(make("sftp", with(sftp, "known_hosts_file", "known_hosts"))));
  CHECK_FALSE(saves::remote::CheckRequest(make("webdav", with(dav, "user", "`me"))));
  CHECK(saves::remote::CheckRequest(make("webdav", with(dav, "password", " \"pass "))));
  CHECK_FALSE(
      saves::remote::CheckRequest(make("s3", with(s3, "endpoint", "http://s3.example.com"), "b")));
  CHECK_FALSE(saves::remote::CheckRequest(make("ftp", dav)));
  CHECK_FALSE(saves::remote::CheckRequest(make("webdav", dav, "../x")));
}

TEST_CASE(
    "a remote is saved beside other rclone sections, found, forgotten and kept off the logs") {
  const fs::path dir = test::TempDir("remote-config-save");
  config::Config config(dir / "settings.toml");
  config.Load();
  test::Isolate(config);
  UseFakeRclone(config, dir);
  const fs::path conf = dir / "rclone.conf";
  const fs::path remotes = dir / "remotes.json";
  test::Touch(conf, "[other]\nx = 1\n");

  saves::remote::RemoteRequest request{.slot = "primary",
                                       .provider = "webdav",
                                       .name = "Home",
                                       .folder = "saves",
                                       .ca_file = {},
                                       .values = {{"url", "https://dav.example.com/remote.php"},
                                                  {"user", "me"},
                                                  {"password", "hunter2-secret"}}};
  const auto saved = saves::remote::SaveRemote(config, request);
  REQUIRE(saved);
  CHECK(saved->name == "Home");
  for (const fs::path& file : {conf, remotes})
    CHECK((fs::status(file).permissions() & fs::perms::all) ==
          (fs::perms::owner_read | fs::perms::owner_write));

  const std::string text = files::ReadFile(conf).value_or("");
  CHECK(text.starts_with("[other]\nx = 1\n"));
  CHECK(text.find("[primary]") != std::string::npos);
  CHECK(text.find("hunter2-secret") == std::string::npos);
  CHECK(files::ReadFile(remotes).value_or("").find("hunter2-secret") == std::string::npos);
  CHECK(files::ReadFile(dir / "calls").value_or("").find("hunter2-secret") == std::string::npos);

  const auto found = saves::remote::FindRemote(config, "primary");
  REQUIRE(found);
  CHECK(found->id == saved->id);
  CHECK(found->provider == "webdav");
  CHECK_FALSE(saves::remote::FindRemote(config, "mirror"));
  const saves::remote::Remote remote = saves::remote::RemoteFor(config, *found);
  CHECK(remote.config_file == conf);
  CHECK(remote.root == "primary:saves");

  request.values["user"] = "you";
  REQUIRE(saves::remote::SaveRemote(config, request));
  const std::string again = files::ReadFile(conf).value_or("");
  CHECK(again.find("[primary]") == again.rfind("[primary]"));
  CHECK(again.find("user = you") != std::string::npos);
  CHECK(again.starts_with("[other]\nx = 1\n"));

  // A folder named like the one Mira makes inside it holds that one, never mira-saves twice.
  for (const auto& [folder, root] :
       {std::pair{"Games/Mira-Saves", "primary:Games"}, {"mira-saves", "primary:"}}) {
    CAPTURE(folder);
    request.folder = folder;
    const auto named = saves::remote::SaveRemote(config, request);
    REQUIRE(named);
    CHECK(saves::remote::RemoteFor(config, *named).root == root);
  }
  request.folder = "saves";

  saves::remote::RemoteRequest mirror = request;
  mirror.slot = "mirror";
  mirror.name = "Backup";
  REQUIRE(saves::remote::SaveRemote(config, mirror));
  REQUIRE(saves::remote::ForgetRemote(config, "primary"));
  CHECK_FALSE(saves::remote::FindRemote(config, "primary"));
  const auto kept = saves::remote::FindRemote(config, "mirror");
  REQUIRE(kept);
  CHECK(kept->name == "Backup");
  const std::string left = files::ReadFile(conf).value_or("");
  CHECK(left.find("[mirror]") != std::string::npos);
  CHECK(left.find("[primary]") == std::string::npos);

  CHECK(saves::remote::ForgetRemote(config, "primary"));
  REQUIRE(saves::remote::ForgetRemote(config, "mirror"));
  CHECK(files::ReadFile(conf) == "[other]\nx = 1\n");
}

namespace {

// One computer with a native GOG game saving in <install>/saves, synced with `shared`'s remote.
struct Computer {
  Computer(std::string_view name, const fs::path& shared) : env(name), saves(env.dir / "g/saves") {
    UseFakeRclone(env.config, shared);
    REQUIRE(saves::remote::SaveRemote(env.config, {.slot = "primary",
                                                   .provider = "webdav",
                                                   .name = "nas",
                                                   .folder = "s",
                                                   .values = {{"url", "https://nas.example"}}}));
    game.id = "gog-1";
    game.name = "Game";
    game.source = "gog";
    game.source_ref = "1";
    game.platform = model::Platform::Native;
    game.install_path = (env.dir / "g").string();
    game.overrides = {{"saves.extra_paths", {"<base>/saves"}}};
    fs::create_directories(env.dir / "g");
    device = {.id = std::string(name), .name = std::string(name)};
  }

  Result<nlohmann::json> Run(saves::CloudAction action = saves::CloudAction::Sync,
                             std::string_view leaf = {}) {
    return saves::remote::RunRemote(
        env.config, env.games.Metadata(), env.games, game, device, action,
        [this]() -> Result<void> {
          ++snapshots;
          if (refuse) return Err("saves_disk_full", "no room");
          return {};
        },
        {}, leaf);
  }
  std::string Moved(saves::CloudAction action = saves::CloudAction::Sync,
                    std::string_view leaf = {}) {
    const auto run = Run(action, leaf);
    if (!run) return run.error().code;
    return run->value("moved", run->value("state", std::string()));
  }
  void Write(const char* file, std::string_view text) { test::Touch(saves / file, text); }
  std::string Read(const char* file) { return files::ReadFile(saves / file).value_or("(none)"); }

  test::TestEnv env;
  fs::path saves;
  model::Game game;
  saves::remote::Device device;
  int snapshots = 0;
  bool refuse = false;
};

}  // namespace

TEST_CASE("saves follow the player between computers, deletions too, and never from an empty one") {
  const fs::path shared = test::TempDir("remote-sync-shared");
  Computer a("remote-sync-a", shared);
  Computer b("remote-sync-b", shared);
  CHECK(a.Moved() == "synced");
  a.Write("one.sav", "1");
  a.Write("two.sav", "2");
  CHECK(a.Moved() == "upload");
  CHECK(a.Moved() == "synced");
  CHECK(b.Moved() == "download");
  CHECK(b.snapshots == 1);
  CHECK(b.Read("one.sav") == "1");
  CHECK(b.Moved() == "synced");
  // A revision never changes once up, so one already read isn't fetched again.
  std::map<fs::path, std::string> manifests;
  for (const auto& entry : fs::recursive_directory_iterator(shared / "box"))
    if (entry.path().filename() == "manifest.json") {
      manifests[entry.path()] = files::ReadFile(entry.path()).value_or("");
      test::Touch(entry.path(), "unreadable");
    }
  REQUIRE_FALSE(manifests.empty());
  CHECK(b.Moved() == "synced");
  for (const auto& [path, text] : manifests) test::Touch(path, text);

  fs::remove(b.saves / "two.sav");
  b.Write("one.sav", "changed");
  CHECK(b.Moved() == "upload");
  CHECK(a.Moved() == "download");
  CHECK(a.Read("one.sav") == "changed");
  CHECK(a.Read("two.sav") == "(none)");

  // Only the time changed: nothing to send.
  fs::last_write_time(a.saves / "one.sav", fs::file_time_type::clock::now());
  CHECK(a.Moved() == "synced");

  // A prefix made anew: asked about, and neither side loses its saves.
  fs::remove_all(a.saves);
  CHECK(a.Moved() == "saves_conflict");
  CHECK(b.Moved() == "synced");
  CHECK(a.Moved(saves::CloudAction::Upload) == "saves_not_found");  // nothing here to keep
  CHECK(a.Moved(saves::CloudAction::Download) == "download");
  CHECK(a.Read("one.sav") == "changed");

  // The remote emptied: what's here goes up again.
  fs::remove_all(shared / "box");
  CHECK(a.Moved() == "upload");
  CHECK(a.Read("one.sav") == "changed");
}

TEST_CASE("saves changed on both computers wait for a choice, and either choice settles it") {
  const fs::path shared = test::TempDir("remote-conflict-shared");
  Computer a("remote-conflict-a", shared);
  Computer b("remote-conflict-b", shared);
  a.Write("s.sav", "base");
  CHECK(a.Moved() == "upload");
  CHECK(b.Moved() == "download");
  a.Write("s.sav", "from a");
  b.Write("s.sav", "from b!");
  CHECK(a.Moved() == "upload");
  CHECK(b.Moved() == "saves_conflict");
  CHECK(b.Read("s.sav") == "from b!");
  b.refuse = true;
  CHECK(b.Moved(saves::CloudAction::Download) == "saves_disk_full");
  CHECK(b.Read("s.sav") == "from b!");
  b.refuse = false;
  CHECK(b.Moved(saves::CloudAction::Upload) == "upload");
  CHECK(a.Moved() == "download");
  CHECK(a.Read("s.sav") == "from b!");

  // Two uploads at once: two leaves, joined by whichever is chosen.
  const std::string key = saves::remote::KeyFor(a.game, "");
  const auto row = a.env.games.RemoteSyncOf("gog-1", "primary");
  REQUIRE(row);
  const auto info = saves::remote::FindRemote(a.env.config, "primary");
  const saves::remote::Remote remote = saves::remote::RemoteFor(a.env.config, *info);
  a.Write("s.sav", "third");
  CHECK(a.Moved() == "upload");
  const fs::path staged = shared / "fork";
  test::Touch(staged / "files/install/saves/s.sav", "fork");
  const Revision fork{
      .id = "20990101T000000Z-fork",
      .parents = {row->base},
      .device_name = "other",
      .taken_at = 4'000'000'000,
      .files = {{"install", "saves/s.sav", 4, 1,
                 (*saves::remote::Sha256({staged / "files/install/saves/s.sav"}))[0]}}};
  REQUIRE(saves::remote::UploadRevision(a.env.config, remote, key, fork, staged));
  const auto checked = b.Run(saves::CloudAction::Check);
  REQUIRE(checked);
  REQUIRE((*checked)["leaves"].size() == 2);
  CHECK((*checked)["leaves"][0]["device"] == "other");  // newest first
  // A device chosen over the newest one.
  const std::string older = (*checked)["leaves"][1]["id"];
  CHECK(b.Moved(saves::CloudAction::Download, older) == "download");
  CHECK(b.Read("s.sav") == "third");
  CHECK(b.Moved(saves::CloudAction::Download, "gone") == "saves_not_found");
  // The choice joined them: the other computer follows it.
  CHECK(a.Moved() == "download");
  CHECK(a.Read("s.sav") == "third");
  CHECK(b.Moved() == "synced");
}

TEST_CASE("a conflict's other side is kept, so either choice works offline and is sent later") {
  const fs::path shared = test::TempDir("remote-kept-shared");
  Computer a("remote-kept-a", shared);
  Computer b("remote-kept-b", shared);
  const auto offline = [&](saves::CloudAction action) {
    const auto run = saves::remote::RunRemote(
        b.env.config, b.env.games.Metadata(), b.env.games, b.game, b.device, action,
        [] { return Result<void>(); }, {}, {}, /*offline=*/true);
    return run ? run->value("state", std::string()) : run.error().code;
  };
  const auto kept = [&] { return saves::remote::ConflictKept(b.env.config, b.env.games, b.game); };
  const auto conflict = [&](const char* theirs, const char* ours) {
    a.Write("s.sav", theirs);
    b.Write("s.sav", ours);
    CHECK(a.Moved() == "upload");
    CHECK(b.Moved() == "saves_conflict");
    CHECK_FALSE(kept());
    REQUIRE(saves::remote::KeepConflict(b.env.config, b.env.games, b.game));
    CHECK(kept());
    CHECK(b.Read("s.sav") == ours);
    test::Touch(shared / "offline");
    CHECK(offline(saves::CloudAction::Sync) == "saves_conflict");  // asked, as online
    CHECK(b.Read("s.sav") == ours);
  };
  a.Write("s.sav", "base");
  CHECK(a.Moved() == "upload");
  CHECK(b.Moved() == "download");

  // Theirs: the kept copy goes in place, and what's played on it is sent.
  conflict("from a", "from b!");
  CHECK(offline(saves::CloudAction::Download) == "synced");
  CHECK(b.Read("s.sav") == "from a");
  CHECK_FALSE(kept());
  b.Write("s.sav", "a, played on b");
  fs::remove(shared / "offline");
  CHECK(b.Moved() == "upload");
  CHECK(a.Moved() == "download");
  CHECK(a.Read("s.sav") == "a, played on b");

  // Ours: owed, and sent without asking again.
  conflict("a once more", "b wins");
  CHECK(offline(saves::CloudAction::Upload) == "local_newer");
  CHECK(b.Read("s.sav") == "b wins");
  CHECK(b.env.games.PendingRemoteSyncs("primary") == std::vector<std::string>{"gog-1"});
  fs::remove(shared / "offline");
  CHECK(b.Moved() == "upload");
  CHECK(a.Moved() == "download");
  CHECK(a.Read("s.sav") == "b wins");

  // Ours, but theirs went on meanwhile: a new conflict, never overwritten.
  conflict("a third", "b third!");
  CHECK(offline(saves::CloudAction::Upload) == "local_newer");
  fs::remove(shared / "offline");
  a.Write("s.sav", "a went on");
  CHECK(a.Moved() == "upload");
  CHECK(b.Moved() == "saves_conflict");
  CHECK(b.Read("s.sav") == "b third!");

  // A kept copy that was damaged is never put in place.
  REQUIRE(saves::remote::KeepConflict(b.env.config, b.env.games, b.game));
  REQUIRE(kept());
  int damaged = 0;
  for (const auto& entry : fs::recursive_directory_iterator(b.env.dir))
    if (entry.is_regular_file() && entry.path().string().contains(".remote-conflict/") &&
        entry.path().filename() == "s.sav") {
      test::Touch(entry.path(), "");
      ++damaged;
    }
  CHECK(damaged == 1);
  test::Touch(shared / "offline");
  CHECK(offline(saves::CloudAction::Download) == "remote_offline");
  CHECK(b.Read("s.sav") == "b third!");
}

TEST_CASE("saves written while a download runs are never overwritten by it") {
  const fs::path shared = test::TempDir("remote-meanwhile-shared");
  Computer a("remote-meanwhile-a", shared);
  Computer b("remote-meanwhile-b", shared);
  a.Write("s.sav", "base");
  CHECK(a.Moved() == "upload");
  CHECK(b.Moved() == "download");
  a.Write("s.sav", "from a");
  CHECK(a.Moved() == "upload");
  test::Touch(shared / "meanwhile",
              std::format("printf played > '{}'\n", (b.saves / "s.sav").string()));
  CHECK(b.Moved() == "saves_busy");
  CHECK(b.Read("s.sav") == "played");
  fs::remove(shared / "meanwhile");
  CHECK(b.Moved() == "saves_conflict");
  CHECK(b.Read("s.sav") == "played");
}

TEST_CASE("a choice made offline between two other computers' saves joins them once online") {
  const fs::path shared = test::TempDir("remote-joined-shared");
  Computer a("remote-joined-a", shared);
  Computer b("remote-joined-b", shared);
  Computer c("remote-joined-c", shared);
  for (const auto action : {saves::CloudAction::Upload, saves::CloudAction::Download}) {
    CAPTURE(action == saves::CloudAction::Upload);
    a.Write("s.sav", action == saves::CloudAction::Upload ? "base" : "base again");
    CHECK(a.Moved() == "upload");
    CHECK(b.Moved() == "download");
    CHECK(c.Moved() == "download");
    // a's and b's uploads don't know of each other: b's goes up as if a's weren't there.
    const fs::path game =
        shared / "box/s/mira-saves/v1" / a.env.games.RemoteSyncOf("gog-1", "primary")->key;
    a.Write("s.sav", "from a");
    CHECK(a.Moved() == "upload");
    const std::string theirs = a.env.games.RemoteSyncOf("gog-1", "primary")->base;
    fs::rename(game / theirs, shared / "aside");
    b.Write("s.sav", "from b!");
    CHECK(b.Moved() == "upload");
    fs::rename(shared / "aside", game / theirs);

    c.Write("s.sav", "c's own");
    CHECK(c.Moved() == "saves_conflict");
    REQUIRE(saves::remote::KeepConflict(c.env.config, c.env.games, c.game));
    test::Touch(shared / "offline");
    const auto run = saves::remote::RunRemote(
        c.env.config, c.env.games.Metadata(), c.env.games, c.game, c.device, action,
        [] { return Result<void>(); }, {}, {}, /*offline=*/true);
    REQUIRE(run);
    c.Write("s.sav", c.Read("s.sav") + ", played on");
    const std::string mine = c.Read("s.sav");
    CHECK(mine.starts_with(action == saves::CloudAction::Upload ? "c's own" : "from "));
    fs::remove(shared / "offline");
    CHECK(c.Moved() == "upload");
    CHECK(a.Moved() == "download");
    CHECK(a.Read("s.sav") == mine);
  }
}

TEST_CASE("an upload waits while the remote is offline, and a hostile revision changes nothing") {
  const fs::path shared = test::TempDir("remote-hostile-shared");
  Computer a("remote-hostile-a", shared);
  a.Write("s.sav", "mine");
  CHECK(a.Moved() == "upload");
  a.Write("s.sav", "mine too");
  test::Touch(shared / "offline");
  CHECK(a.Moved() == "remote_offline");
  fs::remove(shared / "offline");
  CHECK(a.Moved() == "upload");

  const std::string key = saves::remote::KeyFor(a.game, "");
  const auto info = saves::remote::FindRemote(a.env.config, "primary");
  const saves::remote::Remote remote = saves::remote::RemoteFor(a.env.config, *info);
  const auto plant = [&](const char* root, const char* path, const std::string& id) {
    const fs::path staged = shared / id;
    test::Touch(staged / "files" / root / path, "evil");
    const std::string base = a.env.games.RemoteSyncOf("gog-1", "primary")->base;
    const Revision evil{.id = id,
                        .parents = {base},
                        .taken_at = 1,
                        .files = {{root, path, 4, 1,
                                   (*saves::remote::Sha256({staged / "files" / root / path}))[0]}}};
    REQUIRE(saves::remote::UploadRevision(a.env.config, remote, key, evil, staged));
  };
  plant("home", ".bashrc", "evil-home");
  CHECK(a.Moved() == "remote_unsafe");
  REQUIRE(saves::remote::DeleteRevision(a.env.config, remote, key, "evil-home"));
  plant("install", "game.sh", "evil-install");
  CHECK(a.Moved() == "remote_unsafe");
  REQUIRE(saves::remote::DeleteRevision(a.env.config, remote, key, "evil-install"));
  plant("prefix_user", "x.sav", "evil-prefix");
  CHECK(a.Moved() == "saves_unplaceable");
  REQUIRE(saves::remote::DeleteRevision(a.env.config, remote, key, "evil-prefix"));
  fs::create_directories(a.env.dir / "outside");
  fs::create_directory_symlink(a.env.dir / "outside", a.saves / "link");
  plant("install", "saves/link/x.sav", "evil-link");
  CHECK(a.Moved() == "remote_unsafe");
  CHECK_FALSE(fs::exists(a.env.dir / "outside/x.sav"));
  REQUIRE(saves::remote::DeleteRevision(a.env.config, remote, key, "evil-link"));
  // A symlink a wildcard would match, as one it doesn't.
  a.game.overrides = {{"saves.extra_paths", {"<base>/**/saves"}}};
  CHECK(a.Moved() == "synced");
  fs::create_directories(a.env.dir / "outside/saves");
  fs::create_directory_symlink(a.env.dir / "outside", a.env.dir / "g/evil");
  plant("install", "evil/saves/x.sav", "evil-wildcard");
  CHECK(a.Moved() == "remote_unsafe");
  CHECK_FALSE(fs::exists(a.env.dir / "outside/saves/x.sav"));
  CHECK(a.snapshots == 0);
  CHECK(a.Read("s.sav") == "mine too");
}

TEST_CASE("a download cut short is finished before anything else") {
  const fs::path shared = test::TempDir("remote-cut-shared");
  Computer a("remote-cut-a", shared);
  Computer b("remote-cut-b", shared);
  a.Write("one.sav", "1");
  a.Write("two.sav", "2");
  CHECK(a.Moved() == "upload");
  CHECK(b.Moved() == "download");
  a.Write("one.sav", "new 1");
  a.Write("two.sav", "new 2");
  CHECK(a.Moved() == "upload");

  // As a crash after the first file leaves it.
  const auto info = saves::remote::FindRemote(b.env.config, "primary");
  const saves::remote::Remote remote = saves::remote::RemoteFor(b.env.config, *info);
  const std::string key = saves::remote::KeyFor(b.game, "");
  const auto leaves =
      saves::remote::Leaves(*saves::remote::ListRevisions(b.env.config, remote, key));
  REQUIRE(leaves.size() == 1);
  const fs::path staging = saves::remote::StagingFolder(b.env.config, b.game);
  fs::create_directories(staging);
  REQUIRE(saves::remote::DownloadRevision(b.env.config, remote, key, leaves[0], staging));
  test::Touch(staging / "applying.json", saves::remote::ManifestJson(leaves[0]).dump());
  b.Write("one.sav", "new 1");

  CHECK(b.Moved() == "synced");
  CHECK(b.snapshots == 2);
  CHECK(b.Read("two.sav") == "new 2");
  CHECK_FALSE(fs::exists(staging));

  // Given up instead, as after playing: the half-replaced saves are compared, never overwritten.
  a.Write("one.sav", "newer 1");
  CHECK(a.Moved() == "upload");
  test::Touch(staging / "applying.json", "not json");
  b.Write("one.sav", "played");
  CHECK(b.Moved() == "saves_conflict");
  CHECK(b.Read("one.sav") == "played");
}

namespace {

// The "saves are waiting to be uploaded" notifications published so far.
std::vector<nlohmann::json> WaitingNotices(test::LiveServer& server) {
  std::vector<nlohmann::json> found;
  for (const model::Event& event : server.events().Since(0))
    if (event.type == "notification" &&
        event.payload.value("message", "").contains("waiting to be uploaded"))
      found.push_back(event.payload);
  return found;
}

// Connects the WebDAV remote at `url` to `slot`; the job's end state.
nlohmann::json ConnectNas(httplib::Client& client, const char* slot = "primary",
                          const char* url = "https://nas.example") {
  return test::AwaitJob(
      client, client.Put(std::format("/v1/saves/remote/{}", slot),
                         nlohmann::json{{"provider", "webdav"},
                                        {"name", "nas"},
                                        {"values", {{"url", url}, {"password", "hunter22"}}}}
                             .dump(),
                         "application/json"));
}

}  // namespace

TEST_CASE("a remote connected through the API syncs a game before and after play and is mirrored") {
  const fs::path dir = test::TempDir("remote-api");
  test::LiveServer server(dir);
  auto client = server.Client();
  UseFakeRclone(server.MutableConfig(), dir);
  CHECK(ConnectNas(client, "primary", "http://nas.example").value("state", "") == "failed");
  // One that can't be reached replaces nothing.
  REQUIRE(ConnectNas(client, "primary", "https://nas.example").value("state", "") == "finished");
  test::Touch(dir / "offline");
  CHECK(ConnectNas(client, "primary", "https://other.example").value("state", "") == "failed");
  CHECK(files::ReadFile(dir / "rclone.conf")->contains("https://nas.example"));
  fs::remove(dir / "offline");
  REQUIRE(ConnectNas(client, "mirror", "https://nas2.example").value("state", "") == "finished");

  model::Game game;
  game.id = "itch-1";
  game.name = "Game";
  game.source = "itch";
  game.source_ref = "1";
  game.platform = model::Platform::Native;
  game.status = model::GameStatus::Ready;
  game.install_path = (dir / "g").string();
  game.overrides = {{"saves.extra_paths", {"<base>/saves"}}};
  test::Touch(dir / "g/saves/s.sav", "one");
  REQUIRE(server.games().Upsert(game));

  REQUIRE(server.services().SavesBeforeLaunch(game, ""));
  server.services().saves.WaitIdle();
  const auto kept = [&](const char* remote) {
    std::string found;
    for (const auto& entry : fs::recursive_directory_iterator(dir / remote))
      if (entry.path().filename() == "s.sav")
        found += files::ReadFile(entry.path()).value_or("") + " ";
    return found;
  };
  CHECK(kept("box") == "one ");
  CHECK(kept("mirror") == "one ");

  // With the check before play turned off, play starts without asking the remote.
  const std::string asked = files::ReadFile(dir / "calls").value_or("");
  REQUIRE(server.MutableConfig().Set("saves.sync_before_play", false).has_value());
  REQUIRE(server.services().SavesBeforeLaunch(game, ""));
  server.services().saves.WaitIdle();
  CHECK(files::ReadFile(dir / "calls").value_or("") == asked);
  REQUIRE(server.MutableConfig().Set("saves.sync_before_play", true).has_value());

  // Offline after playing: owed, shown, and sent by the next sync.
  test::Touch(dir / "g/saves/s.sav", "two!");
  test::Touch(dir / "offline");
  server.services().SavesAfterPlay("itch-1", [] {});
  server.services().saves.WaitIdle();
  const auto owed = test::GetJson(client, "/v1/saves/remote")["pending"][0];
  CHECK(owed.value("error", "") == "remote_offline");
  CHECK_FALSE(owed.value("message", "").empty());
  // Listed, not popped up: the desktop hears of an outage only once it has lasted a day.
  const auto told = WaitingNotices(server);
  REQUIRE(told.size() == 1);
  CHECK(told[0].value("quiet", false));
  REQUIRE(server.services().SavesBeforeLaunch(game, ""));  // plays with the saves here
  fs::remove(dir / "offline");
  CHECK(test::AwaitJob(client, client.Post("/v1/saves/remote/sync")).value("state", "") ==
        "finished");
  server.services().saves.WaitIdle();
  CHECK(kept("box").contains("two!"));
  CHECK(kept("mirror").contains("two!"));
  const auto shown = test::GetJson(client, "/v1/games/itch-1/saves")["cloud"];
  CHECK(shown.value("kind", "") == "remote");
  CHECK(shown.value("state", "") == "synced");

  // The password is in no reply, no argument and not in the open on disk.
  CHECK_FALSE(test::GetJson(client, "/v1/saves/remote").dump().contains("hunter22"));
  for (const char* file : {"calls", "rclone.conf", "remotes.json"})
    CHECK_FALSE(files::ReadFile(dir / file)->contains("hunter22"));

  REQUIRE(client.Delete("/v1/saves/remote/primary")->status == 200);
  CHECK(test::GetJson(client, "/v1/saves/remote")["mirror"].is_null());
  CHECK(kept("box").contains("two!"));
}

TEST_CASE("a game plays again at once while its last session's saves are still uploading") {
  const fs::path dir = test::TempDir("remote-upload-play");
  test::LiveServer server(dir);
  auto client = server.Client();
  UseFakeRclone(server.MutableConfig(), dir);
  REQUIRE(ConnectNas(client).value("state", "") == "finished");

  // Each session changes the saves, and the first one's upload is held up once it's over.
  model::Game game;
  game.id = "itch-1";
  game.name = "Game";
  game.source = "itch";
  game.source_ref = "1";
  game.platform = model::Platform::Native;
  game.status = model::GameStatus::Ready;
  game.install_path = (dir / "g").string();
  game.exe_path = "run.sh";
  game.overrides = {{"saves.extra_paths", {"<base>/saves"}}};
  test::Touch(dir / "g/saves/s.sav", "one\n");
  test::Touch(dir / "g/run.sh",
              std::format("#!/bin/sh\necho played >> '{0}/g/saves/s.sav'\ntouch '{0}/hold'\n",
                          dir.string()),
              true);
  REQUIRE(server.games().Upsert(game));
  const auto exits = [&] {
    return std::ranges::count_if(server.events().Since(0), [](const model::Event& event) {
      return event.type == "game.state" && event.payload.value("state", "") == "exited";
    });
  };
  REQUIRE(client.Post("/v1/games/itch-1/launch")->status < 300);
  REQUIRE(test::WaitUntil([&] { return exits() == 1; }));
  REQUIRE(test::WaitUntil([&] {
    return test::GetJson(client, "/v1/games/itch-1/saves").value("doing", "") == "uploading";
  }));

  auto again = std::async(std::launch::async,
                          [&] { return server.Client().Post("/v1/games/itch-1/launch")->status; });
  const bool started = again.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
  fs::remove(dir / "hold");
  CHECK(started);
  CHECK(again.get() < 300);
  REQUIRE(test::WaitUntil([&] { return exits() == 2; }));

  // Both sessions' saves reach the remote once it lets them through.
  fs::remove(dir / "hold");
  server.services().saves.WaitIdle();
  REQUIRE(test::WaitUntil(
      [&] { return test::GetJson(client, "/v1/games/itch-1/saves").value("doing", "").empty(); }));
  CHECK(test::AwaitJob(client, client.Post("/v1/saves/remote/sync")).value("state", "") ==
        "finished");
  std::string newest;
  for (const auto& entry : fs::recursive_directory_iterator(dir / "box"))
    if (entry.path().filename() == "s.sav") {
      const std::string text = files::ReadFile(entry.path()).value_or("");
      if (text.size() > newest.size()) newest = text;
    }
  CHECK(newest == "one\nplayed\nplayed\n");
}

TEST_CASE(
    "too-large saves wait quietly for the next session, and backups off or no known save folder "
    "sync nothing") {
  const fs::path dir = test::TempDir("remote-too-large");
  test::LiveServer server(dir);
  auto client = server.Client();
  UseFakeRclone(server.MutableConfig(), dir);
  REQUIRE(ConnectNas(client).value("state", "") == "finished");

  model::Game game;
  game.id = "itch-1";
  game.name = "Game";
  game.source = "itch";
  game.source_ref = "1";
  game.platform = model::Platform::Native;
  game.status = model::GameStatus::Ready;
  game.install_path = (dir / "g").string();
  game.overrides = {{"saves.extra_paths", {"<base>/saves"}}, {"saves.max_mb", 1}};
  test::Touch(dir / "g/saves/s.sav", std::string(2 << 20, 'x'));
  REQUIRE(server.games().Upsert(game));

  server.services().SavesAfterPlay("itch-1", [] {});
  server.services().saves.WaitIdle();
  const auto listed = test::GetJson(client, "/v1/saves/remote")["pending"];
  REQUIRE(listed.size() == 1);
  CHECK(listed[0].value("error", "") == "saves_too_large");
  CHECK_FALSE(test::GetJson(client, "/v1/games/itch-1/saves")["cloud"].value("pending", true));
  CHECK(server.games().PendingRemoteSyncs("primary").empty());
  CHECK(WaitingNotices(server).empty());

  // With backups off, Mira leaves the saves alone: no sync before or after play.
  game.overrides = {{"saves.extra_paths", {"<base>/saves"}}, {"saves.enabled", false}};
  REQUIRE(server.games().Upsert(game));
  test::Touch(dir / "g/saves/s.sav", "small");
  const std::string asked = files::ReadFile(dir / "calls").value_or("");
  REQUIRE(server.services().SavesBeforeLaunch(game, ""));
  server.services().SavesAfterPlay("itch-1", [] {});
  server.services().saves.WaitIdle();
  CHECK(files::ReadFile(dir / "calls").value_or("") == asked);
  CHECK(test::GetJson(client, "/v1/games/itch-1/saves")["cloud"].value("state", "") == "off");

  // Nor while Mira doesn't know where its saves go, and no sync is offered for it.
  game.overrides = nlohmann::json::object();
  REQUIRE(server.games().Upsert(game));
  REQUIRE(server.services().SavesBeforeLaunch(game, ""));
  server.services().SavesAfterPlay("itch-1", [] {});
  server.services().saves.WaitIdle();
  CHECK(files::ReadFile(dir / "calls").value_or("") == asked);
  CHECK(test::GetJson(client, "/v1/games/itch-1/saves")["cloud"].is_null());
  CHECK(client.Post("/v1/games/itch-1/saves/cloud", R"({"action": "sync"})", "application/json")
            ->status == 409);
}

TEST_CASE("saves from another computer are pulled without a launch, and a conflict is only kept") {
  // No server: its own timer would pull too.
  test::TestEnv env("remote-pull");
  const fs::path dir = env.dir;
  api::Services services(env.config, env.games, env.events);
  UseFakeRclone(env.config, dir);
  REQUIRE(saves::remote::SaveRemote(env.config, {.slot = "primary",
                                                 .provider = "webdav",
                                                 .name = "nas",
                                                 .folder = "s",
                                                 .values = {{"url", "https://nas.example"}}}));
  model::Game game;
  game.id = "itch-1";
  game.name = "Game";
  game.source = "itch";
  game.source_ref = "1";
  game.platform = model::Platform::Native;
  game.status = model::GameStatus::Ready;
  game.install_path = (dir / "g").string();
  game.overrides = {{"saves.extra_paths", {"<base>/saves"}}};
  const fs::path save = dir / "g/saves/s.sav";
  test::Touch(save, "one");
  REQUIRE(env.games.Upsert(game));
  REQUIRE(services.SavesBeforeLaunch(game, ""));
  services.saves.WaitIdle();

  const auto info = saves::remote::FindRemote(env.config, "primary");
  REQUIRE(info);
  const auto remote = saves::remote::RemoteFor(env.config, *info);
  // Another computer's upload, built on what's in sync here.
  const auto upload = [&](const std::string& id, const std::string& text) {
    const fs::path staged = dir / ("staged-" + id);
    test::Touch(staged / "files/install/saves/s.sav", text);
    const auto row = env.games.RemoteSyncOf("itch-1", "primary");
    const Revision revision{
        .id = id,
        .parents = {row->base},
        .device_name = "other",
        .taken_at = 1,
        .files = {{"install", "saves/s.sav", text.size(), 1,
                   (*saves::remote::Sha256({staged / "files/install/saves/s.sav"}))[0]}}};
    REQUIRE(saves::remote::UploadRevision(env.config, remote, row->key, revision, staged));
  };
  const auto pull = [&] {
    services.saves.Post([&] { services.PullRemoteSaves(); });
    services.saves.WaitIdle();
  };
  const auto read = [&] { return files::ReadFile(save).value_or(""); };
  const auto conflicts = [&] {
    return std::ranges::count_if(env.events.Since(0), [](const model::Event& event) {
      return event.type == "notification" &&
             event.payload.value("message", "").contains("changed both here");
    });
  };

  upload("r2", "two!");
  pull();
  CHECK(read() == "two!");
  // Nothing new costs one listing.
  const auto calls = [&] {
    return std::ranges::count(files::ReadFile(dir / "calls").value_or(""), '\n');
  };
  const auto before = calls();
  pull();
  CHECK(calls() == before + 1);

  // Checked as its page opens, a launch soon after asks nothing; the one after that does.
  const auto prepare = [&] {
    services.CheckSavesSoon("itch-1");
    services.saves.WaitIdle();
  };
  prepare();
  prepare();
  CHECK(calls() == before + 2);
  REQUIRE(services.SavesBeforeLaunch(game, ""));
  CHECK(calls() == before + 2);
  REQUIRE(services.SavesBeforeLaunch(game, ""));
  CHECK(calls() == before + 3);
  // One with saves on neither side is asked about once too.
  model::Game empty = game;
  empty.id = "itch-2";
  empty.source_ref = "2";
  empty.install_path = (dir / "g2").string();
  fs::create_directories(dir / "g2");
  REQUIRE(env.games.Upsert(empty));
  REQUIRE(services.SavesBeforeLaunch(empty, ""));
  const auto asked_before = calls();
  services.CheckSavesSoon("itch-2");
  services.saves.WaitIdle();
  CHECK(calls() == asked_before + 1);
  REQUIRE(services.SavesBeforeLaunch(empty, ""));
  CHECK(calls() == asked_before + 1);
  // What another computer uploaded meanwhile is here by then.
  upload("r2a", "two a");
  prepare();
  CHECK(read() == "two a");

  // A download that failed is tried again, though its manifest was read.
  upload("r2b", "two b");
  test::Touch(dir / "nofiles");
  pull();
  CHECK(read() == "two a");
  fs::remove(dir / "nofiles");
  pull();
  CHECK(read() == "two b");

  // Not for a game whose check before playing is off, or whose folder isn't there.
  upload("r3", "three");
  REQUIRE(env.config.Set("saves.sync_before_play", false).has_value());
  pull();
  CHECK(read() == "two b");
  REQUIRE(env.config.Set("saves.sync_before_play", true).has_value());
  fs::rename(dir / "g", dir / "unmounted");
  pull();
  CHECK_FALSE(fs::exists(dir / "g"));
  fs::rename(dir / "unmounted", dir / "g");
  pull();
  CHECK(read() == "three");

  // A conflict changes nothing here, is told once, and is settled at a launch with no network.
  upload("r4", "theirs");
  test::Touch(save, "ours!");
  prepare();
  pull();
  CHECK(read() == "ours!");
  CHECK(conflicts() == 1);
  test::Touch(dir / "offline");
  const auto asked = services.SavesBeforeLaunch(game, "");
  REQUIRE_FALSE(asked);
  CHECK(asked.error().code == "saves_conflict");
  REQUIRE(services.SavesBeforeLaunch(game, "use_cloud"));
  CHECK(read() == "theirs");
  REQUIRE(services.SavesBeforeLaunch(game, ""));
  CHECK(read() == "theirs");
}
