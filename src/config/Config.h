#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <json.hpp>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/Result.h"

namespace mira::config {

struct Entry;

// Frontend keys the GUI sets as it's used, rather than a person choosing them: kept in mira.db, not
// frontend.toml.
inline constexpr std::array<std::string_view, 12> kUiStateKeys = {
    "window_width",   "window_height", "window_maximized",   "sidebar_width",
    "details_width",  "tile_width",    "source_tile_widths", "page_tile_widths",
    "library_filter", "sort_by",       "sort_descending",    "onboarded"};

// The on-disk settings.toml, merged with schema defaults so every declared
// key always resolves. The file keeps only the values that were set, so a
// changed default reaches everyone who never chose one. In memory everything
// is JSON; only Load()/Save() speak TOML (via core/TomlJson). Unknown keys are
// preserved across writes.
//
// frontend.toml is a separate, opaque sibling file: the daemon validates
// settings.toml against the schema, but stores/returns frontend.toml
// verbatim so the frontend can evolve its own settings shape freely.
class Config {
 public:
  explicit Config(std::filesystem::path file);

  // Never fails: a missing file is created from defaults and an unparseable
  // one is preserved as <file>.bad and replaced, by `fallback` (the last file
  // that parsed) when there is one, otherwise by defaults. Priority one is that
  // the daemon starts and works, so a broken config degrades rather than blocking.
  void Load(const std::string& fallback = {});
  // Picks up a hand edit made since the file was last read or written: the keys
  // whose value changed. A file that doesn't parse changes nothing and is an error
  // naming the line; a bad value keeps the current one.
  Result<std::vector<std::string>> Reload();
  // What settings.toml held that wasn't used, as "key: why": a value of the wrong kind or a key no
  // setting reads. LoadProblems is Load's; TakeEditProblems hands over hand edits' once.
  std::vector<std::string> LoadProblems() const;
  std::vector<std::string> TakeEditProblems();
  // Called with the text of each settings.toml that loads or is written cleanly.
  void OnValidText(std::function<void(const std::string&)> callback);
  // The text of settings.toml as Load parsed it, empty when it didn't.
  std::string LoadedText() const;
  // settings.toml's values as Load read them, before it dropped what no setting reads, for
  // migrations of settings that moved elsewhere.
  nlohmann::json FileAsLoaded() const;

  nlohmann::json Document() const;  // backend keys only
  nlohmann::json Get(std::string_view key) const;

  Result<void> Set(std::string_view key, const nlohmann::json& value);
  // Applies a partial document, validating every key before changing anything.
  Result<void> Patch(const nlohmann::json& patch);
  Result<void> Reset(std::string_view key);
  Result<void> ResetAll();

  // Where the GUI's window state (kUiStateKeys) is kept instead of frontend.toml,
  // which holds only what a person would set. Before Load().
  void UseUiStateStore(std::function<nlohmann::json()> read,
                       std::function<void(const nlohmann::json&)> write);

  // The opaque [frontend] table, read and written without validation: frontend.toml
  // with the window state merged in.
  nlohmann::json FrontendSettings() const;
  void SetFrontendSettings(nlohmann::json settings);

  bool GetBool(std::string_view key) const;
  std::int64_t GetInt(std::string_view key) const;
  double GetDouble(std::string_view key) const;
  std::string GetString(std::string_view key) const;
  std::vector<std::string> GetStringArray(std::string_view key) const;

  // String value with "~" and $VAR expanded.
  std::filesystem::path GetPath(std::string_view key) const;
  std::vector<std::filesystem::path> GetPathArray(std::string_view key) const;

  const std::filesystem::path& File() const { return file_; }
  // Changes whenever a setting does, so a caller can keep what it derived from them until then.
  std::uint64_t Revision() const { return revision_.load(); }

