#include "freegames/FreeGamesSource.h"

#include <sys/stat.h>

#include <atomic>
#include <filesystem>
#include <format>
#include <fstream>
#include <set>
#include <thread>

#include "core/AtomicFile.h"
#include "core/Files.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/Strings.h"
#include "freegames/FreeGames.h"
#include "itch/ItchKeyless.h"
#include "library/Catalog.h"
#include "library/PrefixNaming.h"
#include "runner/BrowserRunner.h"
#include "runner/Curl.h"
#include "runner/Downloader.h"
#include "runner/Exec.h"
#include "runner/RunnerRegistry.h"
#include "system/Packages.h"

namespace mira::freegames {
namespace {

namespace fs = std::filesystem;

constexpr const char* kVersionFile = ".mira-version";
constexpr const char* kFilesFile =
    ".mira-files";  // what the last install put here, one path a line

fs::path InstallDir(const config::Config& config, const Game& game) {
  return config.GetPath("free.install_root") / game.id;
}

// The name a download is saved as when the list doesn't give one.
std::string FileName(const File& file, std::size_t index) {
  if (!file.name.empty()) return file.name;
  if (!file.url.empty()) {
    std::string last = file.url.substr(file.url.find_last_of('/') + 1);
    last = last.substr(0, last.find_first_of("?#"));
    if (!last.empty() && last != "." && last != "..") return last;
  }
  return std::format("download-{}", index);
}

// An archive's own kind from its first bytes, for downloads (itch's) named without an extension.
std::string SniffSuffix(const fs::path& file) {
  std::ifstream in(file, std::ios::binary);
  char head[8] = {};
  in.read(head, sizeof head);
  const std::string_view bytes(head, static_cast<std::size_t>(in.gcount()));
  if (bytes.starts_with("PK\x03\x04")) return ".zip";
  if (bytes.starts_with("7z\xbc\xaf")) return ".7z";
  if (bytes.starts_with("Rar!")) return ".rar";
  if (bytes.starts_with("\x1f\x8b")) return ".tar.gz";
  if (bytes.starts_with("\xfd"
                        "7zXZ"))
    return ".tar.xz";
  if (bytes.starts_with("BZh")) return ".tar.bz2";
  return {};
}

bool IsArchiveName(const fs::path& name) {
  const std::string lower = strings::ToLower(name.filename().string());
  for (std::string_view ext : {".zip", ".7z", ".rar", ".tar", ".tgz", ".tar.gz", ".tar.xz",
                               ".tar.bz2", ".tar.zst", ".txz", ".tbz2"})
    if (lower.ends_with(ext)) return true;
  // NSIS installers 7-Zip opens, and Inno Setup ones innoextract does.
  return lower.ends_with(".exe") && (lower.contains("installer") || lower.contains("setup"));
}

// install.progress for the whole game, from the bytes on disk, once a second.
class Progress {
 public:
  Progress(api::EventBus& events, std::string ref, std::int64_t total)
      : events_(events), ref_(std::move(ref)), total_(total) {}

  void Watch(const fs::path& file, std::int64_t before) {
    stop_ = false;
    watcher_ = std::jthread([this, file, before](std::stop_token stop) {
      while (!stop.stop_requested() && !stop_) {
        std::error_code ec;
        const auto size = static_cast<std::int64_t>(fs::file_size(file, ec));
        if (!ec) Publish(before + size);
        std::this_thread::sleep_for(std::chrono::seconds(1));
      }
    });
  }
  void Stop() {
    stop_ = true;
    if (watcher_.joinable()) watcher_ = {};
  }
  void Publish(std::int64_t done) {
    const double fraction =
        total_ > 0 ? std::min(0.99, static_cast<double>(done) / static_cast<double>(total_)) : 0;
    events_.Publish("library.install.progress", {{"source", "free"},
                                                 {"ref", ref_},
                                                 {"progress", fraction},
                                                 {"eta", -1},
                                                 {"bps", -1},
                                                 {"downloaded", done},
                                                 {"total", total_}});
  }

