#include "support/TestEnv.h"

#include <doctest.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <fstream>
#include <iterator>
#include <json.hpp>
#include <ranges>
#include <thread>
#include <utility>
#include <vector>

#include "core/Command.h"
#include "runner/Exec.h"

namespace mira::test {
namespace fs = std::filesystem;

namespace {
// Removed when the test binary exits, by the process that made them: a forked child's exit
// mustn't take them from under the run.
const pid_t kTestProcess = ::getpid();
}  // namespace

// Removes `dir` when the test binary exits, but not when a forked child does.
void RemoveAtExit(const fs::path& dir) {
  static std::vector<fs::path> dirs;
  // Registered after dirs exists, so it runs before dirs' destructor.
  static const bool registered = (std::atexit([] {
                                    if (::getpid() != kTestProcess) return;
                                    std::error_code ec;
                                    for (const fs::path& each : dirs) fs::remove_all(each, ec);
                                  }),
                                  true);
  (void)registered;
  dirs.push_back(dir);
}

const fs::path& TestsRoot() {
  static const fs::path root = [] {
    // Sockets made under here must fit sun_path's 108 bytes, so a long TMPDIR is passed over.
    fs::path base = fs::temp_directory_path();
    if (base.native().size() > 24) base = "/tmp";
    fs::path made = base / std::format("mira-tests-{}", ::getpid());
    RemoveAtExit(made);
    return made;
  }();
  return root;
}

// A server still closing its database can remove files from under remove_all; try again.
static void Clear(const fs::path& dir) {
  std::error_code ec;
  for (int attempt = 0; attempt < 20; ++attempt) {
    fs::remove_all(dir, ec);
    if (!ec) return;
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  fs::remove_all(dir);  // throws with the cause
}

fs::path TempDir(std::string_view name) {
  const fs::path dir = TestsRoot() / name;
  Clear(dir);
  fs::create_directories(dir);
  return dir;
}

namespace {
const fs::path& OtherDiskRoot() {
  static const fs::path root = [] {
    fs::path made = std::format("/dev/shm/mira-tests-{}", ::getpid());
    RemoveAtExit(made);
    return made;
  }();
  return root;
}
}  // namespace

std::optional<fs::path> OtherDiskDir(std::string_view name) {
  fs::create_directories(TestsRoot());
  struct stat here{}, there{};
  const bool other = ::stat(TestsRoot().c_str(), &here) == 0 &&
                     ::stat(OtherDiskRoot().parent_path().c_str(), &there) == 0 &&
                     here.st_dev != there.st_dev;
  if (!Has(other, "second disk (/dev/shm on its own device)")) return std::nullopt;
  const fs::path dir = OtherDiskRoot() / name;
  Clear(dir);
  fs::create_directories(dir);
  return dir;
}

std::vector<fs::path> TestsRoots() {
  return {TestsRoot(), OtherDiskRoot()};
}

bool Has(bool available, std::string_view what) {
  if (available) return true;
  if (std::getenv("MIRA_TESTS_REQUIRE_ALL") != nullptr) {
    FAIL_CHECK("this machine has no " << what << ", and MIRA_TESTS_REQUIRE_ALL is set");
  } else {
    WARN_MESSAGE(false, "skipped: this machine has no " << what);
  }
  return false;
}

bool SystemdUserSession() {
  static const bool available = [] {
    Command probe;
    probe.argv = {"systemd-run", "--user", "--scope", "--quiet", "--collect", "--", "true"};
    const auto ran = runner::RunAndWait(probe);
    return ran.has_value() && ran->exit_code == 0;
  }();
  return available;
}

Command MiraRunCommand(const std::string& game_id, const std::filesystem::path& db,
                       const std::vector<std::string>& mira_run_args,
                       const std::vector<std::string>& program) {
  const auto mira_run = std::filesystem::read_symlink("/proc/self/exe").parent_path() / "mira-run";
  Command cmd;
  cmd.argv = {"systemd-run",  "--user",     "--scope",
              "--quiet",      "--collect",  "-p",
              "Delegate=yes", "--",         mira_run.string(),
              "--game-id",    game_id,      "--database",
              db.string(),    "--log-file", (db.parent_path() / "game.log").string()};
  cmd.argv.insert(cmd.argv.end(), mira_run_args.begin(), mira_run_args.end());
  cmd.argv.push_back("--");
  cmd.argv.insert(cmd.argv.end(), program.begin(), program.end());
  return cmd;
}

bool WaitUntil(const std::function<bool()>& done, std::chrono::milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (!done()) {
    if (std::chrono::steady_clock::now() >= deadline) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return true;
}

void Touch(const fs::path& path, std::string_view content, bool executable) {
  fs::create_directories(path.parent_path());
  std::ofstream(path, std::ios::binary) << (executable && content.empty() ? "\x7f"
                                                                            "ELF"
                                                                          : content);
  if (executable) fs::permissions(path, fs::perms::owner_exec, fs::perm_options::add);
}

namespace {

constexpr std::size_t kSector = 2048;

// ISO 9660 stores most numbers twice, little-endian then big-endian.
void PutBoth(std::string& out, std::size_t at, std::uint32_t value, int bytes) {
  for (int i = 0; i < bytes; ++i) {
    out[at + i] = char(value >> (8 * i));
    out[at + 2 * bytes - 1 - i] = char(value >> (8 * i));
  }
}

std::string DirectoryRecord(std::string_view name, std::uint32_t sector, std::uint32_t size,
                            bool directory) {
  std::string record(33 + name.size() + (name.size() % 2 == 0 ? 1 : 0), '\0');
  record[0] = char(record.size());
  PutBoth(record, 2, sector, 4);
  PutBoth(record, 10, size, 4);
  record[18] = char(126);  // recorded in 2026, January 1st
  record[19] = record[20] = 1;
  record[25] = directory ? 2 : 0;
  PutBoth(record, 28, 1, 2);  // volume 1 of the set
  record[32] = char(name.size());
  record.replace(33, name.size(), name);
  return record;
}

}  // namespace

void WriteIso(const fs::path& iso, const fs::path& from) {
  struct Folder {
    fs::path path;
    std::uint16_t parent = 1;  // its number in the path table, counted from 1
    std::uint32_t sector = 0;
    std::vector<fs::path> entries;
  };
  // Breadth first, the order the path table lists folders in.
  std::vector<Folder> folders{{from}};
  for (std::size_t i = 0; i < folders.size(); ++i) {
    std::vector<fs::path> entries(fs::directory_iterator(folders[i].path), {});
    std::ranges::sort(entries);
    for (const fs::path& entry : entries) {
      if (fs::is_directory(entry)) folders.push_back({entry, std::uint16_t(i + 1)});
    }
    folders[i].entries = std::move(entries);
  }
  // System area, then the volume descriptor and its terminator, then both path tables.
  std::uint32_t next = 20;
  for (Folder& folder : folders) folder.sector = next++;
  std::vector<std::pair<fs::path, std::uint32_t>> files;
  for (const Folder& folder : folders) {
    for (const fs::path& entry : folder.entries) {
      if (fs::is_directory(entry)) continue;
      files.emplace_back(entry, next);
      next += std::max<std::uint32_t>(1, (fs::file_size(entry) + kSector - 1) / kSector);
    }
  }
  std::string image(next * kSector, '\0');
  const auto sector_of = [&](const fs::path& entry) {
    for (const Folder& folder : folders) {
      if (folder.path == entry) return folder.sector;
    }
    return std::ranges::find(files, entry, &std::pair<fs::path, std::uint32_t>::first)->second;
  };
  std::string little_table;
  std::string big_table;
  for (std::size_t i = 0; i < folders.size(); ++i) {
    const Folder& folder = folders[i];
    std::string records = DirectoryRecord(std::string(1, '\0'), folder.sector, kSector, true) +
                          DirectoryRecord("\1", folders[folder.parent - 1].sector, kSector, true);
    for (const fs::path& entry : folder.entries) {
      const bool directory = fs::is_directory(entry);
      const std::string name = entry.filename().string() + (directory ? "" : ";1");
      records +=
          DirectoryRecord(name, sector_of(entry),
                          directory ? kSector : std::uint32_t(fs::file_size(entry)), directory);
    }
    REQUIRE(records.size() <= kSector);
    image.replace(folder.sector * kSector, records.size(), records);
    const std::string name = i == 0 ? std::string(1, '\0') : folder.path.filename().string();
    std::string entry(8 + name.size() + name.size() % 2, '\0');
    entry[0] = char(name.size());
    entry.replace(8, name.size(), name);
    std::string little = entry;
    std::string big = entry;
    for (int b = 0; b < 4; ++b) {
      little[2 + b] = char(folder.sector >> (8 * b));
      big[5 - b] = char(folder.sector >> (8 * b));
    }
    little[6] = char(folder.parent);
    little[7] = char(folder.parent >> 8);
    big[6] = char(folder.parent >> 8);
    big[7] = char(folder.parent);
    little_table += little;
    big_table += big;
  }
  image.replace(18 * kSector, little_table.size(), little_table);
  image.replace(19 * kSector, big_table.size(), big_table);
  for (const auto& [path, sector] : files) {
    std::ifstream in(path, std::ios::binary);
    const std::string content{std::istreambuf_iterator<char>(in), {}};
    image.replace(sector * kSector, content.size(), content);
  }
  // The primary volume descriptor.
  std::string descriptor(kSector, '\0');
  descriptor.replace(0, 6, "\1CD001");
  descriptor[6] = 1;
  descriptor.replace(8, 64, std::string(64, ' '));  // system and volume names
  descriptor.replace(40, 4, "MIRA");
  PutBoth(descriptor, 80, next, 4);
  PutBoth(descriptor, 120, 1, 2);
  PutBoth(descriptor, 124, 1, 2);
  PutBoth(descriptor, 128, kSector, 2);
  PutBoth(descriptor, 132, std::uint32_t(little_table.size()), 4);
  for (int b = 0; b < 4; ++b) {
    descriptor[140 + b] = char(18u >> (8 * b));
    descriptor[151 - b] = char(19u >> (8 * b));
  }
  const std::string root = DirectoryRecord(std::string(1, '\0'), folders[0].sector, kSector, true);
  descriptor.replace(156, root.size(), root);
  descriptor.replace(190, 623, std::string(623, ' '));  // publisher, preparer and other names
  for (int date = 0; date < 4; ++date)
    descriptor.replace(813 + 17 * date, 16, std::string(16, '0'));
  descriptor[881] = 1;
  image.replace(16 * kSector, kSector, descriptor);
  image.replace(17 * kSector, 7,
                std::string("\xff"
                            "CD001\1",
                            7));
  std::ofstream(iso, std::ios::binary) << image;
}

PathPrepend::PathPrepend(const fs::path& dir)
    : old_(std::getenv("PATH") != nullptr ? std::getenv("PATH") : "") {
  setenv("PATH", (dir.string() + ":" + old_).c_str(), 1);
}

PathPrepend::~PathPrepend() {
  setenv("PATH", old_.c_str(), 1);
}

FakeNet::FakeNet(std::function<std::optional<std::string>(const std::string& url)> answer) {
  net::SetFake([answer = std::move(answer)](
                   const net::Request& request) -> std::optional<Result<net::Response>> {
    std::optional<std::string> body = answer(request.url);
    if (!body) return Err("fetch_failed", "couldn't fetch " + request.url);
    return net::Response{.status = 200, .body = std::move(*body), .url = request.url};
  });
}

FakeNet::~FakeNet() {
  net::SetFake({});
}

EnvVar::EnvVar(const char* name, const char* value) : name_(name) {
  if (const char* old = std::getenv(name)) old_ = old;
  if (value != nullptr)
    setenv(name, value, 1);
  else
    unsetenv(name);
}

EnvVar::~EnvVar() {
  if (old_)
    setenv(name_, old_->c_str(), 1);
  else
    unsetenv(name_);
}

void Isolate(config::Config& config) {
  // One save for all of it: each Set rewrites and syncs the file.
  nlohmann::json patch = nlohmann::json::object();
  const auto set = [&patch](std::string_view key, nlohmann::json value) {
    nlohmann::json* at = &patch;
    for (const auto part : std::views::split(key, '.'))
      at = &(*at)[std::string(std::string_view(part))];
    *at = std::move(value);
  };
  for (const char* key :
       {"metadata.steam_by_name", "umu.match", "anticheat.check", "anticheat.runtimes",
        "steam.import_playtime", "epic.sync_playtime", "runner_scan_common_dirs", "tags.steam",
        "achievements.enabled", "saves.cloud"}) {
    set(key, false);
  }
  set("metadata.fetch", false);
  // Every folder Mira reads or writes, moved next to the settings file.
  const fs::path dir = config.File().parent_path();
  const std::pair<const char*, nlohmann::json> folders[] = {
      {"other_folders", nlohmann::json::array()},
      // Each Mira folder's Games and Applications are watched, and the default is in the real home.
      {"mira_folders", nlohmann::json::array()},
      {"prefix_root", (dir / "prefixes").string()},
      {"emulators.roms_root", (dir / "Roms").string()},
      {"epic.install_root", (dir / "epic").string()},
      {"gog.install_root", (dir / "gog").string()},
      {"itch.install_root", (dir / "itch").string()},
      {"amazon.install_root", (dir / "amazon").string()},
      {"humble.download_root", (dir / "humble").string()},
      {"runner_search_paths", nlohmann::json::array({(dir / "runners" / "proton").string()})},
      {"wine_search_paths", nlohmann::json::array({(dir / "runners" / "wine").string()})},
      {"desktop_entries.directory", (dir / "applications").string()},
      {"steam.root", (dir / "steam").string()},
      {"lutris.data_dir", (dir / "lutris").string()},
      {"heroic.config_dir", (dir / "heroic").string()},
      {"saves.manifest_url", "file://" + (dir / "endpoints" / "save-locations.yaml").string()},
      {"saves.backup_root", (dir / "saves").string()},
      // Where no socket is: mirad uses the one it serves on, and the default is the user's live
      // Mira's folder, which CI doesn't have.
      {"socket_path", (dir / "no-socket-here" / "mirad.sock").string()},
  };
  for (const auto& [key, value] : folders) {
    set(key, value);
  }
  // Legendary's own sign-in and caches, which Mira reads without a setting.
  setenv("LEGENDARY_CONFIG_PATH", (dir / "legendary-config").c_str(), 1);
  // Games' shader caches.
  setenv("XDG_CACHE_HOME", (dir / "cache").c_str(), 1);
  // Store endpoints achievements are read from; a test that turns them on serves files here.
  for (const char* name : {"STEAM_API", "STEAM_ICONS", "GOG_GAMEPLAY", "GOG_EMBED", "GOG_CONTENT",
                           "GOG_REMOTE_CONFIG", "GOG_CLOUD"}) {
    setenv(std::format("MIRA_{}_URL", name).c_str(),
           ("file://" + (dir / "endpoints" / name).string()).c_str(), 1);
  }
  // Windows games run natively: provisioning through the machine's Wine builds a real prefix.
  set("default_runner.windows", "native:native");
  if (auto patched = config.Patch(patch); !patched) FAIL("Isolate: " << patched.error().message);
}

TestEnv::TestEnv(std::string_view name)
    : dir(TempDir(name)), config(dir / "settings.toml"), games(dir / "mira.db") {
  config.Load();
  games.Load();
  Isolate(config);
}

SteamStandIn::SteamStandIn(const std::filesystem::path& dir) {
  const std::filesystem::path steam = dir / "steam-stand-in" / "steam";
  std::filesystem::create_directories(steam.parent_path());
  // Named by the file it runs.
  std::filesystem::remove(steam);
  std::filesystem::create_symlink(MIRA_TEST_SLEEPER, steam);
  // Started twice removed, so init reaps it whoever kills it: a zombie would still look like Steam.
  int pipe_fds[2];
  REQUIRE(::pipe(pipe_fds) == 0);
  const pid_t child = ::fork();
  if (child == 0) {
    const pid_t grandchild = ::fork();
    if (grandchild == 0) {
      ::close(pipe_fds[0]);
      ::close(pipe_fds[1]);
      ::execl(steam.c_str(), "steam", "600", static_cast<char*>(nullptr));  // 600: an option
      ::_exit(127);
    }
    (void)!::write(pipe_fds[1], &grandchild, sizeof grandchild);
    ::_exit(0);
  }
  ::close(pipe_fds[1]);
  ::waitpid(child, nullptr, 0);
  REQUIRE(::read(pipe_fds[0], &pid_, sizeof pid_) == static_cast<ssize_t>(sizeof pid_));
  ::close(pipe_fds[0]);
  // Named "steam" once it has exec'd.
  REQUIRE(WaitUntil([this] {
    std::ifstream comm(std::format("/proc/{}/comm", pid_));
    std::string name;
    return comm >> name && name == "steam";
  }));
}

SteamStandIn::~SteamStandIn() {
  if (pid_ <= 0) return;
  ::kill(pid_, SIGKILL);
}

}  // namespace mira::test
