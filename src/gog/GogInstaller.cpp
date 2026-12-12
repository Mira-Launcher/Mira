#include "gog/GogInstaller.h"

#include <algorithm>
#include <cstdlib>
#include <json.hpp>

#include "achievements/Achievements.h"
#include "core/Json.h"
#include "core/StoreErrors.h"
#include "gog/Gog.h"
#include "gog/GogImporter.h"
#include "library/InstallSize.h"
#include "library/StoreProgress.h"
#include "model/Types.h"

namespace mira::gog {
namespace {
// Whether GOG lists a Linux build of the game; false when it can't tell.
bool HasLinuxBuild(const std::string& id) {
  const auto result =
      GetWithToken({}, achievements::Endpoint("GOG_API", "https://api.gog.com") + "/products/" + id,
                   std::chrono::seconds(10));
  if (!result) return false;
  const nlohmann::json parsed = nlohmann::json::parse(*result, nullptr, false);
  return core::JsonBool(core::JsonObject(parsed, "content_system_compatibility"), "linux");
}

// gogdl's language code ("de-DE"): gog.language, else the system locale; empty for none (C, POSIX).
std::string Language(const config::Config& config) {
  if (std::string chosen = config.GetString("gog.language"); !chosen.empty()) return chosen;
  for (const char* name : {"LC_ALL", "LC_MESSAGES", "LANG"}) {
    const char* value = std::getenv(name);
    if (value == nullptr || *value == '\0') continue;
    std::string code = value;
    code = code.substr(0, code.find_first_of(".@"));
    if (code == "C" || code == "POSIX") return {};
    std::ranges::replace(code, '_', '-');
    return code;
  }
  return {};
}
}  // namespace

Result<void> InstallTitle(config::Config& config, store::GameStore& games, api::EventBus& events,
                          const std::string& id) {
  if (auto ready = CheckReady(config); !ready) return ready;

  // Where the game already is: its library folder (moved, or outside gog.install_root), else
  // looked for in gog.install_root.
  const auto find_dir = [&] {
    if (const auto game = games.Find("gog-" + id); game && !game->install_path.empty()) {
      const std::filesystem::path dir = game->install_path;
      std::error_code ec;
      if (std::filesystem::exists(dir / ("goggame-" + id + ".info"), ec)) return dir;
    }
    return FindGameDir(config, id);
  };
  // gogdl creates <root>/<Title>/ itself. An update reuses wherever the game already is, so it
  // isn't downloaded a second time.
  std::filesystem::path root =
      config::InstallParent(config, config.GetPath("gog.install_root"), id);
  if (const std::filesystem::path existing = find_dir(); !existing.empty())
    root = existing.parent_path();
  if (find_dir().empty()) {
    if (auto space = library::CheckFreeSpace(config, "gog", id, root); !space) return space;
  }
  library::StoreProgress progress(events, "gog", id);
  const char* dlcs = config.GetBool("gog.install_dlc") ? "--with-dlcs" : "--skip-dlcs";
  const char* platform = HasLinuxBuild(id) ? "linux" : "windows";
  std::vector<std::string> args = {"download",   id,       "--path", root.string(),
                                   "--platform", platform, dlcs};
  if (const std::string language = Language(config); !language.empty()) {
    args.push_back("--lang");
    args.push_back(language);
  }
  if (auto output = RunGogdl(config, std::move(args),
                             [&progress](std::string_view chunk) { progress.Feed(chunk); });
      !output) {
    return std::unexpected(output.error());
  }
  const std::filesystem::path install_dir = find_dir();
  if (install_dir.empty())
    return Err("install_dir_missing", "gogdl finished but no goggame-" + id + ".info was found");

  GogImporter importer(config, games, events);
  if (auto imported = importer.ImportPath(id, install_dir); !imported)
    return std::unexpected(imported.error());
  // Now the newest build: an update it offered is done.
  if (const auto updated =
          games.Update("gog-" + id, [](model::Game& g) { g.store_update.clear(); }))
    events.Publish("game.updated", model::ToJson(*updated));
  return {};
}

}  // namespace mira::gog
