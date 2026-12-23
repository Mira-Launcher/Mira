#include <fcntl.h>
#include <httplib.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <format>
#include <functional>
#include <map>
#include <thread>

#include "api/ErrorCodes.h"
#include "api/Http.h"
#include "api/Routes.h"
#include "api/Services.h"
#include "config/Resolver.h"
#include "core/Files.h"
#include "core/Json.h"
#include "core/Lane.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/Result.h"
#include "core/Strings.h"
#include "display/Display.h"
#include "emulators/Emulators.h"
#include "freegames/FreeGames.h"
#include "launchers/Launchers.h"
#include "launchers/Office.h"
#include "library/AutoInstall.h"
#include "library/Detector.h"
#include "library/FolderTags.h"
#include "library/GameSetup.h"
#include "library/InstallSize.h"
#include "library/LaunchOptions.h"
#include "library/Relocate.h"
#include "library/Scanner.h"
#include "library/ScriptPresets.h"
#include "library/SourceRegistry.h"
#include "library/WinePrefix.h"
#include "proc/Session.h"
#include "runner/AntiCheat.h"
#include "runner/AntiCheatRuntime.h"
#include "runner/Exec.h"
#include "runner/Gpu.h"
#include "runner/RunnerRegistry.h"
#include "runner/WindowsTheme.h"
#include "runner/Winetricks.h"
#include "steam/SteamDetector.h"
#include "stream/Moonlight.h"
#include "system/Packages.h"

namespace mira::api {
namespace {
using httplib::Request;
using httplib::Response;
using nlohmann::json;

// Split on spaces, with no quoting; a doubled or trailing space adds no empty argument.
std::vector<std::string> WrapperTokens(const std::string& entry) {
  std::vector<std::string> tokens = strings::Split(entry, ' ');
  std::erase(tokens, std::string());
  return tokens;
}

// The first wrapper ends up outermost.
void ApplyCommandWrappers(Command& command, const std::vector<std::string>& wrappers) {
  for (auto it = wrappers.rbegin(); it != wrappers.rend(); ++it) {
    const std::vector<std::string> tokens = WrapperTokens(*it);
    command.argv.insert(command.argv.begin(), tokens.begin(), tokens.end());
  }
}

// Fails with the missing wrapper's name instead of an exit code 127 from inside it.
Result<void> CheckCommandWrappers(const std::vector<std::string>& wrappers) {
  for (const std::string& entry : wrappers) {
    const std::vector<std::string> tokens = WrapperTokens(entry);
    if (tokens.empty()) continue;
    if (!runner::FindOnPath(tokens[0])) {
      return Err(
          "wrapper_not_found", std::format("the command wrapper \"{}\" isn't installed", tokens[0]),
          "Install it, or remove it from Command Wrappers.", Fix::Setting("command_wrappers"));
    }
  }
  return {};
}

// Applied under the runner's env, so the game's own env still wins.
void ApplyLaunchEnv(Command& command, const std::vector<std::string>& entries) {
  for (const std::string& entry : entries) {
    const auto split = strings::SplitOnce(entry, '=');
    if (!split) continue;
    const std::string key(split->first);
    if (!command.env.contains(key)) command.env[key] = split->second;
  }
}

// launch.mangohud: on loads MangoHud with its layout; off set for the game drops a MANGOHUD the
// launch environment added, while one in the game's own env still wins.
void ApplyMangoHud(Command& command, const config::Resolver& resolver, const model::Game& game,
                   bool game_set) {
  if (!resolver.GetBool("launch.mangohud")) {
    if (!game_set && game.overrides.contains("launch.mangohud")) command.env.erase("MANGOHUD");
    return;
  }
  command.env.try_emplace("MANGOHUD", "1");
  static const std::map<std::string, std::string> kPresets = {
      {"fps", "1"}, {"horizontal", "2"}, {"extended", "3"}, {"detailed", "4"}};
  const auto preset = kPresets.find(resolver.GetString("launch.mangohud_layout"));
  if (preset == kPresets.end()) return;
  std::string& config = command.env["MANGOHUD_CONFIG"];
  if (config.find("preset=") != std::string::npos) return;  // the game's own choice
  config = "preset=" + preset->second + (config.empty() ? "" : "," + config);
}

// display.hdr: Proton draws through its Wayland driver, which passes HDR to Plasma, and DXVK and
// vkd3d-proton output it. Values the env already has win.
void ApplyHdr(Command& command, const config::Resolver& resolver) {
  if (!resolver.GetBool("display.hdr")) return;
  for (const char* key : {"PROTON_ENABLE_WAYLAND", "PROTON_ENABLE_HDR", "DXVK_HDR"})
    command.env.try_emplace(key, "1");
}

// Flags that follow the game's GPU: ray tracing off on an integrated GPU (launch.ray_tracing),
// Proton's DLSS and FSR 4 upgrades (launch.upscaler_upgrade, skipped for anti-cheat games, which
// may take swapped DLLs for tampering) and the frame cap (launch.fps_limit). Values the env
// already has win.
void ApplyGpuFlags(Command& command, const config::Resolver& resolver, const config::Config& config,
                   const model::Game& game, const runner::GameGpu& gpu, bool proton) {
  const std::string rt = resolver.GetString("launch.ray_tracing");
  if (rt == "off" || (rt.empty() && gpu.integrated)) {
    std::string& vkd3d = command.env["VKD3D_CONFIG"];
    if (vkd3d.find("dxr") == std::string::npos) vkd3d += vkd3d.empty() ? "nodxr" : ",nodxr";
  }
  if (const auto fps = resolver.GetInt("launch.fps_limit"); fps > 0) {
    command.env.try_emplace("DXVK_FRAME_RATE", std::to_string(fps));
    command.env.try_emplace("VKD3D_FRAME_RATE", std::to_string(fps));
  }
  if (!proton || !resolver.GetBool("launch.upscaler_upgrade")) return;
  if (const auto listed = runner::FindAntiCheat(config, game);
      listed && !listed->anticheats.empty())
    return;
  if (gpu.nvidia && resolver.GetBool("launch.nvapi")) {
    command.env.try_emplace("PROTON_DLSS_UPGRADE", "1");
    command.env.try_emplace("PROTON_ENABLE_NGX_UPDATER", "1");  // the driver's own newer DLSS
    command.env.try_emplace("PROTON_STREAMLINE_UPGRADE", "1");  // newer frame generation
  }
  if (gpu.rdna4) command.env.try_emplace("PROTON_FSR4_UPGRADE", "1");
}

// launch.shader_cache: drivers keep 10 GB of shaders rather than 1 GB, and a game outside Proton
// (which caches in the prefix) gets a folder of its own. Values the env already has win.
void ApplyShaderCache(Command& command, const config::Resolver& resolver, const model::Game& game) {
  if (!resolver.GetBool("launch.shader_cache")) return;
  command.env.try_emplace("MESA_SHADER_CACHE_MAX_SIZE", "10G");
  command.env.try_emplace("__GL_SHADER_DISK_CACHE_SIZE", "10737418240");
  command.env.try_emplace("__GL_SHADER_DISK_CACHE_SKIP_CLEANUP", "1");
  if (command.env.contains("PROTONPATH")) {
    command.env.try_emplace("PROTON_LOCAL_SHADER_CACHE", "1");  // per game, in its prefix
    return;
  }
  const std::filesystem::path dir = paths::ShaderCacheDir(game.id);
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  if (ec) return;
  for (const char* key : {"MESA_SHADER_CACHE_DIR", "__GL_SHADER_DISK_CACHE_PATH",
                          "DXVK_STATE_CACHE_PATH", "VKD3D_SHADER_CACHE_PATH"}) {
    command.env.try_emplace(key, dir.string());
  }
}

// The environment settings every way of starting a game applies: launch.env, MangoHud, shader
// cache, HDR, GPU choice and GPU flags.
// gamescope around the command, with gamescope.enabled.
Result<void> ApplyGamescope(Command& command, const config::Resolver& resolver) {
  if (!resolver.GetBool("gamescope.enabled")) return {};
  if (!runner::FindOnPath("gamescope")) {
    return Err("gamescope_missing", "gamescope isn't installed",
               "Install gamescope, or turn off Run in gamescope.",
               Fix::Setting("gamescope.enabled"));
  }
  std::optional<display::Mode> screen;
  if (const auto output = display::Primary()) {
    if (const auto mode = output->modes.find(output->mode); mode != output->modes.end())
      screen = display::ParseMode(mode->second);
  }
  const std::vector<std::string> gamescope = display::GamescopeArgs(resolver, screen);
  command.argv.insert(command.argv.begin(), gamescope.begin(), gamescope.end());
  return {};
}

void ApplyGameEnv(Command& command, const config::Resolver& resolver, const config::Config& config,
                  const model::Game& game, bool proton) {
  const bool game_mangohud = command.env.contains("MANGOHUD");
  ApplyLaunchEnv(command, resolver.GetStringArray("launch.env"));
  ApplyMangoHud(command, resolver, game, game_mangohud);
  ApplyShaderCache(command, resolver, game);
  ApplyHdr(command, resolver);
  const std::string gpu_choice = resolver.GetString("launch.gpu");
  for (const auto& [name, value] : runner::GpuEnv(gpu_choice)) command.env.try_emplace(name, value);
  ApplyGpuFlags(command, resolver, config, game, runner::GameGpuFor(gpu_choice), proton);
}

// Used by the Steam handoff; otherwise mira-run runs the script.
Result<void> RunPreScriptInline(const std::string& pre_script, int timeout_s) {
  if (pre_script.empty()) return {};
  Command script;
  script.argv = {"sh", "-c", pre_script};
  script.timeout_s = timeout_s;  // a stuck script mustn't hold the request forever
  const Result<runner::ExecResult> ran = runner::RunAndWait(script);
  if (!ran || ran->exit_code != 0) {
    return Err(
        "pre_launch_failed",
        !ran ? ran.error().message
             : std::format("the pre-launch script exited {}: {}", ran->exit_code, ran->output),
        "Fix or clear the pre-launch script.", Fix::Setting("launch.pre_script"));
  }
  return {};
}

// Undoes a pre-launch script that ran inline when the start after it failed.
void RunPostScriptInline(const std::string& post_script, std::int64_t timeout_s) {
  if (post_script.empty()) return;
  Command post;
  post.argv = {"sh", "-c", post_script};
  post.timeout_s = static_cast<int>(timeout_s);
  [[maybe_unused]] auto undone = runner::RunAndWait(post);
}

struct WrapperStatus {
  bool ok = false;
  bool read_timed_out =
      false;  // mirad's own read deadline, distinct from mira-run's launch.pre_timeout_s
  std::string
      code;  // "ok" / "pre_failed" / "pre_timeout" / "no_cgroup" / "exec_failed" / "no_status"
  std::string detail;  // session path (ok), the pre script's output (pre_failed) or mira-run's
                       // message (no_cgroup)
};

// Blocks until mira-run writes its status and closes the pipe, or `timeout_s` passes.
WrapperStatus ReadWrapperStatus(int fd, int timeout_s) {
  WrapperStatus result;
  std::string buffer;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeout_s);
  char chunk[4096];
  bool closed = false;
  while (std::chrono::steady_clock::now() < deadline && buffer.size() < 65536) {
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
        deadline - std::chrono::steady_clock::now());
    pollfd pfd{.fd = fd, .events = POLLIN, .revents = 0};
    const int rc = ::poll(
        &pfd, 1, static_cast<int>(std::max<std::chrono::milliseconds::rep>(0, remaining.count())));
    if (rc <= 0) break;  // timed out, or poll itself failed
    const ssize_t n = ::read(fd, chunk, sizeof(chunk));
    if (n <= 0) {  // EOF: mira-run closed its end after writing everything
      closed = true;
      break;
    }
    buffer.append(chunk, static_cast<std::size_t>(n));
  }
  const auto newline = buffer.find('\n');
  if (newline == std::string::npos) {
    // Closed with nothing said: mira-run never ran, e.g. systemd-run couldn't create its scope.
    if (closed && buffer.empty())
      result.code = "no_status";
    else
      result.read_timed_out = true;
    return result;
  }
  result.code = buffer.substr(0, newline);
  result.detail = buffer.substr(newline + 1);
  // Strip mira-run's trailing newline from the session path.
  while (!result.detail.empty() && (result.detail.back() == '\n' || result.detail.back() == '\r')) {
    result.detail.pop_back();
  }
  result.ok = (result.code == "ok");
  return result;
}

