#include "launchers/Shims.h"

#include <format>
#include <fstream>
#include <vector>

#include "core/Paths.h"
#include "core/StoreErrors.h"
#include "runner/Curl.h"
#include "runner/Exec.h"
#include "runner/Winetricks.h"

namespace mira::launchers::shims {
namespace fs = std::filesystem;
namespace {

// Wine loads its own builtin in place of a file that carries this marker.
constexpr std::size_t kBuiltinMarkerAt = 64;
constexpr char kNativeMarker[16] = "Mira native DLL";

// The release the shims URL points at now: the address its first redirect
// names (".../download/v0.1.2/..."), or empty when offline.
std::string LatestShims(const std::string& url) {
  Command command;
  command.argv = {"curl",      "-sI", "--max-time",      "5", "-o",
                  "/dev/null", "-w",  "%{redirect_url}", url};
  const auto result = runner::RunAndWait(command);
  return result && result->exit_code == 0 ? result->output : std::string();
}

}  // namespace

std::string ReadLine(const fs::path& file) {
  std::ifstream in(file);
  std::string line;
  std::getline(in, line);
  return line;
}

Result<fs::path> Dir(const config::Config& config, const fs::path& downloads,
                     std::string* version) {
  std::error_code ec;
  if (const fs::path local = config.GetPath("launchers.shims_dir"); !local.empty()) {
    if (!fs::is_regular_file(local / "sppc.dll", ec)) {
      return Err("shims_missing", std::format("no shim DLLs in {}", local.string()),
                 "Build mira-winapp-shims there, or clear launchers.shims_dir to download them.");
    }
    return local;
  }
  const fs::path dir = paths::UserDir() / "tools" / "mira-winapp-shims";
  const fs::path marker = dir / ".release";
  const std::string url = config.GetString("launchers.shims_url");
  const std::string latest = LatestShims(url);
  const std::string have = ReadLine(marker);
  const auto find = [&dir]() -> std::optional<fs::path> {
    std::error_code walk;
    for (fs::recursive_directory_iterator it(dir, walk), end; !walk && it != end;
         it.increment(walk)) {
      if (it->path().filename() == "sppc.dll") return it->path().parent_path();
    }
    return std::nullopt;
  };
  // Keep what is here unless a different release is out (offline: keep it).
  if (const auto found = find(); found && (latest.empty() || latest == have)) {
    if (version) *version = have;
    return *found;
  }
  const fs::path archive = downloads / "mira-winapp-shims.tar.gz";
  if (auto fetched = runner::CurlDownload(url, archive); !fetched) {
    if (const auto found = find()) return *found;  // an older copy beats none
    return Err("download_failed",
               "couldn't download the Windows app shims: " + fetched.error().message,
               kConnectionHint);
  }
  // Extract beside it and swap, so a bad archive leaves the old copy in place.
  fs::path fresh = dir;
  fresh += ".new";
  fs::remove_all(fresh, ec);
  fs::create_directories(fresh, ec);
  if (auto extracted = runner::Extract(archive, fresh); !extracted) {
    fs::remove_all(fresh, ec);
    return std::unexpected(extracted.error());
  }
  bool has_dll = false;
  for (fs::recursive_directory_iterator it(fresh, ec), end; !ec && it != end; it.increment(ec))
    if (it->path().filename() == "sppc.dll") has_dll = true;
  if (!has_dll) {
    fs::remove_all(fresh, ec);
    return Err("shims_missing", "the shims download has no DLLs in it");
  }
  fs::path old = dir;
  old += ".old";
  fs::remove_all(old, ec);
  fs::rename(dir, old, ec);  // fails harmlessly when there's no copy yet
  fs::rename(fresh, dir, ec);
  if (ec) {
    std::error_code ignored;
    fs::rename(old, dir, ignored);
    fs::remove_all(fresh, ignored);
    return Err("shims_failed",
               std::format("couldn't install the Windows app shims: {}", ec.message()));
  }
  fs::remove_all(old, ec);
  const auto found = find();
  if (!found) return Err("shims_missing", "the shims download has no DLLs in it");
  if (!latest.empty()) std::ofstream(marker) << latest << "\n";  // not after a failed lookup
  if (version) *version = latest;
  return *found;
}

namespace {

Result<void> CopyFile(const fs::path& from, const fs::path& to) {
  std::error_code ec;
  fs::remove(to, ec);  // Proton links its DLLs into the prefix; never write through the link
  fs::copy_file(from, to, ec);
  if (ec)
    return Err("copy_failed",
               std::format("couldn't copy {} to {}: {}", from.string(), to.string(), ec.message()));
  return {};
}

// A Wine install's 64-bit DLLs: lib on Arch and in Proton/Wine builds, lib64 on Fedora, the
// multiarch dir on Debian.
fs::path WineDlls(const fs::path& root) {
  std::error_code ec;
  for (const char* lib : {"lib", "lib64", "lib/x86_64-linux-gnu"}) {
    const fs::path dir = root / lib / "wine" / "x86_64-windows";
    if (fs::is_directory(dir, ec)) return dir;
  }
  return root / "lib" / "wine" / "x86_64-windows";
}

}  // namespace

Result<void> Install(const config::Config& config, const runner::RunnerRegistry& runners,
                     const model::Game& host, const fs::path& downloads, std::span<const Shim> list,
                     std::string* version) {
  const auto shims = Dir(config, downloads, version);
  if (!shims) return std::unexpected(shims.error());
  const auto wine = runner::ResolveWineBinary(runners, host);
  if (!wine) return std::unexpected(wine.error());
  const fs::path wine_dlls = WineDlls(wine->parent_path().parent_path());
  const fs::path system32 = fs::path(host.data_dir) / "drive_c" / "windows" / "system32";

  std::error_code ec;
  for (const Shim& shim : list) {
    const std::string dll =
        shim.name.contains('.') ? std::string(shim.name) : std::format("{}.dll", shim.name);
    if (!shim.wine_copy.empty()) {
      fs::path original = wine_dlls / dll;
      // A newer distro Wine has Direct2D fixes Office's start screen needs.
      if (const fs::path distro = WineDlls("/usr") / dll;
          shim.name == "d2d1" && fs::is_regular_file(distro, ec)) {
        original = distro;
      }
      const fs::path copy = system32 / std::format("{}.dll", shim.wine_copy);
      if (auto copied = CopyFile(original, copy); !copied) return copied;
      if (shim.name == "d2d1") {
        std::fstream file(copy, std::ios::in | std::ios::out | std::ios::binary);
        file.seekp(kBuiltinMarkerAt);
        file.write(kNativeMarker, sizeof kNativeMarker);
      }
    }
    if (auto copied = CopyFile(*shims / dll, system32 / dll); !copied) return copied;
  }
  return {};
}

Result<void> InstallPowerShellHost(const config::Config& config,
                                   const runner::RunnerRegistry& runners, const model::Game& host,
                                   const fs::path& downloads) {
  const auto shims = Dir(config, downloads);
  if (!shims) return std::unexpected(shims.error());
  const fs::path dll = *shims / "System.Management.Automation.dll";
  std::error_code ec;
  if (!fs::is_regular_file(dll, ec))
    return Err("shims_missing", "the Windows app shims have no PowerShell host");
  const fs::path dir = fs::path(host.data_dir) / "drive_c/windows/mira-pshost";
  fs::create_directories(dir, ec);
  if (auto copied = CopyFile(dll, dir / dll.filename()); !copied) return copied;
  // The system environment reaches services too, like the one that runs Autodesk's install steps.
  const auto added = runner::RunWine(
      runners, host,
      {"reg", "add", "HKLM\\System\\CurrentControlSet\\Control\\Session Manager\\Environment", "/v",
       "MONO_PATH", "/t", "REG_SZ", "/d", "C:\\windows\\mira-pshost", "/f"});
  if (!added) return std::unexpected(added.error());
  if (added->exit_code != 0)
    return Err("regedit_failed", "couldn't set MONO_PATH for the PowerShell host");
  return {};
}

Result<void> Override(const runner::RunnerRegistry& runners, const model::Game& host,
                      std::span<const Shim> list) {
  for (const Shim& shim : list) {
    const auto added =
        runner::RunWine(runners, host,
                        {"reg", "add", "HKCU\\Software\\Wine\\DllOverrides", "/v",
                         std::string(shim.name), "/t", "REG_SZ", "/d", "native,builtin", "/f"});
    if (!added) return std::unexpected(added.error());
    if (added->exit_code != 0) {
      return Err("regedit_failed", std::format("couldn't set the {} DLL override", shim.name));
    }
  }
  return {};
}

Result<void> RegisterResProtocol(const runner::RunnerRegistry& runners, const model::Game& host) {
  constexpr std::string_view kClsid = "{6D1E4C5A-3F0B-4E5C-9A7E-4D2B1C8F0A11}";
  const std::string server = std::format("HKCR\\CLSID\\{}\\InprocServer32", kClsid);
  const std::vector<std::vector<std::string>> keys = {
      {server, "/ve", "/d", "C:\\windows\\system32\\resprotocol.dll"},
      {server, "/v", "ThreadingModel", "/d", "Both"},
      {"HKCR\\PROTOCOLS\\Handler\\res", "/v", "CLSID", "/d", std::string(kClsid)},
  };
  for (const auto& key : keys) {
    std::vector<std::string> args = {"reg", "add"};
    args.insert(args.end(), key.begin(), key.end());
    args.insert(args.end(), {"/t", "REG_SZ", "/f"});
    const auto added = runner::RunWine(runners, host, args);
    if (!added) return std::unexpected(added.error());
    if (added->exit_code != 0)
      return Err("regedit_failed", "couldn't register the res protocol shim");
  }
  return {};
}

}  // namespace mira::launchers::shims
