#include "gog/GogInstaller.h"

#include "core/StoreErrors.h"
#include "gog/Gog.h"
#include "gog/GogImporter.h"
#include "library/StoreProgress.h"

namespace mira::gog {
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
  library::StoreProgress progress(events, "gog", id);
  const char* dlcs = config.GetBool("gog.install_dlc") ? "--with-dlcs" : "--skip-dlcs";
  if (auto output =
          RunGogdl(config, {"download", id, "--path", root.string(), "--platform", "windows", dlcs},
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
  return {};
}

}  // namespace mira::gog
