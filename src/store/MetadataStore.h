#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <json.hpp>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "core/Result.h"
#include "store/Database.h"

namespace mira::store {

// Fetched store info and pointers to downloaded art, in cache.db beside the
// library. Images stay files under artwork/<id>/; a row says which file is a
// slot's and its version. Kept for any id, tracked game or store title. All of
// it can be fetched again, so a damaged cache.db is replaced by an empty one.
class MetadataStore {
 public:
  explicit MetadataStore(std::filesystem::path dir);

  // Opens cache.db.
  void Load();

  // The id's info, an empty object when none is cached.
  nlohmann::json Read(const std::string& id) const;
  bool Has(const std::string& id) const;
  using FieldValues = std::unordered_map<std::string, nlohmann::json>;
  // Every cached id's Steam tags or reviews from its info, null where it has none: for a listing
  // over the whole library. Read from the metadata_fields index, not from each info.
  FieldValues SteamTags() const { return Field("steam_tags"); }
  FieldValues SteamReviews() const { return Field("steam_reviews"); }

  // Something fetched for the whole library rather than one id (Steam's tag names), by name; null
  // when none is cached.
  nlohmann::json ReadList(const std::string& name) const;
  Result<void> WriteList(const std::string& name, const nlohmann::json& value);
  // A game's achievements as achievements::ToJson stored them; null when none are cached.
  nlohmann::json ReadAchievements(const std::string& id) const;
  Result<void> WriteAchievements(const std::string& id, std::int64_t fetched_at,
                                 const nlohmann::json& value);

  // Where a GOG or Epic game keeps its cloud saves (saves::CloudInfo as JSON) plus `fetched_at`;
  // null when never asked. Dropped with the game's achievements.
  nlohmann::json ReadCloudSaves(const std::string& id) const;
  Result<void> WriteCloudSaves(const std::string& id, const nlohmann::json& value);

  // A program that starts a game: its path in the game's folder, lower case, and the system it's
  // for ("windows", "linux", or empty when not said).
  struct GameProgram {
    std::string path;
    std::string os{};
  };
  // One game of Ludusavi's save-location manifest, as saves::ParseManifest gives it. One with
  // neither `entry` nor `alias_of` has no saves listed and is only known by its programs.
  struct SaveEntry {
    std::string name;
    std::string norm{};      // saves::Normalize(name)
    std::string alias_of{};  // set when the entry only names another
    std::string entry{};     // its `files` and `registry` as JSON; empty for an alias
    // {"steam" | "gog" | "lutris", ref}, or {"folder", a Normalize'd name its folder goes by}.
    std::vector<std::pair<std::string, std::string>> ids{};
    std::vector<GameProgram> programs{};
  };
  // Replaces the whole index. The new one is written beside the current one in batches, so reads
  // go on meanwhile and see either the old index or the new one, never part of it.
  Result<void> ReplaceSaveEntries(std::span<const SaveEntry> entries);
  // The entry of exactly this name (an alias as itself, `entry` empty), without its programs.
  std::optional<SaveEntry> FindSaveEntry(std::string_view name) const;
  // The name of the entry carrying this store id, or of the entry with this Normalize'd name; empty
  // when none does.
  std::string SaveEntryWithId(std::string_view kind, std::string_view ref) const;
  std::string SaveEntryWithNorm(std::string_view norm) const;
  // The programs of every game with this Normalize'd name, alias or folder.
  std::vector<GameProgram> ProgramsOf(std::string_view norm) const;
  // Up to `limit` entries whose Normalize'd name contains `norm`, those starting with it first,
  // then shorter names first. `entry` is left empty.
  std::vector<SaveEntry> SearchSaveEntries(std::string_view norm, int limit) const;
  // How many games the index holds, aliases left out.
  std::int64_t SaveEntryCount() const;

  // A store's owned titles as it last listed them, in its order.
  struct CatalogRow {
    std::string ref;
    std::string title;
    std::int64_t play_seconds = 0;
    bool owned = true;
    std::string url{};   // its store page; empty when the store gives none
    std::string host{};  // CatalogEntry::host
    std::string category{};
    std::string version{};
    bool operator==(const CatalogRow&) const = default;
  };
  // Null when `source` was never listed (or was signed out of) since; an empty list is a store
  // that owns nothing.
  std::optional<std::vector<CatalogRow>> ReadCatalog(const std::string& source) const;
  // When WriteCatalog last stored `source`'s list (unix seconds); 0 if never.
  std::int64_t CatalogCheckedAt(const std::string& source) const;
  // Replaces the stored list; true when it differs from the one before.
  Result<bool> WriteCatalog(const std::string& source, const std::vector<CatalogRow>& rows);
  void DropCatalog(const std::string& source);
  // Keeps the stored list but has it asked for again at its next listing.
  void StaleCatalog(const std::string& source);
  // One stored title's store page; empty when unlisted or the store gives none.
  std::string CatalogUrl(const std::string& source, const std::string& ref) const;
  // One stored title's name; nullopt when it isn't listed.
  std::optional<std::string> CatalogTitle(const std::string& source, const std::string& ref) const;

  // Replaces the id's info and its art rows together.
  Result<void> Write(const std::string& id, const nlohmann::json& info);
  // Drops the id's info, art rows and art files.
  void Remove(const std::string& id);
  // Drops all but the cover and the art the user picked, for a removed game: the rest is fetched
  // again if it comes back.
  void KeepCoverAndPicks(const std::string& id);

  std::filesystem::path ArtworkDir(const std::string& id) const;

  struct Art {
    std::filesystem::path file;
    std::string content_type;
  };
  // A slot ("cover", "hero", "logo", "icon") whose file is on disk.
  std::optional<Art> ArtFor(const std::string& id, std::string_view slot) const;
  // {"cover": "<version>", ...} for the slots with art, from memory: what a
  // library listing sends so a client refetches only changed images.
  nlohmann::json ArtVersions(const std::string& id) const;
  // The id's ProtonDB tier, from memory, for a listing; empty when none is cached.
  std::string ProtonDbTier(const std::string& id) const;
  // The Steam appid a fetch found by the game's exact name (info's "steam_match"), from memory;
  // empty when it found none or didn't search.
  std::string SteamMatch(const std::string& id) const;

 private:
  Result<void> Open();
  Result<void> WriteLocked(const std::string& id, const nlohmann::json& info);
  std::optional<std::vector<CatalogRow>> ReadCatalogLocked(const std::string& source) const;
  // A game's achievements and cloud save locations.
  void DropGameRowsLocked(const std::string& id);
  // Deletes the save index's rows of every generation but `keep`, a batch per lock.
  Result<void> DropSaveGenerations(std::int64_t keep);

  std::filesystem::path dir_;
  mutable std::mutex mutex_;
  mutable Database db_;
  std::unordered_map<std::string, nlohmann::json> versions_;  // guarded by mutex_
  std::unordered_map<std::string, std::string> tiers_;        // guarded by mutex_
  std::unordered_map<std::string, std::string> matches_;      // guarded by mutex_
  // `key` must be one metadata_fields has.
  FieldValues Field(std::string_view key) const;
  // The save index's rows reads use; a rebuild writes the next one. Guarded by mutex_.
  std::int64_t save_generation_ = 0;
  std::int64_t save_count_ = 0;
  std::mutex save_rebuild_mutex_;  // one ReplaceSaveEntries at a time
};

}  // namespace mira::store
