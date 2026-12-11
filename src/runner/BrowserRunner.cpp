#include "runner/BrowserRunner.h"

#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdlib>
#include <format>
#include <fstream>
#include <sstream>

#include "api/ErrorCodes.h"
#include "config/Resolver.h"
#include "core/Strings.h"
#include "runner/Exec.h"
#include "system/Packages.h"

namespace mira::runner {
namespace {
namespace fs = std::filesystem;

constexpr int kFirstPort = 41000;
constexpr int kPortSpan = 8000;

fs::path BrowserDir(const model::Game& game) {
  return fs::path(game.data_dir) / "browser";
}

// SO_REUSEADDR as httplib binds, so the last session's sockets in TIME_WAIT don't count.
bool PortFree(int port) {
  const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return false;
  const int yes = 1;
  ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = htons(static_cast<std::uint16_t>(port));
  const bool free = ::bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0;
  ::close(fd);
  return free;
}

// Each path segment percent-encoded, keeping the slashes between them.
std::string UrlPath(const std::string& relative) {
  std::string out;
  for (const char c : fs::path(relative).generic_string()) {
    const auto byte = static_cast<unsigned char>(c);
    const bool plain =
        std::isalnum(byte) || c == '-' || c == '_' || c == '.' || c == '~' || c == '/';
    out += plain ? std::string(1, c) : std::format("%{:02X}", byte);
  }
  return out;
}

// Firefox's first-run pages, default-browser question and crash restore, off in the game's profile.
void WriteFirefoxPrefs(const fs::path& profile) {
  std::ofstream prefs(profile / "user.js", std::ios::trunc);
  prefs << "user_pref(\"browser.shell.checkDefaultBrowser\", false);\n"
           "user_pref(\"browser.aboutwelcome.enabled\", false);\n"
           "user_pref(\"browser.startup.homepage_override.mstone\", \"ignore\");\n"
           "user_pref(\"datareporting.policy.dataSubmissionPolicyBypassNotification\", true);\n"
           "user_pref(\"toolkit.telemetry.reportingpolicy.firstRun\", false);\n"
           "user_pref(\"browser.sessionstore.resume_from_crash\", false);\n"
           "user_pref(\"browser.tabs.warnOnClose\", false);\n";
}

// Where Flatpak keeps the user's and the system's apps, as flatpak itself finds them.
std::vector<fs::path> FlatpakDirs() {
  const auto env = [](const char* name) -> std::string {
    const char* value = std::getenv(name);
    return value != nullptr ? value : "";
  };
  std::string user = env("FLATPAK_USER_DIR");
  if (user.empty()) {
    const std::string data = env("XDG_DATA_HOME");
    user = !data.empty() ? data + "/flatpak" : env("HOME") + "/.local/share/flatpak";
  }
  std::string system = env("FLATPAK_SYSTEM_DIR");
  if (system.empty()) system = "/var/lib/flatpak";
  return {user, system};
}

}  // namespace

bool IsFirefoxFamily(std::string_view browser) {
  return browser == "firefox" || browser == "librewolf" || browser == "floorp" ||
         browser == "waterfox" || browser == "zen-browser" || browser == "org.mozilla.firefox" ||
         browser == "io.gitlab.librewolf-community" || browser == "one.ablaze.floorp" ||
         browser == "net.waterfox.waterfox" || browser == "app.zen_browser.zen";
}

bool BrowsersFromFlathub() {
  const system::Family family = system::DetectDistro().family;
  return family == system::Family::Ostree || family == system::Family::SteamOS;
}

Fix ChromiumFix() {
  if (BrowsersFromFlathub())
    return Fix{"link", "https://flathub.org/apps/org.chromium.Chromium", {}};
  return Fix{"packages", "chromium", {}};
}

bool IsFlatpakBrowser(const model::RunnerBuild& build) {
  return std::ranges::contains(kFlatpakBrowsers, build.name);
}

int WebGamePort(const model::Game& game) {
  int seed = 0;
  const std::string hash = strings::StableHash(game.id);
  std::from_chars(hash.data(), hash.data() + 4, seed, 16);
  return kFirstPort + seed % kPortSpan;
}

std::vector<model::RunnerBuild> BrowserRunner::Discover(const config::Config&) const {
  std::vector<model::RunnerBuild> builds;
  std::istringstream names{std::string(kBrowsers)};
  for (std::string name; names >> name;) {
    const std::optional<std::string> path = FindOnPath(name);
    if (!path) continue;
    builds.push_back(
        {.kind = "browser", .name = name, .path = *path, .version = "", .release = name});
  }
  if (const std::optional<std::string> flatpak = FindOnPath("flatpak")) {
    for (const std::string_view id : kFlatpakBrowsers) {
      // Flatpak's own sign that an app is installed in one of its installations.
      if (!std::ranges::any_of(FlatpakDirs(), [&](const fs::path& dir) {
            std::error_code ec;
            return fs::exists(dir / "app" / id / "current" / "active", ec);
          }))
        continue;
      builds.push_back({.kind = "browser",
                        .name = std::string(id),
                        .path = *flatpak,
                        .version = "",
                        .release = std::string(id)});
    }
  }
  // A browser that opens a game as an app beats one that can't, wherever it came from.
  std::ranges::stable_partition(
      builds, [](const model::RunnerBuild& build) { return !IsFirefoxFamily(build.name); });
  return builds;
}

Result<void> BrowserRunner::Provision(const model::Game& game,
                                      const std::optional<model::RunnerBuild>& build) const {
  if (game.data_dir.empty()) {
    return Err("no_data_dir", "this game has no folder for its browser data",
               "Set a data directory for the game, where its saves will go.",
               Fix::Game(game.id, "data_dir"));
  }
  std::error_code ec;
  fs::create_directories(BrowserDir(game) / build->name, ec);
  if (ec) {
    return Err("io_error", std::format("couldn't create {}: {}",
                                       (BrowserDir(game) / build->name).string(), ec.message()));
  }
  return {};
}

Result<Command> BrowserRunner::BuildCommand(const model::Game& game,
                                            const std::optional<model::RunnerBuild>& build) const {
  if (game.exe_path.empty()) return NoExecutable(game);
  // Firefox only opens a plain window: with no browser of Chromium's family installed, Chromium is
  // offered until Firefox is chosen.
  if (build && IsFirefoxFamily(build->name) && !config_.GetBool("runners.browser_firefox") &&
      std::ranges::all_of(Discover(config_), [](const model::RunnerBuild& found) {
        return IsFirefoxFamily(found.name);
      })) {
    return Err(codes::kChromiumSuggested,
               "Web games play best in Chromium, which opens them in a window of their own",
               BrowsersFromFlathub()
                   ? "Install Chromium from Flathub, or turn on \"Play web games in Firefox\"."
                   : "Install Chromium, or turn on \"Play web games in Firefox\".",
               ChromiumFix());
  }
  if (auto ready = Provision(game, build); !ready) return std::unexpected(ready.error());
  // A game played online opens its page; a local one is served from its folder.
  const bool online = IsOnlinePage(game.exe_path);
  const auto mira_run = ResolveSiblingBinary(OwnBinaryDir(), "mira-run");
  if (!online && !mira_run)
    return Err("mira_run_missing", "mira-run wasn't found next to mirad or on PATH");
  const int port = WebGamePort(game);
  if (!online && !PortFree(port)) {
    return Err("web_port_busy",
               std::format("port {}, where {} keeps its saves, is in use by another program", port,
                           game.name),
               "Close the program using it (or another copy of the game), then start it again.");
  }

  const fs::path profile = BrowserDir(game) / build->name;
  const std::string url =
      online ? game.exe_path : std::format("http://127.0.0.1:{}/{}", port, UrlPath(game.exe_path));
  const bool fullscreen = config::Resolver(config_, game.overrides).GetBool("web.fullscreen");

  // A Flatpak sees only its own files: the profile is let in, and the game is served over
  // 127.0.0.1, which it can reach.
  std::vector<std::string> browser = {build->path};
  if (IsFlatpakBrowser(*build))
    browser = {build->path, "run", "--filesystem=" + profile.string(), build->name};
  Command command;
  if (!online)
    command.argv = {*mira_run, "--serve", game.install_path, "--port", std::to_string(port), "--"};
  command.argv.insert(command.argv.end(), browser.begin(), browser.end());
  if (IsFirefoxFamily(build->name)) {
    WriteFirefoxPrefs(profile);
    command.argv.insert(command.argv.end(),
                        {"--new-instance", "--no-remote", "--profile", profile.string()});
    if (fullscreen) command.argv.push_back("--kiosk");
  } else {
    command.argv.insert(command.argv.end(),
                        {"--user-data-dir=" + profile.string(), "--app=" + url, "--no-first-run",
                         "--no-default-browser-check", "--password-store=basic"});
    if (fullscreen) command.argv.push_back("--start-fullscreen");
  }
  const fs::path page =
      online ? fs::path(game.data_dir) / "index" : fs::path(game.install_path) / game.exe_path;
  ApplyGameLaunch(command, game, page);
  if (IsFirefoxFamily(build->name)) command.argv.push_back(url);  // after its flags
  return command;
}

}  // namespace mira::runner