// A missing folder or program is the game's state (409); anything else PrepareCommand refuses is
// the request's (400).
int PrepareStatus(const Error& error) {
  return error.code == codes::kWorkingDirMissing || error.code == codes::kProgramMissing ||
                 error.code == codes::kNotExecutable || error.code == codes::kExecFailed ||
                 error.code == "web_port_busy"
             ? 409
             : 400;
}

struct RunProgram {
  std::string exe_path;
  std::string args;
  bool native = false;  // run as a Linux program, not with the game's runner
  bool as_game = true;  // with launch.env, MangoHud and command wrappers
};

// The command that starts `game` (or `program` in its prefix) under its resolved runner, with
// launch.env and command wrappers applied.
Result<Command> PrepareCommand(Services& s, model::Game& game,
                               const std::optional<RunProgram>& program,
                               const library::LaunchExtras& extras = {}) {
  const runner::RunnerRegistry registry(s.config);
  // A build removed outside Mira: the game moves to the one that runs instead.
  if (registry.StandIn(registry.ResolveRef(game))) {
    s.RepointRemovedRunners();
    if (const auto moved = s.games.Find(game.id)) game.runner_ref = moved->runner_ref;
  }
  // A build "auto" picked, moved to one with the game's fix once there is one.
  if (const auto better = registry.BetterAutoPick(game)) {
    log::Info("{}: {} fits it better than {}", game.id, better->Reference(), game.runner_ref);
    game.runner_ref = better->Reference();
    [[maybe_unused]] auto _ =
        s.games.Update(game.id, [&](model::Game& g) { g.runner_ref = better->Reference(); });
  }
  auto resolved = program && program->native
                      ? Result<runner::RunnerRegistry::Resolved>(
                            runner::RunnerRegistry::Resolved{registry.FindByKind("native"), {}})
                      : registry.Resolve(registry.ResolveRef(game), &game);
  if (!resolved) return std::unexpected(resolved.error());
  // A Steam game launched directly runs in Steam's prefix, with the Proton build picked for it.
  if (resolved->runner->kind() == "steam") {
    const std::string picked = config::Resolver(s.config, game.overrides).GetString("steam.proton");
    if (!picked.empty()) {
      auto proton = registry.Resolve(picked, &game);
      if (!proton) return std::unexpected(proton.error());
      resolved->build = proton->build;
    }
  }

  model::Game target = game;
  const bool windows_path = program && program->exe_path.size() > 1 && program->exe_path[1] == ':';
  if (program) {
    // Wine would start and fail out of sight, so a program that isn't there is refused here.
    const std::filesystem::path full = std::filesystem::path(game.install_path) / program->exe_path;
    if (std::error_code ec; !windows_path && !std::filesystem::is_regular_file(full, ec)) {
      const bool exists = std::filesystem::exists(full, ec);
      return Err(codes::kProgramMissing,
                 std::format("\"{}\" {}", full.string(), exists ? "isn't a file" : "doesn't exist"),
                 "Check the file is still there, or pick it again.");
    }
    target.exe_path = program->exe_path;
    target.args = program->args;
    target.working_dir.clear();
  }
  // In the game's own arguments, so each runner quotes them the same way.
  if (!extras.args.empty()) {
    target.args += (target.args.empty() ? "" : " ") + strings::JoinArgs(extras.args);
  }
  // A free game's packages removed since its install would fail with a bare loader error.
  if (game.source == "free") {
    freegames::RememberPackages(game);
    if (auto ready = system::RequireFeature("free:" + game.source_ref, game.name); !ready)
      return std::unexpected(ready.error());
  }
  auto command = resolved->runner->BuildCommand(target, resolved->build);
  if (!command) return std::unexpected(command.error());
  for (const auto& [name, value] : extras.env) command->env.try_emplace(name, value);
  // Proton's default verb waits for everything in the prefix to exit, so a program beside the game
  // or its launcher wouldn't start until they closed.
  if (program && !program->as_game && !program->native)
    command->env.try_emplace("PROTON_VERB", "run");
  // A C: path starts in its own folder inside the prefix; other drives map elsewhere.
  if (program && windows_path &&
      std::tolower(static_cast<unsigned char>(program->exe_path[0])) == 'c' &&
      !game.data_dir.empty()) {
    std::string dir = program->exe_path.substr(2);
    std::ranges::replace(dir, '\\', '/');
    command->cwd = (library::PrefixRoot(game.data_dir) / "drive_c" /
                    std::filesystem::path(dir).relative_path().parent_path())
                       .lexically_normal();
  }
  // Otherwise the spawned child's chdir fails and it exits 127 before anything is logged.
  if (std::error_code ec;
      !command->cwd.empty() && !std::filesystem::is_directory(command->cwd, ec)) {
    return Err(
        codes::kWorkingDirMissing,
        std::format("the folder the game starts in, \"{}\", doesn't exist", command->cwd.string()),
        "Check the game's folder is still there, or choose its executable again.",
        Fix::Game(game.id, "exe"));
  }
  if (program && !program->as_game) return command;

  const config::Resolver resolver(s.config, game.overrides);
  const std::vector<std::string> wrappers = resolver.GetStringArray("command_wrappers");
  if (auto checked = CheckCommandWrappers(wrappers); !checked)
    return std::unexpected(checked.error());
  ApplyGameEnv(*command, resolver, s.config, game, resolved->runner->kind() == "proton");
  if (resolved->runner->kind() == "proton") {
    auto runtimes = runner::AntiCheatRuntimeEnv(s.config, game);
    if (!runtimes) {
      return Err("anticheat_runtime_unavailable",
                 std::format("couldn't get the anti-cheat runtime this game needs: {}",
                             runtimes.error().message),
                 "Check the internet connection, or turn off Anti-cheat support outside Steam in "
                 "Settings to start it without one.");
    }
    for (const auto& [name, value] : *runtimes) command->env.try_emplace(name, value);
    if (!resolver.GetBool("launch.nvapi")) command->env.try_emplace("PROTON_DISABLE_NVAPI", "1");
    if (resolver.GetBool("launch.hide_nvidia"))
      command->env.try_emplace("PROTON_HIDE_NVIDIA_GPU", "1");
    if (resolver.GetBool("launch.proton_wayland")) {
      if (const auto display = runner::WaylandDisplay()) {
        command->env.try_emplace("PROTON_ENABLE_WAYLAND", "1");
        command->env.try_emplace("WAYLAND_DISPLAY", *display);  // Proton's driver needs it
      }
    }
  }
  if (resolved->runner->kind() == "proton" && resolver.GetBool("launch.proton_log")) {
    const std::filesystem::path logs = proc::ProtonLogDir(s.games.Dir(), game.id);
    std::error_code ec;
    std::filesystem::create_directories(logs, ec);
    command->env["PROTON_LOG"] = "1";
    command->env["PROTON_LOG_DIR"] = logs.string();
  }
  // Inside the command wrappers, around the game.
  if (auto wrapped = ApplyGamescope(*command, resolver); !wrapped)
    return std::unexpected(wrapped.error());
  ApplyCommandWrappers(*command, wrappers);
  return command;
}

