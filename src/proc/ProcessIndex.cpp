#include "proc/ProcessIndex.h"

#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <unordered_set>

#include "core/Strings.h"
#include "model/Types.h"

namespace mira::proc {
namespace {

constexpr std::int64_t kRereadSeconds = 5;

}  // namespace

std::string SteamLaunchAppId(const std::string& argv0, std::istream& rest) {
  if (!argv0.ends_with("/reaper")) return "";
  std::string arg;
  bool launch = false;
  std::string appid;
  while (std::getline(rest, arg, '\0') && arg != "--") {
    if (arg == "SteamLaunch") launch = true;
    if (launch && arg.starts_with("AppId=")) appid = arg.substr(6);
    // Steam's install and uninstall scripts (iscriptevaluator) run under the same wrapper.
    if (launch && arg == "Install=1") return "";
  }
  return appid;
}

namespace {

// Field 22 of /proc/<pid>/stat; differs when a pid is reused. 0 if unreadable.
std::uint64_t StartTime(const std::string& pid) {
  char buffer[1024];
  const int fd = ::open(("/proc/" + pid + "/stat").c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return 0;
  const ssize_t size = ::read(fd, buffer, sizeof(buffer) - 1);
  ::close(fd);
  if (size <= 0) return 0;
  buffer[size] = '\0';
  const char* close = std::strrchr(buffer, ')');  // comm may contain spaces and parens
  if (!close) return 0;
  const char* cursor = close + 1;
  for (int i = 3; i < 22; ++i) {  // skip fields 3..21
    while (*cursor == ' ') ++cursor;
    while (*cursor && *cursor != ' ') ++cursor;
  }
  return std::strtoull(cursor, nullptr, 10);
}

}  // namespace

pid_t ParentOf(pid_t pid) {
  std::ifstream stat_file("/proc/" + std::to_string(pid) + "/stat");
  std::string line;
  std::getline(stat_file, line);
  const auto close = line.rfind(')');  // comm may contain spaces and parens
  if (close == std::string::npos) return 0;
  std::istringstream rest(line.substr(close + 1));
  std::string state;
  pid_t parent = 0;
  return rest >> state >> parent ? parent : 0;
}

namespace {

ProcessInfo Read(const std::string& pid) {
  ProcessInfo info;
  std::ifstream environ_file("/proc/" + pid + "/environ", std::ios::binary);
  std::string item;
  while (std::getline(environ_file, item, '\0')) {
    if (item.starts_with("WINEPREFIX="))
      info.prefix = item.substr(11);
    else if (item.starts_with("STEAM_COMPAT_DATA_PATH=") && info.prefix.empty())
      info.prefix = item.substr(23);
  }
  std::ifstream cmdline_file("/proc/" + pid + "/cmdline", std::ios::binary);
  std::getline(cmdline_file, info.argv0, '\0');
  info.steam_launch = SteamLaunchAppId(info.argv0, cmdline_file);
  if (info.prefix.empty()) {
    info.argv0.clear();  // only Wine processes are matched by path; keep the index small
    info.argv0.shrink_to_fit();
  }
  // Started by its host path, as Mira starts an app's exe, Wine keeps that path: matched as Windows
  // sees it.
  std::string prefix = info.prefix;
  while (prefix.ends_with('/')) prefix.pop_back();
  if (const std::string drive_c = prefix + "/drive_c/";
      !prefix.empty() && info.argv0.starts_with(drive_c)) {
    info.argv0 = "c:/" + info.argv0.substr(drive_c.size());
  }
  std::ranges::replace(info.argv0, '\\', '/');
  info.argv0 = strings::ToLower(info.argv0);
  return info;
}

}  // namespace

void ProcessIndex::Refresh() {
  const std::int64_t now = model::NowSeconds();
  std::unordered_set<pid_t> alive;
  DIR* proc_dir = ::opendir("/proc");
  if (!proc_dir) return;
  while (const dirent* entry = ::readdir(proc_dir)) {
    const std::string name = entry->d_name;
    if (name.empty() || !std::isdigit(static_cast<unsigned char>(name[0]))) continue;
    const pid_t pid = std::atoi(name.c_str());
    alive.insert(pid);
    const auto known = processes_.find(pid);
    const std::uint64_t start_time = StartTime(name);
    const bool same_process = known != processes_.end() && known->second.start_time == start_time;
    if (same_process && now - known->second.first_seen > kRereadSeconds) continue;
    ProcessInfo info = Read(name);
    info.start_time = start_time;
    info.first_seen = same_process ? known->second.first_seen : now;
    processes_[pid] = std::move(info);
  }
  ::closedir(proc_dir);
  std::erase_if(processes_, [&](const auto& item) { return !alive.contains(item.first); });
}

bool UnderWindowsPath(std::string_view argv0, std::string_view win_path) {
  return argv0.starts_with(win_path) &&
         (argv0.size() == win_path.size() || argv0[win_path.size()] == '/');
}

bool InPrefix(std::string_view value, std::string_view data_dir) {
  if (data_dir.empty()) return false;
  if (value == data_dir) return true;
  return value.size() > data_dir.size() && value.starts_with(data_dir) &&
         value[data_dir.size()] == '/';
}

}  // namespace mira::proc
