#include "display/Display.h"

#include <doctest.h>

#include "config/Resolver.h"
#include "support/TestEnv.h"

using namespace mira;

TEST_CASE("The primary monitor, its HDR and modes are read from kscreen-doctor") {
  const std::string text =
      "Output: 2 HDMI-A-1 uuid\n\tenabled\n\tpriority 2\n\tModes:  7:1920x1080@60.00*\n"
      "\tHDR: incapable\n"
      "\x1b[01;32mOutput: \x1b[0;0m1 DP-3 uuid\n\tenabled\n\tpriority 1\n"
      "\tModes:  1:2560x1440@59.95!  2:2560x1440@165.08*  3:2560x1440@144.00  "
      "6:1920x1080@119.88  7:1920x1080@60.00\n"
      "\tHDR: disabled\n\tWide Color Gamut: disabled\n";
  const auto primary = display::ParsePrimary(text);
  REQUIRE(primary);
  CHECK(primary->name == "DP-3");
  CHECK(primary->mode == "2");
  CHECK(primary->hdr == false);
  CHECK(primary->wcg == false);
  CHECK(display::FindMode(*primary, "1920x1080@60") == "7");
  CHECK(display::FindMode(*primary, "2560x1440") == "2");  // the fastest
  CHECK(display::FindMode(*primary, "2560x1440@144") == "3");
  CHECK(display::FindMode(*primary, "1280x720").empty());
  CHECK(display::ModeChoices(*primary) == std::vector<std::string>{"2560x1440@165", "2560x1440@144",
                                                                   "2560x1440@60", "1920x1080@120",
                                                                   "1920x1080@60"});
  CHECK_FALSE(display::ParsePrimary("Output: 1 DP-1 uuid\n\tpriority 2\n"));
}

TEST_CASE("gamescope fills the screen at its refresh, with the game's size and options") {
  test::TestEnv env("gamescope-args");
  CHECK(display::ParseMode("2560x1440@165.08")->refresh == doctest::Approx(165.08));
  CHECK_FALSE(display::ParseMode("big"));
  const config::Resolver resolver(env.config, {{"gamescope.game_size", "1280x720"},
                                               {"gamescope.upscaler", "fsr"},
                                               {"gamescope.args", "--adaptive-sync"}});
  CHECK(display::GamescopeArgs(resolver, display::Mode{1920, 1080, 239.76}) ==
        std::vector<std::string>{"gamescope", "-f", "-W", "1920", "-H", "1080", "-r", "240", "-w",
                                 "1280", "-h", "720", "-F", "fsr", "--adaptive-sync", "--"});
  // An unknown screen leaves its size to gamescope; a frame limit still applies.
  const config::Resolver capped(env.config, {{"gamescope.fps_limit", 60}});
  CHECK(display::GamescopeArgs(capped, std::nullopt) ==
        std::vector<std::string>{"gamescope", "-f", "-r", "60", "-F", "linear", "--"});
}