// One of the game's launch options as a program to run: in its prefix for a Windows game, unless
// it's native.
RunProgram OptionProgram(const model::Game& game, const library::LaunchOption& option) {
  const bool native = option.native || game.platform != model::Platform::Windows;
  std::vector<std::string> args = strings::SplitArgs(option.args);
  for (std::string& arg : args) arg = library::FillLaunchPlaceholders(arg, game, !native);
  return {.exe_path = library::FillLaunchPlaceholders(option.exe, game, false),
          .args = strings::JoinArgs(args),
          .native = native,
          .as_game = option.mode == library::LaunchMode::Play};
}

// Where an option's program is on disk, or nullopt for one given as a Windows path.
std::optional<std::filesystem::path> OptionFile(const model::Game& game,
                                                const library::LaunchOption& option) {
  const std::string exe = library::FillLaunchPlaceholders(option.exe, game, false);
  if (exe.size() > 1 && exe[1] == ':') return std::nullopt;
  return std::filesystem::path(game.install_path) / exe;
}

// Installs the update an option's program downloaded but couldn't install itself, waiting for it.
void ApplySelfUpdate(Services& s, model::Game& game, const std::filesystem::path& package) {
  const std::filesystem::path root = package.parent_path().parent_path();
  std::string windows = "Z:" + package.string();
  std::ranges::replace(windows, '/', '\\');
  auto command = PrepareCommand(
      s, game,
      RunProgram{.exe_path = (root / "Update.exe").string(),
                 .args = strings::JoinArgs({"--silent", "apply", "--package", windows}),
                 .as_game = false});
  auto ran = command ? runner::RunAndWait(*command)
                     : Result<runner::ExecResult>(std::unexpected(command.error()));
  if (!ran || ran->exit_code != 0) {
    log::Warn("couldn't install the update {} downloaded: {}", root.filename().string(),
              ran ? ran->output : ran.error().message);
  } else {
    log::Info("installed {}", package.filename().string());
  }
}

