#include "runner/RunnerUpdates.h"

#include <algorithm>
#include <cstdio>
#include <format>
#include <future>

#include "core/Paths.h"
#include "core/Strings.h"

namespace mira::runner {

std::filesystem::path BuildDir(const model::RunnerBuild& build) {
  const std::filesystem::path path(build.path);
  return build.kind == "wine" ? path.parent_path().parent_path() : path;
}

std::vector<std::filesystem::path> RunnerRoots(const config::Config& config,
                                               const std::string& kind) {
  return config.GetPathArray(kind == "wine" ? "wine_search_paths" : "runner_search_paths");
}

Result<RunnerFamily> FamilyFor(const config::Config& config, const std::string& kind,
                               const std::string& source, const std::string& tag) {
  if (source.empty() && !tag.empty()) {
    if (auto family = FamilyOfBuild(config, kind, tag, tag)) return *family;
  }
  if (source.empty()) {
    const auto families = Families(config, kind);
    if (families.empty())
      return Err("unknown_runner_kind", std::format("nothing to download for \"{}\"", kind));
    return families.front();
  }
  auto family = FindFamily(config, source);
  if (!family || family->kind != kind) {
    return Err("unknown_runner_source", std::format("no {} source \"{}\"", kind, source));
  }
  return *family;
}

Result<void> EnsureRunner(config::Config& config, const std::string& ref, const std::string& source,
                          const std::function<void(const std::string&)>& say) {
  if (ref.empty() || ref == "auto" || RunnerRegistry(config).Resolve(ref)) return {};
  const auto split = strings::SplitOnce(ref, ':');
  if (!split) return Err("invalid_runner_ref", std::format("\"{}\" is not \"kind:name\"", ref));
  const std::string kind(split->first);
  const std::string tag(split->second);
  const auto family = FamilyFor(config, kind, source, tag);
  if (!family) return std::unexpected(family.error());
  const auto releases = ListFamilyReleases(*family, /*every=*/true);
  if (!releases) return std::unexpected(releases.error());
  const auto match = std::ranges::find(*releases, tag, &ReleaseAsset::tag);
  if (match == releases->end()) {
    return Err("release_not_found", std::format("no {} release tagged \"{}\"", family->label, tag),
               "Install that runner, or choose another one.");
  }
  if (say) say("Downloading " + tag);
  return DownloadAndInstall(config, kind, *match);
}

std::vector<model::RunnerBuild> BuildsOfKind(const RunnerRegistry& registry,
                                             const std::string& kind) {
  std::vector<model::RunnerBuild> out = registry.DiscoverAll();
  std::erase_if(out, [&](const model::RunnerBuild& build) { return build.kind != kind; });
  return out;
}

bool HasInstalled(const std::vector<model::RunnerBuild>& builds, const ReleaseAsset& release) {
  return std::ranges::any_of(builds, [&](const model::RunnerBuild& build) {
    return IsInstalledAs(build.kind, build.release, BuildDir(build).filename().string(), release);
  });
}

bool Settled(const ReleaseAsset& newest, std::chrono::system_clock::time_point now) {
  using namespace std::chrono;
  // GitHub's "2026-12-14T10:00:00Z"; GitLab's offset, if any, is off by hours at most.
  int y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0;
  if (std::sscanf(newest.published_at.c_str(), "%4d-%2d-%2dT%2d:%2d:%2d", &y, &mo, &d, &h, &mi,
                  &s) != 6)
    return true;
  const year_month_day day{year{y}, month{static_cast<unsigned>(mo)},
                           std::chrono::day{static_cast<unsigned>(d)}};
  if (!day.ok()) return true;
  const sys_seconds published = sys_days{day} + hours{h} + minutes{mi} + seconds{s};
  return now - published >= kUpdateSettleTime;
}

std::vector<RunnerUpdate> FindRunnerUpdates(const config::Config& config,
                                            const RunnerRegistry& registry) {
  struct Candidate {
    model::RunnerBuild build;
    RunnerFamily family;
    std::vector<model::RunnerBuild> builds;  // its kind's, to tell an installed release
  };
  std::vector<Candidate> candidates;
  for (const std::string kind : {"proton", "wine"}) {
    const std::vector<model::RunnerBuild> builds = BuildsOfKind(registry, kind);
    for (const model::RunnerBuild& build : builds) {
      const std::filesystem::path dir = BuildDir(build);
      if (!paths::IsWithin(dir, RunnerRoots(config, kind))) continue;
      auto family = FamilyOfBuild(config, kind, build.release, dir.filename().string());
      if (!family) continue;
      // One row per family, from its newest build: an older one updates to the same release.
      const auto same = std::ranges::find(
          candidates, family->id, [](const Candidate& candidate) { return candidate.family.id; });
      if (same != candidates.end()) {
        if (BuildOrder(build) > BuildOrder(same->build)) same->build = build;
        continue;
      }
      candidates.push_back({build, std::move(*family), builds});
    }
  }
  // The families asked together.
  std::vector<std::future<Result<std::vector<ReleaseAsset>>>> asked;
  for (const Candidate& candidate : candidates)
    asked.push_back(std::async(
        std::launch::async, [&family = candidate.family] { return ListFamilyReleases(family); }));
  std::vector<RunnerUpdate> out;
  for (std::size_t i = 0; i < candidates.size(); ++i) {
    const auto releases = asked[i].get();
    if (!releases || releases->empty() || HasInstalled(candidates[i].builds, releases->front()) ||
        !Settled(releases->front(), std::chrono::system_clock::now()))
      continue;
    out.push_back(
        {std::move(candidates[i].build), std::move(candidates[i].family), releases->front()});
  }
  return out;
}

}  // namespace mira::runner
