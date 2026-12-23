#include <algorithm>
#include <cctype>
#include <format>
#include <fstream>
#include <functional>
#include <json.hpp>
#include <sstream>

#include "core/Log.h"
#include "core/StoreErrors.h"
#include "core/Strings.h"
#include "launchers/Launchers.h"
#include "launchers/Office.h"
#include "library/Detector.h"
#include "library/ImportSummary.h"
#include "library/WinePrefix.h"

namespace mira::launchers {
namespace {
namespace fs = std::filesystem;

struct Found {
  std::string ref;  // what the launcher's own launch command takes
  std::string name;
  fs::path dir;
  std::string exe = {};  // known up front (Microsoft 365); else detected
};

// Battle.net keeps its install list in a protobuf (product.db); default
// install folders are enough to find the games people actually play.
struct KnownGame {
  std::string_view code;
  std::string_view name;
  std::string_view folder;
};
constexpr KnownGame kBattleNetGames[] = {
    {"WTCG", "Hearthstone", "Hearthstone"},
    {"Fen", "Diablo IV", "Diablo IV"},
    {"OSI", "Diablo II: Resurrected", "Diablo II Resurrected"},
    {"D3", "Diablo III", "Diablo III"},
    {"ANBS", "Diablo Immortal", "Diablo Immortal"},
    {"Pro", "Overwatch 2", "Overwatch"},
    {"WoW", "World of Warcraft", "World of Warcraft"},
    {"Hero", "Heroes of the Storm", "Heroes of the Storm"},
    {"S1", "StarCraft", "StarCraft"},
    {"S2", "StarCraft II", "StarCraft II"},
    {"W3", "Warcraft III", "Warcraft III"},
};

std::vector<Found> FindBattleNet(const fs::path& prefix) {
  std::vector<Found> found;
  std::error_code ec;
  for (const KnownGame& game : kBattleNetGames) {
    for (const char* program_files : {"Program Files (x86)", "Program Files"}) {
      const fs::path dir = prefix / "drive_c" / program_files / game.folder;
      if (!fs::is_directory(dir, ec)) continue;
      found.push_back({std::string(game.code), std::string(game.name), dir});
      break;
    }
  }
  return found;
}

std::vector<Found> FindUbisoft(const fs::path& prefix) {
  std::vector<Found> found;
  std::error_code ec;
  for (const char* key : {"Software\\Wow6432Node\\Ubisoft\\Launcher\\Installs",
                          "Software\\Ubisoft\\Launcher\\Installs"}) {
    for (const auto& [id, values] : library::ReadRegSubkeys(prefix / "system.reg", key)) {
      const auto install_dir = values.find("InstallDir");
      if (install_dir == values.end()) continue;
      const fs::path dir = HostPath(prefix, install_dir->second);
      if (dir.empty() || !fs::is_directory(dir, ec)) continue;
      found.push_back({id, dir.filename().string(), dir});
    }
    if (!found.empty()) break;
  }
  return found;
}

// Text of every <tag>...</tag> in `xml`; enough for installerdata.xml.
std::vector<std::string> TagValues(const std::string& xml, std::string_view tag) {
  std::vector<std::string> values;
  const std::string open = std::format("<{}", tag);
  const std::string close = std::format("</{}>", tag);
  for (std::size_t at = xml.find(open); at != std::string::npos; at = xml.find(open, at + 1)) {
    // Not <contentIDs>, the list <contentID> sits in.
    const char next = at + open.size() < xml.size() ? xml[at + open.size()] : '\0';
    if (next != '>' && next != ' ') continue;
    const std::size_t start = xml.find('>', at);
    const std::size_t end = xml.find(close, at);
    if (start == std::string::npos || end == std::string::npos || start > end) break;
    values.push_back(xml.substr(start + 1, end - start - 1));
  }
  return values;
}

std::vector<Found> FindEa(const fs::path& prefix) {
  std::vector<Found> found;
  std::error_code ec;
  for (const auto& entry : fs::directory_iterator(prefix / "drive_c/Program Files/EA Games", ec)) {
    std::ifstream in(entry.path() / "__Installer/installerdata.xml");
    if (!in) continue;
    std::stringstream xml;
    xml << in.rdbuf();
    const std::vector<std::string> ids = TagValues(xml.str(), "contentID");
    if (ids.empty()) continue;
    const std::vector<std::string> titles = TagValues(xml.str(), "gameTitle");
    std::string joined;
    for (const std::string& id : ids) joined += (joined.empty() ? "" : ",") + id;
    found.push_back(
        {joined, titles.empty() ? entry.path().filename().string() : titles.front(), entry.path()});
  }
  return found;
}

std::vector<Found> FindOffice(const fs::path& prefix) {
  std::vector<Found> found;
  const fs::path dir = prefix / "drive_c" / office::kProgramDir;
  std::error_code ec;
  for (const office::App& app : office::Apps()) {
    if (!fs::is_regular_file(dir / app.exe, ec)) continue;
    found.push_back({std::string(app.ref), std::string(app.name), dir, std::string(app.exe)});
  }
  return found;
}

// Creative Cloud apps by folder ("Adobe Photoshop 2026", a year after the name or none) and exe in
// it.
struct AdobeApp {
  std::string_view ref;
  std::string_view name;
  std::string_view folder;
  std::string_view exe;
};
constexpr AdobeApp kAdobeApps[] = {
    {"photoshop", "Photoshop", "Adobe Photoshop", "Photoshop.exe"},
    {"illustrator", "Illustrator", "Adobe Illustrator",
     "Support Files/Contents/Windows/Illustrator.exe"},
    {"premiere-pro", "Premiere Pro", "Adobe Premiere Pro", "Adobe Premiere Pro.exe"},
    {"after-effects", "After Effects", "Adobe After Effects", "Support Files/AfterFX.exe"},
    {"indesign", "InDesign", "Adobe InDesign", "InDesign.exe"},
    {"audition", "Audition", "Adobe Audition", "Adobe Audition.exe"},
    {"media-encoder", "Media Encoder", "Adobe Media Encoder", "Adobe Media Encoder.exe"},
    {"lightroom", "Lightroom", "Adobe Lightroom CC", "lightroom.exe"},
    {"lightroom-classic", "Lightroom Classic", "Adobe Lightroom Classic", "Lightroom.exe"},
    {"animate", "Animate", "Adobe Animate", "Animate.exe"},
    {"bridge", "Bridge", "Adobe Bridge", "Adobe Bridge.exe"},
    {"acrobat", "Acrobat", "Acrobat DC", "Acrobat/Acrobat.exe"},
};

// "Adobe Photoshop 2026" and "Adobe Photoshop" are Photoshop's folder.
bool IsAppFolder(std::string_view folder, std::string_view name) {
  if (!folder.starts_with(name)) return false;
  const std::string_view year = folder.substr(name.size());
  return year.empty() ||
         (year.size() > 1 && year[0] == ' ' && std::ranges::all_of(year.substr(1), [](char c) {
            return std::isdigit(static_cast<unsigned char>(c));
          }));
}

std::vector<Found> FindAdobe(const fs::path& prefix) {
  const fs::path adobe = prefix / "drive_c/Program Files/Adobe";
  std::error_code ec;
  std::vector<std::string> folders;
  for (const auto& entry : fs::directory_iterator(adobe, ec))
    folders.push_back(entry.path().filename().string());
  std::ranges::sort(folders, std::greater{});  // the newest year first
  std::vector<Found> found;
  for (const AdobeApp& app : kAdobeApps) {
    for (const std::string& folder : folders) {
      if (!IsAppFolder(folder, app.folder) || !fs::is_regular_file(adobe / folder / app.exe, ec))
        continue;
      found.push_back(
          {std::string(app.ref), std::string(app.name), adobe / folder, std::string(app.exe)});
      break;
    }
  }
  return found;
}

}  // namespace

Result<library::ImportSummary> Import(config::Config& config, store::GameStore& games,
                                      api::EventBus& events, const Launcher& launcher) {
  const auto host = games.Find(GameId(launcher));
  if (!host || host->status != model::GameStatus::Ready) {
    return LauncherNotInstalled(launcher.id, launcher.name);
  }
  const fs::path prefix = host->data_dir;
  // Creative Cloud installed before it was an app.
  if (launcher.id == "adobe" && !std::ranges::contains(host->tags, "app")) {
    if (auto tagged = games.Update(host->id, [](model::Game& g) { g.tags.push_back("app"); })) {
      events.Publish("game.updated", model::ToJson(*tagged));
    }
  }
  std::vector<Found> found;
  if (launcher.id == "battlenet") found = FindBattleNet(prefix);
  if (launcher.id == "ubisoft") found = FindUbisoft(prefix);
  if (launcher.id == "ea") found = FindEa(prefix);
  if (launcher.id == "office") found = FindOffice(prefix);
  if (launcher.id == "adobe") found = FindAdobe(prefix);

  library::ImportSummary summary;
  const library::Detector detector(library::SettingsFromConfig(config, &games.Metadata()));
  for (const Found& item : found) {
    const std::string slug =
        strings::Slugify(launcher.id == "ea" ? item.dir.filename().string() : item.ref);
    std::string id = std::format("{}-{}", launcher.id, slug);
    // A scanned or hand-added row for its folder becomes this one, unless apps share the folder.
    if (std::ranges::count(found, item.dir, &Found::dir) == 1 &&
        !library::AdoptGameAt(config, games, events, id, item.dir.string()))
      continue;
    // Its id, or one given beside a game of another source or ref that had it (<id>-2).
    std::optional<model::Game> existing = games.Find(id);
    const bool adopted = existing && (existing->source == "scan" || existing->source == "manual") &&
                         fs::path(existing->install_path) == item.dir;
    const bool other_ref = existing && existing->source == launcher.id &&
                           !existing->source_ref.empty() && existing->source_ref != item.ref;
    if (existing && (existing->source != launcher.id || other_ref) && !adopted) {
      existing.reset();
      const auto library = games.Snapshot();
      for (const model::Game& known : *library) {
        if (known.source == launcher.id && known.source_ref == item.ref &&
            known.id.starts_with(id + "-"))
          existing = known;
      }
      id = existing ? existing->id : games.NextId(id);
    }

    model::Game game = existing.value_or(model::Game{});
    game.id = id;
    game.source = launcher.id;
    game.source_ref = item.ref;
    if (game.name.empty()) game.name = item.name;
    game.install_path = item.dir.string();
    game.platform = model::Platform::Windows;
    game.data_dir = host->data_dir;
    game.runner_ref = host->runner_ref;
    for (const auto& [key, value] : launcher.env) game.env.try_emplace(key, value);
    if (!launcher.umu_store.empty()) game.runner_config["store"] = launcher.umu_store;
    if (!item.exe.empty()) game.exe_path = item.exe;
    // Launched through the launcher; the exe is only for art and menus. Found again once an update
    // renamed it, or the game would count as gone.
    std::error_code exe_ec;
    if (game.exe_path.empty() || !fs::exists(item.dir / game.exe_path, exe_ec)) {
      const library::Detector::Result detected = detector.Detect(item.dir);
      game.candidates = detected.candidates;
      const auto exe =
          std::ranges::find(detected.candidates, false, &model::Candidate::is_installer);
      if (exe != detected.candidates.end()) game.exe_path = exe->rel_path;
    }
    if (launcher.kind == "apps" && std::ranges::find(game.tags, "app") == game.tags.end())
      game.tags.push_back("app");
    game.status = model::GameStatus::Ready;
    game.last_error.clear();
    if (existing && game == *existing) continue;  // nothing new
    game.updated_at = model::NowSeconds();
    if (!existing) game.created_at = game.updated_at;

    library::SaveImported(summary, events, games, existing, game, launcher.name);
  }

  // Uninstalled through the launcher: handled like a scanned game whose
  // folder disappeared.
  for (const model::Game& game : games.All()) {
    std::error_code ec;
    if (game.source != launcher.id || game.status == model::GameStatus::Missing) continue;
    // Its program too: apps that share one folder (Office) are uninstalled one at a time.
    if (fs::is_directory(game.install_path, ec) &&
        (game.exe_path.empty() || fs::exists(fs::path(game.install_path) / game.exe_path, ec)))
      continue;
    // A prefix whose own folder is gone is on a drive that isn't mounted: marked missing, not
    // removed. A prefix deleted by hand still removes its games.
    // An empty prefix folder is an unmounted mount point.
    const bool reachable = fs::is_directory(prefix.parent_path(), ec) &&
                           (!fs::exists(prefix, ec) || fs::is_directory(prefix / "drive_c", ec));
    if (config.GetBool("library.remove_missing") && reachable) {
      if (games.Remove(game.id)) events.Publish("game.removed", {{"id", game.id}});
      continue;
    }
    if (auto missing =
            games.Update(game.id, [](model::Game& g) { g.status = model::GameStatus::Missing; })) {
      events.Publish("game.updated", model::ToJson(*missing));
    }
  }
  return summary;
}

library::ImportSummary ImportAll(config::Config& config, store::GameStore& games,
                                 api::EventBus& events) {
  library::ImportSummary total;
  for (const Launcher& launcher : All()) {
    if (!Installed(games, launcher) || !games.SourceEnabled(launcher.id)) continue;
    const auto summary = Import(config, games, events, launcher);
    if (!summary) continue;
    total.added += summary->added;
    total.updated += summary->updated;
    std::ranges::move(summary->added_games, std::back_inserter(total.added_games));
  }
  return total;
}

}  // namespace mira::launchers
