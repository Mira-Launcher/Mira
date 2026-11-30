#pragma once

#include <filesystem>
#include <system_error>
#include <vector>

namespace mira::steam {

// Each signed-in Steam account's userdata/<id> folder that has a config folder.
inline std::vector<std::filesystem::path> AccountFolders(const std::filesystem::path& steam_root) {
  std::vector<std::filesystem::path> accounts;
  std::error_code ec;
  for (const auto& account : std::filesystem::directory_iterator(steam_root / "userdata", ec)) {
    // "0" is Steam's placeholder before anyone signs in.
    if (account.path().filename() == "0" ||
        !std::filesystem::is_directory(account.path() / "config", ec))
      continue;
    accounts.push_back(account.path());
  }
  return accounts;
}

}  // namespace mira::steam
