#include "steam/SteamSession.h"

#include <sqlite3.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <thread>

#include "core/Command.h"
#include "core/Files.h"
#include "core/Lane.h"
#include "core/Log.h"
#include "runner/Exec.h"
#include "steam/SteamDetector.h"
#include "steam/Vdf.h"

#ifdef MIRA_HAVE_XCB
#include <xcb/xcb.h>
#endif

namespace mira::steam {
namespace {
namespace fs = std::filesystem;
using namespace std::chrono_literals;

std::string PidIn(const fs::path& pid_file) {
  std::string pid = files::ReadFile(pid_file).value_or("");
  std::erase_if(pid, [](char c) { return c < '0' || c > '9'; });
  return pid;
}

std::vector<std::string> Split(const std::string& raw) {
  std::vector<std::string> parts;
  for (size_t at = 0; at < raw.size();) {
    const size_t end = std::min(raw.find('\0', at), raw.size());
    parts.push_back(raw.substr(at, end - at));
    at = end + 1;
  }
  return parts;
}

std::vector<std::string> CommandLine(const std::string& pid) {
  return Split(files::ReadFile(fs::path("/proc") / pid / "cmdline").value_or(""));
}

std::string ParentOf(const std::string& pid) {
  const std::string stat = files::ReadFile(fs::path("/proc") / pid / "stat").value_or("");
  // "pid (comm) state ppid ...": comm may hold spaces and parentheses.
  const size_t close = stat.rfind(')');
  if (close == std::string::npos) return "";
  const size_t start = stat.find(' ', close + 2);
  if (start == std::string::npos) return "";
  return stat.substr(start + 1, stat.find(' ', start + 1) - start - 1);
}

bool DescendsFrom(std::string pid, const std::string& ancestor) {
  for (int depth = 0; depth < 64 && !pid.empty() && pid != "0" && pid != "1"; ++depth) {
    pid = ParentOf(pid);
    if (pid == ancestor) return true;
  }
  return false;
}

void Spawn(const std::vector<std::string>& steam, const std::vector<std::string>& args) {
  Command command;
  command.argv = steam;
  command.argv.insert(command.argv.end(), args.begin(), args.end());
  if (auto spawned = runner::SpawnReaped(command); !spawned)
    log::Warn("couldn't run Steam: {}", spawned.error().message);
}

// The page a history entry stands for, as a steam:// URL; nullopt for one to look past (Steam's
// own frame, a sign-in), "" for one that can't be opened again, which ends the search.
std::optional<std::string> PageFor(const std::string& url) {
  // Library pages are recorded as data: URLs ending in "tracking:<id>:<route>-->".
  if (url.starts_with("data:")) {
    const size_t at = url.find("tracking:");
    if (at == std::string::npos) return std::nullopt;
    const size_t route = url.find(':', at + 9);
    if (route == std::string::npos) return "";
    std::string path = url.substr(route + 1);
    path = path.substr(0, path.find("--"));
    if (path.starts_with("/library/app/")) {
      const std::string appid = path.substr(13, path.find('/', 13) - 13);
      if (!appid.empty() && appid.find_first_not_of("0123456789") == std::string::npos)
        return "steam://nav/games/details/" + appid;
      return "";
    }
    if (path == "/library/downloads") return "steam://open/downloads";
    if (path.starts_with("/library")) return "steam://open/games";
    return "";
  }
  if (!url.starts_with("https://")) return std::nullopt;
  const std::string rest = url.substr(8);
  const std::string host = rest.substr(0, rest.find('/'));
  if (host == "steamloopback.host" || host == "login.steampowered.com") return std::nullopt;
  if (host != "store.steampowered.com" && host != "steamcommunity.com" &&
      host != "help.steampowered.com")
    return "";
  // A checkout or sign-in isn't somewhere to land again.
  if (url.find("/checkout") != std::string::npos || url.find("/login") != std::string::npos ||
      url.find_first_of(" \"'\n") != std::string::npos)
    return "";
  return "steam://openurl/" + url;
}

#ifdef MIRA_HAVE_XCB

struct FreeDeleter {
  void operator()(void* p) const { std::free(p); }
};
template <typename T>
using Reply = std::unique_ptr<T, FreeDeleter>;

class Display {
 public:
  Display() {
    if (std::getenv("DISPLAY") == nullptr) return;
    c_ = xcb_connect(nullptr, nullptr);
    if (xcb_connection_has_error(c_) != 0) {
      xcb_disconnect(c_);
      c_ = nullptr;
      return;
    }
    root_ = xcb_setup_roots_iterator(xcb_get_setup(c_)).data->root;
  }
  ~Display() {
    if (c_ != nullptr) xcb_disconnect(c_);
  }
  Display(const Display&) = delete;
  Display& operator=(const Display&) = delete;

