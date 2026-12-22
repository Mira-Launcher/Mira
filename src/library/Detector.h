#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include "config/Config.h"
#include "model/Types.h"
#include "store/MetadataStore.h"

namespace mira::library {

// Every knob here mirrors a `detect.*` schema key (src/config/Schema.cpp),
// Detector takes plain values rather than a config::Config so it stays
// testable with no settings file involved, and callers (Scanner) are the
// only place that has to know these come from config at all.
struct DetectorSettings {
  int max_depth = 4;
  std::vector<std::string> rules = {
      "deny_patterns", "name_similarity", "engine",       "helpers",  "depth",         "size",
      "build",         "shallowest",      "program_info", "starters", "known_programs"};
  double name_match_bonus = 3.0;
  double depth_penalty = 0.5;
  std::vector<std::string> deny_name_patterns;
  std::vector<std::string> installer_name_patterns;
  // Applied during the walk itself (skips whole subtrees), distinct from
  // deny_name_patterns which only penalises a candidate's score. Should
  // include scan.ignore_globs plus the caller's prefix_root exclusion.
  std::vector<std::string> ignore_globs;
  // The programs known to start the games of a name (MetadataStore::ProgramsOf); unset for none.
  std::function<std::vector<store::MetadataStore::GameProgram>(const std::string& name)> known;
};

// Whether a program's name says it installs something: setup.exe, an .msi. Only a guess, which the
// user confirms.
bool LooksLikeInstaller(const std::string& name, const DetectorSettings& settings);

// An .html or .htm file.
bool IsWebPage(const std::filesystem::path& file);

// The platform a file picked to start a game says it's for: Windows for .exe, .msi, .bat and .cmd,
// web for a page, native for anything else.
model::Platform PlatformOfFile(const std::filesystem::path& file);

// A page that runs a game: it has a script or a canvas, and isn't a page sending you elsewhere (a
// redirect, a link to the developer's site) or one of a game's documents (a readme, credits, a
// walkthrough), which plenty of games ship beside their program.
bool LooksLikeWebGame(const std::filesystem::path& file);

// Reads every detect.*/scan.max_depth/scan.ignore_globs key into one
// DetectorSettings -- shared by Scanner (a fresh scan) and AutoInstall (a
// post-install re-detect), so both score/flag candidates identically.
// `cache`, when given, has to outlive the settings: it knows which programs start which games.
DetectorSettings SettingsFromConfig(const config::Config& config,
                                    const store::MetadataStore* cache = nullptr);

// Scores the executables inside one already-identified game folder. It does
// not discover game folders itself (that is Scanner's job) and does not know
// about runners or prefixes. `detect.rules` selects which of the passes
// below run, and in what order: an unrecognised or omitted name simply does
// nothing, which is what lets a user disable one by editing the list rather
// than needing a code change.
class Detector {
 public:
  struct ListedFile {
    std::filesystem::path path;
    std::int64_t bytes = -1;  // not known
  };
  struct Result {
    std::vector<model::Candidate> candidates;  // sorted best first
  };

  explicit Detector(DetectorSettings settings) : settings_(std::move(settings)) {}

  // `name` is the game's own name, matched instead of the folder's when the folder says nothing
  // (a store's "game-543813").
  Result Detect(const std::filesystem::path& folder, const std::string& name = {}) const;

  // The programs an archive would leave in its folder, from what it lists (paths in it), by name
  // alone: a Windows program by its extension, a native one as an .sh, AppImage or .x86_64.
  Result DetectListed(const std::vector<ListedFile>& files, const std::string& name) const;

 private:
  DetectorSettings settings_;
};

}  // namespace mira::library
