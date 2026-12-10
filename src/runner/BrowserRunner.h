#pragma once

#include <array>
#include <string_view>

#include "runner/IRunner.h"

namespace mira::runner {

// The browsers an HTML game runs in, by their binary's name on PATH, best first: Chromium's family
// opens a page as an app (a window with no tabs or address bar), Firefox's only as a plain window.
inline constexpr std::string_view kBrowsers =
    "helium-browser helium chromium chromium-browser ungoogled-chromium thorium-browser brave "
    "brave-browser google-chrome-stable google-chrome microsoft-edge-stable vivaldi-stable vivaldi "
    "firefox librewolf floorp waterfox zen-browser";

// Browsers installed from Flathub, by app id, best first; found where Flatpak installs apps
// ($FLATPAK_USER_DIR, else ~/.local/share/flatpak, and $FLATPAK_SYSTEM_DIR, else /var/lib/flatpak),
// after the ones on PATH. Bazzite and SteamOS have no other way to add one.
inline constexpr std::array<std::string_view, 11> kFlatpakBrowsers = {
    "org.chromium.Chromium", "io.github.ungoogled_software.ungoogled_chromium",
    "com.brave.Browser",     "com.google.Chrome",
    "com.microsoft.Edge",    "com.vivaldi.Vivaldi",
    "org.mozilla.firefox",   "io.gitlab.librewolf-community",
    "one.ablaze.floorp",     "net.waterfox.waterfox",
    "app.zen_browser.zen"};

// True for a browser in Firefox's family, which takes Firefox's flags: its binary's name, or its
// Flatpak's app id.
bool IsFirefoxFamily(std::string_view browser);

// True for a build that's a Flatpak (its name an app id from kFlatpakBrowsers), run by `flatpak
// run`.
bool IsFlatpakBrowser(const model::RunnerBuild& build);

// Where a missing browser comes from: Flathub on an image-based system (Bazzite, Silverblue,
// SteamOS), whose packages aren't meant to change, else the distribution's packages.
bool BrowsersFromFlathub();
// The fix that gets Chromium there.
Fix ChromiumFix();

// A web game played online: its exe_path is the page's https:// address.
inline bool IsOnlinePage(std::string_view exe_path) {
  return exe_path.starts_with("https://") || exe_path.starts_with("http://");
}

// The port a web game is served on, from its id, so the same on every launch and computer: browsers
// keep a page's saves by its origin, which includes the port.
int WebGamePort(const model::Game& game);

// Runs an HTML game: mira-run serves the game's folder on 127.0.0.1, and a browser opens its page
// in a window of its own, with a profile of its own in the game's data folder, so it never joins a
// browser that's already open and the session ends when that window closes.
class BrowserRunner final : public IRunner {
 public:
  explicit BrowserRunner(const config::Config& config) : config_(config) {}
  std::string kind() const override { return "browser"; }
  // Each browser on PATH or installed as a Flatpak, Chromium's family first, so "browser:auto"
  // takes the best.
  std::vector<model::RunnerBuild> Discover(const config::Config& config) const override;
  Result<void> Provision(const model::Game& game,
                         const std::optional<model::RunnerBuild>& build) const override;
  Result<Command> BuildCommand(const model::Game& game,
                               const std::optional<model::RunnerBuild>& build) const override;

 private:
  const config::Config& config_;
};

}  // namespace mira::runner
