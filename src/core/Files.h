#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <system_error>

namespace mira::files {

// The whole file as bytes, or nullopt when it can't be opened.
std::optional<std::string> ReadFile(const std::filesystem::path& path);

// Copies the file, symlink or directory tree at `from` to the new path `to`, keeping links and
// permissions. Each file is cloned where the filesystem can, else copied by the kernel, else read
// and written. Leaves what it made behind on failure.
std::error_code CopyTree(const std::filesystem::path& from, const std::filesystem::path& to);

}  // namespace mira::files