// Starts a launch option detached, with its output in the game's log: an alongside one in the
// systemd scope `unit`, a tool (no `unit`) as one of the game's open tools.
Result<void> SpawnOption(Services& s, model::Game& game, const library::LaunchOption& option,
                         const std::string& unit, proc::ProcessSupervisor::ToolExit exited = {}) {
  if (const auto file = OptionFile(game, option); file && !option.native) {
    if (const auto package = library::PendingSelfUpdate(*file)) ApplySelfUpdate(s, game, *package);
  }
  auto command = PrepareCommand(s, game, OptionProgram(game, option));
  if (!command) return std::unexpected(command.error());
  if (!unit.empty()) {
    command->argv.insert(
        command->argv.begin(),
        {"systemd-run", "--user", "--scope", "--quiet", "--collect", "--unit", unit,
         "--description", std::format("Mira: {} with {}", option.name, game.name), "--"});
  }
  const std::filesystem::path log = proc::GameLogPath(s.games.Dir(), game.id);
  std::error_code ec;
  std::filesystem::create_directories(log.parent_path(), ec);
  const int log_fd = ::open(log.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
  auto spawned = unit.empty()
                     ? s.supervisor.StartTool(game.id, {.id = option.id, .name = option.name},
                                              *command, log_fd, std::move(exited))
                     : runner::SpawnReaped(*command, log_fd);
  if (log_fd >= 0) ::close(log_fd);
  if (!spawned) return std::unexpected(spawned.error());
  return {};
}

// Starts the game's alongside options once it's tracked; each is stopped when the game exits.
void StartAlongside(Services& s, model::Game game) {
  for (const library::LaunchOption& option : library::LaunchOptions(game)) {
    if (option.mode != library::LaunchMode::Alongside) continue;
    const std::string unit = s.supervisor.CompanionUnit(game.id, option.id);
    if (unit.empty()) return;
    auto start = [&s, game, option, unit]() mutable {
      if (auto started = SpawnOption(s, game, option, unit); !started) {
        log::Warn("couldn't start {} with {}: {}", option.name, game.id, started.error().message);
      }
    };
    // Installing an update takes a while, and the launch's reply waits for this.
    const auto file = OptionFile(game, option);
    if (file && !option.native && library::PendingSelfUpdate(*file)) {
      s.operations.Post(start);
    } else {
      start();
    }
  }
}

// What the game's store adds to this launch; nothing when it adds nothing or can't say.
library::LaunchExtras StoreExtras(Services& s, const model::Game& game, bool sign_in) {
  const library::ILibrarySource* source = library::FindSource(game.source);
  if (source == nullptr) return {};
  auto extras = source->BeforeLaunch(s.config, game, sign_in);
  if (!extras) {
    log::Warn("starting {} without {}'s launch parameters: {}", game.id, game.source,
              extras.error().message);
    if (extras.error().code == "not_authenticated") {
      s.events.PublishNotification(
          model::NotifyLevel::Warning,
          std::format("{} started without signing in to {}; it may not work online.", game.name,
                      game.source),
          api::FailedEvent({{"id", game.id}}, extras.error()));
    }
    return {};
  }
  return std::move(*extras);
}

// For a launch refused before the game started: the files the store wrote for it.
void DiscardExtras(const library::LaunchExtras& extras) {
  std::error_code ec;
  for (const std::filesystem::path& file : extras.remove_after_exit)
    std::filesystem::remove(file, ec);
}

// Starts `command` under mira-run in its own systemd scope and tracks its session.
// Sends the response: an error, or "running".
// A launch reply, with a `warning` when the game's anti-cheat doesn't run on Linux.
json WithAntiCheatWarning(Services& s, const model::Game& game, json reply) {
  const auto anticheat = runner::FindAntiCheat(s.config, game);
  if (!anticheat || !anticheat->Blocks()) return reply;
  std::string names;
  for (const std::string& name : anticheat->anticheats) names += (names.empty() ? "" : ", ") + name;
  if (names.empty()) names = "its anti-cheat";
  reply["warning"] =
      std::format("{} may not work online: {} doesn't run on Linux ({})", game.name, names,
                  anticheat->status == "Denied" ? "the developer refuses" : "not enabled for it");
  return reply;
}

void LaunchUnderWrapper(Services& s, httplib::Response& res, const model::Game& game,
                        const Command& command, const std::string& pre_script,
                        const std::string& post_script, const library::LaunchExtras& extras = {},
                        bool streamed = false) {
  // A start that fails leaves no store files behind; a tracked one removes them at exit.
  struct Leftovers {
    std::vector<std::filesystem::path> files;
    ~Leftovers() {
      std::error_code ec;
      for (const std::filesystem::path& file : files) std::filesystem::remove(file, ec);
    }
  } leftovers{extras.remove_after_exit};
  // Before the game, which looks for it as it starts; stopped again if the game doesn't start.
  struct Shared {
    Services& s;
    const model::Game& game;
    bool started = false;
    bool tracked = false;
    ~Shared() {
      if (started && !tracked) s.StopSharedIfIdle(game.id);
    }
  } shared{s, game};
  if (extras.shared) {
    s.StartShared(game, *extras.shared);
    shared.started = true;
  }
  const config::Resolver resolver(s.config, game.overrides);
  // The monitor in the game's HDR and resolution before it starts, put back if it doesn't.
  // A stream's picture is Moonlight's to set.
  if (!streamed) {
    if (const std::string said = s.display.Start(game.id, resolver.GetBool("display.hdr"),
                                                 resolver.GetString("display.resolution"));
        !said.empty()) {
      log::Warn("{}: {}", game.id, said);
    }
  }
  struct Display {
    Services& s;
    const std::string& id;
    bool tracked = false;
    ~Display() {
      if (!tracked) s.display.Stop(id);
    }
  } display{s, game.id};
  // mira-run owns the session so it survives mirad dying.
  const auto mira_run = runner::ResolveSiblingBinary(runner::OwnBinaryDir(), "mira-run");
  if (!mira_run) {
    return SendError(res, 500, "mira_run_missing",
                     "mira-run wasn't found next to mirad or on PATH");
  }

  const auto systemd_run = runner::FindOnPath("systemd-run");
  if (!systemd_run) {
    return SendError(res, 500, "systemd_missing",
                     "launching games needs systemd (systemd-run wasn't found)");
  }

  const int pre_timeout_s = static_cast<int>(resolver.GetInt("launch.pre_timeout_s"));
  const std::filesystem::path log_file = proc::GameLogPath(s.games.Dir(), game.id);
  Command wrapped;
  wrapped.env = command.env;
  wrapped.cwd = command.cwd;
  wrapped.argv = {*mira_run,
                  "--game-id",
                  game.id,
                  "--database",
                  s.games.File().string(),
                  "--log-file",
                  log_file.string(),
                  "--log-max-mb",
                  std::to_string(resolver.GetInt("launch.log_max_mb")),
                  "--status-fd",
                  "3",
                  "--pre-timeout",
                  std::to_string(pre_timeout_s),
                  "--post-timeout",
                  std::to_string(resolver.GetInt("launch.post_timeout_s"))};
  if (!pre_script.empty()) {
    wrapped.argv.push_back("--pre");
    wrapped.argv.push_back(pre_script);
  }
  if (!post_script.empty()) {
    wrapped.argv.push_back("--post");
    wrapped.argv.push_back(post_script);
  }
  if (!streamed && resolver.GetBool("launch.gamemode")) wrapped.argv.push_back("--gamemode");
  for (const std::string& prefix : extras.redact) {
    wrapped.argv.push_back("--redact");
    wrapped.argv.push_back(prefix);
  }
  wrapped.argv.push_back("--");
  wrapped.argv.insert(wrapped.argv.end(), command.argv.begin(), command.argv.end());
  wrapped.argv.insert(wrapped.argv.begin(),
                      {*systemd_run, "--user", "--scope", "--quiet", "--collect", "-p",
                       "Delegate=yes", "--description", "Mira: " + game.name, "--"});

  int status_fd = -1;
  auto wrapper_pid = runner::SpawnDetachedWithStatus(wrapped, status_fd);
  if (!wrapper_pid) return SendError(res, 500, wrapper_pid.error());

  const WrapperStatus status = ReadWrapperStatus(status_fd, pre_timeout_s + 10);
  ::close(status_fd);
  // Any status but "ok" means mira-run is exiting (or hung, on a read timeout): reap it here,
  // since no watcher will.
  if (!status.ok) {
    if (status.read_timed_out) ::kill(*wrapper_pid, SIGKILL);
    ::waitpid(*wrapper_pid, nullptr, 0);
  }

  if (status.read_timed_out) {
    return SendError(res, 500, "wrapper_unresponsive", "mira-run did not respond in time");
  }
  if (status.code == "pre_failed") {
    return SendError(res, 409,
                     Error{"pre_launch_failed", "the pre-launch script failed: " + status.detail,
                           "Its output is in the game's log.", Fix::Game(game.id, "log")});
  }
  if (status.code == codes::kExecFailed) {
    return SendError(res, 409,
                     Error{"exec_failed", status.detail,
                           "Check the executable and its permissions.", Fix::Game(game.id, "exe")});
  }
  if (status.code == "no_status") {
    return SendError(res, 500,
                     Error{"cgroup_unavailable",
                           "systemd-run couldn't start the game in its own scope",
                           "Mira needs a systemd user session to track games.",
                           {}});
  }
  if (status.code == "no_cgroup") {
    return SendError(res, 500,
                     Error{"cgroup_unavailable",
                           status.detail,
                           "Mira needs a systemd user session to track games.",
                           {}});
  }
  if (status.code == "pre_timeout") {
    return SendError(
        res, 409,
        Error{"pre_launch_timeout",
              std::format("the pre-launch script didn't finish within {}s", pre_timeout_s),
              "Make the script finish sooner, or allow it more time.",
              Fix::Setting("launch.pre_timeout_s")});
  }
  if (!status.ok) {
    return SendError(res, 500, "wrapper_failed",
                     std::format("unexpected mira-run status: {}", status.code));
  }

  std::int64_t session_started_at = 0;
  if (std::from_chars(status.detail.data(), status.detail.data() + status.detail.size(),
                      session_started_at)
          .ec != std::errc()) {
    return SendError(res, 500, "wrapper_failed",
                     std::format("mira-run sent no session start: {}", status.detail));
  }
  // Before tracking starts, so a game that exits at once still finds them.
  s.RemoveAfterExit(game.id, std::exchange(leftovers.files, {}));
  s.NoteStreamed(game.id, streamed);
  if (auto launched = s.supervisor.LaunchWrapped(game, *wrapper_pid, session_started_at);
      !launched) {
    s.NoteStreamed(game.id, false);  // no exit will
    return SendError(res, 409, launched.error());
  }
  shared.tracked = true;
  display.tracked = true;
  // always true: Mira spawned it
  const json reply = {{"status", "running"}, {"tracked", true}};
  SendJson(res, streamed ? reply : WithAntiCheatWarning(s, game, reply));
}

// Plays the game from the stream server. Nothing of the copy here is touched: no saves, scripts or
// runner.
void Stream(Services& s, httplib::Response& res, const model::Game& game) {
  const auto app = s.server_games.AppFor(s.config, game);
  if (!app) {
    if (s.config.GetString("stream.server").empty())
      return SendError(res, 409, stream::StreamCommand(s.config, "").error());
    return SendError(
        res, 409,
        Error{"not_on_stream_server",
              std::format("\"{}\" isn't among the streaming computer's games", game.name),
              "Turn on streaming in Mira there, or set the name it has there on this game's card.",
              Fix::Setting("stream.server")});
  }
  const auto reservation = s.supervisor.Reserve(game.id);
  if (!reservation) {
    const std::string busy = s.supervisor.ReservedFor(game.id);
    if (!busy.empty() && busy != "launched")
      return SendError(res, 409, GameBusyError(game.id, busy));
    return SendError(res, 409, codes::kAlreadyRunning,
                     std::format("\"{}\" is already running", game.id));
  }
  s.TakeLaunchStop(game.id);  // one meant for an earlier launch
  auto command = stream::StreamCommand(s.config, *app);
  if (!command) return SendError(res, 409, command.error());
  if (s.TakeLaunchStop(game.id))
    return SendError(res, 409, "launch_stopped",
                     std::format("{} was stopped before it started", game.name));
  LaunchUnderWrapper(s, res, game, *command, "", "", {}, /*streamed=*/true);
}

}  // namespace

