#include "system/Packages.h"

#include <doctest.h>

#include "support/TestEnv.h"

using namespace mira;

TEST_CASE("Distro families come from os-release, with ostree and SteamOS ahead of ID_LIKE") {
  CHECK(system::ParseOsRelease("ID=cachyos\nID_LIKE=arch\n", false).family == system::Family::Arch);
  CHECK(system::ParseOsRelease("ID=pop\nID_LIKE=\"ubuntu debian\"\n", false).family ==
        system::Family::Debian);
  CHECK(system::ParseOsRelease("ID=bazzite\nID_LIKE=\"fedora\"\n", true).family ==
        system::Family::Ostree);
  CHECK(system::ParseOsRelease("ID=steamos\nID_LIKE=arch\n", false).family ==
        system::Family::SteamOS);
  CHECK(system::ParseOsRelease("ID=nixos\n", false).family == system::Family::Unknown);
}

namespace {

// The family's own tool, the package last, and nothing that would stop to ask.
bool Runs(const std::vector<std::string>& command, std::string_view tool, std::string_view yes,
          std::string_view package) {
  return !command.empty() && command.front() == tool && command.back() == package &&
         std::ranges::find(command, yes) != command.end();
}

}  // namespace

TEST_CASE("Install commands per family; none where Mira can't install") {
  // A downloaded package installs by its path where Mira can update itself.
  CHECK(Runs(system::InstallFileCommand(system::Family::Debian, "/tmp/m.deb"), "apt-get", "-y",
             "/tmp/m.deb"));
  CHECK(system::InstallFileCommand(system::Family::Fedora, "/tmp/m.rpm").back() == "/tmp/m.rpm");
  CHECK(system::InstallFileCommand(system::Family::Arch, "/tmp/m.deb").empty());
  CHECK(system::InstallFileCommand(system::Family::Ostree, "/tmp/m.rpm").empty());
  CHECK(Runs(system::InstallCommand(system::Family::Arch, {"cabextract"}), "pacman", "--noconfirm",
             "cabextract"));
  CHECK(system::InstallCommand(system::Family::Ostree, {"cabextract"}).front() == "rpm-ostree");
  CHECK(system::InstallCommand(system::Family::SteamOS, {"cabextract"}).empty());
  CHECK(system::InstallCommand(system::Family::Fedora, {}).empty());
  CHECK(Runs(system::UninstallCommand(system::Family::Debian, {"dolphin-emu"}), "apt-get", "-y",
             "dolphin-emu"));
  CHECK(system::UninstallCommand(system::Family::Unknown, {"dolphin-emu"}).empty());
  CHECK_FALSE(system::ToolsFor("winetricks").empty());
  CHECK(system::ToolsFor("nonsense").empty());
}

TEST_CASE("Vulkan needs its loader and each GPU's driver, found by the driver's ICD manifest") {
  // A laptop with Intel and NVIDIA graphics needs both drivers beside the loader; a desktop with
  // AMD only its own.
  CHECK(system::VulkanTools({"8086", "10de"}).size() == 3);
  CHECK(system::VulkanTools({"1002"}).size() == 2);
  CHECK(system::VulkanTools({}).size() == 1);
  const auto amd = system::VulkanTools({"1002"}).back();
  CHECK_FALSE(system::PackageFor(amd, system::Family::Debian).empty());
  CHECK_FALSE(system::PackageFor(amd, system::Family::Arch).empty());
  // NVIDIA's comes from NVIDIA, not a package Mira installs.
  CHECK(system::PackageFor(system::VulkanTools({"10de"}).back(), system::Family::Fedora).empty());

  const std::filesystem::path root = test::TempDir("vulkan-icd");
  const std::vector<std::filesystem::path> dirs = {root / "etc", root / "share"};
  std::filesystem::create_directories(root / "share");
  CHECK_FALSE(system::HasIcd(amd.icd, dirs));
  test::Touch(root / "share" / "intel_icd.x86_64.json", "{}");
  CHECK_FALSE(system::HasIcd(amd.icd, dirs));
  test::Touch(root / "share" / "radeon_icd.x86_64.json", "{}");
  CHECK(system::HasIcd(amd.icd, dirs));
}
