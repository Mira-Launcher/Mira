#include "Config.h"

#include <cctype>
#include <chrono>
#include <json.hpp>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <utility>

#include "../Async.h"
#include "../Jobs.h"
#include "../JsonMapping.h"
#include "../Transport.h"
#include "Request.h"

namespace mira_gui::api {
namespace {

using nlohmann::json;

HealthStatus GetHealthSync() {
  HealthStatus status;
  const transport::Reply reply = transport::Get("/v1/health");
  status.reachable = reply.ok;
  if (!reply.ok) {
    status.detail = reply.error.message;
    return status;
  }
  const bool object = reply.body.is_object();
  const json detail = object ? reply.body.value("status", json("ok")) : json("ok");
  status.detail = detail.is_string() ? detail.get<std::string>() : "ok";
  if (object && reply.body.contains("api") && reply.body["api"].is_number_integer()) {
    status.api = reply.body["api"].get<int>();
  }
  if (object) {
    status.version = reply.body.value("version", std::string());
    status.commit = reply.body.value("commit", std::string());
    if (const auto it = reply.body.find("settings_problems");
        it != reply.body.end() && it->is_array())
      for (const json& problem : *it)
        if (problem.is_string()) status.settings_problems.push_back(problem.get<std::string>());
  }
  return status;
}

void FillConfigSchema(ConfigSchemaResult& result, const json& body) {
  for (const json& entry : body) {
    // Set in settings.toml or the CLI only: no screen of the GUI shows it.
    if (entry.value("config_only", false)) continue;
    ConfigSchemaEntry e;
    e.key = entry.value("key", std::string());
    e.type = entry.value("type", std::string());
    e.label = entry.value("label", std::string());
    e.doc = entry.value("doc", std::string());
    e.game_doc = entry.value("game_doc", std::string());
    e.category = entry.value("category", std::string());
    e.group = entry.value("group", 0);
    e.group_label = entry.value("group_label", std::string());
    e.group_window = entry.value("group_window", false);
    e.group_resettable = entry.value("group_resettable", false);
    e.source = entry.value("source", std::string());
    e.path = entry.value("path", std::string());
    e.unit = entry.value("unit", std::string());
    e.zero_text = entry.value("zero_text", std::string());
    e.warning = entry.value("warning", std::string());
    e.item = entry.value("item", std::string());
    e.item_label = entry.value("item_label", std::string());
    e.option_labels = entry.value("option_labels", std::vector<std::string>());
    const std::string scope = entry.value("scope", std::string());
    e.per_game = scope == "per_game" || scope == "game_only";
    e.game_only = scope == "game_only";
    e.is_secret = entry.value("is_secret", false);
    e.is_runner_ref = entry.value("is_runner_ref", false);
    e.runner_kinds = mapping::Strings(entry, "runner_kinds");
    e.link = entry.value("link", std::string());
    e.keywords = entry.value("keywords", std::string());
    e.shown_in = entry.value("shown_in", std::string());
    e.paired_key = entry.value("paired_key", std::string());
    if (const auto depends = entry.find("depends_on");
        depends != entry.end() && depends->is_object()) {
      e.depends_on.key = depends->value("key", std::string());
      if (depends->contains("value"))
        e.depends_on.value = mapping::ToDisplayString((*depends)["value"]);
      e.depends_on.fold = depends->value("fold", false);
    }
    if (entry.contains("default")) e.default_display = mapping::ToDisplayString(entry["default"]);
    e.one_of = mapping::Strings(entry, "one_of");
    for (const json& choice : entry.value("choices", json::array())) {
      if (!choice.is_object()) continue;
      e.choices.push_back({choice.value("value", std::string()),
                           choice.value("label", std::string()), choice.value("doc", std::string()),
                           choice.value("pair", std::string()), choice.value("needs_pair", false)});
    }
    if (entry.contains("minimum") && entry["minimum"].is_number()) {
      e.minimum = entry["minimum"].get<double>();
    }
    if (entry.contains("maximum") && entry["maximum"].is_number()) {
      e.maximum = entry["maximum"].get<double>();
    }
    result.entries.push_back(std::move(e));
  }
}

ConfigSchemaResult GetConfigSchemaSync() {
  return ReadReply<ConfigSchemaResult>(transport::Get("/v1/config/schema"), "GET /v1/config/schema",
                                       Shape::Array, FillConfigSchema);
}

ConfigResult GetConfigSync() {
  return ReadReply<ConfigResult>(transport::Get("/v1/config"), "GET /v1/config", Shape::Object,
                                 [](ConfigResult& result, const json& body) {
                                   mapping::FlattenConfig(body, "", result.values);
                                 });
}

PatchConfigResult PatchConfigSync(const std::vector<ConfigEdit>& edits) {
  json body = json::object();
  for (const ConfigEdit& edit : edits) {
    mapping::AssignDottedKey(body, edit.key, mapping::TypedValueFromText(edit.type, edit.value));
  }
  const transport::Reply reply = transport::Patch("/v1/config", body);
  return {reply.ok, reply.error};
}

PatchConfigResult ResetConfigKeySync(const std::string& key) {
  const transport::Reply reply = transport::Post("/v1/config/reset?key=" + key);
  return {reply.ok, reply.error};
}

void FillFrontendPrefs(FrontendPrefsResult& result, const json& body);

FrontendPrefsResult GetFrontendPrefsSync() {
  return ReadReply<FrontendPrefsResult>(transport::Get("/v1/config"), "GET /v1/config",
                                        Shape::Object, FillFrontendPrefs);
}

// What the window keeps as it's used, not settings: a change to one re-applies nothing (it would
// reset the library's filter, scrolling it to the top).
std::string PrefsFingerprint(json table) {
  for (const char* key :
       {"window_width", "window_height", "window_maximized", "tile_width", "sidebar_width",
        "details_width", "library_filter", "sort_by", "sort_descending", "not_installed_sort",
        "achievements_order", "source_tile_widths", "page_tile_widths", "source_imported_at"}) {
    table.erase(key);
  }
  return table.dump();
}

void FillFrontendPrefs(FrontendPrefsResult& result, const json& body) {
  // Frontend falls back to defaults rather than refusing to start on absense
  // or wrong kind after a hand-edit.
  const auto found = body.find("frontend");
  const json table = found != body.end() ? *found : json::object();
  if (!table.is_object()) return;
  result.fingerprint = PrefsFingerprint(table);

  const auto read_int = [&table](const char* key, std::optional<int>& out) {
    if (table.contains(key) && table[key].is_number_integer()) out = table[key].get<int>();
  };
  read_int("window_width", result.prefs.window_width);
  read_int("window_height", result.prefs.window_height);
  read_int("tile_width", result.prefs.tile_width);
  read_int("sidebar_width", result.prefs.sidebar_width);
  const auto read_string = [&table](const char* key, std::optional<std::string>& out) {
    if (table.contains(key) && table[key].is_string()) out = table[key].get<std::string>();
  };
  const auto read_bool = [&table](const char* key, std::optional<bool>& out) {
    if (table.contains(key) && table[key].is_boolean()) out = table[key].get<bool>();
  };
  read_bool("window_maximized", result.prefs.window_maximized);
  read_string("library_filter", result.prefs.library_filter);
  read_string("sort_by", result.prefs.sort_by);
  read_bool("sort_descending", result.prefs.sort_descending);
  read_string("not_installed_sort", result.prefs.not_installed_sort);
  read_string("achievements_order", result.prefs.achievements_order);
  read_string("theme", result.prefs.theme);
  read_bool("drag_select", result.prefs.drag_select);
  read_bool("double_click_play", result.prefs.double_click_play);
  read_bool("copy_commands", result.prefs.copy_commands);
  read_bool("reduce_animations", result.prefs.reduce_animations);
  read_int("tile_spacing", result.prefs.tile_spacing);
  read_int("grid_margin", result.prefs.grid_margin);
  read_int("tile_radius", result.prefs.tile_radius);
  read_int("panel_radius", result.prefs.panel_radius);
  read_int("control_radius", result.prefs.control_radius);
  read_int("text_size", result.prefs.text_size);
  read_int("sidebar_recent_count", result.prefs.sidebar_recent_count);
  read_bool("sidebar_source_counts", result.prefs.sidebar_source_counts);
  read_bool("sidebar_source_covers", result.prefs.sidebar_source_covers);
  read_string("sidebar_pinned_style", result.prefs.sidebar_pinned_style);
  read_string("sidebar_recent_style", result.prefs.sidebar_recent_style);
  read_bool("sidebar_recent_when", result.prefs.sidebar_recent_when);
  read_bool("library_filter_tabs", result.prefs.library_filter_tabs);
  read_bool("library_continue_row", result.prefs.library_continue_row);
  read_int("library_continue_count", result.prefs.library_continue_count);
  read_bool("library_continue_apps", result.prefs.library_continue_apps);
  read_string("library_apps_shown", result.prefs.library_apps_shown);
  // Two switches before: apps in the library at all, and under All.
  if (!result.prefs.library_apps_shown) {
    std::optional<bool> apps;
    std::optional<bool> in_all;
    read_bool("library_apps", apps);
    read_bool("library_apps_in_all", in_all);
    if (apps == false)
      result.prefs.library_apps_shown = "search";
    else if (in_all == false)
      result.prefs.library_apps_shown = "tab";
  }
  read_bool("tile_status", result.prefs.tile_status);
  read_bool("tile_source_mark", result.prefs.tile_source_mark);
  read_string("big_screen_buttons", result.prefs.big_screen_buttons);
  read_bool("big_screen_large_text", result.prefs.big_screen_large_text);
  read_bool("big_screen_at_start", result.prefs.big_screen_at_start);
  read_bool("start_on_login", result.prefs.start_on_login);
  read_bool("login_opens_window", result.prefs.login_opens_window);
  read_bool("close_to_tray", result.prefs.close_to_tray);
  read_bool("big_screen_sounds", result.prefs.big_screen_sounds);
  read_string("big_screen_rumble", result.prefs.big_screen_rumble);
  read_bool("big_screen_swap_confirm", result.prefs.big_screen_swap_confirm);
  read_string("big_screen_stick", result.prefs.big_screen_stick);
  read_string("big_screen_repeat", result.prefs.big_screen_repeat);
  read_bool("big_screen_trailers", result.prefs.big_screen_trailers);
  read_int("big_screen_trailer_delay_ms", result.prefs.big_screen_trailer_delay_ms);
  read_int("big_screen_trailer_skip_ms", result.prefs.big_screen_trailer_skip_ms);
  read_bool("big_screen_trailer_hd_only", result.prefs.big_screen_trailer_hd_only);
  read_bool("big_screen_fullscreen_games", result.prefs.big_screen_fullscreen_games);
  read_bool("big_screen_trailer_sound", result.prefs.big_screen_trailer_sound);
  read_int("big_screen_trailer_volume", result.prefs.big_screen_trailer_volume);
  read_int("big_screen_idle_suspend", result.prefs.big_screen_idle_suspend);
  read_bool("big_screen_show_apps", result.prefs.big_screen_show_apps);
  read_bool("onboarded", result.prefs.onboarded);
  read_bool("tile_size_synced", result.prefs.tile_size_synced);
  read_bool("zoom_by_rows", result.prefs.zoom_by_rows);
  const auto read_widths = [&table](const char* key,
                                    std::optional<std::map<std::string, int>>& out) {
    if (!table.contains(key) || !table[key].is_object()) return;
    std::map<std::string, int> widths;
    for (const auto& [id, width] : table[key].items()) {
      if (width.is_number_integer()) widths[id] = width.get<int>();
    }
    out = std::move(widths);
  };
  read_widths("source_tile_widths", result.prefs.source_tile_widths);
  read_widths("page_tile_widths", result.prefs.page_tile_widths);
  if (table.contains("shortcuts") && table["shortcuts"].is_object()) {
    std::map<std::string, std::string> overrides;
    for (const auto& [id, keys] : table["shortcuts"].items()) {
      if (keys.is_string()) overrides[id] = keys.get<std::string>();
    }
    result.prefs.shortcut_overrides = std::move(overrides);
  }
  const auto read_strings = [&table](const char* key,
                                     std::optional<std::vector<std::string>>& out) {
    if (table.contains(key) && table[key].is_array()) out = mapping::Strings(table, key);
  };
  read_strings("big_screen_recent_searches", result.prefs.big_screen_recent_searches);
  read_strings("page_shortcuts", result.prefs.page_shortcuts);
}

PatchConfigResult SaveFrontendPrefsSync(const FrontendPrefs& prefs) {
  json table = json::object();
  if (prefs.window_width) table["window_width"] = *prefs.window_width;
  if (prefs.window_height) table["window_height"] = *prefs.window_height;
  if (prefs.window_maximized) table["window_maximized"] = *prefs.window_maximized;
  if (prefs.tile_width) table["tile_width"] = *prefs.tile_width;
  if (prefs.sidebar_width) table["sidebar_width"] = *prefs.sidebar_width;
  if (prefs.library_filter) table["library_filter"] = *prefs.library_filter;
  if (prefs.sort_by) table["sort_by"] = *prefs.sort_by;
  if (prefs.sort_descending) table["sort_descending"] = *prefs.sort_descending;
  if (prefs.not_installed_sort) table["not_installed_sort"] = *prefs.not_installed_sort;
  if (prefs.achievements_order) table["achievements_order"] = *prefs.achievements_order;
  if (prefs.theme) table["theme"] = *prefs.theme;
  if (prefs.drag_select) table["drag_select"] = *prefs.drag_select;
  if (prefs.double_click_play) table["double_click_play"] = *prefs.double_click_play;
  if (prefs.copy_commands) table["copy_commands"] = *prefs.copy_commands;
  if (prefs.reduce_animations) table["reduce_animations"] = *prefs.reduce_animations;
  if (prefs.tile_spacing) table["tile_spacing"] = *prefs.tile_spacing;
  if (prefs.grid_margin) table["grid_margin"] = *prefs.grid_margin;
  if (prefs.tile_radius) table["tile_radius"] = *prefs.tile_radius;
  if (prefs.panel_radius) table["panel_radius"] = *prefs.panel_radius;
  if (prefs.control_radius) table["control_radius"] = *prefs.control_radius;
  if (prefs.text_size) table["text_size"] = *prefs.text_size;
  if (prefs.shortcut_overrides) {
    json shortcuts = json::object();
    for (const auto& [id, keys] : *prefs.shortcut_overrides) shortcuts[id] = keys;
    table["shortcuts"] = shortcuts;
  }
  for (const std::string& id : prefs.cleared_shortcuts) table["shortcuts"][id] = nullptr;
  if (prefs.page_shortcuts) table["page_shortcuts"] = *prefs.page_shortcuts;
  if (prefs.sidebar_recent_count) table["sidebar_recent_count"] = *prefs.sidebar_recent_count;
  if (prefs.sidebar_source_counts) table["sidebar_source_counts"] = *prefs.sidebar_source_counts;
  if (prefs.sidebar_source_covers) table["sidebar_source_covers"] = *prefs.sidebar_source_covers;
  if (prefs.sidebar_pinned_style) table["sidebar_pinned_style"] = *prefs.sidebar_pinned_style;
  if (prefs.sidebar_recent_style) table["sidebar_recent_style"] = *prefs.sidebar_recent_style;
  if (prefs.sidebar_recent_when) table["sidebar_recent_when"] = *prefs.sidebar_recent_when;
  if (prefs.library_filter_tabs) table["library_filter_tabs"] = *prefs.library_filter_tabs;
  if (prefs.library_continue_row) table["library_continue_row"] = *prefs.library_continue_row;
  if (prefs.library_continue_count) table["library_continue_count"] = *prefs.library_continue_count;
  if (prefs.library_continue_apps) table["library_continue_apps"] = *prefs.library_continue_apps;
  if (prefs.library_apps_shown) {
    table["library_apps_shown"] = *prefs.library_apps_shown;
    table["library_apps"] = nullptr;  // the switches it replaced
    table["library_apps_in_all"] = nullptr;
  }
  if (prefs.tile_status) table["tile_status"] = *prefs.tile_status;
  if (prefs.tile_source_mark) table["tile_source_mark"] = *prefs.tile_source_mark;
  if (prefs.big_screen_buttons) table["big_screen_buttons"] = *prefs.big_screen_buttons;
  if (prefs.big_screen_large_text) table["big_screen_large_text"] = *prefs.big_screen_large_text;
  if (prefs.big_screen_at_start) table["big_screen_at_start"] = *prefs.big_screen_at_start;
  if (prefs.start_on_login) table["start_on_login"] = *prefs.start_on_login;
  if (prefs.login_opens_window) table["login_opens_window"] = *prefs.login_opens_window;
  if (prefs.close_to_tray) table["close_to_tray"] = *prefs.close_to_tray;
  if (prefs.big_screen_sounds) table["big_screen_sounds"] = *prefs.big_screen_sounds;
  if (prefs.big_screen_rumble) table["big_screen_rumble"] = *prefs.big_screen_rumble;
  if (prefs.big_screen_swap_confirm)
    table["big_screen_swap_confirm"] = *prefs.big_screen_swap_confirm;
  if (prefs.big_screen_stick) table["big_screen_stick"] = *prefs.big_screen_stick;
  if (prefs.big_screen_repeat) table["big_screen_repeat"] = *prefs.big_screen_repeat;
  if (prefs.big_screen_trailers) table["big_screen_trailers"] = *prefs.big_screen_trailers;
  if (prefs.big_screen_trailer_delay_ms)
    table["big_screen_trailer_delay_ms"] = *prefs.big_screen_trailer_delay_ms;
  if (prefs.big_screen_trailer_skip_ms)
    table["big_screen_trailer_skip_ms"] = *prefs.big_screen_trailer_skip_ms;
  if (prefs.big_screen_trailer_hd_only)
    table["big_screen_trailer_hd_only"] = *prefs.big_screen_trailer_hd_only;
  if (prefs.big_screen_fullscreen_games)
    table["big_screen_fullscreen_games"] = *prefs.big_screen_fullscreen_games;
  if (prefs.big_screen_trailer_sound)
    table["big_screen_trailer_sound"] = *prefs.big_screen_trailer_sound;
  if (prefs.big_screen_trailer_volume)
    table["big_screen_trailer_volume"] = *prefs.big_screen_trailer_volume;
  if (prefs.big_screen_idle_suspend)
    table["big_screen_idle_suspend"] = *prefs.big_screen_idle_suspend;
  if (prefs.big_screen_recent_searches)
    table["big_screen_recent_searches"] = *prefs.big_screen_recent_searches;
  if (prefs.big_screen_show_apps) table["big_screen_show_apps"] = *prefs.big_screen_show_apps;
  if (prefs.onboarded) table["onboarded"] = *prefs.onboarded;
  if (prefs.tile_size_synced) table["tile_size_synced"] = *prefs.tile_size_synced;
  if (prefs.zoom_by_rows) table["zoom_by_rows"] = *prefs.zoom_by_rows;
  if (prefs.source_tile_widths) table["source_tile_widths"] = *prefs.source_tile_widths;
  if (prefs.page_tile_widths) table["page_tile_widths"] = *prefs.page_tile_widths;
  for (const std::string& key : prefs.clear) table[key] = nullptr;  // merge-patch: null deletes

  // Short, because SaveFrontendPrefsBlocking runs this on the UI thread
  // while a window is closing.
  const transport::Reply reply = transport::Patch("/v1/config", json{{"frontend", table}},
                                                  {.read_timeout = std::chrono::seconds(2)});
  return {reply.ok, reply.error};
}

}  // namespace

void ReadGameModeStatus(GameModeStatusResult& result, const json& body) {
  result.ok = true;
  result.installed = body.value("installed", false);
  result.daemon_running = body.value("daemon_running", false);
}

void ReadSystemPackages(SystemPackagesResult& result, const json& body) {
  result.ok = true;
  result.distro = body.value("distro", std::string());
  result.family = body.value("family", std::string());
  for (const json& item : body.value("missing", json::array())) {
    if (!item.is_object()) continue;
    result.missing.push_back(item.value("package", std::string()));
    result.purposes.push_back(item.value("purpose", std::string()));
  }
  for (const json& item : body.value("unavailable", json::array())) {
    if (item.is_object()) result.unavailable.push_back(item.value("purpose", std::string()));
  }
  result.install = body.value("install", std::vector<std::string>());
  result.restart = body.value("restart", false);
}

namespace {

SystemPackagesResult GetSystemPackagesSync(const std::string& feature) {
  return ReadReply<SystemPackagesResult>(transport::Get("/v1/system/packages?for=" + feature),
                                         "GET /v1/system/packages", Shape::Object,
                                         ReadSystemPackages);
}

}  // namespace

std::optional<ChangedPrefs> ParseChangedPrefs(const std::string& payload) {
  const json body = json::parse(payload, nullptr, false);
  if (!body.is_object() || !body.contains("frontend") || !body["frontend"].is_object())
    return std::nullopt;
  FrontendPrefsResult result;
  FillFrontendPrefs(result, body);
  return ChangedPrefs{std::move(result.prefs), std::move(result.fingerprint)};
}

std::string ResolveSocketPath() {
  return transport::SocketPath();
}

void CheckHealthAsync(QObject* context, std::function<void(HealthStatus)> callback) {
  async::Run(context, [] { return GetHealthSync(); }, std::move(callback));
}

void GetConfigSchemaAsync(QObject* context, std::function<void(ConfigSchemaResult)> callback) {
  async::Run(context, [] { return GetConfigSchemaSync(); }, std::move(callback));
}

void GetConfigAsync(QObject* context, std::function<void(ConfigResult)> callback) {
  async::Run(context, [] { return GetConfigSync(); }, std::move(callback));
}

void PatchConfigAsync(QObject* context, const std::vector<ConfigEdit>& edits,
                      std::function<void(PatchConfigResult)> callback) {
  async::Run(context, [edits] { return PatchConfigSync(edits); }, std::move(callback));
}

void ResetConfigKeyAsync(QObject* context, const std::string& key,
                         std::function<void(PatchConfigResult)> callback) {
  async::Run(context, [key] { return ResetConfigKeySync(key); }, std::move(callback));
}

void GetFrontendPrefsAsync(QObject* context, std::function<void(FrontendPrefsResult)> callback) {
  async::Run(context, [] { return GetFrontendPrefsSync(); }, std::move(callback));
}

void SaveFrontendPrefsAsync(QObject* context, const FrontendPrefs& prefs,
                            std::function<void(PatchConfigResult)> callback) {
  async::Run(context, [prefs] { return SaveFrontendPrefsSync(prefs); }, std::move(callback));
}

PatchConfigResult SaveFrontendPrefsBlocking(const FrontendPrefs& prefs) {
  return SaveFrontendPrefsSync(prefs);
}

FrontendPrefsResult GetFrontendPrefsBlocking() {
  return GetFrontendPrefsSync();
}

void GetSystemPackagesAsync(QObject* context, const std::string& feature,
                            std::function<void(SystemPackagesResult)> callback) {
  async::Run(context, [feature] { return GetSystemPackagesSync(feature); }, std::move(callback));
}

void GetSystemDetectAsync(QObject* context, std::function<void(SystemDetectResult)> callback) {
  async::Run(
      context,
      [] {
        return ReadReply<SystemDetectResult>(
            transport::Get("/v1/system/detect"), "GET /v1/system/detect", Shape::Object,
            [](SystemDetectResult& result, const json& body) {
              const json steam = body.value("steam", json::object());
              ReadSteamAccounts(result.steam, steam);
              ReadSteamInstalled(result.steam_installed, steam);
              result.steam.ok = result.steam_installed.ok = true;
              result.lutris = body.value("lutris", false);
              result.heroic = body.value("heroic", false);
              ReadGameModeStatus(result.gamemode, body.value("gamemode", json::object()));
              ReadSystemPackages(result.vulkan, body.value("vulkan", json::object()));
            });
      },
      std::move(callback));
}

void GetDisplayAsync(QObject* context, std::function<void(DisplayResult)> callback) {
  async::Run(
      context,
      [] {
        return ReadReply<DisplayResult>(transport::Get("/v1/display"), "GET /v1/display",
                                        Shape::Object, [](DisplayResult& result, const json& body) {
                                          result.supported = body.value("supported", false);
                                          result.output = body.value("output", std::string());
                                          result.hdr = body.value("hdr", false);
                                          result.modes =
                                              body.value("modes", std::vector<std::string>());
                                        });
      },
      std::move(callback));
}

}  // namespace mira_gui::api
