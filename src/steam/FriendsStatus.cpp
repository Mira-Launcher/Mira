#include "steam/FriendsStatus.h"

#include <signal.h>

#include <format>
#include <fstream>
#include <string>

#include "api/ErrorCodes.h"
#include "core/Command.h"
#include "core/Files.h"
#include "runner/Exec.h"

namespace mira::steam {

// Flatpak's Steam writes its pid as its sandbox sees it, not as /proc here does: it's running when
// a "steam" of the Flatpak's is.
bool FlatpakSteamRunning() {
  std::error_code ec;
  for (std::filesystem::directory_iterator it("/proc", ec), end; !ec && it != end;
       it.increment(ec)) {
    std::ifstream comm(it->path() / "comm");
    std::string name;
    if (!(comm >> name) || name != "steam") continue;
    const auto environ = files::ReadFile(it->path() / "environ");
    if (environ && (std::string(1, '\0') + *environ + '\0')
                           .find(std::string("\0FLATPAK_ID=com.valvesoftware.Steam\0", 36)) !=
                       std::string::npos)
      return true;
  }
  return false;
}

bool SteamRunning(const std::filesystem::path& pid_file) {
  std::ifstream file(pid_file);
  pid_t pid = 0;
  if (!(file >> pid) || pid <= 0) return false;
  if (pid_file.string().find("/.var/app/com.valvesoftware.Steam/") != std::string::npos)
    return FlatpakSteamRunning();
  if (::kill(pid, 0) != 0) return false;
  // A pid file Steam left behind when it crashed may name another program by now.
  std::ifstream comm(std::format("/proc/{}/comm", pid));
  std::string name;
  return !(comm >> name) || name.find("steam") != std::string::npos;
}

Result<void> SetFriendsStatus(std::string_view status, const std::filesystem::path& pid_file,
                              std::vector<std::string> steam) {
  if (status != "online" && status != "invisible") {
    return Err(codes::kInvalidStatus, std::format("unknown Steam status \"{}\"", status),
               "Use online or invisible.");
  }
  if (!SteamRunning(pid_file)) {
    return Err("steam_not_running", "Steam isn't running.",
               "Start Steam, then set the status again.");
  }
  Command command;
  command.argv = std::move(steam);
  command.argv.push_back(std::format("steam://friends/status/{}", status));
  if (auto spawned = runner::SpawnReaped(command); !spawned)
    return std::unexpected(spawned.error());
  return {};
}

}  // namespace mira::steam
