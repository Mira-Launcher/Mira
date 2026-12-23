#include "setup/Binary.h"

#include <cstdlib>
#include <filesystem>

#include "runner/Exec.h"
#include "setup/Setup.h"

namespace mira::setup {
namespace fs = std::filesystem;

std::string BinaryPath(std::string_view name) {
  std::error_code ec;
  fs::path found;
  if (const char* appimage = std::getenv("APPIMAGE"); appimage != nullptr && *appimage != '\0') {
    found = name == "mira-gui" ? fs::path(appimage) : DefaultPaths().bin_dir / name;
  } else if (const auto on_path = runner::FindOnPath(name); on_path && on_path->starts_with('/')) {
    found = *on_path;
  } else {
    found = fs::read_symlink("/proc/self/exe", ec).parent_path() / name;
  }
  if (ec || !fs::is_regular_file(found, ec)) return std::string(name);
  return found.string();
}

}  // namespace mira::setup