void RegisterLaunchRoutes(Router& http, Services& s) {
  // --- launching ------------------------------------------------------------

  http.Post(R"(/v1/games/([^/]+)/launch)", [&s](const Request& req, Response& res) {
    auto game = s.games.Find(req.matches[1]);
    if (!game) return SendError(res, 404, codes::kGameNotFound, "no such game");
    const json asked = req.body.empty() ? json::object() : json::parse(req.body, nullptr, false);
    const std::string where = core::JsonString(asked, "where");
    if (asked.is_object() && asked.contains("where") && where != "here" && where != "stream")
      return SendError(res, 400, "invalid_body", R"("where" must be "here" or "stream")");
    if (stream::OnlyOnServer(*game)) {
      // A server asked to play a game it doesn't have never streams it on from another.
      if (where == "here")
        return SendError(res, 409, "not_installed",
                         std::format("\"{}\" isn't installed on this computer", game->name));
      return Stream(s, res, *game);
    }
    const bool last = config::Resolver(s.config, game->overrides).GetBool("stream.play");
    if (where == "stream" || (where.empty() && !asked.contains("option") &&
                              !asked.contains("files") && s.PlayStreams(*game))) {
      Stream(s, res, *game);
      // With no copy here to play, streaming wasn't a choice between the two.
      if (res.status < 400 && !last && where == "stream" &&
          game->status == model::GameStatus::Ready)
        s.KeepPlayChoice(game->id, true);
      return;
    }
    // Only a choice someone made here counts: not one from a stream (`mira stream-serve`), nor
    // playing here because the server is out of reach.
    if (where == "here" && last && !core::JsonBool(asked, "served") && s.server_games.Reachable())
      s.KeepPlayChoice(game->id, false);
    if (model::WaitsFor(*game, model::SetupStep::Failed) &&
        library::RetryBrokenProvisioning(s.config, s.games, s.events, game->id)) {
      game = s.games.Find(game->id);
      if (!game) return SendError(res, 404, codes::kGameNotFound, "no such game");
    }
    // Still broken for want of a runner: that error, with its fix (installing a browser, say).
    if (model::WaitsFor(*game, model::SetupStep::Failed) &&
        model::NeedsRunnerSetup(game->platform)) {
      const runner::RunnerRegistry runners(s.config);
      if (auto resolved = runners.Resolve(runners.ResolveRef(*game)); !resolved)
        return SendError(res, 409, resolved.error());
    }
    if (game->status == model::GameStatus::NotSetUp) {
      return SendError(
          res, 409, "not_set_up",
          !game->last_error.empty() ? game->last_error
          : game->setup == model::SetupStep::Install
              ? std::format("\"{}\" needs installing before it can launch", game->name)
              : std::format("\"{}\" needs setting up before it can launch", game->name));
    }
    if (game->status != model::GameStatus::Ready) {
      return SendError(res, 409, "not_ready",
                       std::format("\"{}\" is {}, not ready to launch", game->id,
                                   model::ToString(game->status)));
    }

    // No program: open its folder.
    if (game->platform == model::Platform::Folder) {
      Command open;
      open.argv = {"xdg-open", game->install_path};
      if (auto spawned = runner::SpawnReaped(open); !spawned)
        return SendError(res, 500, spawned.error());
      [[maybe_unused]] auto _ =
          s.games.Update(game->id, [](model::Game& g) { g.last_played_at = model::NowSeconds(); });
      return SendJson(res, {{"status", "opened"}, {"tracked", false}});
    }

    // Documents to open, as absolute paths: a Microsoft 365 app opened from a file manager.
    const json body = req.body.empty() ? json::object() : json::parse(req.body, nullptr, false);
    const auto files = body.is_object() ? StringList(body, "files") : std::nullopt;
    if (!files || !std::ranges::all_of(
                      *files, [](const std::string& file) { return file.starts_with('/'); })) {
      return SendError(res, 400, "invalid_body",
                       R"(expected no body, or {"files": ["/absolute/path", ...]})");
    }
    if (!files->empty() && !(launchers::ForGame(*game) && game->source == "office")) {
      return SendError(res, 400, "files_unsupported", "only a Microsoft 365 app opens files");
    }
    // One of the game's launch options, or with none named, its default one.
    if (body.contains("option") && !body["option"].is_string()) {
      return SendError(res, 400, "invalid_body", R"("option" must be a launch option's id)");
    }
    const std::string chosen = body.value("option", std::string());
    // How a cloud save conflict is settled for this launch.
    const std::string saves_choice = core::JsonString(body, "saves");
    if (body.contains("saves") &&
        (saves_choice != "keep_local" && saves_choice != "use_cloud" && saves_choice != "skip")) {
      return SendError(res, 400, "invalid_body",
                       R"("saves" must be "keep_local", "use_cloud" or "skip")");
    }
    // With use_cloud, the device whose saves to take when several saved apart.
    const std::string saves_leaf = core::JsonString(body, "saves_leaf");
    std::optional<library::LaunchOption> option =
        chosen.empty() ? library::DefaultLaunch(*game) : library::FindLaunchOption(*game, chosen);
    if (!chosen.empty() && chosen != library::kGameLaunch && !option) {
      return SendError(res, 404, "launch_option_not_found",
                       std::format("\"{}\" has no launch option \"{}\"", game->id, chosen));
    }
    if (option && option->mode == library::LaunchMode::Alongside) {
      return SendError(res, 400, "alongside_option",
                       std::format("{} only runs beside the game", option->name));
    }
    if (option && option->mode == library::LaunchMode::Tool) {
      // Not while the game's files change: a move, or a mod manager being removed.
      if (const std::string busy = s.supervisor.ReservedFor(game->id); !busy.empty())
        return SendError(res, 409, GameBusyError(game->id, busy));
      if (auto opened = SpawnOption(s, *game, *option, ""); !opened) {
        const bool no_scope = opened.error().code == "cgroup_unavailable";  // as for a game
        return SendError(res, no_scope ? 500 : PrepareStatus(opened.error()), opened.error());
      }
      return SendJson(res, {{"status", "opened"}, {"tracked", false}});
    }

    // An app that's already open is handed the documents anyway; the running one stays tracked.
    // Played again right after exiting: its saves are backed up and synced first, which
    // game.saves_activity tells clients.
    const Services::SavesWait waited = s.WaitForSavesWork(game->id);
    if (waited == Services::SavesWait::kStopping)
      return SendError(res, 503, "shutting_down", "mirad is stopping");
    const auto reservation = s.supervisor.Reserve(game->id);
    if (!reservation) {
      // Being moved or deleted, or a launch already under way.
      const std::string busy = s.supervisor.ReservedFor(game->id);
      if (!busy.empty() && busy != "launched")
        return SendError(res, 409, GameBusyError(game->id, busy));
    }
    if (!reservation && files->empty()) {
      return SendError(res, 409, codes::kAlreadyRunning,
                       std::format("\"{}\" is already running", game->id));
    }
    // Its installer, or apps being added, run in the prefix that starting it would end.
    if (const launchers::Launcher* launcher = launchers::ForGame(*game);
        launcher && s.jobs.RunningFor(launcher->id))
      return SendError(res, 409, "install_running",
                       std::format("{} is still being set up", launcher->name));
    if (reservation) {
      s.TakeLaunchStop(game->id);  // one meant for an earlier launch
      // The last session's saves are still uploading: they're the newest, so there's nothing to
      // fetch first.
      if (waited == Services::SavesWait::kUploading)
        log::Info("starting {} while its saves from the last session upload", game->id);
      if (auto ready = s.SavesBeforeLaunch(
              *game, waited == Services::SavesWait::kUploading ? "skip" : saves_choice, saves_leaf);
          !ready)
        return SendError(res, 409, ready.error());
      if (s.TakeLaunchStop(game->id))
        return SendError(res, 409, "launch_stopped",
                         std::format("{} was stopped before it started", game->name));
    }

    if (const launchers::Launcher* launcher = launchers::ForGame(*game);
        reservation && launcher && launcher->services_outlive_app && !game->data_dir.empty() &&
        std::ranges::none_of(s.games.All(), [&](const model::Game& other) {
          return other.data_dir == game->data_dir && s.supervisor.IsRunning(other.id);
        })) {
      launchers::EndPrefixSession(game->data_dir, true);
    }

    const config::Resolver resolver(s.config, game->overrides);
    const library::LaunchScripts scripts =
        library::ResolveLaunchScripts(s.config, resolver, s.runtime_dir, game->install_path);
    const std::string& pre_script = scripts.pre;
    if (game->platform == model::Platform::Windows &&
        resolver.GetBool("launch.follow_system_theme") && !game->runner_ref.starts_with("steam:")) {
      if (auto synced = runner::SyncWindowsTheme(runner::RunnerRegistry(s.config), *game);
          !synced) {
        log::Warn("couldn't set {}'s Windows theme: {}", game->id, synced.error().message);
      }
    }
    const std::string& post_script = scripts.post;
    const std::int64_t post_timeout_s = resolver.GetInt("launch.post_timeout_s");

    // A play option replaces how the game starts, whatever its source, and is tracked as the game.
    if (option) {
      const library::LaunchExtras extras = StoreExtras(s, *game, library::SignsIn(*game, *option));
      auto command = PrepareCommand(s, *game, OptionProgram(*game, *option), extras);
      if (!command) {
        DiscardExtras(extras);
        return SendError(res, PrepareStatus(command.error()), command.error());
      }
      LaunchUnderWrapper(s, res, *game, *command, pre_script, post_script, extras);
      return StartAlongside(s, *game);
    }

    // A launcher game is started by its launcher, which keeps running after the
    // game exits; the game's own processes are tracked.
    if (const launchers::Launcher* launcher = launchers::ForGame(*game)) {
      if (launcher->id == "office") {
        if (const auto host = s.games.Find(launchers::GameId(*launcher));
            host && !host->data_dir.empty()) {
          if (auto refreshed = launchers::office::RefreshShims(
                  s.config, runner::RunnerRegistry(s.config), *host);
              !refreshed) {
            log::Warn("couldn't update the Microsoft 365 shims: {}", refreshed.error().message);
          }
        }
      }
      auto command = launchers::BuildCommand(s.config, s.games, *game);
      if (!command) return SendError(res, 409, command.error());
      for (const std::string& file : *files) command->argv.push_back(paths::ZDrivePath(file));
      // A file opened in the already running app is no new launch.
      if (reservation) {
        if (auto ran = RunPreScriptInline(
                pre_script, static_cast<int>(resolver.GetInt("launch.pre_timeout_s")));
            !ran) {
          return SendError(res, 409, ran.error());
        }
      }
      ApplyGameEnv(*command, resolver, s.config, *game, command->env.contains("PROTONPATH"));
      const std::vector<std::string> wrappers = resolver.GetStringArray("command_wrappers");
      if (auto checked = CheckCommandWrappers(wrappers); !checked) {
        if (reservation) RunPostScriptInline(post_script, post_timeout_s);  // its pre script ran
        return SendError(res, 409, checked.error());
      }
      // A new launch only: a file opened in the running app changes nothing around it.
      if (reservation) {
        if (auto wrapped = ApplyGamescope(*command, resolver); !wrapped) {
          RunPostScriptInline(post_script, post_timeout_s);  // its pre script ran
          return SendError(res, 409, wrapped.error());
        }
        if (resolver.GetBool("launch.gamemode")) {
          if (runner::FindOnPath("gamemoderun"))
            command->argv.insert(command->argv.begin(), "gamemoderun");
          else
            log::Warn("{}: gamemode is on but gamemoderun isn't installed", game->id);
        }
      }
      ApplyCommandWrappers(*command, wrappers);
      // Its output goes to the game's log, where the live log reads it, not to mirad's own stdout.
      const std::filesystem::path launch_log = proc::GameLogPath(s.games.Dir(), game->id);
      std::error_code log_ec;
      std::filesystem::create_directories(launch_log.parent_path(), log_ec);
      const int log_fd = ::open(launch_log.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
      // Tracked by path, not waited on: reaped, or its zombie keeps it looking alive.
      auto spawned = runner::SpawnReaped(*command, log_fd);
      if (log_fd >= 0) ::close(log_fd);
      if (!spawned) {
        if (reservation) RunPostScriptInline(post_script, post_timeout_s);  // its pre script ran
        return SendError(res, 500, spawned.error());
      }
      [[maybe_unused]] auto _ =
          s.games.Update(game->id, [](model::Game& g) { g.last_played_at = model::NowSeconds(); });
      if (!reservation)
        return SendJson(res, {{"status", "opened_in_running_app"}, {"tracked", false}});
      s.events.Publish("game.launched", {{"id", game->id}, {"via", "launcher"}, {"tracked", true}});
      if (auto started = s.supervisor.TrackLauncherLaunch(
              *game, launchers::TrackedPath(*game), s.config.GetInt("launchers.detect_timeout_s"),
              post_script, post_timeout_s);
          !started) {
        log::Warn("couldn't start tracking {}: {}", game->id, started.error().message);
      }
      StartAlongside(s, *game);
      return SendJson(res, WithAntiCheatWarning(
                               s, *game, {{"status", "launched_via_launcher"}, {"tracked", true}}));
    }

    // Steam games default to a handoff to the Steam client (-applaunch) for overlay, achievements
    // and playtime. Mira can't waitpid() that process; steam.track_process finds it in /proc
    // instead.
    if (game->runner_ref.starts_with("steam:")) {
      if (resolver.GetString("steam.launch_mode") == "steam") {
        const bool track = resolver.GetBool("steam.track_process");
        // Untracked, nothing runs at exit to undo the pre-launch steps, so they don't start either.
        if (auto ran = RunPreScriptInline(
                track ? pre_script
                      : library::OwnScript(resolver.GetString("launch.pre_script"),
                                           game->install_path),
                static_cast<int>(resolver.GetInt("launch.pre_timeout_s")));
            !ran) {
          return SendError(res, 409, ran.error());
        }
        const std::string appid = game->runner_ref.substr(std::string_view("steam:").size());
        Command command;
        // -silent: a Steam that wasn't running starts without opening its window. -applaunch rather
        // than a steam:// URL, which a cold-started client answers by opening its window anyway.
        command.argv = steam::SteamCommand(s.config);
        if (resolver.GetBool("steam.launch_silent")) command.argv.push_back("-silent");
        command.argv.insert(command.argv.end(), {"-applaunch", appid});
        if (auto spawned = runner::SpawnReaped(command); !spawned) {
          if (track) RunPostScriptInline(post_script, post_timeout_s);  // nothing else will
          return SendError(res, 500, spawned.error());
        }
        [[maybe_unused]] auto _ = s.games.Update(
            game->id, [](model::Game& g) { g.last_played_at = model::NowSeconds(); });
        s.events.Publish("game.launched", {{"id", game->id}, {"via", "steam"}, {"tracked", track}});
        if (track) {
          // Never seen starting while Steam sat at its sign-in window: say so.
          auto unseen = [&s, name = game->name] {
            const auto root = steam::FindSteamRoot(s.config);
            if (root && steam::NeedsSignIn(*root))
              s.events.PublishNotification(
                  model::NotifyLevel::Warning,
                  std::format("{} didn't start: Steam needs you to sign in first.", name));
          };
          if (auto started = s.supervisor.TrackSteamLaunch(*game, appid, post_script,
                                                           post_timeout_s, std::move(unseen));
              !started) {
            log::Warn("couldn't start tracking {}: {}", game->id, started.error().message);
          }
          StartAlongside(s, *game);
        }
        return SendJson(res, WithAntiCheatWarning(
                                 s, *game, {{"status", "launched_via_steam"}, {"tracked", track}}));
      }
    }

    const library::LaunchExtras extras = StoreExtras(s, *game, true);
    auto command = PrepareCommand(s, *game, std::nullopt, extras);
    if (!command) {
      DiscardExtras(extras);
      return SendError(res, PrepareStatus(command.error()), command.error());
    }

    LaunchUnderWrapper(s, res, *game, *command, pre_script, post_script, extras);
    StartAlongside(s, *game);
  });

  http.Post(R"(/v1/games/([^/]+)/stop)", [&s](const Request& req, Response& res) {
    // Creative Cloud closes to its tray and leaves services behind, so stopping it ends its whole
    // prefix.
    if (const auto game = s.games.Find(req.matches[1]);
        game && game->source == "launcher" && !game->data_dir.empty()) {
      if (const launchers::Launcher* launcher = launchers::ForGame(*game);
          launcher && launcher->stop_ends_session) {
        launchers::EndPrefixSession(game->data_dir);
        // Its watcher sees it go; one that never found it has nothing to stop.
        [[maybe_unused]] auto _ = s.supervisor.Stop(game->id);
        return SendJson(res, {{"status", "stopping"}});
      }
    }
    std::int64_t timeout_s = 0;
    if (const auto game = s.games.Find(req.matches[1])) {
      if (const emulators::Emulator* emulator = emulators::ForGame(*game))
        timeout_s = emulator->stop_timeout_s;
    }
    if (auto stopped = s.supervisor.Stop(req.matches[1], timeout_s); !stopped) {
      // With the game itself closed, stopping it closes the tools it opened.
      if (stopped.error().code == codes::kNotRunning && s.supervisor.StopTools(req.matches[1]))
        return SendJson(res, {{"status", "stopping"}});
      if (stopped.error().code == codes::kNotRunning && s.StopPendingLaunch(req.matches[1]))
        return SendJson(res, {{"status", "stopping"}});
      // A client that missed the exit gets told it's stopped instead of an error.
      if (stopped.error().code == codes::kNotRunning) {
        if (const auto game = s.games.Find(req.matches[1])) {
          json event = s.Record(*game);
          event["state"] = "idle";
          s.events.Publish("game.state", std::move(event));
          return SendJson(res, {{"status", "not_running"}});
        }
      }
      return SendError(res, 409, stopped.error());
    }
    SendJson(res, {{"status", "stopping"}});
  });

  // A link the desktop hands Mira, such as an Autodesk sign-in's adskidmgr:, opened in the prefix
  // of an app whose launcher takes its scheme: a running one first, else the last played.
  http.Post(R"(/v1/open-url)", [&s](const Request& req, Response& res) {
    const auto body = BodyObject(req, res, R"({"url": "scheme:..."})");
    if (!body) return;
    const std::string url = body->contains("url") && (*body)["url"].is_string()
                                ? (*body)["url"].get<std::string>()
                                : "";
    const size_t colon = url.find(':');
    if (colon == std::string::npos || colon == 0)
      return SendError(res, 400, "invalid_body", R"(expected {"url": "scheme:..."})");
    const std::string scheme = strings::ToLower(url.substr(0, colon));

    const auto rank = [&](const model::Game& game) {
      return std::pair{s.supervisor.IsRunning(game.id), game.last_played_at.value_or(0)};
    };
    std::optional<model::Game> chosen;
    for (const model::Game& game : s.games.All()) {
      const launchers::Launcher* launcher = launchers::ForGame(game);
      if (!launcher || !std::ranges::contains(launcher->url_schemes, scheme) ||
          game.data_dir.empty() || game.status != model::GameStatus::Ready) {
        continue;
      }
      // Not in a prefix being moved or deleted.
      if (const std::string busy = s.supervisor.ReservedFor(game.id);
          !busy.empty() && busy != "launched")
        continue;
      if (!chosen || rank(game) > rank(*chosen)) chosen = game;
    }
    if (!chosen)
      return SendError(res, 404, "no_app_for_url",
                       std::format("no installed app opens {}: links", scheme));

    std::vector<std::string> argv;
    const std::filesystem::path dir = chosen->data_dir;
    for (const auto& reg : {dir / "user.reg", dir / "system.reg", dir / "pfx" / "user.reg",
                            dir / "pfx" / "system.reg"}) {
      if (argv = launchers::UrlCommand(files::ReadFile(reg).value_or(""), scheme, url);
          !argv.empty())
        break;
    }
    if (argv.empty()) {
      return SendError(
          res, 404, "no_url_handler",
          std::format("{} has nothing registered for {}: links", chosen->name, scheme));
    }
    // It may run as long as the program it starts.
    std::thread([&config = s.config, game = *chosen, argv] {
      Guarded("opening a link", [&] {
        if (auto ran = runner::RunWine(runner::RunnerRegistry(config), game, argv); !ran)
          log::Warn("couldn't open a link in {}: {}", game.id, ran.error().message);
      });
    }).detach();
    SendJson(res, {{"status", "opened"}, {"game_id", chosen->id}});
  });

  http.Post(R"(/v1/games/([^/]+)/run)", [&s](const Request& req, Response& res) {
    auto game = s.games.Find(req.matches[1]);
    if (!game) return SendError(res, 404, codes::kGameNotFound, "no such game");

    const auto body = BodyObject(req, res, R"({"exe_path": "...", "args": "..."})");
    if (!body) return;
    if (!body->contains("exe_path") || !(*body)["exe_path"].is_string()) {
      return SendError(res, 400, "invalid_body", R"(expected {"exe_path": "...", "args": "..."})");
    }
    const std::string exe_path = (*body)["exe_path"];
    const std::string args = body->value("args", std::string());

    // Not while the game's files change, as for a tool.
    if (const std::string busy = s.supervisor.ReservedFor(game->id); !busy.empty())
      return SendError(res, 409, GameBusyError(game->id, busy));

    // A game with no usable prefix yet gets one now.
    std::error_code ec;
    const bool had_prefix =
        game->platform == model::Platform::Windows && !game->data_dir.empty() &&
        std::filesystem::exists(library::PrefixRoot(game->data_dir) / "drive_c", ec);
    const bool needs_provisioning = game->platform == model::Platform::Windows && !had_prefix;
    if (needs_provisioning) {
      const runner::RunnerRegistry provisioner(s.config);
      const model::Game provisioned = provisioner.ProvisionGame(*game);
      auto saved = s.games.Update(game->id, [&](model::Game& g) {
        runner::TakeRunner(g, provisioned);
        if (provisioned.status == model::GameStatus::NotSetUp) {
          // One that waits for the user still does.
          if (g.status != model::GameStatus::NotSetUp) {
            g.status = model::GameStatus::NotSetUp;
            g.setup = model::SetupStep::Failed;
          }
          g.last_error = provisioned.last_error;
        } else {
          g.last_error.clear();
        }
      });
      if (!saved) return SendStoreError(res, saved.error());
      game = *saved;
      if (provisioned.status == model::GameStatus::NotSetUp) {
        return SendError(res, 409,
                         Error{"provision_failed",
                               "couldn't set up this game's Wine prefix: " + game->last_error,
                               "The runner may be broken. Try a different one.", Fix::Runners()});
      }
    }

    // Opened as a tool: not a play session. What it installs is offered as launch options once it
    // exits, only in a prefix it had, since a new one's own Program Files would all look new.
    const std::string name = std::filesystem::path(exe_path).filename().string();
    const library::LaunchOption program{.id = "run",
                                        .name = name,
                                        .mode = library::LaunchMode::Tool,
                                        .exe = exe_path,
                                        .args = args,
                                        .sign_in = std::nullopt};
    proc::ProcessSupervisor::ToolExit exited{.program = name, .call = {}};
    if (had_prefix) {
      exited.call = [&s, id = game->id, name,
                     before = library::ProgramFolders(s.config, game->data_dir)] {
        s.OfferNewPrograms(id, name, before);
      };
    }
    if (auto opened = SpawnOption(s, *game, program, "", std::move(exited)); !opened) {
      const bool no_scope = opened.error().code == "cgroup_unavailable";
      return SendError(res, no_scope ? 500 : PrepareStatus(opened.error()), opened.error());
    }
    SendJson(res, {{"status", "opened"}, {"tracked", false}});
  });

  // Describes a game's installer, or the file at ?path=.
  http.Get(R"(/v1/games/([^/]+)/installer)", [&s](const Request& req, Response& res) {
    auto game = s.games.Find(req.matches[1]);
    if (!game) return SendError(res, 404, codes::kGameNotFound, "no such game");
    if (req.has_param("path")) game->exe_path = req.get_param_value("path");
    const auto info = library::DescribeInstaller(s.config, *game);
    if (!info) return SendError(res, 404, info.error());
    json targets = json::array();
    for (const auto& target : info->targets)
      targets.push_back({{"path", target.root.string()}, {"free_bytes", target.free_bytes}});
    SendJson(res, {{"path", info->path.string()},
                   {"size_bytes", info->size_bytes},
                   {"estimated_install_bytes",
                    library::EstimatedInstallBytes(s.games.Metadata().Read(game->id))},
                   {"format", library::ToString(info->format)},
                   {"silent", info->silent},
                   {"silent_args", info->silent_args},
                   {"targets", targets}});
  });

  http.Get(R"(/v1/games/([^/]+)/install/progress)", [&s](const Request& req, Response& res) {
    const std::string id = req.matches[1];
    if (!s.games.Contains(id)) return SendError(res, 404, codes::kGameNotFound, "no such game");
    SendJson(res, OperationJson(library::InstallOperation(id)));
  });

  http.Post(R"(/v1/games/([^/]+)/install)", [&s](const Request& req, Response& res) {
    const auto game = s.games.Find(req.matches[1]);
    if (!game) return SendError(res, 404, codes::kGameNotFound, "no such game");
    const json body = json::parse(req.body.empty() ? "{}" : req.body, nullptr, false);
    if (body.is_discarded() || !body.is_object())
      return SendError(res, 400, "invalid_body", "expected a JSON object");
    const bool interactive = body.value("interactive", false);
    std::optional<std::filesystem::path> installer;
    if (body.contains("installer")) {
      if (!body["installer"].is_string())
        return SendError(res, 400, "invalid_body", "installer must be a string");
      installer = std::filesystem::path(game->install_path) / body["installer"].get<std::string>();
      if (!paths::IsWithin(*installer, {std::filesystem::path(game->install_path)})) {
        return SendError(res, 400, "invalid_body", "installer must be inside the game's folder");
      }
      std::error_code ec;
      if (!std::filesystem::is_regular_file(*installer, ec)) {
        return SendError(res, 404,
                         Error{"installer_missing",
                               std::format("there's no installer at {}", installer->string()),
                               "Pick the installer again."});
      }
    }
    std::optional<std::filesystem::path> target;
    const std::vector<std::filesystem::path> roots = config::LibraryRoots(s.config);
    if (!body.contains("target")) {
      // A disc or a mounted image is full or read-only: the first root unless one is picked.
      if (!roots.empty() && !paths::IsWithin(game->install_path, roots, /*allow_equal=*/true))
        target = roots.front();
    } else {
      const auto it =
          body["target"].is_string()
              ? std::ranges::find(roots, paths::Expand(body["target"].get<std::string>()))
              : roots.end();
      if (it == roots.end())
        return SendError(res, 400, "invalid_body", "target must be one of the library folders");
      target = *it;
    }
    const bool installable = model::WaitsFor(*game, model::SetupStep::Install) ||
                             (installer && game->status == model::GameStatus::NotSetUp);
    if (!installable)
      return SendError(res, 409, "no_installer", "game isn't waiting on an installer");
    if (!library::BeginInstall(game->id)) {
      return SendError(res, 409, "install_running", "an install is already running for this game");
    }

    const std::string job =
        s.QueueInstall(game->id, interactive, installer, target, req.get_param_value("job"));
    SendJson(res, {{"status", "running"}, {"job", job}}, 202);
  });

  // The user's answers for a game that isn't set up: what starts it, its name, which title it is.
  http.Post(R"(/v1/games/([^/]+)/confirm)", [&s](const Request& req, Response& res) {
    const auto game = s.games.Find(req.matches[1]);
    if (!game) return SendError(res, 404, codes::kGameNotFound, "no such game");
    const json body = json::parse(req.body.empty() ? "{}" : req.body, nullptr, false);
    if (body.is_discarded() || !body.is_object())
      return SendError(res, 400, "invalid_body", "expected a JSON object");
    const auto choices = library::ParseSetupChoices(body);
    if (!choices) return SendError(res, 400, choices.error());
    if (game->status != model::GameStatus::NotSetUp)
      return SendError(res, 409, "already_set_up", "the game is already set up");
    if (library::Installing(game->id))
      return SendError(res, 409, "install_running", "its installer is running");
    if (s.supervisor.IsRunning(game->id)) return SendError(res, 409, GameRunningError(game->id));
    model::Game set = *game;
    // Until saved, so no other game takes the prefix it picks.
    auto folders_lock = s.games.LockFolders();
    if (auto done = library::ConfirmSetup(s.config, s.games, set, *choices); !done) {
      Error error = done.error();
      error.fix = Fix::Game(game->id, "exe");
      return SendError(res, 409, std::move(error));
    }
    // Only what confirming changed, so a change made meanwhile stays.
    bool waits = true;
    auto result = s.games.Update(game->id, [&](model::Game& g) {
      waits = g.status == model::GameStatus::NotSetUp;
      if (!waits) return;
      const auto take = [&](auto model::Game::* field) {
        if (set.*field != (*game).*field) g.*field = set.*field;
      };
      take(&model::Game::name);
      take(&model::Game::install_path);
      take(&model::Game::installer_dir);
      take(&model::Game::exe_path);
      take(&model::Game::working_dir);
      take(&model::Game::data_dir);
      take(&model::Game::tags);
      take(&model::Game::overrides);
      g.platform = set.platform;
      g.candidates = set.candidates;
      g.reviewed = set.reviewed;
      g.status = set.status;
      g.setup = set.setup;
      g.last_error.clear();
    });
    folders_lock.unlock();
    if (!result) return SendStoreError(res, result.error());
    if (!waits) return SendError(res, 409, "already_set_up", "the game is already set up");
    s.SyncDesktopEntry(result->id);
    const json record = s.events.Publish("game.updated", s.Record(*result)).payload;
    SendJson(res, record);
    const bool moved = game->install_path != result->install_path;
    if (moved) library::AnnounceInstallerLeftover(s.config, s.events, *result);
    // Its art and store info were looked up by the guess, and its Steam tags wait for this.
    s.fetches.EnqueueNew(s.config, s.events, *result);
    const bool sort = moved || game->tags != result->tags;
    if (result->status == model::GameStatus::SettingUp)
      s.ProvisionLater(*result, sort);  // sorts once its prefix is set up
    else if (sort)
      s.SortByTags({result->id});
  });

  http.Delete(R"(/v1/games/([^/]+)/installer)", [&s](const Request& req, Response& res) {
    const auto game = s.games.Find(req.matches[1]);
    if (!game) return SendError(res, 404, codes::kGameNotFound, "no such game");
    if (s.supervisor.IsRunning(game->id)) return SendError(res, 409, GameRunningError(game->id));
    if (auto deleted = library::DeleteInstallerFolder(s.config, *game, s.games.All()); !deleted) {
      return SendError(res, codes::StatusOf(deleted.error().code, 409), deleted.error());
    }
    auto result = s.games.Update(game->id, [](model::Game& g) { g.installer_dir.clear(); });
    if (!result) return SendStoreError(res, result.error());
    SendJson(res, s.events.Publish("game.updated", s.Record(*result)).payload);
  });

  http.Post(R"(/v1/games/([^/]+)/relocate)", [&s](const Request& req, Response& res) {
    auto game = s.games.Find(req.matches[1]);
    if (!game) return SendError(res, 404, codes::kGameNotFound, "no such game");

    library::RelocateRequest request;
    if (!req.body.empty()) {
      const auto body = BodyObject(req, res, R"({"install_path"?: "...", "data_dir"?: "..."})");
      if (!body) return;
      request.only_given = true;
      if (body->contains("install_path") && (*body)["install_path"].is_string()) {
        request.install_path = std::filesystem::path((*body)["install_path"].get<std::string>());
      }
      if (body->contains("data_dir") && (*body)["data_dir"].is_string()) {
        request.data_dir = std::filesystem::path((*body)["data_dir"].get<std::string>());
      }
    }

    if (s.supervisor.IsRunning(game->id)) return SendError(res, 409, GameRunningError(game->id));

    s.StartJob(req, res, "relocate", game->id, "Moving " + game->name,
               [&s, id = game->id, request](JobRegistry::Progress&) -> Result<json> {
                 auto folders_lock = s.games.LockFolders();
                 // Read again now: the job may have waited behind others while the game was edited
                 // or launched.
                 const auto game = s.games.Find(id);
                 if (!game) return Err(codes::kGameNotFound, "the game was removed");
                 // Held for the whole move, so the game can't launch from half-moved files.
                 const auto claim = s.Claim(id, "moved");
                 if (!claim) return std::unexpected(claim.error());
                 auto relocated = library::Relocate(s.config, *game, request, s.games.All());
                 if (!relocated) return std::unexpected(relocated.error());
                 auto saved = s.games.Update(id, [&](model::Game& g) {
                   g.install_path = relocated->install_path;
                   g.data_dir = relocated->data_dir;
                   // Only what the move changed: a program picked meanwhile stays.
                   if (relocated->exe_path != game->exe_path) g.exe_path = relocated->exe_path;
                   if (relocated->source != game->source) g.source = relocated->source;
                   if (relocated->source_ref != game->source_ref)
                     g.source_ref = relocated->source_ref;
                   g.updated_at = model::NowSeconds();
                 });
                 if (saved)
                   library::PruneEmptyContainers(
                       s.config, library::SortingFolderOf(s.config, *game), s.games.All());
                 else
                   library::UndoRelocate(*game, *relocated);
                 folders_lock.unlock();
                 if (!saved) return std::unexpected(saved.error());
                 s.SyncDesktopEntry(saved->id);
                 // A game sorted by a link needs its link pointed at its new folder.
                 s.SortByTags({saved->id});
                 json record = s.Record(*saved);
                 s.events.Publish("game.updated", record);
                 return record;
               });
  });

  http.Get(R"(/v1/games/([^/]+)/tricks)", [&s](const Request& req, Response& res) {
    const auto game = s.games.Find(req.matches[1]);
    if (!game) return SendError(res, 404, codes::kGameNotFound, "no such game");
    SendJson(res, json{{"installed", runner::InstalledVerbs(*game)}});
  });

  http.Post(R"(/v1/games/([^/]+)/tricks)", [&s](const Request& req, Response& res) {
    auto game = s.games.Find(req.matches[1]);
    if (!game) return SendError(res, 404, codes::kGameNotFound, "no such game");

    const auto body = BodyObject(req, res, R"({"verb": "..."})");
    if (!body) return;
    if (!body->contains("verb") || !(*body)["verb"].is_string() ||
        (*body)["verb"].get<std::string>().empty()) {
      return SendError(res, 400, "invalid_body", R"(expected {"verb": "..."})");
    }
    const std::string verb = (*body)["verb"];
    const std::string id = game->id;

    s.events.Publish("tricks.started", {{"id", id}, {"verb", verb}});
    s.StartJob(
        req, res, "tricks", id, "Running winetricks " + verb,
        [&s, id, verb](JobRegistry::Progress&) -> Result<json> {
          const runner::RunnerRegistry registry(s.config);
          const auto game = s.games.Find(id);
          if (!game) {  // removed while queued
            const Error removed{"game_not_found", "the game was removed", {}, {}};
            s.events.Publish("tricks.failed", FailedEvent({{"id", id}, {"verb", verb}}, removed));
            return std::unexpected(removed);
          }
          if (ThisTaskStop().stop_requested()) {  // mirad stopping
            const Error cancelled{"cancelled", "Cancelled", "", {}};
            s.events.Publish("tricks.failed", FailedEvent({{"id", id}, {"verb", verb}}, cancelled));
            return std::unexpected(cancelled);
          }
          // Its prefix isn't moved, deleted or run in while the verb installs into it.
          const auto claim = s.Claim(id, "set up with winetricks");
          if (!claim) {
            s.events.Publish("tricks.failed",
                             FailedEvent({{"id", id}, {"verb", verb}}, claim.error()));
            return std::unexpected(claim.error());
          }
          if (auto ran = runner::RunTricksVerb(registry, *game, verb); !ran) {
            log::Error("winetricks {} failed for {}: {}", verb, id, ran.error().message);
            s.events.Publish("tricks.failed",
                             FailedEvent({{"id", id}, {"verb", verb}}, ran.error()));
            return std::unexpected(ran.error());
          }
          s.events.Publish("tricks.finished", {{"id", id}, {"verb", verb}});
          return json{{"id", id}, {"verb", verb}};
        },
        &s.tricks,
        [&s, id, verb] {
          s.events.Publish("tricks.failed", FailedEvent({{"id", id}, {"verb", verb}},
                                                        Error{"cancelled", "Cancelled", "", {}}));
        });
  });
}

}  // namespace mira::api
