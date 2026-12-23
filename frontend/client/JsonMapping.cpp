#include "JsonMapping.h"

#include <cstdint>
#include <set>
#include <string>
#include <utility>

namespace mira_gui::mapping {

using nlohmann::json;

namespace {
// Tags array for a game: free-form, with "hidden" treated specially.
// Read the same way everywhere a game arrives from mirad, and carried
// under the same key in the GETs and the SSE payloads.
std::vector<std::string> ReadTags(const json& entry) {
  return Strings(entry, "tags");
}

// `sort_root` and `folder_tags`, each null when it doesn't apply, and the game's `folder_tag` pick.
void ReadSorting(const json& entry, std::string& sort_root,
                 std::optional<std::vector<std::string>>& folder_tags, std::string& folder_tag) {
  sort_root = entry.contains("sort_root") && entry["sort_root"].is_string()
                  ? entry["sort_root"].get<std::string>()
                  : std::string();
  const json pick = entry.value("folder_tag", json());
  folder_tag = pick.is_string() ? pick.get<std::string>() : std::string();
  folder_tags.reset();
  if (entry.contains("folder_tags") && entry["folder_tags"].is_array()) {
    folder_tags = ReadTags({{"tags", entry["folder_tags"]}});
  }
}
}  // namespace

ApiError ToApiError(const json& error) {
  ApiError out;
  out.message = error.contains("message") ? Str(error, "message") : Str(error, "error");
  out.code = Str(error, "code");
  out.hint = Str(error, "hint");
  if (error.contains("fix") && error["fix"].is_object()) {
    const json& fix = error["fix"];
    out.fix = {Str(fix, "kind"), Str(fix, "target"), Str(fix, "step")};
  }
  return out;
}

GameSummary ToGameSummary(const json& entry) {
  GameSummary game;
  game.id = mapping::Str(entry, "id");
  game.name = mapping::Str(entry, "name");
  game.status = mapping::Str(entry, "status");
  game.platform = mapping::Str(entry, "platform");
  game.runner_ref = mapping::Str(entry, "runner_ref");
  game.last_error = mapping::Str(entry, "last_error");
  game.install_path = mapping::Str(entry, "install_path");
  game.setup = mapping::Str(entry, "setup");
  if (entry.contains("last_played_at") && entry["last_played_at"].is_number()) {
    game.last_played_at = entry["last_played_at"].get<std::int64_t>();
  }
  game.play_seconds = mapping::Int64(entry, "play_seconds");
  game.tags = ReadTags(entry);
  game.source = mapping::Str(entry, "source", "scan");
  game.source_ref = mapping::Str(entry, "source_ref");
  game.store_url = mapping::Str(entry, "store_url");
  game.owned_by_other_account = mapping::Bool(entry, "owned_by_other_account");
  game.store_update = mapping::Str(entry, "store_update");
  game.update_waiting = mapping::Bool(entry, "update_waiting");
  game.play_updates = mapping::Bool(entry, "play_updates");
  game.running = mapping::Bool(entry, "running");
  if (const auto tools = entry.find("tools"); tools != entry.end() && tools->is_array()) {
    for (const json& tool : *tools) {
      if (tool.is_object()) game.tools.push_back(mapping::Str(tool, "name"));
    }
  }
  game.art = ToArtVersions(entry);
  ReadSorting(entry, game.sort_root, game.folder_tags, game.folder_tag);
  game.launch = ToGameLaunch(entry);
  if (const auto stream = entry.find("stream"); stream != entry.end() && stream->is_object()) {
    game.stream = {.server = mapping::Str(*stream, "server"),
                   .only = mapping::Bool(*stream, "only"),
                   .play = mapping::Bool(*stream, "play"),
                   .reachable = mapping::Bool(*stream, "reachable", true),
                   .last = mapping::Bool(*stream, "last")};
  }
  return game;
}

GameLaunch ToGameLaunch(const json& entry) {
  GameLaunch launch;
  const json object = entry.is_object() ? entry.value("launch", json::object()) : json::object();
  if (!object.is_object()) return launch;
  launch.default_id = mapping::Str(object, "default");
  launch.only = mapping::Bool(object, "only");
  for (const json& option : object.value("options", json::array())) {
    if (!option.is_object()) continue;
    LaunchOption& added =
        launch.options.emplace_back(LaunchOption{.id = mapping::Str(option, "id"),
                                                 .name = mapping::Str(option, "name"),
                                                 .mode = mapping::Str(option, "mode", "play"),
                                                 .exe = mapping::Str(option, "exe"),
                                                 .args = mapping::Str(option, "args"),
                                                 .native = mapping::Bool(option, "native")});
    if (const auto sign_in = option.find("sign_in");
        sign_in != option.end() && sign_in->is_boolean())
      added.sign_in = sign_in->get<bool>();
  }
  return launch;
}

json ToJson(const GameLaunch& launch) {
  json options = json::array();
  for (const LaunchOption& option : launch.options) {
    json& added = options.emplace_back(json{{"id", option.id},
                                            {"name", option.name},
                                            {"mode", option.mode},
                                            {"exe", option.exe},
                                            {"args", option.args},
                                            {"native", option.native}});
    if (option.sign_in) added["sign_in"] = *option.sign_in;
  }
  return {{"options", std::move(options)}, {"default", launch.default_id}, {"only", launch.only}};
}

UnclearMove ToUnclearMove(const json& entry) {
  UnclearMove move;
  move.folder = mapping::Str(entry, "folder");
  for (const json& game : entry.value("games", json::array())) {
    move.games.emplace_back(mapping::Str(game, "id"), mapping::Str(game, "name"));
  }
  return move;
}

InstallerInfoResult ToInstallerInfo(const json& entry) {
  InstallerInfoResult info;
  info.path = mapping::Str(entry, "path");
  info.size_bytes = mapping::Int64(entry, "size_bytes");
  info.estimated_install_bytes = mapping::Int64(entry, "estimated_install_bytes", -1);
  info.format = mapping::Str(entry, "format", "unknown");
  info.silent = mapping::Bool(entry, "silent");
  for (const json& target : entry.value("targets", json::array())) {
    if (!target.is_object()) continue;
    info.targets.push_back({mapping::Str(target, "path"), mapping::Int64(target, "free_bytes")});
  }
  return info;
}

SavesResult ToSaves(const json& entry) {
  const auto int64 = [](const json& object, const char* key) {
    const auto it = object.find(key);
    return it != object.end() && it->is_number() ? it->get<std::int64_t>() : std::int64_t{0};
  };
  SavesResult saves;
  saves.enabled = mapping::Bool(entry, "enabled");
  saves.status = Str(entry, "status");
  saves.entry = Str(entry, "entry");  // null when no entry matched
  saves.match = Str(entry, "match");
  for (const json& item : entry.value("locations", json::array())) {
    if (!item.is_object()) continue;
    saves.locations.push_back({.pattern = Str(item, "pattern"),
                               .path = Str(item, "path"),
                               .problem = Str(item, "problem"),
                               .files = Int(item, "files"),
                               .bytes = int64(item, "bytes"),
                               .extra = mapping::Bool(item, "extra")});
  }
  for (const json& item : entry.value("snapshots", json::array())) {
    if (!item.is_object()) continue;
    saves.snapshots.push_back({.id = Str(item, "id"),
                               .taken_at = int64(item, "taken_at"),
                               .reason = Str(item, "reason"),
                               .files = Int(item, "files"),
                               .bytes = int64(item, "bytes"),
                               .pinned = mapping::Bool(item, "pinned")});
  }
  saves.doing = Str(entry, "doing");
  if (entry.contains("folders") && entry["folders"].is_object()) {
    saves.install_folder = Str(entry["folders"], "install");
    saves.prefix_folder = Str(entry["folders"], "prefix");
  }
  if (entry.contains("last_error") && entry["last_error"].is_object())
    saves.last_error = ToApiError(entry["last_error"]);
  if (entry.contains("cloud") && entry["cloud"].is_object()) {
    const json& cloud = entry["cloud"];
    saves.cloud = CloudSaves{.store = Str(cloud, "store"),
                             .remote = Str(cloud, "kind") == "remote",
                             .device = Str(cloud, "device"),
                             .state = Str(cloud, "state"),
                             .reason = Str(cloud, "reason"),
                             .error = Str(cloud, "error"),
                             .synced_at = int64(cloud, "synced_at"),
                             .checked_at = int64(cloud, "checked_at"),
                             .local_at = int64(cloud, "local_at"),
                             .cloud_at = int64(cloud, "cloud_at"),
                             .files = Int(cloud, "files"),
                             .bytes = int64(cloud, "bytes")};
  }
  return saves;
}

UnclearDrop ToUnclearDrop(const json& entry) {
  UnclearDrop drop;
  drop.path = mapping::Str(entry, "path");
  drop.name = mapping::Str(entry, "name");
  drop.reason = mapping::Str(entry, "reason");
  for (const json& choice : entry.value("choices", json::array())) {
    drop.choices.emplace_back(mapping::Str(choice, "id"), mapping::Str(choice, "label"));
  }
  return drop;
}

FoundArchive ToFoundArchive(const json& entry) {
  return {.path = Str(entry, "path"),
          .name = Str(entry, "name"),
          .bytes = mapping::Int64(entry, "bytes"),
          .volumes = Int(entry, "volumes"),
          .taken_by = Str(entry, "taken_by")};
}

json FromSetupChoices(const SetupChoices& choices) {
  json body = json::object();
  if (choices.name) body["name"] = *choices.name;
  if (choices.exe_path) body["exe_path"] = *choices.exe_path;
  if (choices.installer) body["installer"] = *choices.installer;
  if (choices.app) body["app"] = *choices.app;
  if (choices.steam_appid) body["steam_appid"] = *choices.steam_appid;
  return body;
}

std::optional<ArtVersions> ToArtVersions(const json& entry) {
  if (!entry.is_object() || !entry.contains("art") || !entry["art"].is_object())
    return std::nullopt;
  ArtVersions art;
  for (const auto& [slot, version] : entry["art"].items()) {
    if (version.is_string()) art[slot] = version.get<std::string>();
  }
  return art;
}

GameDetail ToGameDetail(const json& entry) {
  GameDetail game;
  game.id = mapping::Str(entry, "id");
  game.name = mapping::Str(entry, "name");
  game.status = mapping::Str(entry, "status");
  game.platform = mapping::Str(entry, "platform");
  game.source = mapping::Str(entry, "source", "scan");
  game.install_path = mapping::Str(entry, "install_path");
  game.exe_path = mapping::Str(entry, "exe_path");
  game.args = mapping::Str(entry, "args");
  game.working_dir = mapping::Str(entry, "working_dir");
  game.runner_ref = mapping::Str(entry, "runner_ref");
  game.data_dir = mapping::Str(entry, "data_dir");
  game.last_error = mapping::Str(entry, "last_error");
  game.setup = mapping::Str(entry, "setup");
  if (entry.contains("last_played_at") && entry["last_played_at"].is_number()) {
    game.last_played_at = entry["last_played_at"].get<std::int64_t>();
  }
  game.play_seconds = mapping::Int64(entry, "play_seconds");
  game.runner_config_json = entry.value("runner_config", json::object()).dump(2);
  game.env_json = entry.value("env", json::object()).dump(2);
  game.default_runner = mapping::Str(entry, "default_runner");
  game.files_kept_by = mapping::Str(entry, "files_kept_by");
  if (const auto identity = entry.find("identity");
      identity != entry.end() && identity->is_object()) {
    game.identity.store = identity->value("store", std::string());
    game.identity.store_id = identity->value("store_id", std::string());
    game.identity.steam_appid = identity->value("steam_appid", std::string());
    game.identity.steam_from = identity->value("steam_from", std::string());
    game.identity.umu_id = identity->value("umu_id", std::string());
    game.identity.title = identity->value("title", std::string());
  }
  if (const auto fix = entry.find("protonfix"); fix != entry.end() && fix->is_object()) {
    game.protonfix_known = true;
    game.protonfix_applies = fix->value("applies", false);
    game.protonfix_fixed_in = fix->value("fixed_in", std::string());
  }
  game.proton_log = mapping::Str(entry, "proton_log");
  game.tags = ReadTags(entry);
  ReadSorting(entry, game.sort_root, game.folder_tags, game.folder_tag);

  for (const json& candidate : entry.value("candidates", json::array())) {
    GameDetail::Candidate c;
    c.rel_path = mapping::Str(candidate, "rel_path");
    c.kind = mapping::Str(candidate, "kind");
    c.score = mapping::Double(candidate, "score", 0.0);
    c.chosen = mapping::Bool(candidate, "chosen");
    c.is_installer = mapping::Bool(candidate, "is_installer");
    game.candidates.push_back(std::move(c));
  }
  game.launch = ToGameLaunch(entry);
  return game;
}

std::string ToDisplayString(const json& value) {
  if (value.is_boolean()) return value.get<bool>() ? "true" : "false";
  if (value.is_number_integer()) return std::to_string(value.get<std::int64_t>());
  if (value.is_number()) return value.dump();
  if (value.is_string()) return value.get<std::string>();
  return value.dump();  // an array stays JSON, so an item may hold a comma
}

void FlattenConfig(const json& node, const std::string& prefix,
                   std::map<std::string, std::string>& out) {
  if (!node.is_object()) {
    out[prefix] = ToDisplayString(node);
    return;
  }
  for (const auto& [key, value] : node.items()) {
    // Not settings: the opaque frontend table, and which secrets are set.
    if (prefix.empty() && (key == "frontend" || key == "secrets_set")) continue;
    const std::string dotted = prefix.empty() ? key : prefix + "." + key;
    if (value.is_object()) {
      FlattenConfig(value, dotted, out);
    } else {
      out[dotted] = ToDisplayString(value);
    }
  }
  if (!prefix.empty() || !node.contains("secrets_set") || !node["secrets_set"].is_array()) return;
  for (const json& key : node["secrets_set"]) {
    if (key.is_string()) out[key.get<std::string>()] = kSecretSaved;
  }
}

json MergePatchBetween(const json& before, const json& after) {
  json patch = json::object();
  if (before.is_object()) {
    for (const auto& [key, value] : before.items()) {
      if (!after.is_object() || !after.contains(key)) patch[key] = nullptr;
    }
  }
  if (after.is_object()) {
    for (const auto& [key, value] : after.items()) {
      if (!before.is_object() || !before.contains(key) || before[key] != value) patch[key] = value;
    }
  }
  return patch;
}

std::vector<std::string> ParseListText(const std::string& text) {
  std::vector<std::string> items;
  const json parsed = json::parse(text, nullptr, false);
  if (!parsed.is_array()) {
    if (!text.empty()) items.push_back(text);
    return items;
  }
  for (const json& item : parsed) {
    std::string value = item.is_string() ? item.get<std::string>() : item.dump();
    if (!value.empty()) items.push_back(std::move(value));
  }
  return items;
}

std::string ListText(const std::vector<std::string>& items) {
  return json(items).dump();
}

json TypedValueFromText(const std::string& type, const std::string& value) {
  if (type == "a boolean") return value == "true";
  if (type == "an integer") {
    // The whole text, or it goes as written for the schema to refuse ("8080x" isn't 8080).
    try {
      std::size_t used = 0;
      const auto number = static_cast<std::int64_t>(std::stoll(value, &used));
      if (used == value.size()) return number;
    } catch (...) {
    }
    return value;
  }
  if (type == "a number") {
    try {
      std::size_t used = 0;
      const double number = std::stod(value, &used);
      if (used == value.size()) return number;
    } catch (...) {
    }
    return value;
  }
  if (type == "an array of strings") return ParseListText(value);
  return value;
}

void AssignDottedKey(json& document, const std::string& dotted_key, const json& value) {
  json* cursor = &document;
  size_t start = 0;
  while (true) {
    const size_t dot = dotted_key.find('.', start);
    const std::string segment =
        dotted_key.substr(start, dot == std::string::npos ? std::string::npos : dot - start);
    if (dot == std::string::npos) {
      (*cursor)[segment] = value;
      return;
    }
    cursor = &(*cursor)[segment];
    start = dot + 1;
  }
}

ArtCandidate ToArtCandidate(const json& item) {
  ArtCandidate candidate;
  if (!item.is_object()) return candidate;
  candidate.id = mapping::Int64(item, "id");
  candidate.width = mapping::Int(item, "width");
  candidate.height = mapping::Int(item, "height");
  candidate.style = mapping::Str(item, "style");
  candidate.source = mapping::Str(item, "source", "steamgriddb");
  candidate.nsfw = mapping::Bool(item, "nsfw");
  return candidate;
}

std::vector<GameFailure> ToGameFailures(const json& reply, const char* key) {
  std::vector<GameFailure> out;
  if (!reply.is_object() || !reply.contains(key) || !reply[key].is_array()) return out;
  for (const json& entry : reply[key]) {
    if (!entry.is_object()) continue;
    out.push_back({mapping::Str(entry, "id"), ToApiError(entry.value("error", json::object()))});
  }
  return out;
}

}  // namespace mira_gui::mapping
