#include "steam/Shortcuts.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <format>
#include <fstream>
#include <functional>
#include <optional>
#include <sstream>

#include "core/AtomicFile.h"
#include "core/Strings.h"
#include "steam/AccountFolders.h"
#include "steam/BinaryVdf.h"

namespace mira::steam {
namespace {

void Write(std::string& out, const Node& node) {
  out += char(node.type);
  out += node.name;
  out += '\0';
  if (node.type == kObject) {
    for (const Node& child : node.children) Write(out, child);
    out += char(kEnd);
  } else {
    out += node.bytes;
    if (node.type == kString) out += '\0';
  }
}

Node Str(std::string name, std::string text) {
  return {kString, std::move(name), std::move(text)};
}

Node Int(std::string name, std::uint32_t value) {
  std::string bytes(4, '\0');
  for (int i = 0; i < 4; ++i) bytes[size_t(i)] = char((value >> (8 * i)) & 0xff);
  return {kInt, std::move(name), std::move(bytes)};
}

std::uint32_t Crc32(std::string_view text) {
  std::uint32_t crc = 0xffffffffu;
  for (const char c : text) {
    crc ^= std::uint8_t(c);
    for (int i = 0; i < 8; ++i) crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
  }
  return ~crc;
}

std::string Quoted(const std::string& path) {
  return "\"" + path + "\"";
}

// Sets `key` to `want`, adding it if missing; true when that changed anything.
bool Set(Node& entry, Node want) {
  if (Node* have = entry.Child(want.name)) {
    if (have->type == want.type && have->bytes == want.bytes) return false;
    *have = std::move(want);
  } else {
    entry.children.push_back(std::move(want));
  }
  return true;
}

// Runs `edit` on each signed-in account's shortcuts and writes back the ones it changed. `edit`
// returns the list in `change` the account goes in, or nullptr when nothing changed.
Result<ShortcutChange> EditShortcuts(
    const std::filesystem::path& steam_root,
    const std::function<std::vector<std::string>*(Node& shortcuts, ShortcutChange& change)>& edit) {
  namespace fs = std::filesystem;
  ShortcutChange change;
  std::optional<Error> failure;
  std::error_code ec;
  const std::vector<fs::path> accounts = AccountFolders(steam_root);
  for (const fs::path& account : accounts) {
    const std::string id = account.filename().string();
    const fs::path file = account / "config" / "shortcuts.vdf";

    Node root{kObject, "shortcuts"};
    // An empty file holds no shortcuts, so it's rewritten like a missing one.
    if (fs::exists(file, ec) && fs::file_size(file, ec) != 0) {
      std::ifstream in(file, std::ios::binary);
      std::stringstream buffer;
      buffer << in.rdbuf();
      const std::string data = buffer.str();
      Reader reader{data};
      Node top;
      Node* parsed = nullptr;
      if (reader.Object(top) && top.children.size() == 1 && top.children[0].type == kObject) {
        parsed = &top.children[0];
      }
      // A file this can't read is left alone rather than rewritten without the user's shortcuts.
      if (parsed == nullptr) {
        failure =
            Err("shortcuts_unreadable", std::format("couldn't read {}", file.string())).error();
        change.failed.push_back(id);
        continue;
      }
      root = std::move(*parsed);
    }

    std::vector<std::string>* changed = edit(root, change);
    if (changed == nullptr) continue;
    std::string out;
    Write(out, root);
    out += char(kEnd);
    if (auto ok = WriteFileAtomic(file, out, "io_error", true); !ok) {
      failure = ok.error();
      change.failed.push_back(id);
      continue;
    }
    changed->push_back(id);
  }
  if (failure && change.failed.size() == accounts.size()) return std::unexpected(*failure);
  return change;
}

// Ours: its name, and a program named for it too (Mira's moves between AppImage and package, so
// not the exact path), leaving a user's own shortcut of that name alone.
bool Named(Node& entry, const std::string& name) {
  const Node* app_name = entry.Child("AppName");
  const Node* exe = entry.Child("Exe");
  if (entry.type != kObject || app_name == nullptr || app_name->bytes != name || exe == nullptr)
    return false;
  std::string program = exe->bytes;
  std::erase(program, '"');
  // "mira", "mira-gui", "Mira-x86_64.AppImage": the name whole, then a separator.
  const std::string file = strings::ToLower(std::filesystem::path(program).filename().string());
  const std::string lower = strings::ToLower(name);
  return file == lower || file.starts_with(lower + "-") || file.starts_with(lower + ".") ||
         file.starts_with(lower + "_");
}

}  // namespace

Result<ShortcutChange> EnsureShortcut(const std::filesystem::path& steam_root,
                                      const std::string& name, const std::string& exe,
                                      const std::string& launch_options) {
  return EditShortcuts(
      steam_root, [&](Node& root, ShortcutChange& change) -> std::vector<std::string>* {
        // A duplicate left by another tool is dropped, so only one entry has the exe.
        Node* entry = nullptr;
        bool deduped = false;
        for (auto it = root.children.begin(); it != root.children.end();) {
          if (!Named(*it, name)) {
            ++it;
          } else if (entry == nullptr) {
            entry = &*it++;
          } else {
            it = root.children.erase(it);
            deduped = true;
          }
        }
        const bool adding = entry == nullptr;
        if (adding) {
          // After the highest index, not at the count: another tool may have left gaps.
          std::int64_t next = 0;
          for (const Node& child : root.children) {
            std::int64_t index = -1;
            const auto [end, ec] =
                std::from_chars(child.name.data(), child.name.data() + child.name.size(), index);
            if (ec == std::errc() && end == child.name.data() + child.name.size())
              next = std::max(next, index + 1);
          }
          root.children.push_back({kObject, std::to_string(next)});
          entry = &root.children.back();
        }
        bool changed = adding || deduped;
        changed |= Set(*entry, Int("appid", Crc32(Quoted(exe) + name) | 0x80000000u));
        changed |= Set(*entry, Str("AppName", name));
        changed |= Set(*entry, Str("Exe", Quoted(exe)));
        changed |=
            Set(*entry, Str("StartDir", Quoted(std::filesystem::path(exe).parent_path().string())));
        changed |= Set(*entry, Str("LaunchOptions", launch_options));
        if (adding) {
          for (Node node :
               {Str("icon", ""), Str("ShortcutPath", ""), Int("IsHidden", 0),
                Int("AllowDesktopConfig", 1), Int("AllowOverlay", 1), Int("OpenVR", 0),
                Int("Devkit", 0), Str("DevkitGameID", ""), Int("DevkitOverrideAppID", 0),
                Int("LastPlayTime", 0), Str("FlatpakAppID", "")}) {
            entry->children.push_back(std::move(node));
          }
          entry->children.push_back({kObject, "tags"});
        }
        if (!changed) return nullptr;
        return adding ? &change.added : &change.updated;
      });
}

Result<ShortcutChange> RemoveShortcut(const std::filesystem::path& steam_root,
                                      const std::string& name) {
  return EditShortcuts(
      steam_root, [&](Node& root, ShortcutChange& change) -> std::vector<std::string>* {
        if (std::erase_if(root.children, [&](Node& child) { return Named(child, name); }) == 0)
          return nullptr;
        return &change.removed;
      });
}

}  // namespace mira::steam
