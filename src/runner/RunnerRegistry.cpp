#include "runner/RunnerRegistry.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <filesystem>
#include <format>
#include <map>
#include <memory>
#include <set>
#include <system_error>
#include <tuple>

#include "config/Schema.h"
#include "core/Log.h"
#include "core/Strings.h"
#include "library/GameIdentity.h"
#include "runner/BrowserRunner.h"
#include "runner/Downloader.h"
#include "runner/EmulatorRunner.h"
#include "runner/NativeRunner.h"
#include "runner/ProtonRunner.h"
#include "runner/SteamRunner.h"
#include "runner/UmuDatabase.h"
#include "runner/WineRunner.h"
#include "steam/AppCache.h"
#include "steam/SteamDetector.h"
#include "system/Packages.h"

namespace mira::runner {
namespace {

// Orders builds of one runner kind for "latest". Proton's version field is a
// bare unix timestamp; Wine's is a string like "wine-10.0 (Staging)", where
// parsing from the front yields nothing at all and made every build compare
// equal, so scan to the first digit and read up to two dotted components.
// Only ever compares builds of the same kind, so the differing scales between
// kinds don't matter.
std::int64_t ParseVersion(const std::string& version) {
  size_t i = version.find_first_of("0123456789");
  if (i == std::string::npos) return 0;

  std::int64_t major = 0;
  const auto* begin = version.data() + i;
  const auto* end = version.data() + version.size();
  const auto first = std::from_chars(begin, end, major);
  if (first.ec != std::errc{}) return 0;

  std::int64_t minor = 0;
  if (first.ptr != end && *first.ptr == '.') {
    std::from_chars(first.ptr + 1, end, minor);
  }
  return major * 1000 + minor;
}

// What fits one game: a build with its protonfix, then the Proton Steam picks for it.
struct GameFit {
  std::optional<UmuMatch> identity;
  std::optional<std::filesystem::path> valve;
};

GameFit FitFor(const config::Config& config, const model::Game* game) {
  if (game == nullptr) return {};
  GameFit fit{.identity = UmuIdentity(config, *game), .valve = std::nullopt};
  if (const std::string appid = library::Identify(config, *game).steam_appid; !appid.empty()) {
    if (const auto root = steam::FindSteamRoot(config))
      fit.valve = steam::ValveProtonFor(*root, appid);
  }
  return fit;
}

std::pair<bool, bool> FitRank(const GameFit& fit, const model::RunnerBuild& build) {
  std::error_code ec;
  const bool fixed = fit.identity && HasProtonFix(build.path, *fit.identity);
  const bool valve = fit.valve && std::filesystem::equivalent(*fit.valve, build.path, ec);
  return {fixed, valve};
}

// "auto"'s order: what fits the game, then a build the distro packages (kept current by the
// package manager, and tuned for that system), then Mira's preferred families, then the newest.
std::tuple<bool, bool, bool, int, std::int64_t> AutoRank(const config::Config& config,
                                                         const GameFit& fit,
                                                         const model::RunnerBuild& build) {
  const bool packaged = build.path.starts_with("/usr/") || build.path.starts_with("/opt/");
  const std::vector<RunnerFamily> families = Families(config, build.kind);
  const std::filesystem::path dir =
      build.kind == "wine" ? std::filesystem::path(build.path).parent_path().parent_path()
                           : std::filesystem::path(build.path);
  int preference = 0;
  if (auto family = FamilyOfBuild(config, build.kind, build.release, dir.filename().string())) {
    const auto at = std::ranges::find(families, family->id, &RunnerFamily::id);
    preference = static_cast<int>(families.end() - at);
  }
  const auto [fixed, valve] = FitRank(fit, build);
  return {fixed, valve, packaged, preference, ParseVersion(build.version)};
}

const model::RunnerBuild& PickFor(const config::Config& config,
                                  const std::vector<model::RunnerBuild>& builds,
                                  const GameFit& fit) {
  return *std::ranges::max_element(
      builds, {}, [&](const model::RunnerBuild& build) { return AutoRank(config, fit, build); });
}

}  // namespace

std::vector<model::RunnerBuild> InAutoOrder(const config::Config& config,
                                            std::vector<model::RunnerBuild> builds) {
  const auto kind_rank = [](const model::RunnerBuild& build) {
    return build.kind == "proton" ? 0 : build.kind == "wine" ? 1 : 2;
  };
  std::ranges::stable_sort(builds, [&](const model::RunnerBuild& a, const model::RunnerBuild& b) {
    if (kind_rank(a) != kind_rank(b)) return kind_rank(a) < kind_rank(b);
    if (kind_rank(a) == 2 || a.kind != b.kind) return false;
    return AutoRank(config, {}, a) > AutoRank(config, {}, b);
  });
  return builds;
}

std::int64_t BuildOrder(const model::RunnerBuild& build) {
  return ParseVersion(build.version);
}

RunnerRegistry::RunnerRegistry(config::Config& config) : config_(config) {
  auto native = std::make_unique<NativeRunner>();
  auto proton = std::make_unique<ProtonRunner>(config);
  auto wine = std::make_unique<WineRunner>();
  auto steam = std::make_unique<SteamRunner>();
  runners_[native->kind()] = std::move(native);
  runners_[proton->kind()] = std::move(proton);
  runners_[wine->kind()] = std::move(wine);
  runners_[steam->kind()] = std::move(steam);
  auto emulator = std::make_unique<EmulatorRunner>(config);
  runners_[emulator->kind()] = std::move(emulator);
  auto browser = std::make_unique<BrowserRunner>(config);
  runners_[browser->kind()] = std::move(browser);
}

// One build, discovered once. On a normal Arch/Steam setup `~/.steam/steam`
// symlinks to `~/.local/share/Steam`, which `libraryfolders.vdf` also lists,
// so the same Proton build gets found twice under different `path`s but the
// same `kind:name` reference. Dedupe on resolved path first (the actual
// cause), then on reference (two builds sharing one are indistinguishable
// to any client).
std::vector<model::RunnerBuild> DeduplicateBuilds(std::vector<model::RunnerBuild> builds) {
  std::vector<model::RunnerBuild> unique;
  std::set<std::string> seen_paths;
  std::set<std::string> seen_references;

  for (model::RunnerBuild& build : builds) {
    std::error_code ec;
    const std::filesystem::path resolved = std::filesystem::weakly_canonical(build.path, ec);
    const std::string path_key = ec ? build.path : resolved.string();
    if (!build.path.empty() && !seen_paths.insert(path_key).second) continue;
    if (!seen_references.insert(build.Reference()).second) continue;
    unique.push_back(std::move(build));
  }
  return unique;
}

const model::RunnerBuild& PickAuto(const config::Config& config,
                                   const std::vector<model::RunnerBuild>& builds) {
  return PickFor(config, builds, {});
}

const std::vector<model::RunnerBuild>& RunnerRegistry::BuildsFor(const std::string& kind) const {
  // Discovery is not free: WineRunner spawns `wine --version` per build,
  // and one scan resolves a runner for every new game it finds. A registry
  // is constructed per scan/request, so caching for its lifetime removes the
  // repeated cost without ever going stale in practice.
  std::lock_guard lock(cache_mutex_);
  if (auto it = cache_.find(kind); it != cache_.end()) return it->second;
  const auto runner = runners_.find(kind);
  if (runner == runners_.end()) return cache_[kind];  // empty
  return cache_[kind] = DeduplicateBuilds(runner->second->Discover(config_));
}

std::string RunnerRegistry::RefForRecordedName(std::string_view recorded) const {
  const auto squash = [](std::string_view text) {
    std::string out;
    for (const char c : text)
      if (std::isalnum(static_cast<unsigned char>(c)))
        out += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
  };
  const std::string wanted = squash(recorded);
  if (wanted.empty()) return {};
  for (const model::RunnerBuild& build : BuildsFor("proton")) {
    std::string name = squash(build.name);
    if (name.empty()) continue;
    std::string flipped = name;
    // GE-Proton9-1 is also written Proton-GE-9-1.
    if (name.starts_with("geproton")) flipped = "protonge" + name.substr(8);
    if (wanted.ends_with(name) || wanted.ends_with(flipped)) return build.Reference();
  }
  return {};
}

std::vector<model::RunnerBuild> RunnerRegistry::DiscoverAll() const {
  std::vector<model::RunnerBuild> all;
  for (const auto& [kind, runner] : runners_) {
    const std::vector<model::RunnerBuild>& found = BuildsFor(kind);
    all.insert(all.end(), found.begin(), found.end());
  }
  return all;
}

const IRunner* RunnerRegistry::FindByKind(const std::string& kind) const {
  const auto it = runners_.find(kind);
  return it == runners_.end() ? nullptr : it->second.get();
}

Result<RunnerRegistry::Resolved> RunnerRegistry::Resolve(const std::string& runner_ref,
                                                         const model::Game* game) const {
  const auto split = strings::SplitOnce(runner_ref, ':');
  if (!split) {
    return Err("invalid_runner_ref", std::format("\"{}\" is not \"kind:name\"", runner_ref));
  }
  const std::string kind(split->first);
  const std::string name(split->second);

  const auto runner_it = runners_.find(kind);
  if (runner_it == runners_.end()) {
    return Err("unknown_runner_kind", std::format("no runner of kind \"{}\"", kind));
  }
  const IRunner* runner = runner_it->second.get();
  if (!runner->UsesBuilds()) return Resolved{runner, std::nullopt};  // native

  const std::vector<model::RunnerBuild>& builds = BuildsFor(kind);
  if (builds.empty() && kind == "browser") {
    if (BrowsersFromFlathub()) {
      return Err("missing_browser", "HTML games need a browser, and none is installed",
                 "Install Chromium from Flathub, in your software center.", ChromiumFix());
    }
    // A browser is a system package, so the error offers installing one.
    if (auto required = system::RequireFeature("browser", "HTML games"); !required)
      return std::unexpected(required.error());
  }
  if (builds.empty()) {
    return Err("runner_build_not_found", std::format("no {} builds are installed", kind),
               std::format("Install a {} build.", kind), Fix::Runners());
  }

  // Browsers are found best first; the others are ranked.
  if (name == "auto" && kind == "browser") return Resolved{runner, builds.front()};
  if (name == "auto") {
    return Resolved{runner,
                    PickFor(config_, builds, kind == "proton" ? FitFor(config_, game) : GameFit{})};
  }
  if (name == "latest") {
    auto newest = std::ranges::max_element(
        builds, {}, [](const model::RunnerBuild& build) { return ParseVersion(build.version); });
    return Resolved{runner, *newest};
  }

  const auto match = std::ranges::find(builds, name, &model::RunnerBuild::name);
  if (match == builds.end()) {
    if (auto stand_in = StandIn(runner_ref)) {
      log::Info("{} isn't installed anymore: using {}", runner_ref, stand_in->Reference());
      return Resolved{runner, std::move(*stand_in)};
    }
    return Err("runner_build_not_found",
               std::format("the {} build \"{}\" isn't installed anymore", kind, name),
               "Install it again, or choose another runner.", Fix::Runners());
  }
  return Resolved{runner, *match};
}

std::optional<model::RunnerBuild> RunnerRegistry::StandIn(const std::string& runner_ref) const {
  const auto split = strings::SplitOnce(runner_ref, ':');
  if (!split) return std::nullopt;
  const std::string kind(split->first);
  const std::string name(split->second);
  const IRunner* runner = FindByKind(kind);
  if (runner == nullptr || !runner->UsesBuilds() || name == "auto" || name == "latest")
    return std::nullopt;
  const std::vector<model::RunnerBuild>& builds = BuildsFor(kind);
  if (std::ranges::contains(builds, name, &model::RunnerBuild::name)) return std::nullopt;

  const auto masked = [](std::string text) {
    std::erase_if(text, [](unsigned char c) { return std::isdigit(c); });
    return text;
  };
  const model::RunnerBuild* newest = nullptr;
  for (const model::RunnerBuild& build : builds) {
    if (masked(build.name) != masked(name)) continue;
    if (!newest || ParseVersion(build.version) > ParseVersion(newest->version)) newest = &build;
  }
  if (newest == nullptr) return std::nullopt;
  return *newest;
}

std::optional<model::RunnerBuild> RunnerRegistry::BetterAutoPick(const model::Game& game) const {
  const auto picked = game.runner_config.find(kAutoPicked);
  if (picked == game.runner_config.end() || *picked != true ||
      !game.runner_ref.starts_with("proton:"))
    return std::nullopt;
  const GameFit fit = FitFor(config_, &game);
  if (!fit.identity) return std::nullopt;
  const std::vector<model::RunnerBuild>& builds = BuildsFor("proton");
  if (builds.empty()) return std::nullopt;
  const model::RunnerBuild& best = PickFor(config_, builds, fit);
  // Its build was removed: auto picks again rather than leave it broken.
  const auto pinned = std::ranges::find(builds, game.runner_ref, &model::RunnerBuild::Reference);
  if (pinned == builds.end()) return best;
  // Only for what fits the game: a newer build alone never moves a working game.
  if (FitRank(fit, best) <= FitRank(fit, *pinned)) return std::nullopt;
  return best;
}

std::string RunnerRegistry::ResolveRef(const model::Game& game) const {
  std::string ref = game.runner_ref;
  // Stores with a <source>.runner key can set their own default.
  const bool web = game.platform == model::Platform::Web;
  if (ref.empty() && game.platform != model::Platform::Native && !web && !game.source.empty() &&
      config::Schema::Instance().Find(game.source + ".runner") != nullptr) {
    ref = config_.GetString(game.source + ".runner");
  }
  if (ref.empty()) {
    // Native games have one runner, which starts them directly.
    if (game.platform == model::Platform::Native) return "native:native";
    ref = config_.GetString(web ? "default_runner.web" : "default_runner.windows");
  }
  // "auto" isn't itself "kind:name": for a web game it's the best browser; otherwise it means "the
  // best available windows runner": Proton if a build is installed (protonfixes come with it),
  // else plain Wine, else nothing usable and Resolve below says so clearly.
  if (ref == "auto" && web) ref = "browser:auto";
  if (ref == "auto") ref = BuildsFor("proton").empty() ? "wine:auto" : "proton:auto";
  return ref;
}

void TakeRunner(model::Game& game, const model::Game& provisioned) {
  game.runner_ref = provisioned.runner_ref;
  if (provisioned.runner_config.contains(kAutoPicked))
    game.runner_config[kAutoPicked] = true;
  else
    game.runner_config.erase(kAutoPicked);
}

std::unique_lock<std::mutex> LockPrefix(const std::string& data_dir) {
  static std::mutex map_mutex;
  static std::map<std::string, std::unique_ptr<std::mutex>> locks;
  std::mutex* lock = nullptr;
  {
    const std::lock_guard guard(map_mutex);
    auto& entry = locks[data_dir];
    if (!entry) entry = std::make_unique<std::mutex>();
    lock = entry.get();
  }
  return std::unique_lock(*lock);
}

model::Game RunnerRegistry::ProvisionGame(model::Game game) const {
  const std::string ref = ResolveRef(game);
  const Result<Resolved> resolved = Resolve(ref, &game);
  if (!resolved) {
    game.status = model::GameStatus::NotSetUp;
    game.setup = model::SetupStep::Failed;
    game.last_error = resolved.error().message;
    return game;
  }

  // A runner set on the game is pinned to its build, so a Proton update doesn't change a working
  // game's runtime. A game on the default keeps following it.
  if (!game.runner_ref.empty()) {
    if (resolved->build && ref.ends_with(":auto")) game.runner_config[kAutoPicked] = true;
    game.runner_ref = resolved->build
                          ? std::format("{}:{}", resolved->runner->kind(), resolved->build->name)
                          : ref;
  }

  std::unique_lock<std::mutex> prefix_lock;
  if (!game.data_dir.empty()) prefix_lock = LockPrefix(game.data_dir);
  const Result<void> provisioned = resolved->runner->Provision(game, resolved->build);
  if (!provisioned) {
    game.status = model::GameStatus::NotSetUp;
    game.setup = model::SetupStep::Failed;
    game.last_error = provisioned.error().message;
    log::Warn("provisioning {} failed: {}", game.id, provisioned.error().message);
  } else {
    game.status = model::GameStatus::Ready;
    game.last_error.clear();
  }
  return game;
}

}  // namespace mira::runner
