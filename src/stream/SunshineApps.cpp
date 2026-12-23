#include "stream/SunshineApps.h"

#include <algorithm>
#include <chrono>
#include <format>
#include <map>
#include <mutex>
#include <set>
#include <string_view>
#include <utility>

#include "config/Resolver.h"
#include "core/AtomicFile.h"
#include "core/Files.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "metadata/ImageFit.h"
#include "setup/Binary.h"
#include "store/GameStore.h"
#include "stream/Moonlight.h"

namespace mira::stream {
namespace {
namespace fs = std::filesystem;
using nlohmann::ordered_json;

constexpr std::string_view kCommand = " stream-serve ";
// How long Sunshine lets a game close before it kills what's left; `mira stream-serve` gives up
// sooner. Sunshine's own default, 5 s, is shorter than Mira gives a game to save and quit.
constexpr int kExitTimeoutS = 20;
constexpr metadata::Box kCoverBox{600, 900};

// The game one of Mira's entries starts; nullopt for anyone else's entry.
std::optional<std::string> ServedId(const ordered_json& app) {
  if (!app.is_object()) return std::nullopt;
  const auto command = app.find("cmd");
  if (command == app.end() || !command->is_string()) return std::nullopt;
  const std::string text = command->get<std::string>();
  const auto at = text.rfind(kCommand);
  if (at == std::string::npos) return std::nullopt;
  return text.substr(at + kCommand.size());
}

// Sunshine expands $(NAME) in every value, and reads "$$" as one "$".
std::string Escaped(std::string_view value) {
  std::string out;
  for (const char c : value) {
    if (c == '$') out += '$';
    out += c;
  }
  return out;
}

std::string CoverName(const std::string& id, const fs::path& art) {
  std::error_code ec;
  const auto changed = fs::last_write_time(art, ec).time_since_epoch();
  return std::format("{}-{}.png", id,
                     std::chrono::duration_cast<std::chrono::milliseconds>(changed).count());
}

// The game's cover as a PNG in `covers`, made once per picture.
fs::path PngCover(const store::MetadataStore& cache, const std::string& id,
                  const fs::path& covers) {
  const auto art = cache.ArtFor(id, "cover");
  if (!art) return {};
  const fs::path png = covers / CoverName(id, art->file);
  std::error_code ec;
  if (fs::exists(png, ec)) return png;
  const auto bytes = metadata::AsPng(art->file, kCoverBox);
  if (!bytes) return {};
  if (auto written = WriteFileAtomic(png, *bytes, "cover_write_failed"); !written) {
    log::Warn("could not write {}: {}", png.string(), written.error().message);
    return {};
  }
  return png;
}

}  // namespace

fs::path SunshineAppsFile() {
  return paths::EnvOr("XDG_CONFIG_HOME", paths::Home() / ".config") / "sunshine" / "apps.json";
}

std::optional<ordered_json> WithGames(ordered_json document, const std::vector<ServedGame>& games,
                                      const std::string& mira) {
  if (!document.is_object() || !document.contains("apps") || !document["apps"].is_array())
    return std::nullopt;

  std::set<std::string> taken;  // Moonlight starts an app by its name, so no two share one
  std::map<std::string, ordered_json> ours;
  ordered_json apps = ordered_json::array();
  for (ordered_json& app : document["apps"]) {
    if (const auto id = ServedId(app)) {
      ours.emplace(*id, std::move(app));
      continue;
    }
    if (app.is_object() && app.contains("name") && app["name"].is_string())
      taken.insert(app["name"].get<std::string>());
    apps.push_back(std::move(app));
  }

  for (const ServedGame& game : games) {
    const std::string plain = Escaped(game.name);
    std::string name = plain;
    for (int n = 2; !taken.insert(name).second; ++n) name = std::format("{} ({})", plain, n);

    ordered_json app = ordered_json::object();
    if (const auto had = ours.find(game.id); had != ours.end()) app = std::move(had->second);
    app["name"] = name;
    app["cmd"] = std::format("\"{}\"{}{}", Escaped(mira), kCommand, game.id);
    app["auto-detach"] = false;  // a game that quits at once ends the stream
    app["exit-timeout"] = kExitTimeoutS;
    if (game.cover.empty())
      app.erase("image-path");
    else
      app["image-path"] = Escaped(game.cover.string());
    apps.push_back(std::move(app));
  }
  document["apps"] = std::move(apps);
  return document;
}

bool IsServed(const model::Game& game) {
  if (game.status != model::GameStatus::Ready) return false;
  if (game.platform == model::Platform::Folder) return false;  // nothing runs
  if (OnlyOnServer(game)) return false;                        // two computers could go in circles
  if (std::ranges::contains(game.tags, "app") || game.source == "launcher") return false;
  // Its name would show on the other computer.
  return !store::IsHidden(game);
}

Result<void> SyncSunshineApps(const config::Config& config, const store::MetadataStore& cache,
                              const std::vector<model::Game>& games, const fs::path& covers) {
  // Read, changed and written as one step: scans and edits sync from several threads.
  static std::mutex mutex;
  const std::lock_guard lock(mutex);

  std::error_code ec;
  // A dotfiles link stays a link.
  const fs::path file = fs::weakly_canonical(SunshineAppsFile(), ec);
  const std::optional<std::string> before = ec ? std::nullopt : files::ReadFile(file);
  const bool serve = config.GetBool("stream.serve_games");
  if (!before) {
    if (serve) log::Warn("no Sunshine app list at {}", SunshineAppsFile().string());
    return {};
  }
  if (!serve && !before->contains(kCommand)) return {};

  std::vector<ServedGame> served;
  std::set<fs::path> used;
  if (serve) {
    for (const model::Game& game : games) {
      if (!IsServed(game) ||
          !config::Resolver(config, game.overrides).GetBool("stream.serve_games"))
        continue;
      served.push_back({game.id, game.name, PngCover(cache, game.id, covers)});
      used.insert(served.back().cover);
    }
    std::ranges::sort(served, {}, &ServedGame::id);  // so equal names keep their numbers
  }

  const ordered_json document = ordered_json::parse(*before, nullptr, false);
  const auto after = WithGames(document, served, setup::BinaryPath("mira"));
  if (!after)
    return Err(
        "sunshine_apps_unreadable",
        std::format("{} isn't an app list Mira can read, so it was left alone", file.string()));
  if (*after != document) {
    const fs::path backup = file.string() + ".before-mira";
    if (!fs::exists(backup, ec)) fs::copy_file(file, backup, ec);
    if (auto written = WriteFileAtomic(
            file, after->dump(4, ' ', false, ordered_json::error_handler_t::replace) + "\n",
            "sunshine_apps_write_failed");
        !written) {
      return written;
    }
  }
  for (const fs::path& cover : paths::ListDir(covers))
    if (!used.contains(cover)) fs::remove(cover, ec);
  return {};
}

}  // namespace mira::stream
