#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "config/Config.h"

namespace mira::steam {

// How Steam's main window was. Unknown without an X11 display to ask.
enum class SteamWindow { Unknown, Tray, Shown, Minimized };

struct WindowGeometry {
  std::int32_t x = 0, y = 0;
  std::uint32_t width = 0, height = 0;
  std::uint32_t desktop = 0xFFFFFFFF;  // its virtual desktop; all of them
  bool maximized = false;
};

// What a running Steam was doing, to start it again as close to that as Steam allows.
struct SteamSession {
  bool running = false;
  std::vector<std::string> args;  // its own options (-silent, -no-cef-sandbox, ...)
  bool big_picture = false;
  bool console = false;  // Steam is the session (a console-like Game Mode): never restarted
  SteamWindow main = SteamWindow::Unknown;
  std::optional<WindowGeometry> geometry;
  bool friends = false;         // its friends list or a chat window was open
  bool focused = false;         // one of its windows had focus
  std::uint32_t had_focus = 0;  // the window that had, given focus back after
  std::filesystem::file_time_type started{};
  std::string page;  // a steam:// URL for what its window showed, found once it's closed
};

// Reads the running Steam's session; `running` false without one.
SteamSession ReadSession(const std::filesystem::path& pid_file);

// The page Steam's window last showed since `since`, as a steam:// URL to open it again ("" when
// it can't be told or opened): its built-in browser's history, complete once Steam has closed.
std::string LastPage(const std::filesystem::path& steam_root,
                     std::filesystem::file_time_type since);

// Whether one of Steam's windows has focus: someone is using it.
bool SteamFocused();
// Whether a window of Steam's is open (not just its tray icon). Unknown without X11.
std::optional<bool> SteamWindowOpen();

// Whether any Steam client runs (a process named "steam"), whichever install or pid file it has.
bool AnySteamProcess();

// Whether a game Steam started (a store game or a shortcut) is running.
bool SteamGameRunning(const std::filesystem::path& pid_file);

// Whether Steam signs in by itself when it starts, online: otherwise a restart would leave it at
// its sign-in screen or offline.
bool SignsInByItself(const std::filesystem::path& steam_root);

// Starts Steam as `session` had it, then puts back what it can: the page, the friends list, the
// window minimized, its place and desktop, and focus where it was, in the background once Steam
// is up.
void StartAgain(const config::Config& config, const SteamSession& session);
// The same with Steam's command and pid file given, for a thread that may outlive the config.
void StartAgain(const std::vector<std::string>& steam, const std::filesystem::path& pid_file,
                const SteamSession& session);

}  // namespace mira::steam