  explicit operator bool() const { return c_ != nullptr; }
  xcb_window_t Root() const { return root_; }

  xcb_atom_t Atom(const char* name) const {
    const Reply<xcb_intern_atom_reply_t> reply(xcb_intern_atom_reply(
        c_, xcb_intern_atom(c_, 0, std::uint16_t(std::strlen(name)), name), nullptr));
    return reply ? reply->atom : xcb_atom_t(XCB_ATOM_NONE);
  }

  // A property's values, as 32-bit items or bytes.
  std::vector<std::uint32_t> Values(xcb_window_t window, const char* property,
                                    xcb_atom_t type) const {
    xcb_generic_error_t* error = nullptr;  // a window closed meanwhile
    const Reply<xcb_get_property_reply_t> reply(xcb_get_property_reply(
        c_, xcb_get_property(c_, 0, window, Atom(property), type, 0, 1024), &error));
    std::free(error);
    if (!reply || reply->format != 32) return {};
    const auto* data = static_cast<const std::uint32_t*>(xcb_get_property_value(reply.get()));
    return {data, data + xcb_get_property_value_length(reply.get()) / 4};
  }
  std::string Text(xcb_window_t window, const char* property, xcb_atom_t type) const {
    xcb_generic_error_t* error = nullptr;
    const Reply<xcb_get_property_reply_t> reply(xcb_get_property_reply(
        c_, xcb_get_property(c_, 0, window, Atom(property), type, 0, 1024), &error));
    std::free(error);
    if (!reply || reply->format != 8) return "";
    return {static_cast<const char*>(xcb_get_property_value(reply.get())),
            static_cast<size_t>(xcb_get_property_value_length(reply.get()))};
  }

  struct SteamWindows {
    xcb_window_t main = XCB_NONE;
    std::vector<xcb_window_t> others;  // friends list, chats
    bool big_picture = false;
  };

  // Steam's windows (class "steam"), as the window manager lists them.
  SteamWindows Steam() const {
    SteamWindows found;
    const xcb_atom_t utf8 = Atom("UTF8_STRING");
    const xcb_atom_t normal = Atom("_NET_WM_WINDOW_TYPE_NORMAL");
    for (const xcb_window_t window : Values(root_, "_NET_CLIENT_LIST", XCB_ATOM_WINDOW)) {
      const std::vector<std::string> wm_class = Split(Text(window, "WM_CLASS", XCB_ATOM_STRING));
      if (wm_class.size() < 2 || wm_class[1] != "steam") continue;
      const auto type = Values(window, "_NET_WM_WINDOW_TYPE", XCB_ATOM_ATOM);
      if (!type.empty() && type.front() != normal) continue;
      const std::string title = Text(window, "_NET_WM_NAME", utf8);
      if (Has(window, "_NET_WM_STATE_FULLSCREEN") || title == "Steam Big Picture Mode") {
        found.big_picture = true;
      } else if (title == "Steam") {
        found.main = window;
      } else {
        found.others.push_back(window);
      }
    }
    // Titled otherwise (another language): the first of its windows stands for the main one, so
    // an open Steam isn't taken for one in the tray.
    if (found.main == XCB_NONE && !found.others.empty()) {
      found.main = found.others.front();
      found.others.erase(found.others.begin());
    }
    return found;
  }

  bool Has(xcb_window_t window, const char* state) const {
    return std::ranges::contains(Values(window, "_NET_WM_STATE", XCB_ATOM_ATOM), Atom(state));
  }
  bool Minimized(xcb_window_t window) const {
    const auto wm_state = Values(window, "WM_STATE", Atom("WM_STATE"));
    return Has(window, "_NET_WM_STATE_HIDDEN") || (!wm_state.empty() && wm_state.front() == 3);
  }
  xcb_window_t Active() const {
    const auto active = Values(root_, "_NET_ACTIVE_WINDOW", XCB_ATOM_WINDOW);
    return active.empty() ? XCB_NONE : active.front();
  }

