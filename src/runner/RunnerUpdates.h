#pragma once

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include "config/Config.h"
#include "core/Result.h"
#include "model/Types.h"
#include "runner/Downloader.h"
#include "runner/RunnerRegistry.h"

namespace mira::runner {

// A build's own directory. Wine's path is <dir>/bin/wine.
std::filesystem::path BuildDir(const model::RunnerBuild& build);

// The folders Mira installs builds of `kind` into, and may delete them from.
std::vector<std::filesystem::path> RunnerRoots(const config::Config& config,
                                               const std::string& kind);

// `source`, or when empty the one whose builds `tag` is named like, else the kind's preferred one.
Result<RunnerFamily> FamilyFor(const config::Config& config, const std::string& kind,
                               const std::string& source, const std::string& tag = "");

// Downloads `ref` ("proton:UMU-Proton-10.0-4") from `source` (empty: the family its tag is named
// like) unless it's installed, telling `say` first. An empty or "auto" ref is left alone.
Result<void> EnsureRunner(config::Config& config, const std::string& ref, const std::string& source,
                          const std::function<void(const std::string&)>& say = {});

std::vector<model::RunnerBuild> BuildsOfKind(const RunnerRegistry& registry,
                                             const std::string& kind);

bool HasInstalled(const std::vector<model::RunnerBuild>& builds, const ReleaseAsset& release);

struct RunnerUpdate {
  model::RunnerBuild build;
  RunnerFamily family;
  ReleaseAsset latest;
};

// Removable builds whose source's newest release isn't installed yet.
std::vector<RunnerUpdate> FindRunnerUpdates(const config::Config& config,
                                            const RunnerRegistry& registry);

}  // namespace mira::runner
