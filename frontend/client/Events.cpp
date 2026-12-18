#include "Events.h"

#include <json.hpp>

#include "JsonMapping.h"

namespace mira_gui::events {

using nlohmann::json;

bool ParseGameSummary(const std::string& data, GameSummary* out) {
  const json entry = json::parse(data, nullptr, false);
  if (entry.is_discarded() || !entry.is_object()) return false;
  // An id is what makes this a game record. Without this check any JSON
  // object at all parsed as a game with every field empty.
  if (!entry.contains("id") || !entry["id"].is_string() || entry["id"].get<std::string>().empty()) {
    return false;
  }
  *out = mapping::ToGameSummary(entry);
  return true;
}

bool ParseGameSummaries(const std::string& data, std::vector<GameSummary>* out) {
  const json entry = json::parse(data, nullptr, false);
  if (entry.is_discarded() || !entry.is_object() || !entry.contains("games") ||
      !entry["games"].is_array()) {
    return false;
  }
  out->clear();
  for (const json& game : entry["games"]) {
    if (mapping::Str(game, "id") != "") out->push_back(mapping::ToGameSummary(game));
  }
  return true;
}

bool ParseGameState(const std::string& data, GameStateEvent* out) {
  const json entry = json::parse(data, nullptr, false);
  if (entry.is_discarded() || !entry.is_object()) return false;
  out->id = mapping::Str(entry, "id");
  out->state = mapping::Str(entry, "state");
  out->played_seconds = mapping::Int64(entry, "played_seconds");
  out->error = mapping::ToApiError(entry);
  return !out->id.empty();
}

bool ParseGameLaunched(const std::string& data, GameLaunchedEvent* out) {
  const json entry = json::parse(data, nullptr, false);
  if (entry.is_discarded() || !entry.is_object()) return false;
  out->id = mapping::Str(entry, "id");
  if (out->id.empty()) return false;
  out->tracked = mapping::Bool(entry, "tracked");
  return true;
}

bool ParseUnclearMove(const std::string& data, UnclearMove* out) {
  const json entry = json::parse(data, nullptr, false);
  if (entry.is_discarded() || !entry.is_object()) return false;
  *out = mapping::ToUnclearMove(entry);
  return !out->folder.empty() && out->games.size() >= 2;
}

std::string ParseSettledFolder(const std::string& data) {
  const json entry = json::parse(data, nullptr, false);
  if (entry.is_discarded() || !entry.is_object()) return {};
  return mapping::Str(entry, "folder");
}

bool ParseUnclearDrop(const std::string& data, UnclearDrop* out) {
  const json entry = json::parse(data, nullptr, false);
  if (entry.is_discarded() || !entry.is_object()) return false;
  *out = mapping::ToUnclearDrop(entry);
  return !out->path.empty() && !out->choices.empty();
}

std::string ParseSettledPath(const std::string& data) {
  const json entry = json::parse(data, nullptr, false);
  if (entry.is_discarded() || !entry.is_object()) return {};
  return mapping::Str(entry, "path");
}

std::string ParseGameId(const std::string& data) {
  const json entry = json::parse(data, nullptr, false);
  if (entry.is_discarded() || !entry.is_object()) return {};
  return mapping::Str(entry, "id");
}

std::string ParseSavesDoing(const std::string& data) {
  const json entry = json::parse(data, nullptr, false);
  if (entry.is_discarded() || !entry.is_object()) return {};
  return mapping::Str(entry, "doing");
}

std::vector<std::string> ParseChangedKeys(const std::string& data) {
  const json entry = json::parse(data, nullptr, false);
  return mapping::Strings(entry, "keys");
}

bool ChangedAmong(const std::string& data,
                  const std::function<bool(const std::string&)>& concerns) {
  const std::vector<std::string> keys = ParseChangedKeys(data);
  return keys.empty() || std::ranges::any_of(keys, concerns);
}

bool SettingsChanged(const std::string& data) {
  return ChangedAmong(data, [](const std::string& key) { return key != "frontend"; });
}

std::vector<std::string> ParseRemovedIds(const std::string& data) {
  const json entry = json::parse(data, nullptr, false);
  std::vector<std::string> ids;
  if (entry.is_discarded() || !entry.is_object() || !entry.contains("ids") ||
      !entry["ids"].is_array())
    return ids;
  for (const json& id : entry["ids"]) {
    if (id.is_string() && !id.get<std::string>().empty()) ids.push_back(id.get<std::string>());
  }
  return ids;
}

bool ParseMetadataEvent(const std::string& data, MetadataEvent* out) {
  const json payload = json::parse(data, nullptr, false);
  if (!payload.is_object()) return false;
  const std::string id = mapping::Str(payload, "id");
  if (id.empty()) return false;
  out->id = id;
  out->code = mapping::Str(payload, "code");
  out->error = mapping::ToApiError(payload);
  out->art = mapping::ToArtVersions(payload);
  return true;
}

bool ParseArtworkSelectEvent(const std::string& data, ArtworkSelectEvent* out) {
  const json payload = json::parse(data, nullptr, false);
  if (!payload.is_object()) return false;
  const std::string id = mapping::Str(payload, "id");
  if (id.empty()) return false;
  out->id = id;
  out->slot = mapping::Str(payload, "type");
  out->error = mapping::ToApiError(payload);
  out->art = mapping::ToArtVersions(payload);
  return true;
}

bool ParseArtCandidatesEvent(const std::string& data, ArtCandidatesEvent* out) {
  const json payload = json::parse(data, nullptr, false);
  if (!payload.is_object()) return false;
  out->id = mapping::Str(payload, "id");
  if (out->id.empty()) return false;
  out->slot = mapping::Str(payload, "type");
  out->page = mapping::Int(payload, "page");
  out->request = mapping::Str(payload, "request");
  out->total = mapping::Int(payload, "total");
  out->code = mapping::Str(payload, "code");
  out->error = mapping::ToApiError(payload);
  out->candidates.clear();
  if (payload.contains("candidates") && payload["candidates"].is_array()) {
    for (const json& item : payload["candidates"])
      out->candidates.push_back(mapping::ToArtCandidate(item));
  }
  out->styles.reset();
  if (const auto styles = payload.find("styles"); styles != payload.end() && styles->is_object()) {
    out->styles.emplace();
    for (const auto& [style, count] : styles->items()) {
      if (count.is_number_integer()) out->styles->emplace_back(style, count.get<int>());
    }
  }
  out->adult = mapping::Int(payload, "adult");
  return true;
}

bool ParseArtThumbsEvent(const std::string& data, ArtThumbsEvent* out) {
  const json payload = json::parse(data, nullptr, false);
  if (!payload.is_object()) return false;
  out->id = mapping::Str(payload, "id");
  if (out->id.empty()) return false;
  out->slot = mapping::Str(payload, "type");
  out->error = mapping::ToApiError(payload);
  const auto ids = [&](const char* key) {
    std::vector<std::int64_t> list;
    if (!payload.contains(key) || !payload[key].is_array()) return list;
    for (const json& item : payload[key]) {
      if (item.is_number_integer()) list.push_back(item.get<std::int64_t>());
    }
    return list;
  };
  out->ready = ids("ready");
  out->failed = ids("failed");
  return true;
}

bool ParseNotification(const std::string& data, NotificationEvent* out) {
  const json payload = json::parse(data, nullptr, false);
  if (payload.is_discarded() || !payload.is_object()) return false;
  out->message = mapping::Str(payload, "message");
  if (out->message.empty()) return false;
  out->level = mapping::Str(payload, "level", "info");
  out->persistent = mapping::Bool(payload, "persistent");
  out->quiet = mapping::Bool(payload, "quiet");
  out->id = mapping::Str(payload, "id");
  out->error = payload.contains("code") ? mapping::ToApiError(payload) : ApiError();
  return true;
}

bool ParseTitleArtworkEvent(const std::string& event_type, const std::string& data,
                            StoreEvent* out) {
  constexpr std::string_view kPrefix = "library.artwork_";
  if (!event_type.starts_with(kPrefix)) return false;
  const json entry = json::parse(data, nullptr, false);
  if (entry.is_discarded() || !entry.is_object()) return false;
  out->kind = "artwork";
  out->state = event_type.substr(kPrefix.size());  // "ready" | "failed"
  out->source = mapping::Str(entry, "source");
  out->ref = mapping::Str(entry, "ref");
  out->error = mapping::ToApiError(entry);
  return !out->ref.empty();
}

bool ParseFoundArchive(const std::string& data, FoundArchive* out) {
  const json entry = json::parse(data, nullptr, false);
  if (!entry.is_object()) return false;
  *out = mapping::ToFoundArchive(entry);
  return !out->path.empty();
}

bool ParseAutoInstall(const std::string& data) {
  const json entry = json::parse(data, nullptr, false);
  return entry.is_object() && mapping::Bool(entry, "auto_install");
}

bool ParseInstallerLeftover(const std::string& data, InstallerLeftoverEvent* out) {
  const json entry = json::parse(data, nullptr, false);
  if (!entry.is_object()) return false;
  out->id = mapping::Str(entry, "id");
  out->installer_dir = mapping::Str(entry, "installer_dir");
  out->bytes = mapping::Int64(entry, "bytes");
  return !out->id.empty() && !out->installer_dir.empty();
}

bool ParseProgramsFound(const std::string& data, ProgramsFoundEvent* out) {
  const json entry = json::parse(data, nullptr, false);
  if (!entry.is_object()) return false;
  out->id = mapping::Str(entry, "id");
  out->by = mapping::Str(entry, "by");
  out->programs.clear();
  for (const json& program : entry.value("programs", json::array())) {
    if (!program.is_object()) continue;
    ProgramsFoundEvent::Program found{mapping::Str(program, "name"), mapping::Str(program, "exe")};
    if (!found.exe.empty()) out->programs.push_back(std::move(found));
  }
  return !out->id.empty() && !out->programs.empty();
}

bool ParseInstallEvent(const std::string& event_type, const std::string& data, InstallEvent* out) {
  constexpr std::string_view kPrefix = "game.install.";
  if (!event_type.starts_with(kPrefix)) return false;
  const json entry = json::parse(data, nullptr, false);
  if (entry.is_discarded() || !entry.is_object()) return false;
  out->state = event_type.substr(kPrefix.size());
  out->id = mapping::Str(entry, "id");
  out->error = mapping::ToApiError(entry);
  return !out->id.empty();
}

bool ParseStoreEvent(const std::string& event_type, const std::string& data, StoreEvent* out) {
  // Each runner tool's setup event has its own prefix. (A store's setup is a job.)
  static const std::pair<std::string_view, std::string_view> kSetupPrefixes[] = {
      {"umu.setup.", "umu"},
      {"winetricks.setup.", "winetricks"},
      {"rclone.setup.", "rclone"},
      {"whisper.setup.", "whisper"},
  };
  std::string_view state;
  for (const auto& [prefix, source] : kSetupPrefixes) {
    if (event_type.starts_with(prefix)) {
      out->source = source;
      out->kind = "setup";
      state = std::string_view(event_type).substr(prefix.size());
    }
  }
  constexpr std::string_view kInstall = "library.install.";
  constexpr std::string_view kLauncher = "launcher.install.";
  if (event_type.starts_with(kLauncher)) {
    out->kind = "setup";  // source is the launcher id, read below
    state = std::string_view(event_type).substr(kLauncher.size());
  } else if (event_type.starts_with(kInstall)) {
    out->kind = "install";
    state = std::string_view(event_type).substr(kInstall.size());
  }
  if (state.empty()) return false;

  const json entry = json::parse(data, nullptr, false);
  if (entry.is_discarded() || !entry.is_object()) return false;
  out->state = std::string(state);
  if (out->kind == "install") {
    out->source = mapping::Str(entry, "source");
    out->ref = mapping::Str(entry, "ref");
    out->update = mapping::Bool(entry, "update");
    if (out->state == "progress") {
      out->progress = mapping::Double(entry, "progress", 0.0);
      out->eta_seconds = static_cast<std::int64_t>(mapping::Double(entry, "eta", -1.0));
      out->bytes_per_second = mapping::Double(entry, "bps", -1.0);
      out->downloaded_bytes = mapping::Int64(entry, "downloaded", -1);
      out->total_bytes = mapping::Int64(entry, "total", -1);
    }
  } else if (event_type.starts_with(kLauncher)) {
    out->source = mapping::Str(entry, "id");
    if (out->state == "progress") out->progress = mapping::Double(entry, "progress", 0.0);
  }
  out->error = mapping::ToApiError(entry);
  return true;
}

bool ParseCatalogCheck(const std::string& event_type, const std::string& data,
                       CatalogCheckEvent* out) {
  if (event_type != "library.catalog_checking" && event_type != "library.catalog_checked")
    return false;
  const json entry = json::parse(data, nullptr, false);
  if (entry.is_discarded() || !entry.is_object()) return false;
  out->source = mapping::Str(entry, "source");
  out->checking = event_type == "library.catalog_checking";
  out->changed = mapping::Bool(entry, "changed");
  out->error = entry.contains("code") ? mapping::ToApiError(entry) : ApiError();
  return !out->source.empty();
}

bool ParseHiddenChanged(const std::string& event_type, const std::string& data,
                        std::string* source) {
  if (event_type != "library.hidden_changed") return false;
  const json entry = json::parse(data, nullptr, false);
  if (entry.is_discarded() || !entry.is_object()) return false;
  *source = mapping::Str(entry, "source");
  return !source->empty();
}

bool ParseHiddenState(const std::string& event_type, const std::string& data,
                      HiddenStateEvent* out) {
  if (event_type != "hidden.changed") return false;
  const json entry = json::parse(data, nullptr, false);
  if (entry.is_discarded() || !entry.is_object()) return false;
  out->password = mapping::Bool(entry, "password");
  out->locked = mapping::Bool(entry, "locked");
  return true;
}

bool ParseRunnerDownload(const std::string& event_type, const std::string& data,
                         RunnerDownloadEvent* out) {
  constexpr std::string_view kPrefix = "runners.download.";
  if (!event_type.starts_with(kPrefix)) return false;

  const json entry = json::parse(data, nullptr, false);
  if (entry.is_discarded() || !entry.is_object()) return false;
  out->state = event_type.substr(kPrefix.size());
  out->kind = mapping::Str(entry, "kind");
  out->tag = mapping::Str(entry, "tag");
  out->name = mapping::Str(entry, "name");
  out->label = mapping::Str(entry, "label", out->name);
  out->source = mapping::Str(entry, "source");
  out->replaced = mapping::Str(entry, "replaced");
  out->progress = mapping::Double(entry, "progress", -1.0);
  out->error = mapping::ToApiError(entry);
  return true;
}

bool ParseTricksEvent(const std::string& event_type, const std::string& data, TricksEvent* out) {
  constexpr std::string_view kPrefix = "tricks.";
  if (!event_type.starts_with(kPrefix)) return false;

  const json entry = json::parse(data, nullptr, false);
  if (entry.is_discarded() || !entry.is_object()) return false;
  out->state = event_type.substr(kPrefix.size());
  out->id = mapping::Str(entry, "id");
  out->verb = mapping::Str(entry, "verb");
  out->error = mapping::ToApiError(entry);
  return true;
}

}  // namespace mira_gui::events
