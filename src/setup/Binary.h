#pragma once

#include <string>
#include <string_view>

namespace mira::setup {

// `mira` or `mira-gui` by full path, since a desktop session's PATH often lacks ~/.local/bin: from
// an AppImage, the wrapper `mira setup` writes and the AppImage itself; from a package, the one on
// PATH (/usr/bin's scripts set up its environment); otherwise the one next to mirad.
std::string BinaryPath(std::string_view name);

}  // namespace mira::setup
