#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace mira::paths {

// Everything the user might want to back up or put under version control lives
// in one directory: $XDG_CONFIG_HOME/mira (default ~/.config/mira). This is a
// deliberate departure from the usual XDG three-way config/data/cache split:
// backup-friendliness was asked for explicitly, and a single folder of TOML
// files serves that better than state scattered across three directories.
std::filesystem::path UserDir();

// Where the socket's folder goes: $XDG_RUNTIME_DIR, or without one the user's cache folder, never
// /tmp, where another user could make the folder first and take the socket's place. Expand gives it
// for an unset $XDG_RUNTIME_DIR.
std::filesystem::path RuntimeDir();

std::filesystem::path Home();

// A game's shader caches: rebuilt when lost and many gigabytes, so under XDG_CACHE_HOME
// rather than UserDir().
std::filesystem::path ShaderCacheDir(const std::string& game_id);

// $name when set and non-empty, otherwise fallback.
std::filesystem::path EnvOr(const char* name, const std::filesystem::path& fallback);

// $XDG_DATA_DIRS's folders, or the base-dir spec's default when it's unset.
std::vector<std::filesystem::path> DataDirs();

std::filesystem::path SettingsFile();  // <UserDir>/settings.toml
std::filesystem::path DatabaseFile();  // <UserDir>/mira.db

// Expands a leading "~" and any $VAR references, so config files can be
// written the way a user would naturally type a path.
std::filesystem::path Expand(std::string_view raw);

// `path` as Wine programs see it through drive Z: ("Z:\\home\\...").
std::string ZDrivePath(const std::filesystem::path& path);

// Whether `a` and `b` resolve (symlinks included) to the same path; false when either is empty.
bool Same(const std::filesystem::path& a, const std::filesystem::path& b);

// Whether `target` resolves (symlinks included) inside one of `roots`. A root
// itself only counts with `allow_equal`. Empty roots never match.
bool IsWithin(const std::filesystem::path& target, const std::vector<std::filesystem::path>& roots,
              bool allow_equal = false);

// The disk space under `root`, or `root` itself when it's a file; 0 when it's gone. Links aren't
// followed, and a hard-linked file counts once.
std::uintmax_t TreeBytes(const std::filesystem::path& root);

// The entries directly under `dir`, or none when it can't be read. Unlike a
// range-for over directory_iterator this never throws, even if the folder
// changes or a node becomes unreadable mid-listing.
std::vector<std::filesystem::path> ListDir(const std::filesystem::path& dir);

}  // namespace mira::paths
