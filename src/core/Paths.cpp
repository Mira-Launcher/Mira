#include "core/Paths.h"

#include <pwd.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <set>
#include <sstream>

namespace mira::paths {

std::filesystem::path EnvOr(const char* name, const std::filesystem::path& fallback) {
  const char* value = std::getenv(name);
  return (value && *value) ? std::filesystem::path(value) : fallback;
}

std::vector<std::filesystem::path> DataDirs() {
  const char* listed = std::getenv("XDG_DATA_DIRS");
  if (listed == nullptr || *listed == '\0') return {"/usr/local/share", "/usr/share"};
  std::vector<std::filesystem::path> dirs;
  std::istringstream parts{std::string(listed)};
  for (std::string dir; std::getline(parts, dir, ':');) {
    if (!dir.empty()) dirs.emplace_back(dir);
  }
  return dirs;
}

std::filesystem::path Home() {
  if (const char* home = std::getenv("HOME"); home && *home) return home;
  if (const passwd* pw = ::getpwuid(::getuid())) return pw->pw_dir;
  return "/tmp";
}

std::filesystem::path UserDir() {
  return EnvOr("XDG_CONFIG_HOME", Home() / ".config") / "mira";
}

std::filesystem::path RuntimeDir() {
  return EnvOr("XDG_RUNTIME_DIR", EnvOr("XDG_CACHE_HOME", Home() / ".cache"));
}

std::filesystem::path ShaderCacheDir(const std::string& game_id) {
  return EnvOr("XDG_CACHE_HOME", Home() / ".cache") / "mira" / "shaders" / game_id;
}

std::filesystem::path SettingsFile() {
  return UserDir() / "settings.toml";
}
std::filesystem::path DatabaseFile() {
  return UserDir() / "mira.db";
}

std::filesystem::path Expand(std::string_view raw) {
  std::string out;
  out.reserve(raw.size());

  for (size_t i = 0; i < raw.size(); ++i) {
    if (raw[i] == '~' && i == 0 && (raw.size() == 1 || raw[1] == '/')) {
      out += Home().string();
    } else if (raw[i] == '$' && i + 1 < raw.size()) {
      size_t end = i + 1;
      while (end < raw.size() &&
             (std::isalnum(static_cast<unsigned char>(raw[end])) != 0 || raw[end] == '_')) {
        ++end;
      }
      const std::string name(raw.substr(i + 1, end - i - 1));
      if (const char* value = std::getenv(name.c_str()); value && *value) {
        out += value;
      } else if (name == "XDG_RUNTIME_DIR") {
        out += RuntimeDir().string();
      } else {
        out += raw.substr(i, end - i);  // unset stays as written, rather than shortening the path
      }
      i = end - 1;
    } else {
      out += raw[i];
    }
  }
  // "~/Games/" and "~/Games" name the same root; compared as paths, they differ.
  while (out.size() > 1 && out.back() == '/') out.pop_back();
  return out;
}

std::uintmax_t TreeBytes(const std::filesystem::path& root) {
  namespace fs = std::filesystem;
  std::error_code ec;
  if (fs::is_regular_file(root, ec)) return fs::file_size(root, ec);
  std::uintmax_t total = 0;
  // A link isn't the space it points at (a prefix links Proton's own files), and a file hard-linked
  // in twice takes its space once.
  std::set<std::pair<dev_t, ino_t>> seen;
  for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec),
       end;
       !ec && it != end; it.increment(ec)) {
    struct stat st{};
    if (::lstat(it->path().c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
    if (st.st_nlink > 1 && !seen.emplace(st.st_dev, st.st_ino).second) continue;
    total += static_cast<std::uintmax_t>(st.st_size);
  }
  return total;
}

std::string ZDrivePath(const std::filesystem::path& path) {
  std::string out = "Z:" + path.string();
  std::ranges::replace(out, '/', '\\');
  return out;
}

bool Same(const std::filesystem::path& a, const std::filesystem::path& b) {
  if (a.empty() || b.empty()) return false;
  std::error_code ec;
  const std::filesystem::path left = std::filesystem::weakly_canonical(a, ec);
  return !ec && left == std::filesystem::weakly_canonical(b, ec) && !ec;
}

bool IsWithin(const std::filesystem::path& target, const std::vector<std::filesystem::path>& roots,
              bool allow_equal) {
  std::error_code ec;
  const std::filesystem::path resolved = std::filesystem::weakly_canonical(target, ec);
  if (ec) return false;
  return std::ranges::any_of(roots, [&](const std::filesystem::path& root) {
    if (root.empty()) return false;
    std::error_code root_ec;
    const std::filesystem::path base = std::filesystem::weakly_canonical(root, root_ec);
    if (root_ec) return false;
    const auto [base_end, resolved_at] = std::ranges::mismatch(base, resolved);
    if (base_end != base.end()) return false;
    return allow_equal || resolved_at != resolved.end();
  });
}

std::vector<std::filesystem::path> ListDir(const std::filesystem::path& dir) {
  std::vector<std::filesystem::path> entries;
  std::error_code ec;
  for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
    entries.push_back(it->path());
  }
  return entries;
}

}  // namespace mira::paths