  std::optional<WindowGeometry> Geometry(xcb_window_t window) const {
    const Reply<xcb_get_geometry_reply_t> geometry(
        xcb_get_geometry_reply(c_, xcb_get_geometry(c_, window), nullptr));
    const Reply<xcb_translate_coordinates_reply_t> at(xcb_translate_coordinates_reply(
        c_, xcb_translate_coordinates(c_, window, root_, 0, 0), nullptr));
    if (!geometry || !at) return std::nullopt;
    WindowGeometry out{
        .x = at->dst_x, .y = at->dst_y, .width = geometry->width, .height = geometry->height};
    if (const auto desktop = Values(window, "_NET_WM_DESKTOP", XCB_ATOM_CARDINAL); !desktop.empty())
      out.desktop = desktop.front();
    out.maximized =
        Has(window, "_NET_WM_STATE_MAXIMIZED_VERT") && Has(window, "_NET_WM_STATE_MAXIMIZED_HORZ");
    return out;
  }

  // Source 2 (a pager) in each: window managers honor it without focus-stealing checks.
  void Send(xcb_window_t window, const char* type, std::initializer_list<std::uint32_t> data) {
    xcb_client_message_event_t event{};
    event.response_type = XCB_CLIENT_MESSAGE;
    event.format = 32;
    event.window = window;
    event.type = Atom(type);
    std::ranges::copy(data, event.data.data32);
    xcb_send_event(c_, 0, root_,
                   XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY,
                   reinterpret_cast<const char*>(&event));
    xcb_flush(c_);
  }
  void Minimize(xcb_window_t window) { Send(window, "WM_CHANGE_STATE", {3}); }  // IconicState
  void Activate(xcb_window_t window) { Send(window, "_NET_ACTIVE_WINDOW", {2, XCB_CURRENT_TIME}); }
  void Place(xcb_window_t window, const WindowGeometry& geometry) {
    if (geometry.desktop != 0xFFFFFFFF) Send(window, "_NET_WM_DESKTOP", {geometry.desktop, 2});
    if (geometry.maximized) {
      Send(window, "_NET_WM_STATE",
           {1, Atom("_NET_WM_STATE_MAXIMIZED_VERT"), Atom("_NET_WM_STATE_MAXIMIZED_HORZ"), 2});
      return;
    }
    // Gravity static (10), with x, y, width and height given (bits 8-11), from a pager (2 << 12).
    Send(window, "_NET_MOVERESIZE_WINDOW",
         {10u | 0xF00u | (2u << 12), static_cast<std::uint32_t>(geometry.x),
          static_cast<std::uint32_t>(geometry.y), geometry.width, geometry.height});
  }

