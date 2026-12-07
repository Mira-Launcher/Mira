#include "steam/FriendsStatus.h"

#include <signal.h>

#include <format>
#include <fstream>
#include <string>

#include "core/Command.h"
#include "runner/Exec.h"

namespace mira::steam {

bool SteamRunning(const std::filesystem::path& pid_file) {
  std::ifstream file(pid_file);
  pid_t pid = 0;
  if (!(file >> pid) || pid <= 0 || ::kill(pid, 0) != 0) return false;
  // A pid file Steam left behind when it crashed may name another program by now.
  std::ifstream comm(std::format("/proc/{}/comm", pid));
  std::string name;
  return !(comm >> name) || name.find("steam") != std::string::npos;
}

Result<void> SetFriendsStatus(std::string_view status, const std::filesystem::path& pid_file,
                              std::vector<std::string> steam) {
  if (status != "online" && status != "invisible") {
    return Err("invalid_status", std::format("unknown Steam status \"{}\"", status),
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
