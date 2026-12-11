#pragma once

#include <string_view>
#include <utility>

// The error codes a client acts on by name, and the HTTP status a route answers some of them with.
// mirad, the CLI and the GUI all spell these codes through the constants here, so renaming one
// doesn't build until every user follows. Header-only: the GUI includes it without linking mirad.
namespace mira::codes {

inline constexpr char kCancelled[] = "cancelled";
inline constexpr char kSavesConflict[] = "saves_conflict";
inline constexpr char kSavesNotFound[] = "saves_not_found";
inline constexpr char kSavesBusy[] = "saves_busy";
inline constexpr char kSavesTooLarge[] = "saves_too_large";
inline constexpr char kNoSteamgriddbKey[] = "no_steamgriddb_key";
inline constexpr char kSteamgriddbUnreachable[] = "steamgriddb_unreachable";
inline constexpr char kSteamgriddbKeyRejected[] = "steamgriddb_key_rejected";
inline constexpr char kWrongPassword[] = "wrong_password";
inline constexpr char kSnapshotNotFound[] = "snapshot_not_found";
inline constexpr char kSizeUnsupported[] = "size_unsupported";
inline constexpr char kSizeUnknown[] = "size_unknown";
inline constexpr char kNotRunning[] = "not_running";
inline constexpr char kGameRunning[] = "game_running";
inline constexpr char kGameBusy[] = "game_busy";
inline constexpr char kAlreadyThere[] = "already_there";
inline constexpr char kEmulatorMissing[] = "emulator_missing";
inline constexpr char kNoAchievements[] = "no_achievements";
inline constexpr char kNoAchievementsSource[] = "no_achievements_source";
inline constexpr char kChromiumSuggested[] = "chromium_suggested";
inline constexpr char kAlreadyRunning[] = "already_running";
inline constexpr char kSteamNotFound[] = "steam_not_found";
inline constexpr char kNoRunner[] = "no_runner";
inline constexpr char kNothingToDownload[] = "nothing_to_download";
inline constexpr char kArchiveNotFound[] = "archive_not_found";
inline constexpr char kStartFailed[] = "start_failed";
inline constexpr char kKilled[] = "killed";
inline constexpr char kJobNotFound[] = "job_not_found";
inline constexpr char kGameNotFound[] = "game_not_found";
inline constexpr char kInvalidStatus[] = "invalid_status";
inline constexpr char kLauncherNotInstalled[] = "launcher_not_installed";
inline constexpr char kNoInstallerDir[] = "no_installer_dir";
inline constexpr char kNotSearchable[] = "not_searchable";
inline constexpr char kNoFreeList[] = "no_free_list";
inline constexpr char kStoreUnavailable[] = "store_unavailable";
inline constexpr char kRemoteOffline[] = "remote_offline";
inline constexpr char kRemoteSignIn[] = "remote_sign_in";
inline constexpr char kRcloneMissing[] = "rclone_missing";
inline constexpr char kSharedPrefix[] = "shared_prefix";
inline constexpr char kSharedFolder[] = "shared_folder";
inline constexpr char kPathOutsideRoot[] = "path_outside_root";
inline constexpr char kWorkingDirMissing[] = "working_dir_missing";
inline constexpr char kProgramMissing[] = "program_missing";
inline constexpr char kNotExecutable[] = "not_executable";
inline constexpr char kExecFailed[] = "exec_failed";

// A code's own status; a code not listed answers with the route's.
inline constexpr std::pair<std::string_view, int> kStatuses[] = {
    {kWrongPassword, 403},  {kSnapshotNotFound, 404},     {kSizeUnsupported, 400},
    {kSizeUnknown, 404},    {kAlreadyThere, 409},         {kEmulatorMissing, 409},
    {kNoAchievements, 404}, {kJobNotFound, 404},          {kGameNotFound, 404},
    {kInvalidStatus, 400},  {kLauncherNotInstalled, 409}, {kNoInstallerDir, 404},
    {kNotSearchable, 404},  {kNoFreeList, 404},           {kStoreUnavailable, 502},
};

constexpr int StatusOf(std::string_view code, int fallback) {
  for (const auto& [name, status] : kStatuses)
    if (name == code) return status;
  return fallback;
}

}  // namespace mira::codes