 private:
  xcb_connection_t* c_ = nullptr;
  xcb_window_t root_ = XCB_NONE;
};

#endif

}  // namespace

SteamSession ReadSession(const fs::path& pid_file) {
  SteamSession session;
  const std::string pid = PidIn(pid_file);
  if (pid.empty()) return session;
  const std::vector<std::string> args = CommandLine(pid);
  if (args.empty()) return session;
  session.running = true;
  std::error_code ec;
  session.started = fs::last_write_time(pid_file, ec);
  // Past the program, without what Steam's runtime adds itself or a URL it was opened with.
  for (size_t i = 1; i < args.size(); ++i) {
    if (args[i] == "-srt-logger-opened" || args[i] == "-shutdown" ||
        args[i].starts_with("steam://"))
      continue;
    if (args[i] == "-steamos3" || args[i] == "-steamdeck" || args[i] == "-steampal")
      session.console = true;
    if (args[i] == "-gamepadui" || args[i] == "-bigpicture") session.big_picture = true;
    session.args.push_back(args[i]);
  }
  // Under gamescope, Steam is the session: closing it ends that.
  const std::string environ = files::ReadFile(fs::path("/proc") / pid / "environ").value_or("");
  if (environ.find("GAMESCOPE_WAYLAND_DISPLAY=") != std::string::npos) session.console = true;
#ifdef MIRA_HAVE_XCB
  Display display;
  if (display) {
    const auto windows = display.Steam();
    session.big_picture = session.big_picture || windows.big_picture;
    if (windows.main == XCB_NONE) {
      session.main = SteamWindow::Tray;
    } else {
      session.main = display.Minimized(windows.main) ? SteamWindow::Minimized : SteamWindow::Shown;
      session.geometry = display.Geometry(windows.main);
    }
    session.friends = !windows.others.empty();
    const xcb_window_t active = display.Active();
    session.focused = active != XCB_NONE &&
                      (active == windows.main || std::ranges::contains(windows.others, active));
    // On Wayland a native window's focus shows as a stand-in that isn't a window to give it back
    // to.
    if (std::ranges::contains(display.Values(display.Root(), "_NET_CLIENT_LIST", XCB_ATOM_WINDOW),
                              active))
      session.had_focus = active;
  }
#endif
  return session;
}

std::string LastPage(const fs::path& steam_root, fs::file_time_type since) {
  const fs::path history = steam_root / "config" / "htmlcache" / "Default" / "History";
  std::error_code ec;
  if (!fs::is_regular_file(history, ec)) return "";
  // Read-only and unlocked: Steam has closed, and nothing here may change its file.
  std::string uri = "file:";
  for (const char c : history.string()) {
    if (c == '%' || c == '?' || c == '#' || c == ' ')
      uri += std::format("%{:02X}", static_cast<unsigned char>(c));
    else
      uri += c;
  }
  uri += "?immutable=1";
  sqlite3* db = nullptr;
  if (sqlite3_open_v2(uri.c_str(), &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, nullptr) !=
      SQLITE_OK) {
    sqlite3_close(db);
    return "";
  }
  const std::unique_ptr<sqlite3, decltype(&sqlite3_close)> owner(db, sqlite3_close);
  sqlite3_stmt* raw = nullptr;
  if (sqlite3_prepare_v2(db,
                         "SELECT u.url FROM visits v JOIN urls u ON u.id = v.url "
                         "WHERE v.visit_time >= ? ORDER BY v.visit_time DESC, v.id DESC LIMIT 100",
                         -1, &raw, nullptr) != SQLITE_OK)
    return "";
  const std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement(raw, sqlite3_finalize);
  // Chromium's times: microseconds since 1601.
  const auto unix_seconds = std::chrono::duration_cast<std::chrono::seconds>(
      std::chrono::clock_cast<std::chrono::system_clock>(since).time_since_epoch());
  sqlite3_bind_int64(raw, 1, (unix_seconds.count() + 11644473600LL) * 1000000LL);
  while (sqlite3_step(raw) == SQLITE_ROW) {
    const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(raw, 0));
    if (text == nullptr) continue;
    if (const auto page = PageFor(text)) return *page;
  }
  return "";
}

bool SteamFocused() {
#ifdef MIRA_HAVE_XCB
  Display display;
  if (!display) return false;
  const auto windows = display.Steam();
  const xcb_window_t active = display.Active();
  return active != XCB_NONE &&
         (active == windows.main || std::ranges::contains(windows.others, active));
#else
  return false;
#endif
}

std::optional<bool> SteamWindowOpen() {
#ifdef MIRA_HAVE_XCB
  Display display;
  if (!display) return std::nullopt;
  const auto windows = display.Steam();
  return windows.main != XCB_NONE || windows.big_picture || !windows.others.empty();
#else
  return std::nullopt;
#endif
}

bool AnySteamProcess() {
  std::error_code ec;
  for (fs::directory_iterator it("/proc", ec), end; !ec && it != end; it.increment(ec)) {
    const auto comm = files::ReadFile(it->path() / "comm");
    if (comm && (*comm == "steam\n" || *comm == "steam")) return true;
  }
  return false;
}

bool SteamGameRunning(const fs::path& pid_file) {
  const std::string steam = PidIn(pid_file);
  if (steam.empty()) return false;
  std::error_code ec;
  for (fs::directory_iterator it("/proc", ec), end; !ec && it != end; it.increment(ec)) {
    const std::string pid = it->path().filename().string();
    if (pid.empty() || pid.find_first_not_of("0123456789") != std::string::npos) continue;
    const auto environ = files::ReadFile(it->path() / "environ");
    if (!environ) continue;
    // Steam marks what it starts with its app id, or a shortcut's game id, and SteamClientLaunch.
    bool marked = false;
    bool client_launch = false;
    for (const std::string& entry : Split(*environ)) {
      for (const std::string_view key : {"SteamAppId=", "SteamGameId="}) {
        if (entry.starts_with(key) && entry.size() > key.size() && entry.substr(key.size()) != "0")
          marked = true;
      }
      client_launch = client_launch || entry == "SteamClientLaunch=1";
    }
    // Mira's own Proton games carry an app id too; only what Steam started counts. Its runtime
    // may run a game outside its own process tree, which SteamClientLaunch still tells.
    if (marked && (client_launch || DescendsFrom(pid, steam))) return true;
  }
  return false;
}

