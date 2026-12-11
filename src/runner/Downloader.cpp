#include "runner/Downloader.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <json.hpp>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <thread>

#include "config/RunnerSources.h"
#include "core/Json.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/Strings.h"
#include "runner/Curl.h"
#include "runner/Exec.h"

namespace mira::runner {
namespace {
namespace fs = std::filesystem;
using nlohmann::json;

struct Source {
  std::string repo;
  std::string asset_pattern;
  std::vector<std::string> exclude;
};

Result<Source> SourceFor(const config::Config& config, const std::string& kind) {
  if (kind == "proton" || kind == "wine") {
    const RunnerFamily family = Families(config, kind).front();
    return Source{
        .repo = family.repo, .asset_pattern = family.asset_pattern, .exclude = family.exclude};
  }
  // Not a runner kind: the store CLIs (legendary, gogdl, butler, nile,
  // humble-cli, and GOG's comet) share the same "list a GitHub repo's releases, filter assets
  // by glob" shape, so they reuse ListReleases rather than duplicating the
  // GitHub API call. Each one's repo and pattern are settings.
  if (kind == "legendary" || kind == "gog" || kind == "itch" || kind == "amazon" ||
      kind == "humble" || kind == "comet") {
    const std::string prefix = "runner_sources." + kind;
    return Source{.repo = config.GetString(prefix + ".repo"),
                  .asset_pattern = config.GetString(prefix + ".asset_pattern"),
                  .exclude = {}};
  }
  if (kind == "umu") {
    return Source{.repo = std::string(config::runner_sources::kUmuLauncherRepo),
                  .asset_pattern = std::string(config::runner_sources::kUmuLauncherAssetPattern),
                  .exclude = {}};
  }
  if (kind == "rclone") {
    return Source{.repo = std::string(config::runner_sources::kRcloneRepo),
                  .asset_pattern = std::string(config::runner_sources::kRcloneAssetPattern),
                  .exclude = {}};
  }
  if (kind == "whisper") {
    return Source{.repo = std::string(config::runner_sources::kWhisperRepo),
                  .asset_pattern = std::string(config::runner_sources::kWhisperAssetPattern),
                  .exclude = {}};
  }
  return Err("unknown_runner_kind", std::format("no downloadable source for kind \"{}\"", kind));
}

std::filesystem::path InstallDirFor(const config::Config& config, const std::string& kind) {
  const auto paths =
      config.GetPathArray(kind == "proton" ? "runner_search_paths" : "wine_search_paths");
  return paths.empty() ? fs::path() : paths.front();
}

std::string ArchiveStem(const std::string& asset_name) {
  for (const char* ext : {".tar.gz", ".tar.xz", ".tar.zst", ".tgz", ".zip"}) {
    if (asset_name.ends_with(ext))
      return asset_name.substr(0, asset_name.size() - std::strlen(ext));
  }
  return asset_name;
}

// A release's checksum for `tarball_name`: "<stem>.sha512sum" or
// "<stem>.sha256sum" beside it, or one sha256sums.txt for the whole release
// (Kron4ek).
void FindChecksum(const json& assets, const std::string& tarball_name, ReleaseAsset& out) {
  const std::string stem = ArchiveStem(tarball_name);
  std::string list;
  for (const auto& asset : assets) {
    const std::string name = asset.value("name", std::string());
    const std::string url = asset.value("browser_download_url", std::string());
    if (name == stem + ".sha512sum") {
      out.checksum_url = url;
      out.checksum_is_list = false;
      out.checksum_is_sha256 = false;
      return;
    }
    if (name == stem + ".sha256sum") {
      out.checksum_url = url;
      out.checksum_is_sha256 = true;
    }
    if (name == "sha256sums.txt") list = url;
  }
  if (!out.checksum_url.empty() || list.empty()) return;
  out.checksum_url = list;
  out.checksum_is_list = true;
  out.checksum_is_sha256 = true;
}

bool Excluded(const std::vector<std::string>& exclude, const std::string& text) {
  return std::ranges::any_of(exclude, [&](const std::string& word) { return text.contains(word); });
}

// A release's first asset that matches; one per release is expected. GitHub and Forgejo list
// assets, GitLab links under assets.links.
// Checks `target` against `checksum_file` beside it, removing the checksum file, and `target` too
// unless it matches.
Result<void> RunChecksum(bool sha256, const fs::path& target, const fs::path& checksum_file) {
  std::error_code ec;
  Command verify;
  verify.argv = {sha256 ? "sha256sum" : "sha512sum", "-c", checksum_file.filename().string()};
  verify.cwd = target.parent_path();
  const Result<ExecResult> verified = RunAndWait(verify);
  fs::remove(checksum_file, ec);
  if (!verified || verified->exit_code == 127) {  // 127: the tool couldn't be run
    fs::remove(target, ec);
    return Err("checksum_unchecked",
               std::format("couldn't run {} to check the download", verify.argv[0]));
  }
  if (verified->exit_code != 0) {
    fs::remove(target, ec);
    return Err(
        "checksum_mismatch",
        "downloaded file's checksum didn't match, so it was discarded instead of installing a "
        "corrupted or tampered build");
  }
  return {};
}

// The download writes straight into `file`, so its size against the release's says how far along it
// is.
std::jthread WatchDownload(const fs::path& file, std::int64_t total,
                           const std::function<void(double)>& on_progress) {
  return std::jthread([file, total, &on_progress](std::stop_token stop) {
    int reported = -1;
    while (!stop.stop_requested()) {
      std::error_code size_ec;
      const auto size = fs::file_size(file, size_ec);
      const int percent =
          size_ec ? 0 : static_cast<int>(std::min<std::uintmax_t>(size * 100 / total, 100));
      if (percent != reported) on_progress((reported = percent) / 100.0);
      std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
  });
}

std::optional<ReleaseAsset> AssetOf(const json& release, const std::string& pattern,
                                    const std::vector<std::string>& exclude) {
  if (!release.is_object() || !release.contains("assets")) return std::nullopt;
  const bool gitlab = release["assets"].is_object();
  const json& assets = gitlab ? release["assets"].value("links", json::array()) : release["assets"];
  if (!assets.is_array()) return std::nullopt;
  for (const auto& asset : assets) {
    const std::string name = core::JsonString(asset, "name");
    if (!strings::GlobMatch(pattern, name) || Excluded(exclude, name) || !ForThisMachine(name))
      continue;
    ReleaseAsset entry;
    entry.tag = core::JsonString(release, "tag_name");
    entry.asset_name = name;
    entry.download_url = core::JsonString(asset, gitlab ? "url" : "browser_download_url");
    entry.size_bytes = core::JsonInt(asset, "size");
    entry.digest = core::JsonString(asset, "digest");
    entry.published_at = core::JsonString(release, gitlab ? "released_at" : "published_at");
    FindChecksum(assets, name, entry);
    return entry;
  }
  return std::nullopt;
}

// Lists `repo`'s releases, keeping the first asset per release that matches: the newest 10, or with
// `every` up to the newest 500.
Result<std::vector<ReleaseAsset>> FetchReleases(const std::string& repo, const std::string& pattern,
                                                const std::vector<std::string>& exclude,
                                                bool every = false) {
  const int per_page = every ? 100 : 10;
  std::vector<ReleaseAsset> releases;
  for (int page = 1; page <= (every ? 5 : 1); ++page) {
    const Result<json> listed =
        CurlJson(std::format("https://api.github.com/repos/{}/releases?per_page={}&page={}", repo,
                             per_page, page),
                 30, std::chrono::minutes(10));
    // Older pages are extra: the newer ones still count without them.
    if (!listed && page > 1) break;
    if (!listed)
      return Err("github_api_error",
                 std::format("couldn't list releases for {}: {}", repo, listed.error().message),
                 kGitHubHint);
    const json& parsed = *listed;
    if (!parsed.is_array()) {
      return Err("github_api_error",
                 std::format("couldn't list releases for {}: {}", repo, parsed.dump()),
                 kGitHubHint);
    }
    for (const auto& release : parsed) {
      if (auto entry = AssetOf(release, pattern, exclude)) releases.push_back(std::move(*entry));
    }
    if (std::ssize(parsed) < per_page) break;
  }
  return releases;
}

// Downloads `asset` to `target` and verifies it against
// asset.checksum_url if the release had one -- the part DownloadAndInstall
// and InstallToolBinary share before they diverge on what to do with the
// downloaded file (extract a tarball vs. chmod a bare/extracted binary).
// `target`'s own filename must equal asset.asset_name for the checksum
// file's recorded name to match what sha512sum -c finds on disk --
// callers that want a different final name rename after this returns.
Result<void> DownloadVerified(const ReleaseAsset& asset, const fs::path& target) {
  // No checksum file, but GitHub published the asset's digest.
  if (asset.checksum_url.empty() && asset.digest.starts_with("sha256:"))
    return DownloadWithDigest(asset, target, {});
  std::error_code ec;
  if (auto downloaded = CurlDownload(asset.download_url, target); !downloaded) return downloaded;

  if (asset.checksum_url.empty()) {
    log::Warn("no checksum available for {}, installing unverified", asset.asset_name);
    return {};
  }

  const fs::path checksum_file =
      target.parent_path() /
      (asset.asset_name + (asset.checksum_is_sha256 ? ".sha256sum" : ".sha512sum"));
  if (auto fetched = CurlDownload(asset.checksum_url, checksum_file); !fetched) {
    fs::remove(target, ec);
    fs::remove(checksum_file, ec);
    return Err("checksum_fetch_failed", "couldn't fetch the checksum file to verify the download");
  }

  if (asset.checksum_is_sha256) {
    // Keep only this asset's line, so other files a list names aren't checked.
    std::ifstream in(checksum_file);
    std::string line, mine;
    while (std::getline(in, line)) {
      if (line.ends_with(" " + asset.asset_name) || line.ends_with("*" + asset.asset_name))
        mine = line;
    }
    in.close();
    if (mine.empty()) {
      fs::remove(target, ec);
      fs::remove(checksum_file, ec);
      return Err("checksum_missing",
                 std::format("the checksum file doesn't list {}", asset.asset_name));
    }
    std::ofstream out(checksum_file, std::ios::trunc);
    out << mine << "\n";
    out.close();  // so a failed flush counts too
    if (!out) {
      fs::remove(target, ec);
      fs::remove(checksum_file, ec);
      return Err("download_failed", std::format("couldn't write {}", checksum_file.string()));
    }
  }

  return RunChecksum(asset.checksum_is_sha256, target, checksum_file);
}

// Recursively searches `dir` for a regular file named `name`, for pulling
// a known binary out of an archive whose internal layout isn't assumed
// (e.g. butler-linux-amd64.zip nests everything under "linux-amd64/").
std::optional<fs::path> FindFileNamed(const fs::path& dir, const std::string& name) {
  std::error_code ec;
  std::error_code entry_ec;
  for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
    if (it->is_regular_file(entry_ec) && it->path().filename() == name) return it->path();
  }
  return std::nullopt;
}

// Moves everything in `from` into `to`, all or nothing: an entry already in `to` fails it before
// anything moves, and a move that fails takes the ones already moved back out.
Result<void> MoveAllInto(const fs::path& from, const fs::path& to) {
  const std::vector<fs::path> entries = paths::ListDir(from);
  std::error_code ec;
  for (const fs::path& entry : entries) {
    if (fs::exists(to / entry.filename(), ec)) {
      return Err("install_failed",
                 std::format("{} is already there", (to / entry.filename()).string()));
    }
  }
  std::vector<fs::path> moved;
  for (const fs::path& entry : entries) {
    fs::rename(entry, to / entry.filename(), ec);
    if (ec) {
      const std::string message = ec.message();
      for (const fs::path& done : moved) fs::remove_all(done, ec);
      return Err("install_failed", std::format("couldn't move {} into place: {}",
                                               entry.filename().string(), message));
    }
    moved.push_back(to / entry.filename());
  }
  return {};
}

bool IsZip(const std::string& asset_name) {
  return asset_name.ends_with(".zip");
}
bool IsTarball(const std::string& asset_name) {
  // Xenia Canary's is "xenia_canary_linux.tar_.xz".
  return asset_name.ends_with(".tar") || asset_name.ends_with(".tar_.xz") ||
         asset_name.ends_with(".tar.gz") || asset_name.ends_with(".tar.xz") ||
         asset_name.ends_with(".tar.zst") || asset_name.ends_with(".tgz");
}

Result<void> Chmod(const fs::path& path) {
  std::error_code ec;
  fs::permissions(path,
                  fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec |
                      fs::perms::others_read | fs::perms::others_exec,
                  ec);
  if (ec) return Err("chmod_failed", ec.message());
  return {};
}

}  // namespace

bool ForThisMachine(const std::string& asset_name, bool arm) {
  // Releases such as UMU-Proton's ship an ARM and an x86_64 build side by side, either can sort
  // first. A name that gives no architecture is taken as fine.
  const auto names = [&](std::initializer_list<const char*> marks) {
    return std::ranges::any_of(marks, [&](const char* mark) { return asset_name.contains(mark); });
  };
  return arm ? !names({"x86_64", "amd64"}) : !names({"aarch64", "arm64"});
}

Result<std::vector<ReleaseAsset>> ListReleases(const config::Config& config,
                                               const std::string& kind) {
  if (kind == "proton" || kind == "wine") return ListFamilyReleases(Families(config, kind).front());
  const Result<Source> source = SourceFor(config, kind);
  if (!source) return std::unexpected(source.error());
  // Through the same cache, so an Updates check doesn't ask GitHub again within minutes.
  RunnerFamily family;
  family.repo = source->repo;
  family.asset_pattern = source->asset_pattern;
  family.exclude = source->exclude;
  return ListFamilyReleases(family);
}

std::vector<RunnerFamily> Families(const config::Config& config, const std::string& kind) {
  namespace rs = config::runner_sources;
  std::vector<RunnerFamily> all = {
      {.id = "proton_umu",
       .kind = "proton",
       .label = "UMU-Proton",
       .repo = std::string(rs::kUmuProtonRepo),
       .asset_pattern = "UMU-Proton-*.tar.gz",
       .build_pattern = "UMU-Proton-*",
       .exclude = {}},
      {.id = "proton_ge",
       .kind = "proton",
       .label = "GE-Proton",
       .repo = config.GetString("runner_sources.proton_ge.repo"),
       .asset_pattern = config.GetString("runner_sources.proton_ge.asset_pattern"),
       .build_pattern = "GE-Proton*",
       .exclude = {}},
      {.id = "proton_cachyos",
       .kind = "proton",
       .label = "Proton-CachyOS",
       .repo = std::string(rs::kProtonCachyOSRepo),
       .asset_pattern = std::string(rs::kProtonCachyOSAssetPattern),
       .build_pattern = "cachyos-*-slr",
       .exclude = {}},
      {.id = "proton_em",
       .kind = "proton",
       .label = "Proton-EM",
       .repo = std::string(rs::kProtonEMRepo),
       .asset_pattern = "proton-EM-*.tar.xz",
       .build_pattern = "proton-EM-*",
       .exclude = {}},
      {.id = "proton_sarek",
       .kind = "proton",
       .label = "Proton-Sarek (older GPUs)",
       .repo = std::string(rs::kProtonSarekRepo),
       .asset_pattern = "Proton-Sarek*.tar.gz",
       .build_pattern = "Proton-Sarek*",
       .exclude = {"async"}},
      {.id = "wine_staging_tkg",
       .kind = "wine",
       .label = "Wine staging-tkg (Kron4ek)",
       .repo = config.GetString("runner_sources.wine.repo"),
       .asset_pattern = config.GetString("runner_sources.wine.asset_pattern"),
       .build_pattern = "wine-*-staging-tkg-amd64",
       .exclude = {}},
      {.id = "wine_staging",
       .kind = "wine",
       .label = "Wine staging (Kron4ek)",
       .repo = std::string(rs::kKron4ekRepo),
       .asset_pattern = "wine-*-staging-amd64.tar.xz",
       .build_pattern = "wine-*-staging-amd64",
       .exclude = {"tkg"}},
      {.id = "wine_vanilla",
       .kind = "wine",
       .label = "Wine (Kron4ek)",
       .repo = std::string(rs::kKron4ekRepo),
       .asset_pattern = "wine-*-amd64.tar.xz",
       .build_pattern = "wine-*-amd64",
       .exclude = {"staging", "proton"}},
      {.id = "wine_ge",
       .kind = "wine",
       .label = "Wine-GE (archived)",
       .repo = std::string(rs::kWineGERepo),
       .asset_pattern = "*x86_64.tar.xz",
       .build_pattern = "lutris-GE-Proton*",
       .exclude = {}},
      {.id = "wine_lutris",
       .kind = "wine",
       .label = "Lutris Wine (archived)",
       .repo = std::string(rs::kLutrisWineRepo),
       .asset_pattern = "wine-lutris-*-x86_64.tar.xz",
       .build_pattern = "lutris-*-x86_64",
       .exclude = {"GE-Proton"}},
  };
  if (kind.empty()) return all;
  std::erase_if(all, [&](const RunnerFamily& family) { return family.kind != kind; });
  return all;
}

std::optional<RunnerFamily> FindFamily(const config::Config& config, const std::string& id) {
  for (RunnerFamily& family : Families(config, "")) {
    if (family.id == id) return std::move(family);
  }
  return std::nullopt;
}

std::optional<RunnerFamily> FamilyOfBuild(const config::Config& config, const std::string& kind,
                                          const std::string& name, const std::string& folder) {
  const auto matches = [](const RunnerFamily& family, const std::string& text) {
    return strings::GlobMatch(family.build_pattern, text) && !Excluded(family.exclude, text);
  };
  for (RunnerFamily& family : Families(config, kind)) {
    if (matches(family, folder) || (kind == "proton" && matches(family, name)))
      return std::move(family);
  }
  return std::nullopt;
}

bool IsInstalledAs(const std::string& kind, const std::string& name, const std::string& folder,
                   const ReleaseAsset& asset) {
  const std::string stem = ArchiveStem(asset.asset_name);
  // Wine-GE's "wine-lutris-GE-…" unpacks to "lutris-GE-…"; Proton builds
  // name themselves after the release tag in their version file.
  return folder == stem || "wine-" + folder == stem || (kind == "proton" && name == asset.tag);
}

std::string ReleaseName(const std::string& kind, const ReleaseAsset& asset) {
  return kind == "wine" ? ArchiveStem(asset.asset_name) : asset.tag;
}

std::string BuildLabel(const std::string& kind, const std::string& name) {
  if (kind != "wine") return name;
  std::string text = name.starts_with("wine-lutris-") ? name.substr(5) : name;
  for (const char* suffix : {"-x86_64", "-amd64"}) {
    if (text.ends_with(suffix)) text.resize(text.size() - std::strlen(suffix));
  }
  if (text.starts_with("lutris-GE-Proton")) return "Wine-GE " + text.substr(16);
  if (text.starts_with("lutris-")) return "Lutris Wine " + text.substr(7);
  if (text.starts_with("wine-")) {
    // "wine-11.18-staging-tkg" reads "Wine 11.18 staging-tkg".
    std::string rest = text.substr(5);
    if (const auto dash = rest.find('-'); dash != std::string::npos) rest[dash] = ' ';
    return "Wine " + rest;
  }
  return name;
}

namespace {
using Clock = std::chrono::steady_clock;
struct CachedReleases {
  Clock::time_point at;
  std::vector<ReleaseAsset> releases;
};
std::mutex release_cache_mutex;
std::map<std::string, CachedReleases> release_cache;
std::map<std::string, std::pair<Clock::time_point, ReleaseAsset>> latest_cache;  // by url|pattern
}  // namespace

Result<std::vector<ReleaseAsset>> ListFamilyReleases(const RunnerFamily& family, bool every) {
  std::string key = family.repo + "|" + family.asset_pattern + (every ? "|every" : "");
  for (const std::string& out : family.exclude) key += "|-" + out;
  {
    std::lock_guard lock(release_cache_mutex);
    if (auto it = release_cache.find(key);
        it != release_cache.end() && Clock::now() - it->second.at < std::chrono::minutes(10)) {
      return it->second.releases;
    }
  }
  auto releases = FetchReleases(family.repo, family.asset_pattern, family.exclude, every);
  std::lock_guard lock(release_cache_mutex);
  if (!releases) {
    // GitHub allows 60 unauthenticated requests an hour and a full listing takes up to 5: when it
    // won't answer, the list seen earlier beats an error.
    if (const auto it = release_cache.find(key); it != release_cache.end()) {
      log::Warn("{}; using the list from earlier", releases.error().message);
      return it->second.releases;
    }
    return releases;
  }
  release_cache[key] = {Clock::now(), *releases};
  return releases;
}

void ForgetCachedReleases() {
  std::lock_guard lock(release_cache_mutex);
  // Expired, not erased, so they still stand in when GitHub won't answer.
  for (auto& [key, cached] : release_cache) cached.at = {};
  latest_cache.clear();
}

Result<void> DownloadAndInstall(const config::Config& config, const std::string& kind,
                                const ReleaseAsset& asset,
                                const std::function<void(double)>& on_progress) {
  // Two requests for one build would download and extract into the same folder.
  static std::mutex in_flight_mutex;
  static std::set<std::string> in_flight;
  const std::string in_flight_key = kind + "|" + asset.tag;
  {
    const std::lock_guard lock(in_flight_mutex);
    if (!in_flight.insert(in_flight_key).second) {
      return Err("already_installing",
                 std::format("{} {} is already being installed", kind, asset.tag));
    }
  }
  const struct Release {
    const std::string& key;
    ~Release() {
      const std::lock_guard lock(in_flight_mutex);
      in_flight.erase(key);
    }
  } release{in_flight_key};

  const fs::path install_dir = InstallDirFor(config, kind);
  if (install_dir.empty()) {
    return Err("no_search_path", std::format("no {} search path configured to install into", kind));
  }
  std::error_code ec;
  fs::create_directories(install_dir, ec);
  if (ec) return Err("install_dir_failed", ec.message());

  // Downloaded into the install dir itself so a same-filesystem rename
  // isn't a concern and there's nothing to clean up across filesystems;
  // both the archive and (if present) its checksum file are removed again
  // once extraction succeeds.
  const fs::path archive = install_dir / asset.asset_name;
  std::jthread watch;
  if (on_progress && asset.size_bytes > 0)
    watch = WatchDownload(archive, asset.size_bytes, on_progress);
  auto downloaded = DownloadVerified(asset, archive);
  if (watch.joinable()) {
    watch.request_stop();
    watch.join();
  }
  if (!downloaded) return downloaded;

  // Extracted aside and moved in, so a failed extraction never leaves a half-built runner Discover
  // accepts.
  const fs::path staging = install_dir / (".extracting-" + asset.asset_name);
  fs::remove_all(staging, ec);
  fs::create_directories(staging, ec);
  Result<void> extracted = Extract(archive, staging);
  fs::remove(archive, ec);
  if (extracted) extracted = MoveAllInto(staging, install_dir);
  fs::remove_all(staging, ec);
  return extracted;
}

static Result<ReleaseAsset> FetchLatest(const std::string& url, const std::string& pattern,
                                        const std::vector<std::string>& exclude);

// Cached ten minutes like the release lists: GitHub allows 60 unsigned requests an hour.
Result<ReleaseAsset> LatestRelease(const std::string& url, const std::string& pattern,
                                   const std::vector<std::string>& exclude) {
  std::string key = url + "|" + pattern;
  for (const std::string& out : exclude) key += "|-" + out;
  {
    std::lock_guard lock(release_cache_mutex);
    if (auto it = latest_cache.find(key);
        it != latest_cache.end() && Clock::now() - it->second.first < std::chrono::minutes(10))
      return it->second.second;
  }
  auto latest = FetchLatest(url, pattern, exclude);
  if (!latest) return latest;
  std::lock_guard lock(release_cache_mutex);
  latest_cache[key] = {Clock::now(), *latest};
  return latest;
}

static Result<ReleaseAsset> FetchLatest(const std::string& url, const std::string& pattern,
                                        const std::vector<std::string>& exclude) {
  const Result<json> release = CurlJson(url);
  if (!release)
    return Err("release_api_error",
               std::format("couldn't read {}: {}", url, release.error().message), kGitHubHint);
  // GitHub and Forgejo answer a missing release with {"message": "Not Found"}, and a refusal
  // (such as a rate limit) with its reason.
  if (const std::string message = release->is_object() ? core::JsonString(*release, "message") : "";
      !message.empty()) {
    if (message == "Not Found")
      return Err("release_not_found", std::format("there's no release at {}", url));
    return Err("release_api_error", std::format("{} answered: {}", url, message), kGitHubHint);
  }
  auto asset = AssetOf(*release, pattern, exclude);
  if (!asset)
    return Err("no_release_asset",
               std::format("the latest release at {} has no file matching {}", url, pattern));
  return *asset;
}

Result<void> DownloadWithDigest(const ReleaseAsset& asset, const fs::path& target,
                                const std::function<void(double)>& on_progress) {
  constexpr std::string_view kPrefix = "sha256:";
  if (!asset.digest.starts_with(kPrefix))
    return Err("checksum_missing", std::format("{} has no checksum to verify", asset.asset_name));
  std::jthread watch;
  if (on_progress && asset.size_bytes > 0)
    watch = WatchDownload(target, asset.size_bytes, on_progress);
  if (auto downloaded = CurlDownload(asset.download_url, target); !downloaded) return downloaded;

  fs::path checksum_file = target;
  checksum_file += ".sha256sum";
  std::ofstream out(checksum_file);
  out << asset.digest.substr(kPrefix.size()) << "  " << target.filename().string() << "\n";
  out.close();  // so a failed flush counts too
  if (!out) {
    std::error_code ec;
    fs::remove(target, ec);
    fs::remove(checksum_file, ec);
    return Err("download_failed", std::format("couldn't write {}", checksum_file.string()));
  }
  return RunChecksum(/*sha256=*/true, target, checksum_file);
}

namespace {

fs::path ToolDir(const config::Config& config, const std::string& tool_name) {
  return config.File().parent_path() / "tools" / tool_name;
}

// .version: the release tag, the binary's path in the tool's folder, and when it was published.
Result<fs::path> Recorded(const fs::path& tool_dir, const ReleaseAsset& asset,
                          const fs::path& binary) {
  const fs::path record = tool_dir / ".version";
  const fs::path pending = tool_dir / ".version.tmp";
  std::ofstream out(pending, std::ios::trunc);
  out << asset.tag << "\n"
      << binary.lexically_relative(tool_dir).string() << "\n"
      << asset.published_at << "\n";
  out.close();  // so a failed flush counts too
  std::error_code ec;
  if (out) fs::rename(pending, record, ec);
  if (!out || ec) {
    fs::remove(pending, ec);
    return Err("download_failed", std::format("couldn't write {}", record.string()));
  }
  return binary;
}

}  // namespace

std::optional<InstalledTool> InstalledToolOf(const config::Config& config,
                                             const std::string& tool_name) {
  std::ifstream in(ToolDir(config, tool_name) / ".version");
  InstalledTool tool;
  std::string binary;
  if (!std::getline(in, tool.tag) || !std::getline(in, binary) || binary.empty())
    return std::nullopt;
  std::getline(in, tool.published_at);
  tool.binary = ToolDir(config, tool_name) / binary;
  return tool;
}

Result<fs::path> InstallToolBinary(const config::Config& config, const std::string& tool_name,
                                   const ReleaseAsset& asset, const std::string& binary_name,
                                   bool require_digest) {
  // Two setups of one tool would share .downloading and remove each other's files.
  static std::mutex in_flight_mutex;
  static std::set<std::string> in_flight;
  {
    const std::lock_guard lock(in_flight_mutex);
    if (!in_flight.insert(tool_name).second) {
      return Err("already_installing", std::format("{} is already being installed", tool_name));
    }
  }
  const struct Release {
    const std::string& key;
    ~Release() {
      const std::lock_guard lock(in_flight_mutex);
      in_flight.erase(key);
    }
  } release{tool_name};

  const fs::path tool_dir = ToolDir(config, tool_name);
  std::error_code ec;
  fs::create_directories(tool_dir, ec);
  if (ec) return Err("install_dir_failed", ec.message());

  // Downloaded beside the installed tool, never over it, so a failed or cut-short download leaves
  // it working.
  const fs::path download_dir = tool_dir / ".downloading";
  fs::remove_all(download_dir, ec);
  fs::create_directories(download_dir, ec);
  if (ec) return Err("install_dir_failed", ec.message());
  const fs::path downloaded = download_dir / asset.asset_name;
  const Result<void> fetched =
      require_digest ? DownloadWithDigest(asset, downloaded) : DownloadVerified(asset, downloaded);
  if (!fetched) {
    fs::remove_all(download_dir, ec);
    return std::unexpected(fetched.error());
  }

  const fs::path target = tool_dir / binary_name;
  if (IsZip(asset.asset_name) || IsTarball(asset.asset_name)) {
    // Searched in its own extraction, so a binary left from an older release's layout is never
    // found instead. Only the archive's own entries are replaced: the folder also holds tool data
    // (itch's butler.db).
    const fs::path staging = tool_dir / (".extracting-" + asset.asset_name);
    fs::remove_all(staging, ec);
    fs::create_directories(staging, ec);
    const Result<void> extracted = Extract(downloaded, staging);
    fs::remove_all(download_dir, ec);
    const auto found = extracted ? FindFileNamed(staging, binary_name) : std::nullopt;
    if (!found) {
      fs::remove_all(staging, ec);
      if (!extracted) return std::unexpected(extracted.error());
      return Err("binary_not_found", std::format("{} didn't contain a file named \"{}\"",
                                                 asset.asset_name, binary_name));
    }
    // The old files go aside rather than away, so a failed move puts them back.
    std::vector<fs::path> set_aside;
    for (const fs::path& entry : paths::ListDir(staging)) {
      const fs::path old = tool_dir / entry.filename();
      if (!fs::exists(fs::symlink_status(old, ec))) continue;
      // One left by a crash would make the rename fail.
      fs::remove_all(old.string() + ".mira-old", ec);
      fs::rename(old, old.string() + ".mira-old", ec);
      if (!ec) set_aside.push_back(old);
    }
    const Result<void> moved = MoveAllInto(staging, tool_dir);
    for (const fs::path& old : set_aside) {
      const fs::path aside = old.string() + ".mira-old";
      if (moved) {
        fs::remove_all(aside, ec);
      } else {
        fs::rename(aside, old, ec);
      }
    }
    fs::remove_all(staging, ec);
    if (!moved) return std::unexpected(moved.error());
    const fs::path binary = tool_dir / found->lexically_relative(staging);
    // Recorded first: a binary that can't be made executable then reads as not installed.
    const Result<fs::path> recorded = Recorded(tool_dir, asset, binary);
    if (!recorded) return recorded;
    if (auto chmodded = Chmod(binary); !chmodded) return std::unexpected(chmodded.error());
    return recorded;
  }

  fs::rename(downloaded, target, ec);
  const std::error_code renamed = ec;
  fs::remove_all(download_dir, ec);
  if (renamed) return Err("install_failed", renamed.message());
  const Result<fs::path> recorded = Recorded(tool_dir, asset, target);
  if (!recorded) return recorded;
  if (auto chmodded = Chmod(target); !chmodded) return std::unexpected(chmodded.error());
  return recorded;
}

}  // namespace mira::runner
