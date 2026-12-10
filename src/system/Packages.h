#pragma once

#include <filesystem>
#include <json.hpp>
#include <string>
#include <string_view>
#include <vector>

#include "core/Result.h"

// The system packages Mira's features need, by distribution: what's missing, and the command that
// installs it, which a client runs as root (pkexec).
namespace mira::system {

enum class Family { Unknown, Arch, Debian, Fedora, Suse, Ostree, SteamOS };

struct Distro {
  Family family = Family::Unknown;
  std::string id;    // os-release ID, e.g. "cachyos"
  std::string name;  // PRETTY_NAME
};

// From /etc/os-release (ID, then ID_LIKE). An ostree-booted system (Bazzite, Silverblue) is Ostree
// whatever its ID: packages are layered with rpm-ostree and take effect after a restart.
Distro DetectDistro();
Distro ParseOsRelease(std::string_view text, bool ostree_booted);

// One program (or library) a feature uses, and the package that has it on each family.
struct Tool {
  std::string_view id;
  std::string_view
      binary;  // on PATH; alternatives separated by spaces ("7z 7zz"); empty for a library
  std::string_view
      library;  // a shared library loaded at runtime ("libSDL3.so.0"), checked with dlopen
  std::string_view purpose;
  std::string_view arch, debian, fedora, suse;
  // A Vulkan driver, there when an ICD manifest's file name starts with one of these
  // ("radeon_icd amd_icd"); binary and library are empty then.
  std::string_view icd = {};
};

// Every tool Mira knows but an emulator's, or those `feature` needs ("core", "wine", "winetricks",
// "adobe", "archives", "performance", "controllers", "vulkan", "browser", or an emulator's id).
// Empty for an unknown feature.
std::vector<Tool> ToolsFor(std::string_view feature = {});

// What games need to draw with Vulkan on a PC with GPUs from `vendors` (runner::GpuVendors): the
// Vulkan loader, and each vendor's driver.
std::vector<Tool> VulkanTools(const std::vector<std::string>& vendors);

// Where the Vulkan loader looks for drivers' ICD manifests.
std::vector<std::filesystem::path> IcdDirs();
// Whether one of `dirs` holds a manifest whose name starts with one of `names` (space-separated).
bool HasIcd(std::string_view names, const std::vector<std::filesystem::path>& dirs);

// Asked for a feature the table doesn't have ("free:<id>"). Its views must outlive the process.
void SetToolProvider(std::vector<Tool> (*provider)(std::string_view feature));

// The package for `tool` on `family`, alternatives separated by spaces; Ostree layers Fedora's.
std::string_view PackageFor(const Tool& tool, Family family);

// The command that installs `packages` as root, or empty where Mira can't (SteamOS, unknown).
std::vector<std::string> InstallCommand(Family family, const std::vector<std::string>& packages);

// The command that installs a downloaded .deb or .rpm, by absolute path, as root; empty where the
// family's package manager doesn't. The caller has verified the file, and Mira's rpms are unsigned.
std::vector<std::string> InstallFileCommand(Family family, const std::string& file);

// Remembers in `file` the packages `report` (from Report(feature)) lists as missing: the ones Mira
// offers to install, as opposed to ones the user already had.
void RecordOffered(const std::filesystem::path& file, std::string_view feature,
                   const nlohmann::json& report);

// The packages of `feature`'s installed programs (not the libraries they use), named for this
// distro, that Mira offered to install (RecordOffered in `offered`); ones installed by hand stay.
std::vector<std::string> InstalledPackages(std::string_view feature,
                                           const std::filesystem::path& offered);
// The command that removes `packages` as root, or empty where Mira can't (SteamOS, unknown).
std::vector<std::string> UninstallCommand(Family family, const std::vector<std::string>& packages);

// The tools of `feature` not installed: {"distro", "family", "missing": [{tool, package, purpose}],
// "unavailable": [{tool, purpose, unchecked}], "install": [argv...], "restart": bool}.
// `unavailable` has no package on this distro; `install` is empty when nothing's missing or Mira
// can't install them.
nlohmann::json Report(std::string_view feature = {});
// The name `install` runs its script under when it turns on Arch's multilib repository first.
inline constexpr std::string_view kMultilibScript = "mira-enable-multilib";

// An error naming what's missing for `feature` and the command that installs it, with a fix a
// client turns into an install button; nothing when all of it is there.
Result<void> RequireFeature(std::string_view feature, std::string_view what);

}  // namespace mira::system
