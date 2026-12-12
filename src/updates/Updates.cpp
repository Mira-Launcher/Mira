#include "updates/Updates.h"

#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <functional>
#include <future>
#include <map>
#include <mutex>
#include <optional>
#include <regex>
#include <sstream>

#include "core/Json.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "emulators/Emulators.h"
#include "library/Stores.h"
#include "modmanagers/ModManagers.h"
#include "runner/Curl.h"
#include "runner/Downloader.h"
#include "runner/Exec.h"
#include "runner/ProtonRunner.h"
#include "runner/RunnerUpdates.h"
#include "runner/Winetricks.h"
#include "saves/remote/Rclone.h"
#include "voice/Voice.h"

#ifndef MIRA_VERSION
#define MIRA_VERSION "0"
#endif

namespace mira::updates {

std::string BuiltVersion() {
  return MIRA_VERSION;
}

std::string BuiltCommit() {
  return MIRA_COMMIT;
}

namespace {
namespace fs = std::filesystem;

std::string WithoutV(const std::string& tag) {
  return tag.starts_with('v') ? tag.substr(1) : tag;
}

// Whether `output` contains `version` as a whole token, not as part of a longer version.
bool MentionsVersion(const std::string& output, const std::string& version) {
  std::string spaced = output;
  std::ranges::replace_if(
      spaced,
      [](unsigned char c) {
        return !std::isalnum(c) && c != '.' && c != '-' && c != '_' && c != '+';
      },
      ' ');
  std::istringstream tokens(spaced);
  for (std::string token; tokens >> token;) {
    if (WithoutV(token) == version) return true;
  }
  return false;
}

// A moving tag (DuckStation's "latest") is compared by when it was published.
bool Behind(const runner::InstalledTool& installed, const runner::ReleaseAsset& latest) {
  if (installed.tag != latest.tag) return true;
  return !installed.published_at.empty() && latest.published_at > installed.published_at;
}

constexpr const char* kMiraRepo = "Mira-Launcher/Mira";

std::string ReleasesUrl() {
  return std::format("https://api.github.com/repos/{}/releases?per_page=100", kMiraRepo);
}

// CI's build of main's latest commit, kept on one prerelease whose notes name the commit.
std::string DevUrl() {
  return std::format("https://api.github.com/repos/{}/releases/tags/dev", kMiraRepo);
}

bool IsNewer(const std::string& tag) {
  return strverscmp(WithoutV(tag).c_str(), MIRA_VERSION) > 0;
}

// This process's own: it doesn't change while running, and asking takes a package manager's time.
const std::string& InstallKind() {
  static const std::string kind = [] {
    const char* appimage = std::getenv("APPIMAGE");
    std::error_code ec;
    const fs::path exe = fs::read_symlink("/proc/self/exe", ec);
    return ClassifyInstall(appimage != nullptr ? appimage : "", exe, system::DetectDistro().family,
                           [](const std::vector<std::string>& argv) {
                             Command command;
                             command.argv = argv;
                             const auto result = runner::RunAndWait(command);
                             return result && result->exit_code == 0;
                           });
  }();
  return kind;
}

// The tag `fetch` finds, kept for 10 minutes: GitHub allows 60 unauthenticated requests an hour.
Result<std::string> CachedTag(const std::string& key, bool refresh,
                              const std::function<Result<std::string>()>& fetch) {
  using Clock = std::chrono::steady_clock;
  static std::mutex mutex;
  static std::map<std::string, std::pair<Clock::time_point, std::string>> cache;
  {
    std::lock_guard lock(mutex);
    const auto found = cache.find(key);
    if (!refresh && found != cache.end() &&
        Clock::now() - found->second.first < std::chrono::minutes(10))
      return found->second.second;
  }
  auto tag = fetch();
  if (tag) {
    std::lock_guard lock(mutex);
    cache[key] = {Clock::now(), *tag};
  }
  return tag;
}

Result<std::string> LatestTag(const std::string& url, const std::string& pattern,
                              const std::vector<std::string>& exclude, bool refresh) {
  return CachedTag(url, refresh, [&]() -> Result<std::string> {
    const auto latest = runner::LatestRelease(url, pattern, exclude);
    if (!latest) return std::unexpected(latest.error());
    return latest->tag;
  });
}

// Mira's releases that have an AppImage built, as "tag floor" lines ("-" for none): the floor is
// the `<!-- upgrades-from: v0.19.0 -->` line the release script adds to the notes.
Result<std::string> ReleaseList(bool refresh) {
  return CachedTag(ReleasesUrl(), refresh, [refresh]() -> Result<std::string> {
    const auto releases = runner::CurlJson(
        ReleasesUrl(), 30, refresh ? std::chrono::seconds(0) : std::chrono::minutes(10));
    if (!releases) return std::unexpected(releases.error());
    if (!releases->is_array())
      return Err("release_api_error", "GitHub didn't list Mira's releases: " +
                                          core::JsonString(*releases, "message", "no answer"));
    static const std::regex kFloor(R"(<!-- upgrades-from: (\S+) -->)");
    std::string list;
    for (const nlohmann::json& release : *releases) {
      if (!release.is_object() || release.value("draft", false) ||
          release.value("prerelease", false))
        continue;
      const auto assets = release.find("assets");
      if (assets == release.end() || !assets->is_array() ||
          std::ranges::none_of(*assets, [](const nlohmann::json& asset) {
            return core::JsonString(asset, "name").ends_with(".AppImage");
          }))
        continue;
      const std::string notes = core::JsonString(release, "body");
      std::smatch floor;
      list += core::JsonString(release, "tag_name") + " " +
              (std::regex_search(notes, floor, kFloor) ? floor.str(1) : "-") + "\n";
    }
    return list;
  });
}

struct Steps {
  std::string next;         // NextStep's
  std::string newest = {};  // regardless of floors
};

Result<Steps> MiraSteps(bool refresh) {
  const auto listed = ReleaseList(refresh);
  if (!listed) return std::unexpected(listed.error());
  std::vector<Release> releases;
  std::istringstream lines(*listed);
  for (std::string tag, floor; lines >> tag >> floor;)
    releases.push_back({.tag = tag, .upgrades_from = floor == "-" ? std::string() : floor});
  Steps steps{.next = NextStep(MIRA_VERSION, releases)};
  for (const Release& release : releases) {
    if (steps.newest.empty() ||
        strverscmp(WithoutV(release.tag).c_str(), WithoutV(steps.newest).c_str()) > 0)
      steps.newest = release.tag;
  }
  return steps;
}

// The commit the dev build was made from.
Result<std::string> DevCommit(bool refresh) {
  return CachedTag(DevUrl(), refresh, []() -> Result<std::string> {
    const auto release = runner::CurlJson(DevUrl());
    if (!release) return std::unexpected(release.error());
    static const std::regex kSha("[0-9a-f]{40}");
    const std::string notes = release->is_object() ? core::JsonString(*release, "body") : "";
    if (core::JsonString(*release, "message") == "Not Found")  // none published yet
      return Err("no_dev_build", "No build of Mira's latest change is published yet",
                 "Turn off \"Update to every commit\" or check again later.",
                 Fix::Setting("updates.every_commit"));
    if (!release->contains("body"))  // rate limited, say
      return Err("release_api_error", "GitHub didn't list Mira's latest build: " +
                                          core::JsonString(*release, "message", "no answer"));
    std::smatch found;
    if (!std::regex_search(notes, found, kSha))
      return Err("no_dev_build", "Mira's build of its latest change is being updated",
                 "Check again in a few minutes.");
    return found.str();
  });
}

// Whether `dev` has changes `built` lacks, so an update to it is a step forward. A build GitHub
// doesn't know (made from changes not pushed yet), one ahead of or beside `dev`, and one whose only
// difference is `dev` merging the branch it was built from (no file differs) aren't behind it.
// A pull request's build is of GitHub's merge commit for it, which main never gets: beside `dev`
// only by that commit, so it's the branch's own commit (its second parent) that's compared.
Result<bool> DevIsAhead(const std::string& built, const std::string& dev, bool refresh,
                        bool merged = false) {
  const std::string url =
      std::format("https://api.github.com/repos/{}/compare/{}...{}", kMiraRepo, built, dev);
  const auto status = CachedTag(url, refresh, [&]() -> Result<std::string> {
    const auto compared = runner::CurlJson(url);
    if (!compared) return std::unexpected(compared.error());
    const std::string message = core::JsonString(*compared, "message");
    if (message == "Not Found") return std::string("unpublished");
    const std::string status = core::JsonString(*compared, "status");
    if (status.empty())  // rate limited, say
      return Err("release_api_error", "GitHub didn't compare this build with Mira's latest: " +
                                          (message.empty() ? "no answer" : message));
    const auto files = compared->find("files");
    if (status == "ahead" && (files == compared->end() || !files->is_array() || files->empty()))
      return std::string("same files");
    if (status == "diverged" && compared->value("behind_by", 0) == 1) {
      const nlohmann::json parents = compared->value("base_commit", nlohmann::json::object())
                                         .value("parents", nlohmann::json());
      if (parents.is_array() && parents.size() == 2 && parents[1].is_object())
        return "merge " + core::JsonString(parents[1], "sha");
    }
    return status;
  });
  if (!status) return std::unexpected(status.error());
  if (status->starts_with("merge ") && !merged)
    return DevIsAhead(status->substr(6), dev, refresh, /*merged=*/true);
  return *status == "ahead";
}

std::optional<Update> MiraDevUpdate(bool refresh) {
  const std::string built = MIRA_COMMIT;
  const auto failed = [](const std::string& message) {
    log::Warn("couldn't check for a Mira update: {}", message);
    return Update{.kind = "mira", .id = "mira", .name = "Mira", .error = message};
  };
  if (built.empty()) return failed("this copy of Mira doesn't know which change it was built from");
  const auto commit = DevCommit(refresh);
  if (!commit) return failed(commit.error().message);
  if (*commit == built) return std::nullopt;
  const auto ahead = DevIsAhead(built, *commit, refresh);
  if (!ahead) return failed(ahead.error().message);
  if (!*ahead) return std::nullopt;
  return Update{.kind = "mira",
                .id = "mira",
                .name = "Mira",
                .installed = std::format("{} ({})", MIRA_VERSION, built.substr(0, 7)),
                .latest = "dev " + commit->substr(0, 7),
                .url = std::format("https://github.com/{}/commit/{}", kMiraRepo, *commit),
                .install = InstallKind()};
}

std::optional<Update> MiraUpdate(bool refresh) {
  const auto steps = MiraSteps(refresh);
  if (!steps) {
    log::Warn("couldn't check for a Mira update: {}", steps.error().message);
    return Update{.kind = "mira", .id = "mira", .name = "Mira", .error = steps.error().message};
  }
  if (steps->next.empty()) return std::nullopt;
  return Update{.kind = "mira",
                .id = "mira",
                .name = "Mira",
                .installed = MIRA_VERSION,
                .latest = steps->next,
                .newest = steps->newest != steps->next ? steps->newest : std::string(),
                .url = std::format("https://github.com/{}/releases/tag/{}", kMiraRepo, steps->next),
                .install = InstallKind()};
}

std::optional<Update> ModManagerUpdate(const modmanagers::ModManager& manager, bool refresh) {
  const std::string installed = modmanagers::InstalledVersion(manager);
  if (installed.empty()) return std::nullopt;
  const auto latest = LatestTag(manager.release_url, manager.asset, manager.exclude, refresh);
  if (!latest) {
    log::Warn("couldn't check for a {} update: {}", manager.name, latest.error().message);
    return Update{.kind = "mod_manager",
                  .id = manager.id,
                  .name = manager.name,
                  .error = latest.error().message};
  }
  if (*latest == installed) return std::nullopt;
  return Update{.kind = "mod_manager",
                .id = manager.id,
                .name = manager.name,
                .installed = installed,
                .latest = *latest,
                .url = ""};
}

fs::path PackageDir() {
  return paths::EnvOr("XDG_CACHE_HOME", paths::Home() / ".cache") / "mira" / "update";
}

std::optional<Update> EmulatorUpdate(const config::Config& config,
                                     const emulators::Emulator& emulator) {
  const auto installed = runner::InstalledToolOf(config, emulator.id);
  if (!installed || emulators::Binary(config, emulator) != installed->binary) return std::nullopt;
  const auto latest = emulators::Latest(config, emulator);
  if (!latest) {
    log::Warn("couldn't check for a {} update: {}", emulator.name, latest.error().message);
    return Update{.kind = "emulator",
                  .id = emulator.id,
                  .name = emulator.name,
                  .error = latest.error().message};
  }
  if (!Behind(*installed, *latest)) return std::nullopt;
  return Update{.kind = "emulator",
                .id = emulator.id,
                .name = emulator.name,
                .installed = installed->tag,
                .latest = latest->tag,
                .url = ""};
}

// Whether `path` is a tool Mira downloaded, under its tools folder.
bool Managed(const config::Config& config, const std::string& path) {
  const fs::path relative =
      fs::path(path).lexically_relative(config.File().parent_path() / "tools");
  return !path.empty() && !relative.empty() && *relative.begin() != "..";
}

// A tool Mira downloaded to `path`, from the releases of `release_kind`. One downloaded before Mira
// kept a record of its tag is compared by the version it prints.
std::optional<Update> ToolUpdate(const config::Config& config, const std::string& id,
                                 const std::string& name, const std::string& release_kind,
                                 const std::string& path) {
  if (!Managed(config, path)) return std::nullopt;
  const fs::path relative =
      fs::path(path).lexically_relative(config.File().parent_path() / "tools");
  const auto releases = runner::ListReleases(config, release_kind);
  if (!releases) {
    log::Warn("couldn't check for a {} update: {}", name, releases.error().message);
    return Update{.kind = "tool", .id = id, .name = name, .error = releases.error().message};
  }
  if (releases->empty()) return std::nullopt;
  const runner::ReleaseAsset& latest = releases->front();
  std::string installed;
  if (const auto record = runner::InstalledToolOf(config, relative.begin()->string())) {
    if (!Behind(*record, latest)) return std::nullopt;
    installed = record->tag;
  } else {
    installed = runner::ToolVersion(path);
    if (installed.empty() || MentionsVersion(installed, WithoutV(latest.tag))) return std::nullopt;
  }
  return Update{.kind = "tool",
                .id = id,
                .name = name,
                .installed = installed,
                .latest = latest.tag,
                .url = ""};
}

// Only the copy Mira downloaded, by the version its script names.
std::optional<Update> WinetricksUpdate(const config::Config& config, bool refresh) {
  const std::string path = runner::WinetricksPath();
  if (!Managed(config, path)) return std::nullopt;
  const std::string installed = runner::InstalledWinetricksVersion(path);
  if (installed.empty()) return std::nullopt;
  const auto latest = CachedTag("winetricks", refresh, runner::LatestWinetricksTag);
  if (!latest) {
    log::Warn("couldn't check for a winetricks update: {}", latest.error().message);
    return std::nullopt;
  }
  if (*latest == installed) return std::nullopt;
  return Update{.kind = "tool",
                .id = "winetricks",
                .name = "winetricks",
                .installed = installed,
                .latest = *latest,
                .url = ""};
}

}  // namespace

std::string NextStep(const std::string& installed, const std::vector<Release>& releases) {
  const auto older = [](const std::string& a, const std::string& b) {
    return strverscmp(WithoutV(a).c_str(), WithoutV(b).c_str()) < 0;
  };
  std::string step;     // the newest that takes `installed` directly
  std::string closest;  // the oldest newer one, should none
  for (const Release& release : releases) {
    const std::string version = WithoutV(release.tag);
    if (version.empty() || !std::isdigit(static_cast<unsigned char>(version[0])) ||
        !older(installed, release.tag))
      continue;
    if (closest.empty() || older(release.tag, closest)) closest = release.tag;
    if (!older(installed, release.upgrades_from) && (step.empty() || older(step, release.tag)))
      step = release.tag;
  }
  return step.empty() ? closest : step;
}

std::string ClassifyInstall(const std::string& appimage, const fs::path& exe, system::Family family,
                            const std::function<bool(const std::vector<std::string>&)>& succeeds) {
  if (!appimage.empty()) return "appimage";
  const std::string path = exe.string();
  if (!path.starts_with("/usr/") && !path.starts_with("/opt/")) return "none";
  if (family == system::Family::Debian && succeeds({"dpkg", "-S", path})) return "deb";
  if ((family == system::Family::Fedora || family == system::Family::Suse) &&
      succeeds({"rpm", "-qf", path}))
    return "rpm";
  return "manual";
}

Result<nlohmann::json> DownloadMira(
    bool every_commit,
    const std::function<void(int percent, const std::string& message)>& on_progress) {
  // Two at once would write the same download.
  static std::mutex downloading;
  const std::unique_lock lock(downloading, std::try_to_lock);
  if (!lock.owns_lock()) return Err("update_busy", "a Mira update is already downloading");
  const std::string& kind = InstallKind();
  if (kind != "appimage" && kind != "deb" && kind != "rpm")
    return Err("update_unsupported", "this copy of Mira can't update itself");
  std::string url = DevUrl();
  if (!every_commit) {
    const auto steps = MiraSteps(/*refresh=*/false);
    if (!steps) return std::unexpected(steps.error());
    if (steps->next.empty()) return Err("no_update", "this is already the latest Mira");
    url = std::format("https://api.github.com/repos/{}/releases/tags/{}", kMiraRepo, steps->next);
  }
  const auto latest =
      runner::LatestRelease(url, std::format("*.{}", kind == "appimage" ? "AppImage" : kind));
  if (!latest) return std::unexpected(latest.error());
  if (every_commit) {
    const auto commit = DevCommit(/*refresh=*/false);
    if (!commit) return std::unexpected(commit.error());
    if (*commit == MIRA_COMMIT) return Err("no_update", "this is already Mira's latest build");
  } else if (!IsNewer(latest->tag)) {
    return Err("no_update", "this is already the latest Mira");
  }
  const auto progress = [&on_progress, total = latest->size_bytes](double fraction) {
    constexpr std::int64_t kMegabyte = 1000 * 1000;
    on_progress(
        static_cast<int>(fraction * 100),
        std::format("{} MB of {} MB", static_cast<std::int64_t>(fraction * total) / kMegabyte,
                    total / kMegabyte));
  };

  std::error_code ec;
  if (kind == "appimage") {
    const fs::path appimage = std::getenv("APPIMAGE");
    const fs::path folder = appimage.parent_path();
    // Beside it, since only a rename within its folder can't leave half a file behind.
    if (::access(folder.c_str(), W_OK) != 0)
      return Err("update_not_writable",
                 std::format("Mira can't write to {}. Move its AppImage to a folder you own, or "
                             "replace it by hand.",
                             folder.string()));
    fs::path download = appimage;
    download += ".update";
    if (auto downloaded = runner::DownloadWithDigest(*latest, download, progress); !downloaded) {
      std::error_code ignored;
      fs::remove(download, ignored);
      return std::unexpected(downloaded.error());
    }
    fs::permissions(download,
                    fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec |
                        fs::perms::others_read | fs::perms::others_exec,
                    ec);
    // The old build stays as .old until the new mirad is serving, so a copy that won't start can
    // be put back by hand.
    fs::path previous = appimage;
    previous += ".old";
    // A second name for the old file, then one rename over it: the path never goes missing.
    if (!ec) {
      std::error_code ignored;
      fs::remove(previous, ignored);
      fs::create_hard_link(appimage, previous, ignored);
      if (ignored) {  // a filesystem without hard links
        fs::copy_file(appimage, previous, ignored);
        if (ignored) fs::remove(previous, ignored);  // not a partial copy that looks whole
      }
      fs::rename(download, appimage, ec);
    }
    if (ec) {
      std::error_code ignored;
      fs::remove(download, ignored);
      return Err("update_failed",
                 std::format("couldn't replace {}: {}", appimage.string(), ec.message()));
    }
    log::Info("replaced {} with Mira {}", appimage.string(), latest->tag);
    return nlohmann::json{{"install", nlohmann::json::array()}};
  }

  const fs::path folder = PackageDir();
  fs::create_directories(folder, ec);
  if (ec)
    return Err("update_failed",
               std::format("couldn't create {}: {}", folder.string(), ec.message()));
  const fs::path package = folder / latest->asset_name;
  if (auto downloaded = runner::DownloadWithDigest(*latest, package, progress); !downloaded)
    return std::unexpected(downloaded.error());
  const auto install = system::InstallFileCommand(system::DetectDistro().family, package.string());
  if (install.empty()) {
    RemoveDownloadedMira();
    return Err("update_unsupported", "Mira doesn't know how to install a package on this system");
  }
  return nlohmann::json{{"install", install}};
}

void RemoveDownloadedMira() {
  std::error_code ec;
  fs::remove_all(PackageDir(), ec);
  if (const char* appimage = std::getenv("APPIMAGE"); appimage != nullptr && *appimage != '\0') {
    for (const char* suffix : {".update", ".old"}) {
      fs::path leftover = appimage;
      leftover += suffix;
      fs::remove(leftover, ec);
    }
  }
}

std::vector<Update> FindUpdates(config::Config& config, bool refresh) {
  if (refresh) runner::ForgetCachedReleases();
  std::vector<std::future<std::optional<Update>>> checks;
  checks.push_back(std::async(std::launch::async,
                              config.GetBool("updates.every_commit") ? MiraDevUpdate : MiraUpdate,
                              refresh));
  for (const emulators::Emulator& emulator : emulators::All()) {
    if (!emulators::Downloads(emulator)) continue;
    checks.push_back(std::async(std::launch::async,
                                [&config, &emulator] { return EmulatorUpdate(config, emulator); }));
  }
  for (const library::Store& store : library::AllStores()) {
    checks.push_back(std::async(std::launch::async, [&config, &store] {
      return ToolUpdate(config, store.id, store.tool, store.release_kind,
                        store.status(config).tool.path);
    }));
    // The store's setup also updates its helper. One the tool fetches itself has no release to
    // compare with.
    if (store.helper_status && store.helper_release_kind) {
      checks.push_back(std::async(std::launch::async, [&config, &store]() -> std::optional<Update> {
        const std::string path = store.helper_status(config).path;
        if (!path.empty())
          return ToolUpdate(config, store.id, store.helper, store.helper_release_kind, path);
        // A store set up before it had a helper: offered with nothing installed.
        if (!Managed(config, store.status(config).tool.path)) return std::nullopt;
        const auto releases = runner::ListReleases(config, store.helper_release_kind);
        if (!releases || releases->empty()) return std::nullopt;
        return Update{.kind = "tool",
                      .id = store.id,
                      .name = store.helper,
                      .installed = "",
                      .latest = releases->front().tag,
                      .url = ""};
      }));
    }
  }
  checks.push_back(std::async(std::launch::async, [&config] {
    return ToolUpdate(config, "umu", "umu", "umu", runner::UmuRunPath());
  }));
  checks.push_back(std::async(std::launch::async, [&config] {
    return ToolUpdate(config, "rclone", "rclone", "rclone",
                      saves::remote::DetectRclone(config).path);
  }));
  checks.push_back(std::async(std::launch::async, [&config] {
    return ToolUpdate(config, "whisper", "whisper.cpp", "whisper",
                      voice::ManagedServerPath(config).string());
  }));
  checks.push_back(std::async(std::launch::async, WinetricksUpdate, std::cref(config), refresh));
  for (const modmanagers::ModManager& manager : modmanagers::All()) {
    checks.push_back(std::async(std::launch::async, ModManagerUpdate, std::cref(manager), refresh));
  }

  std::vector<Update> updates;
  for (auto& check : checks) {
    if (auto update = check.get()) updates.push_back(std::move(*update));
  }
  const runner::RunnerRegistry registry(config);
  for (const runner::RunnerUpdate& update : runner::FindRunnerUpdates(config, registry)) {
    updates.push_back(
        {.kind = "runner",
         .id = update.build.Reference(),
         .name = update.family.label,
         .installed = runner::BuildLabel(update.build.kind, update.build.name),
         .latest = runner::BuildLabel(update.build.kind,
                                      runner::ReleaseName(update.build.kind, update.latest)),
         .url = "",
         .release = runner::ReleaseName(update.build.kind, update.latest)});
  }
  return updates;
}

}  // namespace mira::updates
