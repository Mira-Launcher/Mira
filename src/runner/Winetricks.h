#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "core/Result.h"
#include "model/Types.h"
#include "runner/Exec.h"
#include "runner/RunnerRegistry.h"

namespace mira::runner {

// Runs `winetricks --unattended <verb>` against a game's own Wine/Proton
// prefix, rather than reimplementing its crowdsourced verb definitions.
// Soft dependency on `winetricks` being on PATH: missing is reported
// clearly, never a startup failure.
//
// Resolves each runner kind's WINE binary once here (WineRunner's build path
// IS the binary; Proton/SteamRunner bundle one at files/bin/wine) rather
// than teaching winetricks-awareness to every IRunner.
// winetricks on PATH, else the copy Mira installed; empty if neither.
std::string WinetricksPath();

// The runner, and its download source, that .NET Framework 4.x installs on: Proton 11 can't unpack
// the cabinet of winetricks' dotnet40, which dotnet48 starts with.
inline constexpr std::string_view kDotnetRunner = "proton:UMU-Proton-10.0-4";
inline constexpr std::string_view kDotnetRunnerSource = "proton_umu";

// Installs the latest winetricks release's script into Mira's tools folder.
Result<void> InstallWinetricks();

// The tag of winetricks' latest release.
Result<std::string> LatestWinetricksTag();

// The version that script names, or empty if it isn't there.
std::string InstalledWinetricksVersion(const std::filesystem::path& script);

// The wine binary a game's runner uses (Proton's bundled one for Proton).
Result<std::filesystem::path> ResolveWineBinary(const RunnerRegistry& runners,
                                                const model::Game& game);

// Runs `wine <args>` in the game's prefix and waits for it, for setup steps
// such as regedit.
Result<ExecResult> RunWine(const RunnerRegistry& runners, const model::Game& game,
                           const std::vector<std::string>& args);

Result<void> RunTricksVerb(const RunnerRegistry& runners, const model::Game& game,
                           const std::string& verb, const OutputFn& on_output = {});

// The verbs winetricks has installed in the game's prefix, in the order it ran them, from the
// winetricks.log it keeps there.
std::vector<std::string> InstalledVerbs(const model::Game& game);

}  // namespace mira::runner
