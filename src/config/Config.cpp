#include "config/Config.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <iterator>
#include <sstream>

#include "config/Schema.h"
#include "core/AtomicFile.h"
#include "core/Files.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/Strings.h"
#include "core/TomlJson.h"

namespace mira::config {
namespace {

// Local date and time for a backup's name: "20261121-143005".
std::string Stamp() {
  const std::time_t now = std::time(nullptr);
  std::tm local{};
  localtime_r(&now, &local);
  char text[32];
  std::strftime(text, sizeof(text), "%Y%m%d-%H%M%S", &local);
  return text;
}

constexpr mode_t kSettingsMode = 0600;  // it holds API keys
using nlohmann::json;

// Leads every settings.toml Mira writes. Older versions wrote every default, so a file without it
// is cleaned once on load.
constexpr std::string_view kHeader =
    "# Only the settings you change are kept here; the rest follow Mira's defaults.\n"
    "# `mira config describe` lists every setting with its default.\n\n";

void Erase(json& set, const json::json_pointer& pointer) {
  if (!pointer.empty() && set.contains(pointer))
    set[pointer.parent_pointer()].erase(pointer.back());
}

// Removes the tables left empty once their settings went, so the file doesn't list bare headers.
// An object-valued setting is a value, kept even when empty.
void Prune(json& table, const std::string& prefix) {
  for (auto it = table.begin(); it != table.end();) {
    const std::string key = prefix + it.key();
    if (it->is_object() && Schema::Instance().Find(key) == nullptr) {
      Prune(*it, key + ".");
      if (it->empty()) {
        it = table.erase(it);
        continue;
      }
    }
    ++it;
  }
}

// Drops the values an older Mira wrote out without anyone choosing them: today's default and the
// earlier ones. Whether anything was dropped.
bool DropWrittenDefaults(json& set) {
  bool dropped = false;
  for (const Entry& entry : Schema::Instance().Entries()) {
    const auto pointer = Schema::Pointer(entry.key);
    if (!set.contains(pointer)) continue;
    const json& value = set[pointer];
    if (value == entry.default_value || std::ranges::contains(entry.old_defaults, value)) {
      Erase(set, pointer);
      dropped = true;
    }
  }
  return dropped;
}

// Drops what no setting reads (settings since removed, the old [frontend] table), adding each
// dotted key to `dropped`. A setting's own value is its data, so it's never looked into.
void DropUnknown(json& table, const std::string& prefix, std::vector<std::string>& dropped) {
  for (auto it = table.begin(); it != table.end();) {
    const std::string key = prefix + it.key();
    if (Schema::Instance().Find(key) == nullptr) {
      if (it->is_object()) DropUnknown(*it, key + ".", dropped);
      if (!it->is_object() || it->empty()) {
        if (!it->is_object()) dropped.push_back(key);
        it = table.erase(it);
        continue;
      }
    }
    ++it;
  }
}

// The folders inside each Mira folder that are watched for games and apps.
constexpr std::string_view kMiraFolderLibraries[] = {"Games", "Applications"};

std::string WithoutTrailingSlash(std::string path) {
  while (path.size() > 1 && path.ends_with('/')) path.pop_back();
  return path;
}

// Settings that were renamed or now count in other units. On load an old key's value moves to the
// new one, converted; a null result drops it. A new key already set wins.
struct Moved {
  std::string_view from;
  std::string_view to;
  json (*convert)(const json& old, const json& whole);
};

constexpr Moved kMoved[] = {
    // Each Mira folder's Games and Applications are watched without being listed now.
    {"library_roots", "other_folders",
     [](const json& old, const json& whole) -> json {
       if (!old.is_array()) return nullptr;
       const json fallback = Schema::Instance().Find("mira_folders")->default_value;
       const json& folders = whole.value(Schema::Pointer("mira_folders"), fallback);
       json others = json::array();
       for (const json& root : old) {
         if (!root.is_string()) continue;
         const std::filesystem::path path =
             paths::Expand(WithoutTrailingSlash(root.get<std::string>()));
         const bool inside = std::ranges::any_of(folders, [&](const json& folder) {
           if (!folder.is_string()) return false;
           const std::filesystem::path base = paths::Expand(folder.get<std::string>());
           return std::ranges::any_of(kMiraFolderLibraries,
                                      [&](std::string_view part) { return path == base / part; });
         });
         if (!inside) others.push_back(root);
       }
       return others.empty() ? json() : others;
     }},
    {"metadata.disabled", "metadata.fetch",
     [](const json& old, const json&) -> json {
       return old.is_boolean() && old.get<bool>() ? json(false) : json();
     }},
    {"scan.debounce_ms", "scan.delay_s",
     [](const json& old, const json&) -> json {
       if (!old.is_number()) return nullptr;
       const double seconds = old.get<double>() / 1000.0;
       return seconds == std::floor(seconds) ? json(static_cast<std::int64_t>(seconds))
                                             : json(seconds);
     }},
    {"gog.folder_naming", "install.folder_naming",
     [](const json& old, const json&) -> json { return old; }},
};

// Moves what `whole` holds under a renamed key; whether anything was there.
bool MoveRenamed(json& whole) {
  bool moved = false;
  for (const Moved& move : kMoved) {
    const auto from = Schema::Pointer(move.from);
    if (!whole.contains(from)) continue;
    const json value = move.convert(whole[from], whole);
    Erase(whole, from);
    moved = true;
    if (const auto to = Schema::Pointer(move.to); !value.is_null() && !whole.contains(to))
      whole[to] = value;
  }
  return moved;
}

// A key with a dot above a setting ({"tags.folders": ...}) would be saved as one stray table key,
// since TOML quotes it: settings nest. Inside a setting's own value, keys are its data.
void FindDottedKeys(const json& table, const std::string& prefix,
                    std::vector<std::string>& problems) {
  for (const auto& [key, value] : table.items()) {
    const std::string dotted = prefix + key;
    if (key.find('.') != std::string::npos) {
      problems.push_back(std::format("{}: write it as nested tables, not a dotted key", dotted));
    } else if (value.is_object() && Schema::Instance().Find(dotted) == nullptr) {
      FindDottedKeys(value, dotted + ".", problems);
    }
  }
}

}  // namespace

Config::Config(std::filesystem::path file)
    : file_(file), frontend_file_(file.parent_path() / "frontend.toml") {
  document_ = Schema::Instance().Defaults();
}

std::vector<std::string> Config::ResetInvalid(
    json& whole, const std::function<std::optional<json>(const Entry&)>& fallback,
    std::string_view note) {
  const Schema& schema = Schema::Instance();
  std::vector<std::string> problems;
  for (const Entry& entry : schema.Entries()) {
    const auto pointer = Schema::Pointer(entry.key);
    if (!whole.contains(pointer)) continue;
    if (auto problem = schema.Validate(entry.key, whole[pointer])) {
      log::Warn("settings: {}: {} {}", entry.key, *problem, note);
      problems.push_back(std::format("{}: {}", entry.key, *problem));
      if (auto value = fallback(entry)) {
        whole[pointer] = std::move(*value);
      } else {
        Erase(whole, pointer);
      }
    }
  }
  return problems;
}

void Config::SetLocked(json set) {
  set_ = std::move(set);
  Prune(set_, "");
  document_ = Schema::Instance().Defaults();
  document_.merge_patch(set_);
}

std::string Config::TextLocked() const {
  return std::string(kHeader) + tomljson::ToTomlText(set_);
}

void Config::Load(const std::string& fallback) {
  std::lock_guard lock(mutex_);
  SetLocked(json::object());
  load_problems_.clear();
  frontend_ = json::object();
  file_as_loaded_ = json::object();
  ++revision_;
  keep_file_ = false;
  keep_frontend_file_ = false;
  unbacked_copy_.clear();
  loaded_text_.clear();

  std::error_code ec;
  const auto write_text = [&](const auto& text) {
    std::ostringstream out;
    out << text;
    if (auto written =
            WriteFileAtomic(file_, out.str(), "config_write_failed", true, kSettingsMode);
        !written) {
      log::Warn("couldn't write {}: {}", file_.string(), written.error().message);
    }
  };
  const auto apply = [&](const toml::table& table, const std::string& text) {
    json whole = tomljson::ToJson(table);
    const bool moved = MoveRenamed(whole);

    // An individual bad value falls back to its default rather than
    // rejecting the whole file, so one typo cannot leave the user with a
    // daemon that refuses to start.
    const json before_reset = whole;
    load_problems_ =
        ResetInvalid(whole, [](const Entry&) { return std::nullopt; }, "(using the default)");
    const bool reset = whole != before_reset;
    loaded_text_ = text;
    file_as_loaded_ = whole;
    std::vector<std::string> unknown;
    DropUnknown(whole, "", unknown);
    for (const std::string& key : unknown) load_problems_.push_back(key + ": no such setting");
    const bool cleaned = !text.starts_with(kHeader) && DropWrittenDefaults(whole);
    if (cleaned || reset || moved || !unknown.empty()) {
      // Stamped, so a later release's cleaning never replaces an earlier copy.
      const std::string suffix = std::string(cleaned ? ".with-defaults"
                                             : reset ? ".with-invalid-settings"
                                             : moved ? ".with-renamed-settings"
                                                     : ".with-removed-settings") +
                                 "." + Stamp();
      std::filesystem::copy_file(file_, std::filesystem::path(file_) += suffix,
                                 std::filesystem::copy_options::skip_existing, ec);
      // Without the copy, the file stays as the user wrote it; the cleaned values apply in memory.
      const bool backed_up = !ec;
      if (!backed_up)
        log::Warn("settings: couldn't copy {} to {}{}, so it isn't rewritten: {}", file_.string(),
                  file_.string(), suffix, ec.message());
      if (reset) {
        log::Warn(
            "settings: values of the wrong kind went back to their defaults (the file as "
            "it was is {}{})",
            file_.string(), suffix);
      }
      if (cleaned) {
        log::Info(
            "settings: kept only the values that differ from Mira's defaults (the file as it "
            "was is {}{})",
            file_.string(), suffix);
      }
      if (moved) {
        log::Info(
            "settings: moved renamed settings to their new names (the file as it was is {}{})",
            file_.string(), suffix);
      }
      if (!unknown.empty()) {
        std::string keys;
        for (const std::string& key : unknown) keys += (keys.empty() ? "" : ", ") + key;
        log::Info(
            "settings: dropped what no setting reads any more: {} (the file as it was is {}{})",
            keys, file_.string(), suffix);
      }
      // Written back too, so the next start doesn't back the same values up again.
      SetLocked(std::move(whole));
      if (!backed_up) {
        unbacked_copy_ = std::filesystem::path(file_) += suffix;  // tried again before a save
        return;
      }
      loaded_text_ = TextLocked();
      write_text(loaded_text_);
      return;
    }
    SetLocked(std::move(whole));
  };

  if (!std::filesystem::exists(file_, ec)) {
    log::Info("no settings at {}, starting from the defaults", file_.string());
    loaded_text_ = TextLocked();
    write_text(loaded_text_);
  } else {
    // A file from before saves were owner-only.
    std::filesystem::permissions(
        file_, std::filesystem::perms::group_all | std::filesystem::perms::others_all,
        std::filesystem::perm_options::remove, ec);
    const auto read = files::ReadFile(file_);
    const std::string text = read.value_or("");
    toml::parse_result parsed = toml::parse(text, file_.string());
    if (!read && std::filesystem::exists(file_, ec)) {
      // Unreadable is not empty: defaults saved over it would lose every setting.
      keep_file_ = true;
      log::Error("could not read the settings at {}; continuing with defaults and not saving",
                 file_.string());
    } else if (parsed) {
      apply(parsed.table(), text);
    } else if (const auto broken = SetAside(file_)) {
      toml::parse_result last_good = toml::parse(fallback);
      if (!fallback.empty() && last_good) {
        log::Error(
            "settings at {} could not be parsed ({}); kept it as {} and went back to the last "
            "settings that loaded",
            file_.string(), parsed.error().description(), broken->string());
        write_text(fallback);
        apply(last_good.table(), fallback);
      } else {
        log::Error(
            "settings at {} could not be parsed ({}); kept it as {} and continuing with defaults",
            file_.string(), parsed.error().description(), broken->string());
        loaded_text_ = TextLocked();
        write_text(loaded_text_);
      }
    } else {
      keep_file_ = true;
      log::Error(
          "settings at {} could not be parsed ({}) or set aside ({}); continuing with defaults",
          file_.string(), parsed.error().description(), broken.error().message);
    }
  }

  // frontend.toml is opaque (no schema, nothing to validate) and entirely
  // optional: nothing has necessarily ever written to it yet.
  if (std::filesystem::exists(frontend_file_, ec)) {
    const auto read = files::ReadFile(frontend_file_);
    toml::parse_result parsed = toml::parse(read.value_or(""), frontend_file_.string());
    if (!read) {
      // Unreadable is not broken: setting it aside would lose every display setting.
      keep_frontend_file_ = true;
      log::Error("could not read the frontend settings at {}; continuing with none and not saving",
                 frontend_file_.string());
    } else if (!parsed) {
      if (const auto broken = SetAside(frontend_file_)) {
        log::Error(
            "frontend settings at {} could not be parsed ({}); kept it as {} and continuing with "
            "none",
            frontend_file_.string(), parsed.error().description(), broken->string());
      } else {
        keep_frontend_file_ = true;
        log::Error(
            "frontend settings at {} could not be parsed ({}) or set aside ({}); continuing with "
            "none",
            frontend_file_.string(), parsed.error().description(), broken.error().message);
      }
    } else {
      frontend_ = tomljson::ToJson(parsed.table());
    }
  }

  if (read_ui_state_) {
    ui_state_ = read_ui_state_();
    if (!ui_state_.is_object()) ui_state_ = json::object();
  }
}

void Config::UseUiStateStore(std::function<json()> read, std::function<void(const json&)> write) {
  std::lock_guard lock(mutex_);
  read_ui_state_ = std::move(read);
  write_ui_state_ = std::move(write);
}

bool Config::TakeUiState(json& table) {
  if (!read_ui_state_ || !table.is_object()) return false;
  bool taken = false;
  for (const std::string_view key : kUiStateKeys) {
    const auto found = table.find(key);
    if (found == table.end()) continue;
    if (found->is_null()) {
      ui_state_.erase(std::string(key));
    } else {
      ui_state_[std::string(key)] = *found;
    }
    table.erase(found);
    taken = true;
  }
  return taken;
}

void Config::OnValidText(std::function<void(const std::string&)> callback) {
  std::lock_guard lock(mutex_);
  on_valid_text_ = std::move(callback);
}

Result<std::vector<std::string>> Config::SyncLocked() {
  const Schema& schema = Schema::Instance();
  const auto read = files::ReadFile(file_);
  if (!read) {
    std::error_code ec;
    if (std::filesystem::exists(file_, ec)) keep_file_ = true;  // unreadable, so not saved over
    return std::vector<std::string>{};
  }
  const std::string& text = *read;
  if (text == loaded_text_) {
    keep_file_ = false;  // readable again, as last loaded
    return std::vector<std::string>{};
  }

  toml::parse_result parsed = toml::parse(text, file_.string());
  if (!parsed) {
    const auto& error = parsed.error();
    return Err("settings_invalid",
               std::format("{} line {}: {}", file_.filename().string(), error.source().begin.line,
                           error.description()),
               "Fix the line, or change the setting in Mira. Until then the settings before the "
               "edit stay in use.");
  }
  json whole = tomljson::ToJson(parsed.table());
  MoveRenamed(whole);  // a hand edit that still uses an old name
  {
    json copy = whole;
    std::vector<std::string> unknown;
    DropUnknown(copy, "", unknown);
    for (const std::string& key : unknown) edit_problems_.push_back(key + ": no such setting");
  }
  std::vector<std::string> invalid = ResetInvalid(
      whole,
      [this](const Entry& entry) -> std::optional<json> {
        const auto pointer = Schema::Pointer(entry.key);
        if (set_.contains(pointer)) return set_[pointer];
        return std::nullopt;
      },
      "(keeping the current value)");
  std::ranges::move(invalid, std::back_inserter(edit_problems_));
  const json before = document_;
  SetLocked(std::move(whole));

  std::vector<std::string> changed;
  for (const Entry& entry : schema.Entries()) {
    const auto pointer = Schema::Pointer(entry.key);
    if (document_.value(pointer, json()) != before.value(pointer, json()))
      changed.push_back(entry.key);
  }
  loaded_text_ = text;
  keep_file_ = false;
  ++revision_;
  pending_text_ = text;
  return changed;
}

void Config::Flush() {
  const std::lock_guard order(flush_mutex_);
  std::optional<std::string> text;
  std::optional<json> ui;
  std::function<void(const std::string&)> on_text;
  std::function<void(const json&)> write_ui;
  {
    const std::lock_guard lock(mutex_);
    text = std::exchange(pending_text_, std::nullopt);
    ui = std::exchange(pending_ui_, std::nullopt);
    on_text = on_valid_text_;
    write_ui = write_ui_state_;
  }
  if (text && on_text) on_text(*text);
  if (ui && write_ui) write_ui(*ui);
}

Result<std::vector<std::string>> Config::Reload() {
  Result<std::vector<std::string>> synced;
  {
    std::lock_guard lock(mutex_);
    synced = SyncLocked();
    if (synced) {
      // What an app save adopted before this saw it is reported here too.
      for (std::string& key : swept_keys_)
        if (!std::ranges::contains(*synced, key)) synced->push_back(std::move(key));
      swept_keys_.clear();
    }
  }
  Flush();
  return synced;
}

Result<void> Config::ChangeAndSave(const std::function<void()>& change) {
  Result<void> saved = ChangeAndSaveHeld(change);
  Flush();
  return saved;
}

Result<void> Config::ChangeAndSaveHeld(const std::function<void()>& change) {
  std::lock_guard lock(mutex_);
  auto synced = SyncLocked();
  if (synced) {
    for (const std::string& key : *synced)
      if (!std::ranges::contains(swept_keys_, key)) swept_keys_.push_back(key);
  } else {
    // The app's change is saved over a broken hand edit, which is kept as <file>.bad.
    if (const auto broken = SetAside(file_)) {
      log::Warn("{}; kept it as {} and saved the settings before it with this change",
                synced.error().message, broken->string());
    } else {
      keep_file_ = true;
    }
  }
  json before = set_;  // put back if the change can't be saved
  change();
  SetLocked(std::move(set_));
  ++revision_;  // every change to the settings saves
  if (keep_file_) {
    SetLocked(std::move(before));
    return KeptFileError(file_);
  }
  // The file as the user wrote it is copied aside before it's first saved over.
  if (!unbacked_copy_.empty()) {
    std::error_code ec;
    std::filesystem::copy_file(file_, unbacked_copy_, std::filesystem::copy_options::skip_existing,
                               ec);
    if (ec) {
      SetLocked(std::move(before));
      return Err("config_write_failed",
                 std::format("couldn't copy {} to {} before saving over it: {}", file_.string(),
                             unbacked_copy_.string(), ec.message()),
                 "Check there's space and that the settings folder is writable.");
    }
    unbacked_copy_.clear();
  }
  const std::string text = TextLocked();
  if (auto written = WriteFileAtomic(file_, text, "config_write_failed", true, kSettingsMode);
      !written) {
    SetLocked(std::move(before));
    return written;
  }
  loaded_text_ = text;
  pending_text_ = text;
  return {};
}

Result<void> Config::SaveFrontendFile() {
  std::lock_guard lock(mutex_);  // frontend_ is also written by Patch and SetFrontendSettings
  if (keep_frontend_file_) return KeptFileError(frontend_file_);
  return WriteFileAtomic(frontend_file_, tomljson::ToTomlText(frontend_), "config_write_failed",
                         true);
}

std::vector<std::string> Config::LoadProblems() const {
  std::lock_guard lock(mutex_);
  return load_problems_;
}

std::vector<std::string> Config::TakeEditProblems() {
  std::lock_guard lock(mutex_);
  return std::exchange(edit_problems_, {});
}

std::string Config::LoadedText() const {
  std::lock_guard lock(mutex_);
  return loaded_text_;
}

json Config::FileAsLoaded() const {
  std::lock_guard lock(mutex_);
  return file_as_loaded_;
}

json Config::Document() const {
  std::lock_guard lock(mutex_);
  return document_;
}

json Config::GetLocked(std::string_view key) const {
  const auto pointer = Schema::Pointer(key);
  if (document_.contains(pointer)) return document_[pointer];
  if (const Entry* entry = Schema::Instance().Find(key)) return entry->default_value;
  return json();
}

json Config::Get(std::string_view key) const {
  std::lock_guard lock(mutex_);
  return GetLocked(key);
}

Result<void> Config::Set(std::string_view key, const json& value) {
  if (auto problem = Schema::Instance().Validate(key, value)) {
    return Err("invalid_setting", std::format("{}: {}", key, *problem));
  }
  const Entry* entry = Schema::Instance().Find(key);
  if (value.is_string() && entry != nullptr && (entry->is_secret || key == "steam.steamid64"))
    return ChangeAndSave(
        [&] { set_[Schema::Pointer(key)] = strings::Trim(value.get<std::string>()); });
  return ChangeAndSave([&] { set_[Schema::Pointer(key)] = value; });
}

Result<void> Config::Patch(const json& patch) {
  const Schema& schema = Schema::Instance();

  // Validate the whole patch first: a rejected patch must change nothing.
  std::vector<std::string> problems;
  for (const Entry& entry : schema.Entries()) {
    const auto pointer = Schema::Pointer(entry.key);
    if (!patch.contains(pointer) || patch[pointer].is_null()) continue;  // null: back to default
    if (auto problem = schema.Validate(entry.key, patch[pointer])) {
      problems.push_back(std::format("{}: {}", entry.key, *problem));
    }
  }
  // A key the schema doesn't know (a typo) would be saved unchecked. A setting's value may nest (a
  // list, a map). A removal (null) sets nothing; an empty object or list flattens to null too, so
  // look at the real value.
  if (patch.is_object()) {
    json settings = patch;
    settings.erase("frontend");
    FindDottedKeys(settings, "", problems);
  }
  const json flat = patch.flatten();  // named: items() would outlive a temporary
  for (const auto& item : flat.items()) {
    const std::string& pointer = item.key();
    if (pointer.empty() || patch[json::json_pointer(pointer)].is_null()) continue;
    if (pointer == "/frontend" || pointer.starts_with("/frontend/")) continue;
    std::string key = pointer.substr(1);
    std::ranges::replace(key, '/', '.');
    const std::string dotted = key;
    while (schema.Find(key) == nullptr && key.rfind('.') != std::string::npos)
      key.resize(key.rfind('.'));
    if (schema.Find(key) == nullptr) problems.push_back(std::format("{}: unknown setting", dotted));
  }
  if (!problems.empty()) {
    std::string joined;
    for (const std::string& problem : problems) {
      if (!joined.empty()) joined += "; ";
      joined += problem;
    }
    return Err("invalid_setting", joined);
  }

  json backend_patch = patch;
  // A pasted key or ID often brings a space or newline along, which the masked field hides.
  for (const Entry& entry : schema.Entries()) {
    const auto pointer = Schema::Pointer(entry.key);
    if ((entry.is_secret || entry.key == "steam.steamid64") && backend_patch.contains(pointer) &&
        backend_patch[pointer].is_string())
      backend_patch[pointer] = strings::Trim(backend_patch[pointer].get<std::string>());
  }
  if (backend_patch.contains("frontend") && !backend_patch["frontend"].is_object() &&
      !backend_patch["frontend"].is_null()) {
    return Err("invalid_setting", "frontend: expected an object");
  }
  json frontend_patch = backend_patch.contains("frontend") ? backend_patch["frontend"] : json();
  backend_patch.erase("frontend");
  // The settings file first, so a failed write there saves neither. A null removes the value, back
  // to the default.
  if (auto saved = ChangeAndSave([&] { set_.merge_patch(backend_patch); }); !saved) return saved;
  if (!frontend_patch.is_object()) return {};
  bool settings_changed = false;
  {
    std::lock_guard lock(mutex_);
    if (TakeUiState(frontend_patch)) pending_ui_ = ui_state_;
    settings_changed = !frontend_patch.empty();
    frontend_.merge_patch(frontend_patch);
  }
  Flush();
  if (settings_changed) return SaveFrontendFile();
  return {};
}

Result<void> Config::Reset(std::string_view key) {
  const Entry* entry = Schema::Instance().Find(key);
  if (entry == nullptr) return Err("unknown_setting", std::format("unknown setting \"{}\"", key));
  return ChangeAndSave([&] { Erase(set_, Schema::Pointer(key)); });
}

Result<void> Config::ResetAll() {
  return ChangeAndSave([&] { set_ = json::object(); });
}

json Config::FrontendSettings() const {
  std::lock_guard lock(mutex_);
  json merged = frontend_;
  merged.update(ui_state_);
  return merged;
}

void Config::SetFrontendSettings(json settings) {
  {
    std::lock_guard lock(mutex_);
    ui_state_ = json::object();
    TakeUiState(settings);
    pending_ui_ = ui_state_;
    frontend_ = std::move(settings);
  }
  Flush();
  if (auto result = SaveFrontendFile(); !result) {
    log::Error("failed to save frontend settings: {}", result.error().message);
  }
}

bool Config::GetBool(std::string_view key) const {
  const json value = Get(key);
  return value.is_boolean() && value.get<bool>();
}

std::int64_t Config::GetInt(std::string_view key) const {
  const json value = Get(key);
  return value.is_number() ? value.get<std::int64_t>() : 0;
}

double Config::GetDouble(std::string_view key) const {
  const json value = Get(key);
  return value.is_number() ? value.get<double>() : 0.0;
}

std::string Config::GetString(std::string_view key) const {
  const json value = Get(key);
  return value.is_string() ? value.get<std::string>() : std::string();
}

std::vector<std::string> Config::GetStringArray(std::string_view key) const {
  std::vector<std::string> out;
  const json value = Get(key);
  if (!value.is_array()) return out;
  for (const json& item : value) {
    if (item.is_string()) out.push_back(item.get<std::string>());
  }
  return out;
}

std::filesystem::path Config::GetPath(std::string_view key) const {
  const std::string value = GetString(key);
  if (value.empty() && !MiraFolderPart(key).empty())
    return DefaultMiraFolder(*this) / MiraFolderPart(key);
  return paths::Expand(value);
}

std::vector<std::filesystem::path> Config::GetPathArray(std::string_view key) const {
  std::vector<std::filesystem::path> out;
  for (const std::string& value : GetStringArray(key)) out.push_back(paths::Expand(value));
  return out;
}

bool IsMiraFolder(const Config& config, const std::filesystem::path& path) {
  if (path.empty()) return false;
  const std::filesystem::path expanded = paths::Expand(path.string());
  return std::ranges::any_of(config.GetPathArray("mira_folders"),
                             [&](const std::filesystem::path& folder) {
                               return paths::IsWithin(expanded, {folder}, /*allow_equal=*/true) &&
                                      paths::IsWithin(folder, {expanded}, /*allow_equal=*/true);
                             });
}

std::filesystem::path DefaultMiraFolder(const Config& config) {
  const std::vector<std::filesystem::path> folders = config.GetPathArray("mira_folders");
  const std::filesystem::path chosen = paths::Expand(config.GetString("default_mira_folder"));
  if (IsMiraFolder(config, chosen)) return chosen;
  const std::filesystem::path home = paths::Home();
  for (const std::filesystem::path& folder : folders)
    if (paths::IsWithin(folder, {home}, /*allow_equal=*/true)) return folder;
  return folders.empty() ? home / "Mira" : folders.front();
}

std::string_view MiraFolderPart(std::string_view key) {
  static constexpr std::pair<std::string_view, std::string_view> kParts[] = {
      {"prefix_root", "prefixes"},         {"relocate.install_root", "Games"},
      {"epic.install_root", "Games/Epic"}, {"gog.install_root", "Games/GOG"},
      {"itch.install_root", "Games/Itch"}, {"amazon.install_root", "Games/Amazon"},
      {"free.install_root", "Games/Free"}, {"humble.download_root", "Games/Humble"},
      {"emulators.roms_root", "Roms"}};
  for (const auto& [setting, part] : kParts)
    if (setting == key) return part;
  return {};
}

std::vector<std::filesystem::path> PathsOf(const Config& config, std::string_view key) {
  if (!config.GetString(key).empty() || MiraFolderPart(key).empty()) return {config.GetPath(key)};
  std::vector<std::filesystem::path> paths;
  for (const std::filesystem::path& folder : config.GetPathArray("mira_folders"))
    paths.push_back(folder / MiraFolderPart(key));
  if (const std::filesystem::path chosen = config.GetPath(key);
      !std::ranges::contains(paths, chosen))
    paths.push_back(chosen);
  return paths;
}

std::vector<std::filesystem::path> StoreInstallRoots(const Config& config) {
  std::vector<std::filesystem::path> roots;
  for (const char* key : {"epic.install_root", "gog.install_root", "itch.install_root",
                          "amazon.install_root", "free.install_root", "humble.download_root"})
    std::ranges::move(PathsOf(config, key), std::back_inserter(roots));
  return roots;
}

std::vector<std::string> LibraryRootTexts(const Config& config) {
  std::vector<std::string> roots;
  const auto add = [&](std::string root) {
    root = WithoutTrailingSlash(std::move(root));
    const std::filesystem::path expanded = paths::Expand(root);
    if (std::ranges::none_of(roots,
                             [&](const std::string& r) { return paths::Expand(r) == expanded; }))
      roots.push_back(std::move(root));
  };
  for (const std::string& folder : config.GetStringArray("mira_folders")) {
    const std::string base = WithoutTrailingSlash(folder);
    for (std::string_view part : kMiraFolderLibraries) add(std::format("{}/{}", base, part));
  }
  for (const std::string& other : config.GetStringArray("other_folders")) add(other);
  return roots;
}

std::vector<std::filesystem::path> LibraryRoots(const Config& config) {
  std::vector<std::filesystem::path> roots;
  for (const std::string& text : LibraryRootTexts(config)) {
    std::filesystem::path root = paths::Expand(text);
    // One folder reached two ways (a link to it, a trailing slash) would scan its games twice.
    const bool seen = std::ranges::any_of(roots, [&](const std::filesystem::path& earlier) {
      std::error_code ec;
      return std::filesystem::equivalent(earlier, root, ec);
    });
    if (!seen) roots.push_back(std::move(root));
  }
  return roots;
}

std::filesystem::path InstallParent(const Config& config, const std::filesystem::path& root,
                                    std::string_view id) {
  return config.GetString("install.folder_naming") == "id" ? root / id : root;
}

void SetEnvEntry(nlohmann::json& list, const std::string& key, const std::string& value) {
  nlohmann::json kept = nlohmann::json::array();
  for (const nlohmann::json& entry : list) {
    if (!entry.is_string() || !entry.get<std::string>().starts_with(key + "="))
      kept.push_back(entry);
  }
  kept.push_back(key + "=" + value);
  list = std::move(kept);
}

}  // namespace mira::config
