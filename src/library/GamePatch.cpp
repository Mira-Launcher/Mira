#include "library/GamePatch.h"

#include <filesystem>
#include <format>

#include "config/Resolver.h"
#include "config/Schema.h"
#include "library/Detector.h"
#include "library/FolderTags.h"
#include "library/LaunchOptions.h"
#include "runner/RunnerRegistry.h"

namespace mira::library {
using nlohmann::json;

std::string StoredExePath(const std::string& install_path, const std::string& exe_path) {
  if (install_path.empty() || exe_path.empty()) return exe_path;
  const std::filesystem::path full =
      (std::filesystem::path(install_path) / exe_path).lexically_normal();
  const std::filesystem::path inside =
      full.lexically_relative(std::filesystem::path(install_path).lexically_normal());
  if (inside.empty() || inside == "." || *inside.begin() == "..") return full.string();
  // Inside the install folder, an absolute pick is stored relative like a detected one.
  return std::filesystem::path(exe_path).is_absolute() ? inside.string() : exe_path;
}

bool IsSettablePlatform(const json& value) {
  return value.is_string() &&
         model::PlatformFromString(value.get<std::string>()) != model::Platform::Unknown;
}

model::Game ParseGamePatch(const model::Game& base, const json& patch) {
  model::Game game = base;
  if (patch.contains("name") && patch["name"].is_string()) game.name = patch["name"];
  if (patch.contains("exe_path") && patch["exe_path"].is_string()) {
    game.exe_path = StoredExePath(game.install_path, patch["exe_path"]);
  }
  if (patch.contains("args") && patch["args"].is_string()) game.args = patch["args"];
  if (patch.contains("platform") && patch["platform"].is_string()) {
    game.platform = model::PlatformFromString(patch["platform"].get<std::string>());
  } else if (patch.contains("exe_path") &&
             (IsWebPage(game.exe_path) || game.platform == model::Platform::Web)) {
    // A page picked as what starts it, or something else picked in a page's place.
    game.platform = PlatformOfFile(game.exe_path);
  } else if (patch.contains("exe_path") && !game.exe_path.empty() &&
             !game.runner_ref.starts_with("steam:") &&
             (game.platform == model::Platform::Windows ||
              game.platform == model::Platform::Native)) {
    // A Linux program picked for a Windows game makes it native, and an .exe the other way.
    game.platform = PlatformOfFile(game.exe_path);
  }
  if (patch.contains("working_dir") && patch["working_dir"].is_string()) {
    game.working_dir = patch["working_dir"];
  }
  const std::string runner_before = game.runner_ref;
  if (patch.contains("runner_ref") && patch["runner_ref"].is_string()) {
    game.runner_ref = patch["runner_ref"];
  } else if ((game.platform == model::Platform::Web) != game.runner_ref.starts_with("browser:") &&
             !game.runner_ref.empty()) {
    // Turned into a web game or out of one: a browser runs only web games, and only a browser them.
    game.runner_ref.clear();
  } else if (game.platform != base.platform && !game.runner_ref.starts_with("steam:")) {
    // Wine or Proton runs only Windows games, so a game turned native (or back) takes the
    // platform's default runner.
    game.runner_ref.clear();
  }
  if (patch.contains("data_dir") && patch["data_dir"].is_string()) {
    game.data_dir = patch["data_dir"];
  }
  if (patch.contains("runner_config") && patch["runner_config"].is_object()) {
    game.runner_config.merge_patch(patch["runner_config"]);
  }
  // A runner chosen by hand stays.
  if (game.runner_ref != runner_before) game.runner_config.erase(runner::kAutoPicked);
  // Replaced, not merged; {"tags": []} clears them.
  if (patch.contains("tags") && patch["tags"].is_array()) {
    game.tags.clear();
    for (const auto& tag : patch["tags"]) {
      if (tag.is_string()) game.tags.push_back(tag.get<std::string>());
    }
  }
  // "" goes back to tags.folders' order.
  if (patch.contains("folder_tag") && patch["folder_tag"].is_string())
    game.folder_tag = patch["folder_tag"];
  DropStalePick(game);
  // Merged by key; the options list is replaced whole.
  if (patch.contains("launch") && patch["launch"].is_object()) {
    json launch = game.launch.is_object() ? game.launch : json::object();
    launch.merge_patch(patch["launch"]);
    game.launch = WithLaunchIds(std::move(launch));
  }
  // "env": null clears every entry; {"K": null} removes just K.
  if (patch.contains("env") && patch["env"].is_null()) {
    game.env.clear();
  } else if (patch.contains("env") && patch["env"].is_object()) {
    for (const auto& [key, value] : patch["env"].items()) {
      if (value.is_null()) {
        game.env.erase(key);
      } else if (value.is_string()) {
        game.env[key] = value.get<std::string>();
      }
    }
  }
  // A correction counts as the human having looked; a patch that changed nothing doesn't.
  if (model::ToJson(game) != model::ToJson(base)) game.reviewed = true;
  if (patch.contains("reviewed") && patch["reviewed"].is_boolean())
    game.reviewed = patch["reviewed"];
  // Confirmed: the other programs Mira weighed aren't kept; "Detect again" finds them anew.
  if (game.reviewed)
    std::erase_if(game.candidates,
                  [&](const model::Candidate& c) { return c.rel_path != game.exe_path; });
  return game;
}

// The first wrong-typed field of a game patch, named, so a bad body is a 400 rather than silently
// ignored.
std::optional<std::string> GamePatchProblem(const json& patch) {
  if (!patch.is_object()) return "expected a JSON object";
  for (const char* key : {"name", "exe_path", "args", "working_dir", "runner_ref", "data_dir",
                          "folder_tag", "install_path"}) {
    if (patch.contains(key) && !patch[key].is_string())
      return std::format("\"{}\" must be a string", key);
  }
  if (patch.contains("name") && patch["name"].get<std::string>().empty())
    return "\"name\" can't be empty";
  if (patch.contains("platform") && !IsSettablePlatform(patch["platform"])) {
    return "\"platform\" must be \"windows\", \"native\" or \"web\"";
  }
  if (patch.contains("tags") && !patch["tags"].is_array()) return "\"tags\" must be an array";
  if (patch.contains("runner_config") && !patch["runner_config"].is_object())
    return "\"runner_config\" must be an object";
  if (patch.contains("env") && !patch["env"].is_object() && !patch["env"].is_null())
    return "\"env\" must be an object or null";
  if (patch.contains("env") && patch["env"].is_object()) {
    for (const auto& [key, value] : patch["env"].items())
      if (!value.is_string() && !value.is_null())
        return std::format("\"env\".\"{}\" must be a string or null", key);
  }
  if (patch.contains("reviewed") && !patch["reviewed"].is_boolean())
    return "\"reviewed\" must be true or false";
  if (patch.contains("drop_prefix") && !patch["drop_prefix"].is_boolean())
    return "\"drop_prefix\" must be true or false";
  if (patch.contains("launch")) {
    if (auto problem = LaunchProblem(patch["launch"])) return problem;
  }
  return std::nullopt;
}

// Applies a flat {"dotted.key": value} overrides patch; null removes an override.
void ApplyOverridesPatch(model::Game& game, const json& patch, const config::Config& config) {
  for (const auto& [key, value] : patch.items()) {
    // A value the game would get anyway isn't kept, so the game follows later changes to it.
    if (value.is_null() || value == config.Get(key)) {
      game.overrides.erase(key);
    } else {
      game.overrides[key] = value;
    }
  }
}

// Checked first so a bad key rejects the whole patch, like Config::Patch.
std::optional<std::string> ValidateOverridesPatch(const json& patch) {
  for (const auto& [key, value] : patch.items()) {
    if (value.is_null()) continue;  // removal; nothing to validate
    if (!config::Resolver::IsOverridable(key)) {
      return std::format("\"{}\" cannot be overridden per game", key);
    }
    if (auto problem = config::Schema::Instance().Validate(key, value)) {
      return std::format("{}: {}", key, *problem);
    }
  }
  return std::nullopt;
}

}  // namespace mira::library