 private:
  api::EventBus& events_;
  std::string ref_;
  std::int64_t total_;
  std::atomic<bool> stop_{false};
  std::jthread watcher_;
};

std::string ShellQuote(const std::string& arg) {
  std::string out = "'";
  for (char c : arg) out += c == '\'' ? std::string("'\\''") : std::string(1, c);
  return out + "'";
}

Result<void> WriteLauncher(const fs::path& dir, const std::vector<std::string>& command) {
  std::string script = "#!/bin/sh\ncd \"$(dirname \"$0\")\" || exit 1\nexec";
  for (const std::string& arg : command) script += " " + ShellQuote(arg);
  script += " \"$@\"\n";
  const fs::path file = dir / "play.sh";
  if (auto written = WriteFileAtomic(file, script, "io_error"); !written) return written;
  std::error_code ec;
  fs::permissions(file,
                  fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec |
                      fs::perms::others_read | fs::perms::others_exec,
                  ec);
  return {};
}

// Removes links an archive left pointing outside `root`, so nothing later writes through them.
void DropOutsideLinks(const fs::path& root) {
  std::error_code ec;
  std::vector<fs::path> outside;
  for (auto it = fs::recursive_directory_iterator(
           root, fs::directory_options::skip_permission_denied, ec);
       !ec && it != fs::end(it); it.increment(ec)) {
    std::error_code link_ec;
    if (!it->is_symlink(link_ec)) continue;
    const fs::path target = fs::read_symlink(it->path(), link_ec);
    const fs::path joined = target.is_absolute() ? target : it->path().parent_path() / target;
    // Both: the lexical form for a target that doesn't exist yet, the resolved one for a path
    // through another link ("up -> .." makes "up/.." climb out where the lexical form wouldn't).
    const fs::path resolved = fs::weakly_canonical(joined, link_ec);
    if (link_ec || !paths::IsWithin(joined.lexically_normal(), {root}) ||
        !paths::IsWithin(resolved, {root}))
      outside.push_back(it->path());
  }
  for (const fs::path& link : outside) fs::remove(link, ec);
}

void MakeExecutable(const fs::path& file) {
  std::error_code ec;
  if (fs::is_regular_file(fs::symlink_status(file, ec)))
    fs::permissions(file, fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec,
                    fs::perm_options::add, ec);
}

// Copies what `from` holds over `to`, replacing files of the same name and keeping the rest
// (saves a game writes into its own folder).
Result<void> MergeInto(const fs::path& from, const fs::path& to) {
  std::error_code ec;
  fs::create_directories(to, ec);
  DropOutsideLinks(to);  // a copy writes through a link already there
  fs::copy(from, to,
           fs::copy_options::recursive | fs::copy_options::overwrite_existing |
               fs::copy_options::copy_symlinks,
           ec);
  if (ec) return Err("io_error", std::format("couldn't fill {}: {}", to.string(), ec.message()));
  return {};
}

// Relative paths of everything under `root`, so a later update can drop what it no longer ships.
std::vector<std::string> ListFiles(const fs::path& root) {
  std::vector<std::string> out;
  std::error_code ec;
  for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
    if (it->is_directory(ec) && !it->is_symlink(ec)) continue;
    out.push_back(it->path().lexically_relative(root).generic_string());
  }
  return out;
}

// Removes what the last install put in `dir` and `keep` no longer holds; saves were never listed.
void DropRemovedFiles(const fs::path& dir, const std::set<std::string>& keep) {
  const auto old = files::ReadFile(dir / kFilesFile);
  if (!old) return;
  std::error_code ec;
  for (const std::string& line : strings::Split(*old, '\n')) {
    if (line.empty() || keep.contains(line)) continue;
    const fs::path path = (dir / line).lexically_normal();
    if (paths::IsWithin(path, {dir})) fs::remove(path, ec);
  }
}

Result<void> Fetch(const Game& game, const File& file, std::size_t index, const fs::path& downloads,
                   fs::path& saved, Progress& progress, std::int64_t done) {
  std::string url = file.url;
  std::string name = FileName(file, index);
  if (!file.itch.empty()) {
    const auto page = itch::ParsePageRef(file.itch);
    if (!page) return Err("bad_manifest", std::format("{} has a bad itch.io page", game.title));
    // Checked on every install: a game that stopped being free isn't downloaded.
    if (auto free = itch::ReadFreePage(*page); !free) return std::unexpected(free.error());
    auto link = itch::KeylessDownloadUrl(*page, file.upload);
    if (!link) return std::unexpected(link.error());
    url = *link;
  }
  saved = downloads / name;
  progress.Watch(saved, done);
  Result<void> got;
  if (!file.sha256.empty()) {
    runner::ReleaseAsset asset;
    asset.asset_name = name;
    asset.download_url = url;
    asset.digest = "sha256:" + file.sha256;
    got = runner::DownloadWithDigest(asset, saved);
  } else {
    got = runner::CurlDownload(url, saved);
  }
  progress.Stop();
  if (!got) {
    return Err(
        got.error().code,
        std::format("couldn't download {} for {}: {}", name, game.title, got.error().message),
        "The download may have moved. Try again later, or after updating the list.");
  }
  if (file.extract && !IsArchiveName(name) && !runner::IsTarball(name)) {
    if (const std::string suffix = SniffSuffix(saved); !suffix.empty()) {
      std::error_code ec;
      const fs::path renamed = saved.string() + suffix;
      fs::rename(saved, renamed, ec);
      if (!ec) saved = renamed;
    }
  }
  return {};
}

// Downloads and unpacks `game` into a fresh folder beside its install, then merges it in.
Result<void> InstallFiles(const Game& game, const fs::path& dir, api::EventBus& events) {
  std::error_code ec;
  const fs::path staging = dir.string() + ".mira-partial";
  fs::remove_all(staging, ec);
  const fs::path downloads = staging / ".downloads";
  fs::create_directories(downloads, ec);
  if (ec)
    return Err("io_error", std::format("couldn't create {}: {}", staging.string(), ec.message()));
  const auto cleanup = [&] { fs::remove_all(staging, ec); };

  std::int64_t total = 0;
  for (const File& file : game.files) total += file.size;
  Progress progress(events, game.id, total);
  std::int64_t done = 0;
  for (std::size_t i = 0; i < game.files.size(); ++i) {
    const File& file = game.files[i];
    fs::path saved;
    if (auto got = Fetch(game, file, i, downloads, saved, progress, done); !got) {
      cleanup();
      return got;
    }
    if (const auto size = fs::file_size(saved, ec); !ec) done += static_cast<std::int64_t>(size);
    progress.Publish(done);  // a file done in under the watcher's second counts too
    const fs::path into = staging / file.into;
    fs::create_directories(into, ec);
    if (file.extract && (IsArchiveName(saved) || runner::IsTarball(saved))) {
      if (auto extracted = runner::Extract(saved, into); !extracted) {
        cleanup();
        return extracted;
      }
      fs::remove(saved, ec);
      DropOutsideLinks(staging);
    } else {
      const fs::path target = into / FileName(file, i);
      fs::rename(saved, target, ec);
      if (ec) {
        cleanup();
        return Err("io_error", std::format("couldn't move {}: {}", target.string(), ec.message()));
      }
      MakeExecutable(target);
    }
  }
  fs::remove_all(downloads, ec);
  if (!game.command.empty()) {
    if (auto written = WriteLauncher(staging, game.command); !written) {
      cleanup();
      return written;
    }
  }
  if (!game.exe.empty()) MakeExecutable(staging / game.exe);
  const std::vector<std::string> listed = ListFiles(staging);
  DropRemovedFiles(dir, {listed.begin(), listed.end()});
  if (auto merged = MergeInto(staging, dir); !merged) {
    cleanup();
    // Half new, half old: no version means it counts as not up to date.
    fs::remove(dir / kVersionFile, ec);
    return Err(merged.error().code, merged.error().message,
               "The install is incomplete. Install it again to repair it.");
  }
  cleanup();
  std::string manifest;
  for (const std::string& path : listed) manifest += path + "\n";
  if (auto written = WriteFileAtomic(dir / kFilesFile, manifest, "io_error"); !written)
    return written;
  return WriteFileAtomic(dir / kVersionFile, game.version + "\n", "io_error");
}

Result<void> InstallGame(config::Config& config, store::GameStore& games, api::EventBus& events,
                         const Game& entry) {
  if (!entry.packages.empty()) {
    if (auto ready = system::RequireFeature(Feature(entry), entry.title); !ready)
      return std::unexpected(ready.error());
  }
  const fs::path dir = InstallDir(config, entry);
  std::string exe = entry.command.empty() ? entry.exe : "play.sh";
  // A web game with files plays from them; one without is played online.
  if (entry.platform == model::Platform::Web && entry.files.empty()) {
    exe = entry.url;
    if (!entry.itch_web.empty()) {
      const auto page = itch::ParsePageRef(entry.itch_web);
      if (!page) return Err("bad_manifest", std::format("{} has a bad itch.io page", entry.title));
      auto free = itch::ReadFreePage(*page);
      if (!free) return std::unexpected(free.error());
      if (free->web_player.empty())
        return Err("itch_no_player", std::format("{} can't be played online", entry.title));
      exe = free->web_player;
    }
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (auto written = WriteFileAtomic(dir / kVersionFile, entry.version + "\n", "io_error");
        !written)
      return written;
  } else if (auto installed = InstallFiles(entry, dir, events); !installed) {
    return installed;
  }

  const std::string id = "free-" + entry.id;
  model::Game game = games.Find(id).value_or(model::Game{});
  const bool existed = !game.id.empty();
  game.id = id;
  game.name = entry.title;
  game.source = "free";
  game.source_ref = entry.id;
  game.install_path = dir.string();
  game.exe_path = exe;
  game.args = entry.args;
  if (game.platform != entry.platform) game.runner_ref.clear();  // a new version moved platform
  game.platform = entry.platform;
  if (entry.platform == model::Platform::Web) game.runner_ref = "browser:auto";
  if (game.data_dir.empty() && entry.platform != model::Platform::Native)
    game.data_dir = library::PrefixDir(config, games, game).string();
  game.status = model::GameStatus::SettingUp;
  game.last_error.clear();
  game.updated_at = model::NowSeconds();
  if (!existed) game.created_at = game.updated_at;
  const model::Game provisioned = runner::RunnerRegistry(config).ProvisionGame(game);
  runner::TakeRunner(game, provisioned);
  game.runner_config["free_packages"] = PackagesJson(entry);
  game.data_dir = provisioned.data_dir;
  game.status = provisioned.status;
  game.last_error = provisioned.last_error;
  if (auto saved = games.Upsert(game); !saved) return std::unexpected(saved.error());
  events.Publish(existed ? "game.updated" : "game.added", model::ToJson(game));
  return {};
}

std::vector<system::Tool> ProvideTools(std::string_view feature) {
  return Tools(feature);
}

}  // namespace

