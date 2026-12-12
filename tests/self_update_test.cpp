#include <doctest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

#include "runner/Downloader.h"
#include "runner/Winetricks.h"
#include "support/TestEnv.h"
#include "updates/Updates.h"

using namespace mira;
using system::Family;
using test::TempDir;
namespace fs = std::filesystem;

TEST_CASE("ClassifyInstall tells how this copy of Mira updates") {
  const auto owned = [](const std::vector<std::string>&) { return true; };
  const auto unowned = [](const std::vector<std::string>&) { return false; };
  const fs::path packaged = "/usr/bin/mirad";

  CHECK(updates::ClassifyInstall("/home/a/Mira.AppImage", "/tmp/.mount/usr/bin/mirad", Family::Arch,
                                 unowned) == "appimage");
  CHECK(updates::ClassifyInstall("", "/home/a/Mira/build/mirad", Family::Debian, owned) == "none");
  CHECK(updates::ClassifyInstall("", packaged, Family::Debian, owned) == "deb");
  CHECK(updates::ClassifyInstall("", packaged, Family::Fedora, owned) == "rpm");
  CHECK(updates::ClassifyInstall("", packaged, Family::Suse, owned) == "rpm");
  // Installed some other way, or a package Mira can't replace itself.
  CHECK(updates::ClassifyInstall("", packaged, Family::Debian, unowned) == "manual");
  CHECK(updates::ClassifyInstall("", packaged, Family::Arch, owned) == "manual");
  CHECK(updates::ClassifyInstall("", packaged, Family::Ostree, owned) == "manual");
}

TEST_CASE("A Mira update goes to the newest release that upgrades from it directly") {
  const std::vector<updates::Release> releases = {{"v0.30.0", "v0.25.0"},
                                                  {"v0.27.0", "v0.25.0"},
                                                  {"v0.25.1", "v0.17.0"},
                                                  {"v0.24.0", "v0.17.0"},
                                                  {"v0.16.0"},
                                                  {"dev"}};
  CHECK(updates::NextStep("0.21.0", releases) == "v0.25.1");
  CHECK(updates::NextStep("0.25.1", releases) == "v0.30.0");
  CHECK(updates::NextStep("0.10.0", releases) == "v0.16.0");  // released before floors
  CHECK(updates::NextStep("0.30.0", releases).empty());
  // None takes it directly (the list was cut short): the closest newer one.
  CHECK(updates::NextStep("0.21.0", {{"v0.30.0", "v0.25.0"}, {"v0.28.0", "v0.25.0"}}) == "v0.28.0");
}

TEST_CASE("Updating to every commit offers main's build only when it has changes this copy lacks") {
  test::TestEnv env("dev-update");
  REQUIRE(env.config.Set("updates.every_commit", true));
  // GitHub's answers: the dev build's notes name its commit, and compare says where it stands.
  std::string compared;
  std::string branch_compared;
  const test::FakeNet net([&](const std::string& url) -> std::optional<std::string> {
    if (url.contains("releases/tags/dev"))
      return R"({"body": "Built from 0123456789abcdef0123456789abcdef01234567"})";
    if (url.contains("compare/feedbeef")) return branch_compared;
    if (url.contains("compare/")) return compared;
    return R"({"message": "Not Found"})";
  });
  const auto mira_when = [&](const std::string& answer) {
    compared = answer;
    const auto found = updates::FindUpdates(env.config, /*refresh=*/true);
    const auto mira = std::ranges::find(found, std::string("mira"), &updates::Update::kind);
    return mira == found.end() ? std::optional<updates::Update>() : *mira;
  };

  const auto newer = mira_when(R"({"status": "ahead", "files": [{"filename": "src/a.cpp"}]})");
  REQUIRE(newer.has_value());
  CHECK(newer->error.empty());
  CHECK(newer->latest.find("0123456") != std::string::npos);

  // Main merged the branch this was built from and nothing else: no file differs.
  CHECK_FALSE(mira_when(R"({"status": "ahead", "files": []})").has_value());
  CHECK_FALSE(
      mira_when(R"({"status": "diverged", "files": [{"filename": "src/a.cpp"}]})").has_value());
  CHECK_FALSE(
      mira_when(R"({"status": "behind", "files": [{"filename": "src/a.cpp"}]})").has_value());
  // A pull request's build, of GitHub's merge commit for it: its branch's commit is what counts.
  branch_compared = R"({"status": "ahead", "files": [{"filename": "src/a.cpp"}]})";
  const std::string merge_build =
      R"({"status": "diverged", "behind_by": 1, "files": [{"filename": "src/a.cpp"}],
          "base_commit": {"parents": [{"sha": "aaaa"}, {"sha": "feedbeef"}]}})";
  CHECK(mira_when(merge_build).has_value());
  branch_compared = R"({"status": "diverged", "files": [{"filename": "src/a.cpp"}]})";
  CHECK_FALSE(mira_when(merge_build).has_value());
  // Built from changes GitHub doesn't have.
  CHECK_FALSE(mira_when(R"({"message": "Not Found", "status": "404"})").has_value());
  // GitHub won't say: reported as a failed check, not an offer.
  const auto limited = mira_when(R"({"message": "API rate limit exceeded"})");
  REQUIRE(limited.has_value());
  CHECK_FALSE(limited->error.empty());
}

TEST_CASE("DownloadWithDigest keeps only a file matching its digest") {
  const fs::path dir = TempDir("self-update");
  const fs::path source = dir / "source";
  std::ofstream(source) << "hello\n";  // sha256 below
  const std::string hello = "5891b5b522d5df086d0ff0b110fbd9d21bb4fc7163af34d08286a2e846f6be03";

  runner::ReleaseAsset asset;
  asset.asset_name = "Mira-x86_64.AppImage";
  asset.download_url = "file://" + source.string();
  const fs::path target = dir / "target";

  SUBCASE("a match stays") {
    asset.digest = "sha256:" + hello;
    REQUIRE(runner::DownloadWithDigest(asset, target));
    CHECK(fs::exists(target));
  }
  SUBCASE("a mismatch is removed") {
    asset.digest = "sha256:" + std::string(64, '0');
    const auto result = runner::DownloadWithDigest(asset, target);
    REQUIRE_FALSE(result);
    CHECK(result.error().code == "checksum_mismatch");
    CHECK_FALSE(fs::exists(target));
  }
  SUBCASE("no digest is refused before downloading") {
    const auto result = runner::DownloadWithDigest(asset, target);
    REQUIRE_FALSE(result);
    CHECK(result.error().code == "checksum_missing");
    CHECK_FALSE(fs::exists(target));
  }
  CHECK_FALSE(fs::exists(dir / "target.sha256sum"));
}

TEST_CASE("InstalledWinetricksVersion reads the version the script names") {
  const fs::path dir = TempDir("winetricks-version");
  const fs::path script = dir / "winetricks";
  std::ofstream(script) << "#!/bin/sh\nWINETRICKS_VERSION=20260125\necho hi\n";
  CHECK(runner::InstalledWinetricksVersion(script) == "20260125");
  CHECK(runner::InstalledWinetricksVersion(dir / "missing").empty());
}