bool SignsInByItself(const fs::path& steam_root) {
  const auto text = files::ReadFile(steam_root / "config" / "loginusers.vdf");
  if (!text) return false;
  const auto parsed = ParseVdf(*text);
  if (!parsed) return false;
  const VdfValue* users = parsed->Get({"users"});
  if (users == nullptr) return false;
  // The account Steam signs in as: the most recent one; newer Steam leaves that out and marks it
  // AutoLogin instead; else the one used last.
  const auto flagged = [&users](const char* key) -> const VdfValue* {
    for (const auto& [id, user] : users->children) {
      const VdfValue* value = user.Get({key});
      if (value != nullptr && value->scalar == "1") return &user;
    }
    return nullptr;
  };
  const VdfValue* account = flagged("mostrecent");
  if (account == nullptr) account = flagged("autologin");
  if (account == nullptr) {
    long long newest = -2;  // below a missing timestamp's -1, so a lone account is still picked
    for (const auto& [id, user] : users->children) {
      const VdfValue* stamp = user.Get({"timestamp"});
      if (const long long at =
              stamp != nullptr && stamp->scalar ? std::atoll(stamp->scalar->c_str()) : -1;
          at > newest) {
        newest = at;
        account = &user;
      }
    }
  }
  if (account == nullptr) return false;
  const auto is = [account](std::string_view key, const char* value) {
    const VdfValue* found = account->Get({key});
    return found != nullptr && found->scalar == value;
  };
  return is("rememberpassword", "1") && !is("wantsofflinemode", "1");
}

#ifdef MIRA_HAVE_XCB
namespace {

// Puts back what Steam's own start doesn't, once its window is there: Steam may sign in or update
// itself first, so this waits a few minutes, on a thread of its own.
void Restore(const std::vector<std::string>& steam, const SteamSession& session,
             const fs::path& pid_file) {
  Display display;
  if (!display) return;
  const bool window = session.main == SteamWindow::Shown || session.main == SteamWindow::Minimized;
  xcb_window_t main = XCB_NONE;
  for (const auto until = std::chrono::steady_clock::now() + 3min;
       std::chrono::steady_clock::now() < until; std::this_thread::sleep_for(500ms)) {
    if (window) {
      main = display.Steam().main;
      if (main != XCB_NONE) break;
    } else if (!PidIn(pid_file).empty()) {
      break;
    }
  }
  if (window && main == XCB_NONE) return;
  if (window && !session.page.empty()) Spawn(steam, {session.page});
  if (session.friends) Spawn(steam, {"steam://open/friends"});
  if (!window) return;
  // Each of those may raise it; then it's put back.
  std::this_thread::sleep_for(2s);
  if (session.geometry) display.Place(main, *session.geometry);
  if (session.main == SteamWindow::Minimized) display.Minimize(main);
  // Focus back where it was, unless the user has moved it on since.
  const auto windows = display.Steam();
  const xcb_window_t active = display.Active();
  const bool steams =
      active == XCB_NONE || active == windows.main || std::ranges::contains(windows.others, active);
  if (!session.focused && session.had_focus != XCB_NONE && steams)
    display.Activate(session.had_focus);
}

}  // namespace
#endif

void StartAgain(const std::vector<std::string>& steam, const fs::path& pid_file,
                const SteamSession& session) {
  std::vector<std::string> args = session.args;
  const bool window = session.main == SteamWindow::Shown || session.main == SteamWindow::Minimized;
  // Its window open again, or only its tray icon, as it was.
  if (window) std::erase(args, std::string("-silent"));
  if (session.main == SteamWindow::Tray && !std::ranges::contains(args, std::string("-silent")))
    args.push_back("-silent");
  if (session.big_picture && !std::ranges::contains(args, std::string("-gamepadui")))
    args.push_back("steam://open/bigpicture");
  Spawn(steam, args);
#ifdef MIRA_HAVE_XCB
  if ((window || session.friends) && !session.big_picture)
    std::thread([steam, session, pid_file] {
      Guarded("restoring Steam", [&] { Restore(steam, session, pid_file); });
    }).detach();
#endif
}

void StartAgain(const config::Config& config, const SteamSession& session) {
  StartAgain(SteamCommand(config), SteamPidFile(config), session);
}

}  // namespace mira::steam