FreeGamesSource::FreeGamesSource() {
  system::SetToolProvider(&ProvideTools);
}

Result<std::vector<library::CatalogEntry>> FreeGamesSource::Catalog(
    const config::Config& config, const store::GameStore& games) const {
  std::vector<library::CatalogEntry> entries;
  if (!games.Source("free").added) return entries;  // nothing to fetch for a source not set up
  Refresh(config);
  const auto manifest = Current();
  for (const Game& game : manifest->games) {
    library::CatalogEntry entry;
    entry.source = "free";
    entry.ref = game.id;
    entry.title = game.title;
    entry.url = game.page;
    entry.category = game.category;
    entry.version = game.version;
    library::MarkTracked(games, entry);
    entries.push_back(std::move(entry));
  }
  return entries;
}

Result<void> FreeGamesSource::Install(config::Config& config, store::GameStore& games,
                                      api::EventBus& events, downloads::Queue&,
                                      const std::string& ref) {
  const auto manifest = Current();
  const Game* game = Find(*manifest, ref);
  if (game == nullptr)
    return Err("unknown_game", std::format("the free games list has no \"{}\"", ref));
  return InstallGame(config, games, events, *game);
}

Result<void> FreeGamesSource::Update(config::Config& config, store::GameStore& games,
                                     api::EventBus& events, downloads::Queue& downloads,
                                     const std::string& ref) {
  return Install(config, games, events, downloads, ref);
}

}  // namespace mira::freegames