 private:
  nlohmann::json GetLocked(std::string_view key) const;
  // Resets each invalid value in `whole` to fallback(entry), or removes it when that's empty, and
  // logs it with `note`. Returns each as "key: why".
  static std::vector<std::string> ResetInvalid(
      nlohmann::json& whole,
      const std::function<std::optional<nlohmann::json>(const Entry&)>& fallback,
      std::string_view note);
  // Replaces the set values, and with them the merged document.
  void SetLocked(nlohmann::json set);
  // settings.toml as it's written: the set values under a header.
  std::string TextLocked() const;
  Result<std::vector<std::string>> SyncLocked();
  // Every app change: picks up hand edits first, so only the keys the app set change.
  Result<void> ChangeAndSave(const std::function<void()>& change);
  Result<void> ChangeAndSaveHeld(const std::function<void()>& change);
  // Hands the latest settings text and window state to their stores, outside mutex_: they take
  // the library's lock, which a library writer holds while reading settings.
  void Flush();
  Result<void> SaveFrontendFile();
  // Moves the window-state keys of `table` into ui_state_; whether any were there.
  bool TakeUiState(nlohmann::json& table);

  mutable std::mutex mutex_;
  std::filesystem::path file_;                     // settings.toml: backend keys only
  std::filesystem::path frontend_file_;            // frontend.toml: opaque, the frontend's own
  nlohmann::json set_ = nlohmann::json::object();  // what settings.toml holds
  nlohmann::json document_;                        // the defaults with set_ over them
  nlohmann::json frontend_ = nlohmann::json::object();
  nlohmann::json ui_state_ = nlohmann::json::object();
  std::function<nlohmann::json()> read_ui_state_;
  std::function<void(const nlohmann::json&)> write_ui_state_;
  // An unparseable file couldn't be set aside: saving would overwrite the only copy.
  std::vector<std::string> load_problems_;
  std::vector<std::string> edit_problems_;
  std::vector<std::string> swept_keys_;  // hand edits a save adopted, for the next Reload to report
  std::string loaded_text_;              // as last read or written, to tell a hand edit apart
  nlohmann::json file_as_loaded_ = nlohmann::json::object();
  std::function<void(const std::string&)> on_valid_text_;
  std::optional<std::string> pending_text_;   // for on_valid_text_, under mutex_
  std::optional<nlohmann::json> pending_ui_;  // for write_ui_state_, under mutex_
  std::mutex flush_mutex_;                    // keeps the stores' writes in order
  bool keep_file_ = false;
  bool keep_frontend_file_ = false;
  std::filesystem::path unbacked_copy_;  // a backup the load couldn't make yet
  std::atomic<std::uint64_t> revision_{0};
};

// `path` is one of mira_folders, whatever its trailing slash or "~".
bool IsMiraFolder(const Config& config, const std::filesystem::path& path);

// Where downloads and installs go unless told otherwise: default_mira_folder, else the Mira folder
// on the boot drive (in the home folder), else the first.
std::filesystem::path DefaultMiraFolder(const Config& config);

// Where a folder setting that lives in a Mira folder (prefix_root, a store's install_root,
// emulators.roms_root, relocate.install_root) sits inside one, or empty for
// any other key. Left empty, such a setting is that folder in the default Mira folder.
std::string_view MiraFolderPart(std::string_view key);

// Every folder such a setting has pointed at: its own value when set, else its folder in each Mira
// folder, since what went into one while another Mira folder was the default is still there.
std::vector<std::filesystem::path> PathsOf(const Config& config, std::string_view key);

// Where Epic, GOG, itch.io and Amazon have installed games and Humble downloaded, as PathsOf gives
// each.
std::vector<std::filesystem::path> StoreInstallRoots(const Config& config);

// The folders Mira watches for games and apps: Games and Applications in each Mira folder, then
// other_folders. As written (with "~"), and expanded.
std::vector<std::string> LibraryRootTexts(const Config& config);
std::vector<std::filesystem::path> LibraryRoots(const Config& config);

// Where a store puts a new install: inside a folder named by its store ID when
// install.folder_naming is "id", else `root` itself.
std::filesystem::path InstallParent(const Config& config, const std::filesystem::path& root,
                                    std::string_view id);

// Sets `key` in a launch.env list of "KEY=VALUE" strings: drops its earlier entries and appends
// the new one.
void SetEnvEntry(nlohmann::json& list, const std::string& key, const std::string& value);

}  // namespace mira::config
