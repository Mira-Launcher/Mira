#include "runner/NativeRunner.h"

#include <cctype>
#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "api/ErrorCodes.h"
#include "core/Strings.h"
#include "runner/Exec.h"

namespace mira::runner {
namespace {

// The absolute interpreter a "#!" script names, else empty.
std::string Interpreter(const std::filesystem::path& exe) {
  std::ifstream in(exe, std::ios::binary);
  char magic[2] = {};
  if (!in.read(magic, 2) || magic[0] != '#' || magic[1] != '!') return {};
  std::string line;
  std::getline(in, line);
  const std::string rest = strings::Trim(line);
  const std::string path = rest.substr(0, rest.find_first_of(" \t"));
  return path.starts_with('/') ? path : std::string();
}
namespace fs = std::filesystem;

// Only meaningful for a file that actually exists: a nonexistent exe_path
// is left to fail at
// exec time as before, not reported as "not executable".
bool MissingExecuteBit(const fs::path& path) {
  std::error_code ec;
  const auto status = fs::status(path, ec);
  if (ec || !fs::exists(status)) return false;
  return (status.permissions() & fs::perms::owner_exec) == fs::perms::none;
}

// Downloaded AppImages routinely lose their executable bit (a browser
// download strips it) -- every AppImage-aware launcher chmods it before
// running rather than erroring out over something this routine to fix.
// Best-effort: MissingExecuteBit below still catches a filesystem that
// won't allow it (read-only, no permission).
void MakeExecutable(const fs::path& path) {
  std::error_code ec;
  const auto current = fs::status(path, ec).permissions();
  if (ec) return;
  fs::permissions(
      path, current | fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec, ec);
}

}  // namespace

bool HasFuse() {
  std::error_code ec;
  return std::filesystem::exists("/dev/fuse", ec) &&
         (FindOnPath("fusermount") || FindOnPath("fusermount3"));
}

namespace {

// The #! line's program and argument, e.g. {"/usr/bin/env", "bash"}; `fallback` without one.
std::vector<std::string> Interpreter(const std::filesystem::path& script, const char* fallback) {
  std::ifstream in(script);
  std::string line;
  if (!std::getline(in, line) || !line.starts_with("#!")) return {fallback};
  std::istringstream words(line.substr(2));
  std::vector<std::string> argv;
  // Linux passes everything after the program as one argument.
  if (std::string program; words >> program) argv.push_back(program);
  if (std::string rest; std::getline(words >> std::ws, rest) && !rest.empty()) {
    while (!rest.empty() && std::isspace(static_cast<unsigned char>(rest.back()))) rest.pop_back();
    argv.push_back(rest);
  }
  std::error_code ec;
  if (argv.empty() || !std::filesystem::exists(argv.front(), ec)) return {fallback};
  return argv;
}

}  // namespace

Result<Command> NativeRunner::BuildCommand(const model::Game& game,
                                           const std::optional<model::RunnerBuild>&) const {
  if (game.exe_path.empty()) return NoExecutable(game);

  const std::filesystem::path exe = std::filesystem::path(game.install_path) / game.exe_path;
  const std::string ext = strings::ToLower(exe.extension().string());

  Command command;
  if (ext == ".sh" || ext == ".bash") {
    // A .sh routinely loses its executable bit in an archive (see library::Detector), so its
    // interpreter is run directly: the one its #! line names (a bash script under sh can't
    // `source` a file beside it), else sh.
    command.argv = Interpreter(exe, ext == ".bash" ? "bash" : "sh");
    command.argv.push_back(exe.string());
  } else if (ext == ".appimage") {
    // Downloaded AppImages routinely lose their executable bit too (a
    // browser download strips it) -- an AppImage execs itself either way
    // (--appimage-extract-and-run is still argv[0] = the AppImage, just
    // telling its own embedded runtime not to need FUSE), so the bit is
    // required regardless of which branch below runs.
    if (MissingExecuteBit(exe)) MakeExecutable(exe);
    if (MissingExecuteBit(exe)) {
      return Err(
          codes::kNotExecutable,
          std::format("\"{}\" isn't allowed to run, and Mira couldn't change that", exe.string()),
          "Make the file executable (chmod +x), or check the folder isn't read-only.");
    }
    command.argv = HasFuse() ? std::vector<std::string>{exe.string()}
                             : std::vector<std::string>{exe.string(), "--appimage-extract-and-run"};
  } else {
    if (MissingExecuteBit(exe)) {
      return Err(codes::kNotExecutable,
                 std::format("\"{}\" isn't marked as a program that can run", exe.string()),
                 "Make it executable (chmod +x), or choose the game's real launcher instead.",
                 Fix::Game(game.id, "exe"));
    }
    // A missing interpreter fails exec out of sight when the program starts in a scope of its own.
    if (const std::string interpreter = Interpreter(exe);
        !interpreter.empty() && !std::filesystem::exists(interpreter)) {
      return Err(codes::kExecFailed,
                 std::format("\"{}\" needs {}, which isn't installed", exe.string(), interpreter),
                 "Install it, or choose the game's real launcher instead.");
    }
    command.argv.push_back(exe.string());
  }

  ApplyGameLaunch(command, game, exe);
  return command;
}

}  // namespace mira::runner
