#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/Result.h"
#include "saves/remote/Rclone.h"

// Asking a WebDAV remote what's in a folder without starting rclone, for the check before a launch.
namespace mira::saves::remote {

// The password in rclone's obscured form of it; nullopt when `obscured` isn't one.
std::optional<std::string> Reveal(std::string_view obscured);

// The names of the folders in `folder`, from the answer to a PROPFIND of depth 1 for it; nullopt
// when the answer isn't one, or doesn't name `folder` itself.
std::optional<std::vector<std::string>> FoldersIn(std::string_view answer, std::string_view folder);

// The folders in `path` ("primary:a/b") of a WebDAV remote, in one request. Err remote_not_found
// when it has no such folder, and remote_failed when it's another kind of remote or gave any other
// answer: rclone is asked then, and says what's wrong.
Result<std::vector<std::string>> ListWebDav(const Remote& remote, std::string_view path);

}  // namespace mira::saves::remote
