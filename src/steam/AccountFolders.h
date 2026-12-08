#pragma once

#include <charconv>
#include <cstdint>
#include <filesystem>
#include <set>
#include <string>
#include <system_error>
#include <vector>

#include "core/Paths.h"
#include "steam/SteamDetector.h"

namespace mira::steam {

// The userdata/<id> folder, with a config folder, of each account signed in to Steam on this
// computer (loginusers.vdf). Without that list, every account folder Steam has.
inline std::vector<std::filesystem::path> AccountFolders(const std::filesystem::path& steam_root) {
  constexpr std::uint64_t kSteamId64Base = 76561197960265728ULL;
  std::set<std::string> signed_in;
  for (const SteamAccount& account : Accounts(steam_root)) {
    std::uint64_t id64 = 0;
    const std::string& text = account.steamid64;
    if (std::from_chars(text.data(), text.data() + text.size(), id64).ec == std::errc() &&
        id64 > kSteamId64Base)
      signed_in.insert(std::to_string(id64 - kSteamId64Base));
  }
  std::vector<std::filesystem::path> accounts;
  std::error_code ec;
  for (const std::filesystem::path& account : paths::ListDir(steam_root / "userdata")) {
    const std::string id = account.filename().string();
    // "0" is Steam's placeholder before anyone signs in.
    if (id == "0" || (!signed_in.empty() && !signed_in.contains(id)) ||
        !std::filesystem::is_directory(account / "config", ec))
      continue;
    accounts.push_back(account);
  }
  return accounts;
}

}  // namespace mira::steam
