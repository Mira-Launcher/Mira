// mira: command-line client for mirad.
//
// A pure REST client over the same Unix socket the frontend uses: no direct
// access to settings.toml or the library database, no special privilege.

#include <fcntl.h>
#include <httplib.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <functional>
#include <future>
#include <iostream>
#include <json.hpp>
#include <optional>
#include <string>
#include <thread>
#include <toml.hpp>
#include <vector>

#include "api/ErrorCodes.h"
#include "config/Config.h"
#include "config/Schema.h"
#include "core/Paths.h"
#include "core/Strings.h"
#include "core/TomlJson.h"
#include "setup/Setup.h"
#include "system/Packages.h"

namespace {
using nlohmann::json;

// $MIRA_SOCKET, else the socket_path setting, as the GUI resolves it. Read-only: Config::Load
// would write defaults or quarantine a bad file under the running daemon.
std::filesystem::path ResolveSocketPath() {
  static const std::filesystem::path path = [] {
    if (const char* override_path = std::getenv("MIRA_SOCKET"); override_path && *override_path) {
      return mira::paths::Expand(override_path);
    }
    const auto pointer = mira::config::Schema::Pointer("socket_path");
    json settings = mira::config::Schema::Instance().Defaults();
    if (toml::parse_result parsed = toml::parse_file(mira::paths::SettingsFile().string());
        parsed) {
      const json saved = mira::tomljson::ToJson(parsed.table());
      if (saved.contains(pointer) && saved[pointer].is_string()) settings[pointer] = saved[pointer];
    }
    return mira::paths::Expand(settings[pointer].get<std::string>());
  }();
  return path;
}

// Talks to whatever mirad is running, starting none.
httplib::Client ConnectRunning() {
  httplib::Client client(ResolveSocketPath().string(), 80);
  client.set_address_family(AF_UNIX);
  client.set_connection_timeout(std::chrono::seconds(2));
  return client;
}

pid_t g_started_daemon = 0;

void StopStartedDaemon() {
  if (g_started_daemon <= 0) return;
  // The mirad this command started dies with it, so its jobs (an install, a download) finish first.
  bool told = false;
  // Not forever: a stuck job would keep the command from ever ending.
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::hours(6);
  bool exited = false;
  while (!(exited = ::waitpid(g_started_daemon, nullptr, WNOHANG) != 0) &&
         std::chrono::steady_clock::now() < deadline) {
    const auto res = ConnectRunning().Get("/v1/jobs");
    if (!res || res->status != 200) break;
    const json body = json::parse(res->body, nullptr, false);
    if (!body.is_object() || body.value("running", 0) == 0) break;
    if (!std::exchange(told, true)) std::fprintf(stderr, "waiting for Mira's work to finish...\n");
    std::this_thread::sleep_for(std::chrono::seconds(1));
  }
  // Not once reaped: its pid may belong to another process by now.
  if (!exited) {
    ::kill(g_started_daemon, SIGTERM);
    ::waitpid(g_started_daemon, nullptr, 0);
  }
  g_started_daemon = 0;
}

// Runs `program` beside this binary, else from PATH, with no terminal. `detach` puts it in a
// session of its own, so it outlives this command and a Ctrl-C here.
pid_t Spawn(const std::string& program, std::vector<std::string> args, bool detach) {
  std::error_code ec;
  const std::filesystem::path sibling =
      std::filesystem::read_symlink("/proc/self/exe", ec).parent_path() / program;
  const std::string exe = !ec && std::filesystem::exists(sibling, ec) ? sibling.string() : program;
  const pid_t pid = ::fork();
  if (pid != 0) return pid;
  if (detach) ::setsid();
  if (const int null = ::open("/dev/null", O_RDWR); null >= 0) {
    ::dup2(null, STDIN_FILENO);
    ::dup2(null, STDOUT_FILENO);
    ::dup2(null, STDERR_FILENO);
  }
  std::vector<char*> argv = {const_cast<char*>(exe.c_str())};
  for (std::string& arg : args) argv.push_back(arg.data());
  argv.push_back(nullptr);
  ::execvp(exe.c_str(), argv.data());
  ::_exit(127);
}

// With Mira closed nothing is listening. On a desktop, start Mira hidden in the tray, which
// starts mirad and stays; without one (SSH, a script), start mirad for this command only. A game
// launched either way keeps running, and mira-run records its session itself.
void EnsureDaemon() {
  static bool checked = false;
  if (std::exchange(checked, true) || ConnectRunning().Get("/v1/health")) return;
  const bool desktop =
      std::getenv("WAYLAND_DISPLAY") != nullptr || std::getenv("DISPLAY") != nullptr;
  const pid_t pid =
      desktop ? Spawn("mira-gui", {"--hidden"}, /*detach=*/true)
              : Spawn("mirad", {"--socket", ResolveSocketPath().string()}, /*detach=*/false);
  if (pid < 0) return;
  if (!desktop) {
    g_started_daemon = pid;
    std::atexit(StopStartedDaemon);
  }
  for (int i = 0; i < 150; ++i) {
    if (ConnectRunning().Get("/v1/health")) return;
    // Gone already: the request that follows reports mirad unreachable.
    if (::waitpid(pid, nullptr, WNOHANG) == pid) {
      g_started_daemon = 0;
      return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
}

httplib::Client Connect() {
  EnsureDaemon();
  return ConnectRunning();
}

// The command that does an error's `fix` (docs/api.md), or "" when there isn't one.
std::string FixCommand(const json& fix) {
  const std::string kind = fix.value("kind", std::string());
  const std::string target = fix.value("target", std::string());
  const std::string step = fix.value("step", std::string());
  if (kind == "setting") return std::format("mira config set {} <value>", target);
  if (kind == "runners")
    return target.empty() ? "mira runners catalog" : "mira runners tools install " + target;
  if (kind == "source")
    return step == "install" ? "mira launcher install " + target
                             : std::format("mira store {} {}", target, step);
  if (kind == "game" && step == "exe") return std::format("mira set {} --exe <path>", target);
  if (kind == "game" && step == "data_dir")
    return std::format("mira set {} --data-dir <path>", target);
  if (kind == "game" && step == "saves") return "mira saves " + target;
  return "";
}

// An error response's code, or "".
std::string ErrorCode(const httplib::Result& res) {
  if (!res) return "";
  const json body = json::parse(res->body, nullptr, false);
  const json error = body.is_object() ? body.value("error", json::object()) : json::object();
  return error.is_object() ? error.value("code", std::string()) : "";
}

void PrintError(const httplib::Result& res) {
  if (res) {
    const json body = json::parse(res->body, nullptr, false);
    const json error = body.is_object() ? body.value("error", json::object()) : json::object();
    const std::string message = error.value("message", res->body);
    std::fprintf(stderr, "mira: %s (HTTP %d)\n", message.c_str(), res->status);
    const std::string hint = error.value("hint", std::string());
    const std::string command = error.contains("fix") ? FixCommand(error["fix"]) : std::string();
    if (!hint.empty()) std::fprintf(stderr, "      %s\n", hint.c_str());
    if (!command.empty()) std::fprintf(stderr, "      Try: %s\n", command.c_str());
  } else {
    std::fprintf(
        stderr,
        "mira: cannot reach Mira's background service at %s (%s). Open Mira and try again.\n",
        ResolveSocketPath().string().c_str(), httplib::to_string(res.error()).c_str());
  }
}

bool Ok(const httplib::Result& res) {
  return res && res->status >= 200 && res->status < 300;
}

// A request's JSON body ({} when it has none), or nullopt once why it failed is printed.
std::optional<json> Reply(const httplib::Result& res) {
  if (!Ok(res)) {
    PrintError(res);
    return std::nullopt;
  }
  if (res->body.empty()) return json::object();
  json body = json::parse(res->body, nullptr, false);
  if (body.is_discarded()) {
    std::fputs("mira: unexpected reply from mirad\n", stderr);
    return std::nullopt;
  }
  return body;
}

// Percent-encodes user input for a URL path segment or query value.
std::string Seg(std::string_view text) {
  std::string out;
  for (const unsigned char c : text) {
    if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~')
      out += static_cast<char>(c);
    else
      out += std::format("%{:02X}", c);
  }
  return out;
}

volatile std::sig_atomic_t g_interrupted = 0;

// A long request's reply is 202 {job}: waits for that job (docs/api.md, Jobs)
// and fills `result` with what it returned. Prints why and returns false if
// the request or the job failed.
bool AwaitJob(httplib::Client& client, const httplib::Result& res, json& result,
              const std::function<void(const json& state)>& on_state = {}) {
  if (!Ok(res)) {
    PrintError(res);
    return false;
  }
  const json started = json::parse(res->body, nullptr, false);
  const std::string id = started.is_object() ? started.value("job", std::string()) : std::string();
  if (id.empty()) {
    result = started;
    return true;
  }
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::hours(1);
  g_interrupted = 0;
  const auto previous = std::signal(SIGINT, [](int) { g_interrupted = 1; });
  const auto restore = [&] { std::signal(SIGINT, previous); };
  while (std::chrono::steady_clock::now() < deadline) {
    if (g_interrupted) {
      client.Post("/v1/jobs/" + id + "/cancel", "", "application/json");
      std::fputs("mira: cancelled\n", stderr);
      restore();
      return false;
    }
    auto job = client.Get("/v1/jobs/" + id);
    if (!Ok(job)) {
      PrintError(job);
      restore();
      return false;
    }
    const json state = json::parse(job->body, nullptr, false);
    if (on_state) on_state(state);
    const std::string done = state.value("state", std::string());
    if (done == "finished") {
      result = state.value("result", json::object());
      restore();
      return true;
    }
    if (done == "failed") {
      const json error = state.value("error", json::object());
      std::fprintf(stderr, "mira: %s\n",
                   error.value("message", std::string("the job failed")).c_str());
      const std::string hint = error.value("hint", std::string());
      const std::string command = error.contains("fix") ? FixCommand(error["fix"]) : std::string();
      if (!hint.empty()) std::fprintf(stderr, "      %s\n", hint.c_str());
      if (!command.empty()) std::fprintf(stderr, "      Try: %s\n", command.c_str());
      restore();
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
  }
  restore();
  std::fprintf(stderr, "mira: gave up waiting for job %s; it may still be running\n", id.c_str());
  return false;
}

int CmdStatus() {
  auto client = ConnectRunning();
  const std::optional<json> reply = Reply(client.Get("/v1/health"));
  if (!reply) return 1;
  const json health = *reply;
  if (!health.is_object() || health.value("api", 0) != mira::kApiVersion) {
    std::fprintf(
        stderr,
        "mira: the running Mira is a different version; quit it from the tray and try again\n");
    return 1;
  }
  std::puts("mirad is running");
  return 0;
}

int CmdScan() {
  auto client = Connect();
  json summary;
  if (!AwaitJob(client, client.Post("/v1/library/scan"), summary)) return 1;
  std::printf("added: %lld  missing: %lld  restored: %lld  moved: %lld\n",
              summary.value("added", 0LL), summary.value("missing", 0LL),
              summary.value("restored", 0LL), summary.value("moved", 0LL));
  return 0;
}

int CmdLibraryRelocate() {
  auto client = Connect();
  json summary;
  if (!AwaitJob(client, client.Post("/v1/library/relocate"), summary)) return 1;
  const long long failed = summary.value("failed", 0LL);
  std::printf("moved: %lld  failed: %lld\n", summary.value("moved", 0LL), failed);
  return failed > 0 ? 1 : 0;
}

int CmdRunnersList() {
  auto client = Connect();
  const std::optional<json> reply = Reply(client.Get("/v1/runners"));
  if (!reply) return 1;
  json builds = *reply;
  if (builds.empty()) {
    std::puts("(no runner builds found, check runner_search_paths / wine_search_paths)");
    return 0;
  }
  for (const json& build : builds) {
    std::printf("%-40s %s\n", build.value("reference", "").c_str(),
                build.value("path", "").c_str());
  }
  return 0;
}

// Prints `path`'s JSON array, one line per entry via `line`.
int PrintList(const std::string& path, const char* empty,
              const std::function<void(const json&)>& line) {
  auto client = Connect();
  const std::optional<json> reply = Reply(client.Get(path));
  if (!reply) return 1;
  const json entries = *reply;
  if (entries.empty()) std::puts(empty);
  for (const json& entry : entries) line(entry);
  return 0;
}

int CmdRunnersSources(int argc, char** argv) {
  const std::string kind = argc > 0 ? argv[0] : "";
  return PrintList("/v1/runners/sources?kind=" + Seg(kind), "(no sources)", [](const json& s) {
    std::printf("%-20s %-8s %s\n", s.value("id", "").c_str(), s.value("kind", "").c_str(),
                s.value("label", "").c_str());
  });
}

int CmdRunnersUpdates() {
  return PrintList("/v1/runners/updates", "(everything is up to date)", [](const json& u) {
    std::printf("%-40s -> %s\n", u.value("reference", "").c_str(), u.value("name", "").c_str());
  });
}

int CmdRunnersUpdate(int argc, char** argv) {
  if (argc < 1) {
    std::fprintf(
        stderr,
        "usage: mira runners update <kind:name>\n"
        "  installs the newest release from that build's source and moves its games onto it.\n");
    return 2;
  }
  auto client = Connect();
  const std::optional<json> reply = Reply(
      client.Post("/v1/runners/update", json{{"reference", argv[0]}}.dump(), "application/json"));
  if (!reply) return 1;
  std::printf("updating to %s: watch `mira watch` for runners.download.finished/failed\n",
              reply->value("name", "").c_str());
  return 0;
}

int CmdRunnersTools(int argc, char** argv) {
  if (argc > 0 && (argc != 2 || std::string_view(argv[0]) != "install")) {
    std::fprintf(stderr, "usage: mira runners tools [install <id>]\n");
    return 2;
  }
  if (argc == 2) {
    auto client = Connect();
    const auto reply = Reply(client.Post(std::format("/v1/runners/tools/{}/setup", Seg(argv[1]))));
    if (!reply) return 1;
    std::printf("installing %s (job %s): watch `mira watch` for %s.setup.finished/failed\n",
                argv[1], reply->value("job", "").c_str(), argv[1]);
    return 0;
  }
  return PrintList("/v1/runners/tools", "", [](const json& t) {
    std::printf("%-12s %-14s %s\n", t.value("id", "").c_str(),
                t.value("installed", false) ? "installed" : "not installed",
                t.value("path", "").c_str());
  });
}

int CmdRunnersCatalog(int argc, char** argv) {
  std::string kind = "proton", source;
  for (int i = 0; i < argc; ++i) {
    if (std::string_view(argv[i]) == "--kind" && i + 1 < argc)
      kind = argv[++i];
    else if (std::string_view(argv[i]) == "--source" && i + 1 < argc)
      source = argv[++i];
    else {
      std::fprintf(stderr, "usage: mira runners catalog [--kind KIND] [--source SOURCE]\n");
      return 2;
    }
  }
  auto client = Connect();
  const std::optional<json> reply = Reply(
      client.Get(std::format("/v1/runners/catalog?kind={}&source={}", Seg(kind), Seg(source))));
  if (!reply) return 1;
  json releases = *reply;
  if (releases.empty()) {
    std::puts("(no releases found, check runner_sources.*.repo / .asset_pattern)");
    return 0;
  }
  for (const json& r : releases) {
    std::printf("%-24s %-40s %8.1f MB%s%s\n", r.value("tag", "").c_str(),
                r.value("asset_name", "").c_str(), r.value("size_bytes", 0LL) / 1024.0 / 1024.0,
                r.value("has_checksum", false) ? "" : "  (no checksum)",
                r.value("installed", false) ? "  (installed)" : "");
  }
  return 0;
}

int CmdRunnersDownload(int argc, char** argv) {
  std::string kind, tag, source;
  for (int i = 0; i < argc; ++i) {
    const std::string_view arg = argv[i];
    if (arg == "--kind" && i + 1 < argc)
      kind = argv[++i];
    else if (arg == "--tag" && i + 1 < argc)
      tag = argv[++i];
    else if (arg == "--source" && i + 1 < argc)
      source = argv[++i];
    else {
      std::fprintf(stderr, "mira: unknown runners download option \"%s\"\n", argv[i]);
      return 2;
    }
  }
  if (kind.empty() || tag.empty()) {
    std::fprintf(stderr,
                 "usage: mira runners download --kind proton|wine --tag TAG [--source ID]\n");
    return 2;
  }
  auto client = Connect();
  const json body = {{"kind", kind}, {"tag", tag}, {"source", source}};
  const auto reply = Reply(client.Post("/v1/runners/download", body.dump(), "application/json"));
  if (!reply) return 1;
  std::printf(
      "downloading %s %s (job %s): watch `mira watch` for runners.download.finished/failed\n",
      kind.c_str(), tag.c_str(), reply->value("job", "").c_str());
  return 0;
}

int CmdRunnersSchema(int argc, char** argv) {
  if (argc < 1) {
    std::fprintf(stderr, "usage: mira runners schema <kind>\n");
    return 2;
  }
  auto client = Connect();
  const std::optional<json> reply =
      Reply(client.Get(std::format("/v1/runners/{}/schema", Seg(argv[0]))));
  if (!reply) return 1;
  std::cout << reply->dump(2) << '\n';
  return 0;
}

int CmdRunnersRemove(int argc, char** argv) {
  if (argc < 1) {
    std::fprintf(
        stderr,
        "usage: mira runners remove <kind:name>\n"
        "  uninstalls a build fetched via `runners download` (e.g. proton:GE-Proton11-7).\n"
        "  Refuses anything not really inside runner_search_paths/wine_search_paths --\n"
        "  the system wine, or a hand-edited path, can't be removed this way.\n");
    return 2;
  }
  auto client = Connect();
  if (!Reply(client.Delete(std::format("/v1/runners/{}", Seg(argv[0]))))) return 1;
  std::puts("removed");
  return 0;
}

int CmdRunners(int argc, char** argv) {
  if (argc == 0) return CmdRunnersList();
  const std::string_view sub = argv[0];
  if (sub == "catalog") return CmdRunnersCatalog(argc - 1, argv + 1);
  if (sub == "download") return CmdRunnersDownload(argc - 1, argv + 1);
  if (sub == "schema") return CmdRunnersSchema(argc - 1, argv + 1);
  if (sub == "remove") return CmdRunnersRemove(argc - 1, argv + 1);
  if (sub == "sources") return CmdRunnersSources(argc - 1, argv + 1);
  if (sub == "updates") return CmdRunnersUpdates();
  if (sub == "update") return CmdRunnersUpdate(argc - 1, argv + 1);
  if (sub == "tools") return CmdRunnersTools(argc - 1, argv + 1);
  std::fprintf(
      stderr,
      "usage: mira runners [sources [KIND] | catalog [--kind K] [--source ID] |\n"
      "                     download --kind K --tag TAG [--source ID] | updates | update "
      "<kind:name> |\n"
      "                     tools [install umu|winetricks|rclone] | schema <kind> | remove "
      "<kind:name>]\n");
  return 2;
}

int CmdLaunch(int argc, char** argv) {
  constexpr const char* kUsage =
      "usage: mira launch <id> [--here|--stream] [--saves keep_local|use_cloud|skip] [file...]\n";
  if (argc < 1) {
    std::fprintf(stderr, "%s", kUsage);
    return 2;
  }
  json body = json::object();
  json files = json::array();
  for (int i = 1; i < argc; ++i) {
    if (std::string_view(argv[i]) == "--saves") {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "%s", kUsage);
        return 2;
      }
      body["saves"] = argv[++i];
      continue;
    }
    if (std::string_view(argv[i]) == "--here" || std::string_view(argv[i]) == "--stream") {
      if (body.contains("where")) {
        std::fprintf(stderr, "%s", kUsage);
        return 2;
      }
      body["where"] = argv[i] + 2;
      continue;
    }
    if (std::string_view(argv[i]).starts_with("--")) {
      std::fprintf(stderr, "mira: unknown launch option \"%s\"\n%s", argv[i], kUsage);
      return 2;
    }
    files.push_back(std::filesystem::absolute(argv[i]).string());
  }
  if (!files.empty()) body["files"] = files;
  auto client = Connect();
  auto res = client.Post(std::format("/v1/games/{}/launch", Seg(argv[0])),
                         body.empty() ? std::string() : body.dump(), "application/json");
  if (!Ok(res)) {
    PrintError(res);
    if (ErrorCode(res) == mira::codes::kSavesConflict)
      std::fprintf(stderr,
                   "Start it with the saves on this computer (uploading them), with the cloud's, "
                   "or without syncing:\n  mira launch %s --saves keep_local\n  mira launch %s "
                   "--saves use_cloud\n  mira launch %s --saves skip\n",
                   argv[0], argv[0], argv[0]);
    return 1;
  }
  const json reply = json::parse(res->body, nullptr, false);
  const std::string status = reply.is_object() ? reply.value("status", "running") : "running";
  const std::string warning = reply.is_object() ? reply.value("warning", "") : "";
  if (!warning.empty()) std::fprintf(stderr, "mira: %s\n", warning.c_str());
  std::puts(status.c_str());
  return 0;
}

int CmdOpenUrl(int argc, char** argv) {
  if (argc < 1) {
    std::fprintf(stderr, "usage: mira open-url <url>\n");
    return 2;
  }
  auto client = Connect();
  if (!Reply(client.Post("/v1/open-url", json{{"url", argv[0]}}.dump(), "application/json")))
    return 1;
  return 0;
}

int CmdStop(int argc, char** argv) {
  if (argc < 1) {
    std::fprintf(stderr, "usage: mira stop <id>\n");
    return 2;
  }
  auto client = Connect();
  if (!Reply(client.Post(std::format("/v1/games/{}/stop", Seg(argv[0]))))) return 1;
  std::puts("stopping");
  return 0;
}

volatile std::sig_atomic_t g_stream_ended = 0;

// What Sunshine runs for a streamed game (stream/SunshineApps): the stream lasts as long as this
// does, and Sunshine sends SIGTERM once the player ends it. So it stays for as long as the game
// runs, and stops the game when told to go.
int CmdStreamServe(int argc, char** argv) {
  if (argc != 1) {
    std::fprintf(stderr, "usage: mira stream-serve <id>\n");
    return 2;
  }
  std::signal(SIGTERM, [](int) { g_stream_ended = 1; });
  std::signal(SIGINT, [](int) { g_stream_ended = 1; });
  const std::string game = std::format("/v1/games/{}", Seg(argv[0]));
  // mirad kills a game that ignores Stop. A Steam game still starting counts as running until it
  // shows up, so this doesn't wait for that.
  constexpr auto kStopWait = std::chrono::seconds(12);
  using Clock = std::chrono::steady_clock;
  auto client = Connect();
  // Its saves are synced first, which can outlast the stream: stopped then, it never starts.
  const auto launch = [&](const json& body) {
    auto posted = std::async(std::launch::async, [&game, text = body.dump()] {
      auto launcher = Connect();
      launcher.set_read_timeout(std::chrono::minutes(10));
      return launcher.Post(game + "/launch", text, "application/json");
    });
    std::optional<Clock::time_point> asked;
    while (posted.wait_for(std::chrono::milliseconds(200)) != std::future_status::ready) {
      if (!g_stream_ended) continue;
      if (!asked) asked = Clock::now();
      client.Post(game + "/stop");
      if (Clock::now() - *asked > kStopWait) std::_Exit(0);  // `posted` would wait for the answer
    }
    return posted.get();
  };
  // Here and nowhere else: a game this computer streams itself must not go round in circles.
  auto res = launch({{"where", "here"}, {"served", true}});
  // Nobody is at this computer to choose, so it starts with the saves it has, and the conflict
  // stays to be settled.
  if (!Ok(res) && !g_stream_ended && ErrorCode(res) == mira::codes::kSavesConflict)
    res = launch({{"where", "here"}, {"served", true}, {"saves", "skip"}});
  bool tracked = true;
  if (Ok(res)) {
    const json reply = json::parse(res->body, nullptr, false);
    tracked = !reply.is_object() || reply.value("tracked", true);
  } else if (g_stream_ended && ErrorCode(res) != mira::codes::kAlreadyRunning) {
    return 0;
  } else if (ErrorCode(res) != mira::codes::kAlreadyRunning) {  // a running game is streamed as is
    PrintError(res);
    return 1;
  }

  constexpr auto kDaemonWait = std::chrono::seconds(60);  // mirad restarts under a running game
  client.set_read_timeout(std::chrono::seconds(10));
  std::optional<Clock::time_point> stopped;
  Clock::time_point answered = Clock::now();
  while (true) {
    if (g_stream_ended && !stopped) {
      stopped = Clock::now();
      client.Post(game + "/stop");
    }
    if (stopped && Clock::now() - *stopped > kStopWait) return 0;
    if (auto now = client.Get(game); Ok(now)) {
      answered = Clock::now();
      const json record = json::parse(now->body, nullptr, false);
      const bool running = record.is_object() && record.value("running", false);
      // Mira can't see an untracked game end; only the player ends that stream.
      if (!running && (tracked || stopped)) return 0;
    } else if (now || Clock::now() - answered > kDaemonWait) {
      return 1;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
  }
}

int CmdRun(int argc, char** argv) {
  std::string id, exe_path, args;
  for (int i = 0; i < argc; ++i) {
    const std::string_view arg = argv[i];
    if (arg == "--exe" && i + 1 < argc)
      exe_path = argv[++i];
    else if (arg == "--args" && i + 1 < argc)
      args = argv[++i];
    else if (id.empty() && !arg.starts_with("--"))
      id = arg;
    else {
      std::fprintf(stderr, "mira: unknown run option \"%s\"\n", argv[i]);
      return 2;
    }
  }
  if (id.empty() || exe_path.empty()) {
    std::fprintf(stderr,
                 "usage: mira run <id> --exe PATH [--args ARGS]\n"
                 "  runs an arbitrary exe inside this game's own prefix (tracked like a normal\n"
                 "  launch). It provisions one first if it doesn't have one yet, which is how a\n"
                 "  installer of a game that isn't set up gets run.\n");
    return 2;
  }
  auto client = Connect();
  // As in `mira add`: a path that's there from this shell is made absolute, else it's the game
  // folder's.
  std::error_code ec;
  json body = {{"exe_path", std::filesystem::exists(exe_path, ec)
                                ? std::filesystem::absolute(exe_path, ec).string()
                                : exe_path}};
  if (!args.empty()) body["args"] = args;
  if (!Reply(
          client.Post(std::format("/v1/games/{}/run", Seg(id)), body.dump(), "application/json")))
    return 1;
  std::puts("running");
  return 0;
}

int CmdAdd(int argc, char** argv) {
  std::string install_path, exe_path, name, platform;
  bool is_installer = false;
  std::vector<std::string> positional;
  for (int i = 0; i < argc; ++i) {
    const std::string_view arg = argv[i];
    if (arg == "--name" && i + 1 < argc)
      name = argv[++i];
    else if (arg == "--platform" && i + 1 < argc)
      platform = argv[++i];
    else if (arg == "--installer")
      is_installer = true;
    else
      positional.push_back(std::string(arg));
  }
  if (positional.size() != 2) {
    std::fprintf(stderr,
                 "usage: mira add <install_path> <exe_path> [--name N] "
                 "[--platform windows|native] [--installer]\n"
                 "  creates a game record for a path outside anywhere Mira already scans --\n"
                 "  point it at an installer with --installer, run it with `mira run`, then\n"
                 "  `mira confirm` once it's actually installed.\n");
    return 2;
  }
  // mirad would resolve a relative path against its own folder, not this shell's. The exe may be
  // relative to the install folder instead, so it's made absolute only if it's there from here.
  std::error_code ec;
  const std::filesystem::path exe = positional[1];
  json body = {
      {"install_path", std::filesystem::absolute(positional[0], ec).string()},
      {"exe_path", std::filesystem::exists(exe, ec) ? std::filesystem::absolute(exe, ec).string()
                                                    : exe.string()}};
  if (!name.empty()) body["name"] = name;
  if (!platform.empty()) body["platform"] = platform;
  if (is_installer) body["is_installer"] = true;

  auto client = Connect();
  const std::optional<json> reply =
      Reply(client.Post("/v1/games/manual", body.dump(), "application/json"));
  if (!reply) return 1;
  json game = *reply;
  std::printf("%s: %s\n", game.value("id", "").c_str(), game.value("status", "").c_str());
  return 0;
}

int CmdInstall(int argc, char** argv) {
  if (argc < 1) {
    std::fprintf(stderr,
                 "usage: mira install <id> [--interactive] [--installer PATH] [--into ROOT]\n"
                 "       (a relative PATH is in the game's folder, else the current one)\n"
                 "       mira install <id> --info [--installer PATH]\n"
                 "       mira install <id> --progress\n");
    return 2;
  }
  const std::string id = argv[0];
  bool interactive = false;
  bool info = false;
  bool progress = false;
  std::string installer;
  std::string into;
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg = argv[i];
    if (arg == "--interactive") {
      interactive = true;
    } else if (arg == "--into" && i + 1 < argc) {
      into = std::filesystem::absolute(argv[++i]).string();
    } else if (arg == "--info") {
      info = true;
    } else if (arg == "--progress") {
      progress = true;
    } else if (arg == "--installer" && i + 1 < argc) {
      installer = argv[++i];
    } else {
      std::fprintf(stderr, "mira: unknown install option \"%s\"\n", argv[i]);
      return 2;
    }
  }
  if ((info && progress) || (progress && (interactive || !installer.empty() || !into.empty())) ||
      (info && (interactive || !into.empty()))) {
    std::fprintf(stderr, "mira: --info and --progress each go alone (--info takes --installer)\n");
    return 2;
  }

  auto client = Connect();
  // A relative installer is the game folder's, like the API's, or else this shell's.
  if (!installer.empty() && std::filesystem::path(installer).is_relative()) {
    const auto game = client.Get(std::format("/v1/games/{}", Seg(id)));
    std::error_code ec;
    const json record = Ok(game) ? json::parse(game->body, nullptr, false) : json();
    const bool in_game =
        record.is_object() && !record.value("install_path", "").empty() &&
        std::filesystem::is_regular_file(
            std::filesystem::path(record.value("install_path", "")) / installer, ec);
    if (!in_game) installer = std::filesystem::absolute(installer).string();
  }
  httplib::Result res;
  if (info) {
    httplib::Params params;
    if (!installer.empty()) params.emplace("path", installer);
    res = client.Get(std::format("/v1/games/{}/installer", Seg(id)), params, httplib::Headers{});
  } else if (progress) {
    res = client.Get(std::format("/v1/games/{}/install/progress", Seg(id)));
  } else {
    json body = {{"interactive", interactive}};
    if (!installer.empty()) body["installer"] = installer;
    if (!into.empty()) body["target"] = into;
    res =
        client.Post(std::format("/v1/games/{}/install", Seg(id)), body.dump(), "application/json");
  }
  if (!Ok(res)) {
    PrintError(res);
    return 1;
  }
  if (info || progress) {
    std::puts(json::parse(res->body).dump(2).c_str());
  } else {
    std::printf("installing: `mira install %s --progress` to check on it\n", id.c_str());
  }
  return 0;
}

int CmdConfirm(int argc, char** argv) {
  json body = json::object();
  std::string id;
  bool ok = true;
  for (int i = 0; i < argc; ++i) {
    const std::string_view arg = argv[i];
    const auto value = [&]() -> std::string {
      if (i + 1 < argc) return argv[++i];
      ok = false;
      return {};
    };
    if (arg == "--name") {
      body["name"] = value();
    } else if (arg == "--exe") {
      body["exe_path"] = value();
    } else if (arg == "--app" || arg == "--game") {
      body["app"] = arg == "--app";
    } else if (arg == "--installer" || arg == "--program") {
      body["installer"] = arg == "--installer";
    } else if (arg == "--steam-appid") {
      const std::string text = value();
      std::int64_t appid = 0;
      const auto parsed = std::from_chars(text.data(), text.data() + text.size(), appid);
      ok = ok && parsed.ec == std::errc() && parsed.ptr == text.data() + text.size();
      body["steam_appid"] = appid;
    } else if (id.empty() && !arg.starts_with("--")) {
      id = arg;
    } else {
      ok = false;
    }
  }
  if (!ok || id.empty()) {
    std::fprintf(stderr,
                 "usage: mira confirm <id> [--name N] [--exe PATH] [--app|--game]\n"
                 "                         [--installer|--program] [--steam-appid N]\n"
                 "  sets up a game that isn't: what's left out stays as Mira guessed it.\n"
                 "  --exe may be inside the game's prefix, where an installer put it.\n"
                 "  --steam-appid 0 says it isn't on Steam.\n");
    return 2;
  }
  auto client = Connect();
  const std::optional<json> game = Reply(
      client.Post(std::format("/v1/games/{}/confirm", Seg(id)), body.dump(), "application/json"));
  if (!game) return 1;
  std::puts(game->value("status", "").c_str());
  return 0;
}

int CmdRelocate(int argc, char** argv) {
  if (argc < 1) {
    std::fprintf(
        stderr,
        "usage: mira relocate <id>\n"
        "  moves this game's files into Mira's own canonical layout under\n"
        "  the library folders/prefix_root (see prefix_naming) -- the escape hatch after a\n"
        "  Lutris import, or after changing where prefix_root points.\n");
    return 2;
  }
  auto client = Connect();
  json game;
  if (!AwaitJob(client, client.Post(std::format("/v1/games/{}/relocate", Seg(argv[0]))), game))
    return 1;
  std::printf("%s: install_path=%s data_dir=%s\n", game.value("id", "").c_str(),
              game.value("install_path", "").c_str(), game.value("data_dir", "").c_str());
  return 0;
}

int CmdRemove(int argc, char** argv) {
  if (argc < 1) {
    std::fprintf(
        stderr,
        "usage: mira remove <id> [--delete-files] [--delete-prefix] [--delete-metadata] [--purge]\n"
        "  removes the game, keeping what you set on it for when it's added again.\n"
        "  A game in Mira's folders or a store's is deleted with it, as in the app,\n"
        "  so a scan doesn't add it back; another app's games are never deleted.\n"
        "  --delete-files     also deletes the game's own folder when it is outside\n"
        "                     Mira's folders\n"
        "  --delete-prefix    removes its Wine/Proton prefix; use --delete-files\n"
        "                     alone to remove the game but leave the prefix in place\n"
        "  --delete-metadata  forgets it entirely: store info, picked art and what\n"
        "                     you set on it\n"
        "  --purge            shorthand for all three of the above\n");
    return 2;
  }
  const std::string id = argv[0];
  bool delete_files = false, delete_prefix = false, delete_metadata = false, purge = false;
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg = argv[i];
    if (arg == "--delete-files")
      delete_files = true;
    else if (arg == "--delete-prefix")
      delete_prefix = true;
    else if (arg == "--delete-metadata")
      delete_metadata = true;
    else if (arg == "--purge")
      purge = true;
    else {
      std::fprintf(stderr, "mira: unknown remove option \"%s\"\n", argv[i]);
      return 2;
    }
  }
  auto client = Connect();
  // As the app does: files Mira or a store put there go with the game, so a scan doesn't add it
  // back; another app's games and folders outside Mira's stay unless asked for.
  if (!delete_files) {
    const auto plans =
        Reply(client.Post("/v1/games/removal", json{{"ids", {id}}}.dump(), "application/json"));
    if (!plans) return 1;
    const std::string kind =
        plans->is_array() && !plans->empty() ? (*plans)[0].value("kind", "") : "";
    delete_files = !kind.empty() && kind != "external" && kind != "outside";
  }
  std::string path = std::format("/v1/games/{}", Seg(id));
  if (delete_files || delete_prefix || delete_metadata || purge) {
    path += "?";
    if (delete_files) path += "delete_files=true&";
    if (delete_prefix) path += "delete_prefix=true&";
    if (delete_metadata) path += "delete_metadata=true&";
    if (purge) path += "purge=true&";
    path.pop_back();  // trailing '&' or '?'
  }
  // A job when it deletes files or a prefix; AwaitJob takes a plain reply as well.
  json result;
  if (!AwaitJob(client, client.Delete(path), result)) return 1;
  std::puts(result.value("handed_to", "") == "steam"
                ? "opened Steam's uninstall; the game leaves Mira once Steam has removed it"
                : "removed");
  return 0;
}

int CmdSteamScan() {
  auto client = Connect();
  json summary;
  if (!AwaitJob(client, client.Post("/v1/steam/scan"), summary)) return 1;
  std::printf("added: %lld  updated: %lld\n", summary.value("added", 0LL),
              summary.value("updated", 0LL));
  return 0;
}

int CmdSteamStatus(const char* status) {
  auto client = Connect();
  if (!Reply(client.Post("/v1/steam/status", json{{"status", status}}.dump(), "application/json")))
    return 1;
  return 0;
}

int CmdSteam(int argc, char** argv) {
  if (argc > 0 && std::string_view(argv[0]) == "scan") return CmdSteamScan();
  if (argc > 1 && std::string_view(argv[0]) == "status") return CmdSteamStatus(argv[1]);
  std::fprintf(stderr, "usage: mira steam scan\n       mira steam status online|invisible\n");
  return 2;
}

int CmdLutrisImport() {
  auto client = Connect();
  json summary;
  if (!AwaitJob(client, client.Post("/v1/lutris/import"), summary)) return 1;
  std::printf("added: %lld  updated: %lld\n", summary.value("added", 0LL),
              summary.value("updated", 0LL));
  if (const long long other = summary.value("other_runner", 0LL); other > 0) {
    std::printf(
        "%lld left to another runner (Steam, Flatpak, ...). They stay in Lutris, and a Steam "
        "game is picked up by `mira steam scan`\n",
        other);
  }
  if (const long long incomplete = summary.value("incomplete", 0LL); incomplete > 0) {
    std::printf("%lld not imported: their Lutris config has no prefix or no absolute exe path\n",
                incomplete);
  }
  return 0;
}

int CmdHeroic(int argc, char** argv) {
  if (argc == 0 || std::string_view(argv[0]) != "import") {
    std::fprintf(stderr, "usage: mira heroic import\n");
    return 2;
  }
  auto client = Connect();
  json summary;
  if (!AwaitJob(client, client.Post("/v1/heroic/import"), summary)) return 1;
  std::printf("added: %lld  updated: %lld\n", summary.value("added", 0LL),
              summary.value("updated", 0LL));
  if (const long long unsupported = summary.value("unsupported", 0LL); unsupported > 0)
    std::printf("%lld left in Heroic: macOS or browser games\n", unsupported);
  if (const long long incomplete = summary.value("incomplete", 0LL); incomplete > 0)
    std::printf("%lld not imported: Heroic's files name no program or prefix for them\n",
                incomplete);
  return 0;
}

int CmdLutris(int argc, char** argv) {
  if (argc > 0 && std::string_view(argv[0]) == "import") return CmdLutrisImport();
  std::fprintf(stderr, "usage: mira lutris import\n");
  return 2;
}

int CmdLauncher(int argc, char** argv) {
  const std::string_view sub = argc > 0 ? argv[0] : "";
  auto client = Connect();
  if (sub == "list") {
    const std::optional<json> reply = Reply(client.Get("/v1/launchers"));
    if (!reply) return 1;
    for (const json& launcher : *reply) {
      const std::string state = launcher.value("installed", false) ? "installed"
                                : launcher.value("install_state", "") == "running"
                                    ? "installing"
                                    : "not installed";
      std::printf("%-10s %-16s %s\n", launcher.value("id", "").c_str(),
                  launcher.value("name", "").c_str(), state.c_str());
    }
    return 0;
  }
  if ((sub == "install" || sub == "import") && argc >= 2) {
    auto res = client.Post(std::format("/v1/launchers/{}/{}", Seg(argv[1]), sub));
    if (sub == "import") {
      json summary;
      if (!AwaitJob(client, res, summary)) return 1;
      std::printf("added: %lld  updated: %lld\n", summary.value("added", 0LL),
                  summary.value("updated", 0LL));
      return 0;
    }
    if (!Ok(res)) {
      PrintError(res);
      return 1;
    }
    if (sub == "install") {
      std::printf("installing: `mira launcher list` to check on it\n");
    }
    return 0;
  }
  if (sub == "open" && argc >= 2) {
    json body = json::object();
    for (int i = 2; i < argc; ++i) {
      const std::string_view arg = argv[i];
      if ((arg == "--launch" || arg == "--install") && i + 1 < argc) {
        body["action"] = arg.substr(2);
        body["ref"] = argv[++i];
      } else {
        std::fprintf(stderr, "mira: unknown launcher option \"%s\"\n", argv[i]);
        return 2;
      }
    }
    if (!Reply(client.Post(std::format("/v1/launchers/{}/open", Seg(argv[1])), body.dump(),
                           "application/json")))
      return 1;
    return 0;
  }
  std::fprintf(stderr,
               "usage: mira launcher list\n"
               "       mira launcher install|import <battlenet|ubisoft|ea|office>\n"
               "       mira launcher open <id> [--launch REF | --install REF]\n");
  return 2;
}

termios g_echoing{};

// Ctrl-C while a password is typed: the terminal gets its echo back before the command dies.
void RestoreEchoAndExit(int signal) {
  ::tcsetattr(STDIN_FILENO, TCSANOW, &g_echoing);
  std::signal(signal, SIG_DFL);
  std::raise(signal);
}

// A line typed without echo on a terminal, or read as is from a pipe.
std::string ReadSecret(const char* prompt) {
  const bool terminal = ::isatty(STDIN_FILENO) && ::tcgetattr(STDIN_FILENO, &g_echoing) == 0;
  if (terminal) {
    std::fputs(prompt, stderr);
    termios quiet = g_echoing;
    quiet.c_lflag &= ~static_cast<tcflag_t>(ECHO);
    std::signal(SIGINT, RestoreEchoAndExit);
    ::tcsetattr(STDIN_FILENO, TCSANOW, &quiet);
  }
  std::string line;
  std::getline(std::cin, line);
  if (terminal) {
    ::tcsetattr(STDIN_FILENO, TCSANOW, &g_echoing);
    std::signal(SIGINT, SIG_DFL);
    std::fputs("\n", stderr);
  }
  if (!line.empty() && line.back() == '\r') line.pop_back();
  return line;
}

// What each store wants pasted after signing in.
const char* CredentialPrompt(std::string_view store) {
  if (store == "epic")
    return "Paste the \"authorizationCode\" shown, or the whole page.\ncode (or pasted JSON): ";
  if (store == "gog")
    return "It redirects to a blank page. Paste that page's whole address-bar URL, or just its "
           "\"code\".\nurl or code: ";
  if (store == "amazon")
    return "It ends on an amazon.com page. Paste that page's whole address-bar URL.\nurl: ";
  if (store == "itch") return "Paste an API key.\napi key: ";
  return "Paste the _simpleauth_sess cookie value of a logged-in browser session.\nsession key: ";
}

int CmdStoreStatus(httplib::Client& client, const std::string& id) {
  const std::optional<json> reply = Reply(client.Get(std::format("/v1/stores/{}/status", Seg(id))));
  if (!reply) return 1;
  const json status = *reply;
  const json& tool = status["tool"];
  if (!status.value("installed", false)) {
    std::printf("%s: tool not installed, run \"mira store %s setup\"\n", id.c_str(), id.c_str());
    return 0;
  }
  std::printf("tool: installed (%s, %s) at %s\n", tool.value("source", "").c_str(),
              tool.value("version", "").c_str(), tool.value("path", "").c_str());
  if (!status.value("signed_in", false)) {
    std::printf("not authenticated, run \"mira store %s login\"\n", id.c_str());
  } else if (const std::string account = status.value("account", std::string()); !account.empty()) {
    std::printf("authenticated as %s\n", account.c_str());
  } else {
    std::puts("authenticated");
  }
  return 0;
}

// `argument`, when given, is the credential, so nothing is asked.
int CmdStoreLogin(httplib::Client& client, const std::string& id, const std::string& argument) {
  const std::optional<json> reply =
      Reply(client.Post(std::format("/v1/stores/{}/login/begin", Seg(id))));
  if (!reply) return 1;
  std::printf("Visit this URL and sign in:\n%s\n\n", reply->value("url", "").c_str());
  // A terminal paste routinely carries a trailing \r or spaces.
  const std::string credential =
      mira::strings::Trim(argument.empty() ? ReadSecret(CredentialPrompt(id)) : argument);
  if (credential.empty()) {
    std::fprintf(stderr, "mira: nothing entered\n");
    return 2;
  }
  const std::optional<json> signed_in =
      Reply(client.Post(std::format("/v1/stores/{}/login", Seg(id)),
                        json{{"credential", credential}}.dump(), "application/json"));
  if (!signed_in) return 1;
  const std::string account = signed_in->value("account", std::string());
  std::puts(account.empty() ? "authenticated"
                            : std::format("authenticated as {}", account).c_str());
  return 0;
}

int CmdStoreItchCollections(httplib::Client& client, int argc, char** argv) {
  const std::string_view action = argc > 0 ? argv[0] : "list";
  if (action == "add" && argc > 1) {
    const std::optional<json> reply = Reply(client.Post(
        "/v1/stores/itch/collections", json{{"link", argv[1]}}.dump(), "application/json"));
    if (!reply) return 1;
    const json added = *reply;
    std::printf("added %s (%lld games)\n", added.value("title", std::string()).c_str(),
                added.value("games_count", 0LL));
    return 0;
  }
  if (action == "remove" && argc > 1) {
    if (!Reply(client.Delete(std::format("/v1/stores/itch/collections/{}", Seg(argv[1])))))
      return 1;
    std::puts("removed");
    return 0;
  }
  if (action != "list") {
    std::fprintf(stderr, "usage: mira store itch collections [list | add <link> | remove <id>]\n");
    return 2;
  }
  const std::optional<json> reply = Reply(client.Get("/v1/stores/itch/collections"));
  if (!reply) return 1;
  for (const json& collection : *reply) {
    std::printf("%-10lld %-5s %4lld games  %s\n", collection.value("id", 0LL),
                collection.value("own", false) ? "own" : "added",
                collection.value("games_count", 0LL),
                collection.value("title", std::string()).c_str());
  }
  return 0;
}

int CmdStoreHumble(httplib::Client& client, std::string_view action, int argc, char** argv) {
  if (action == "bundles") {
    const std::optional<json> reply = Reply(client.Get("/v1/stores/humble/bundles"));
    if (!reply) return 1;
    const json bundles = *reply;
    if (bundles.empty()) {
      std::puts(
          "(nothing found. Is humble-cli set up and signed in? Try `mira store humble status`)");
      return 0;
    }
    for (const json& bundle : bundles) {
      std::printf("%-24s %-8s %s\n", bundle.value("key", "").c_str(),
                  bundle.value("claimed", false) ? "claimed" : "",
                  bundle.value("name", "").c_str());
    }
    return 0;
  }
  if (argc < 1) {
    std::fprintf(stderr, "usage: mira store humble download <bundle-key> [item-numbers]\n");
    return 2;
  }
  json body = {{"bundle_key", argv[0]}};
  if (argc > 1) body["item_numbers"] = argv[1];
  json result;
  if (!AwaitJob(client, client.Post("/v1/stores/humble/download", body.dump(), "application/json"),
                result))
    return 1;
  std::printf("downloaded into %s\n", result.value("path", std::string()).c_str());
  return 0;
}

// mira store [list] | mira store <id> status|setup|login|logout|import
int CmdStore(int argc, char** argv) {
  auto client = Connect();
  if (argc == 0 || std::string_view(argv[0]) == "list") {
    const std::optional<json> reply = Reply(client.Get("/v1/stores"));
    if (!reply) return 1;
    for (const json& store : *reply) {
      std::printf("%-8s %-16s %s\n", store.value("id", "").c_str(), store.value("name", "").c_str(),
                  store.value("tool", "").c_str());
    }
    return 0;
  }
  const std::string id = argv[0];
  const std::string_view action = argc > 1 ? argv[1] : "status";
  if (action == "status") return CmdStoreStatus(client, id);
  if (action == "login") return CmdStoreLogin(client, id, argc > 2 ? argv[2] : "");
  if (id == "itch" && action == "collections")
    return CmdStoreItchCollections(client, argc - 2, argv + 2);
  if (id == "humble" && (action == "bundles" || action == "download")) {
    return CmdStoreHumble(client, action, argc - 2, argv + 2);
  }
  if (action == "logout") {
    if (!Reply(client.Post(std::format("/v1/stores/{}/logout", Seg(id))))) return 1;
    std::puts("logged out");
    return 0;
  }
  if (action == "setup" || action == "import") {
    json result;
    if (!AwaitJob(client, client.Post(std::format("/v1/stores/{}/{}", Seg(id), action)), result))
      return 1;
    if (action == "setup") {
      std::printf("installed %s\n", result.value("tag", std::string()).c_str());
    } else {
      std::printf("added: %lld  updated: %lld\n", result.value("added", 0LL),
                  result.value("updated", 0LL));
    }
    return 0;
  }
  std::fprintf(stderr,
               "usage: mira store [list]\n"
               "       mira store <epic|gog|itch|amazon|humble> status|setup|login|logout|import\n"
               "       mira store itch collections [list | add <link> | remove <id>]\n"
               "       mira store humble bundles | download <bundle-key> [item-numbers]\n"
               "       (installing is source-generic: mira library install <source> <ref>)\n");
  return 2;
}

int CmdLibraryList(int argc, char** argv) {
  auto client = Connect();
  const std::string path =
      argc > 0 ? std::format("/v1/library?source={}", Seg(argv[0])) : std::string("/v1/library");
  const std::optional<json> reply = Reply(client.Get(path.c_str()));
  if (!reply) return 1;
  json entries = *reply;
  if (entries.empty()) {
    std::puts(
        "(nothing found. Is the source configured and authenticated? Try `mira store epic "
        "status`)");
    return 0;
  }
  for (const json& entry : entries) {
    std::printf("%-8s %-40s %-12s %-9s %s\n", entry.value("source", "").c_str(),
                entry.value("ref", "").c_str(),
                entry.value("installed", false) ? "[installed]" : "",
                entry.value("hidden", false) ? "[hidden]" : "", entry.value("title", "").c_str());
  }
  return 0;
}

int CmdLibraryInstallOrUpdate(int argc, char** argv, bool is_update) {
  if (argc < 2 || argc > 3 || (is_update && argc > 2)) {
    std::fprintf(stderr, "usage: mira library %s <source> <ref>%s\n",
                 is_update ? "update" : "install", is_update ? "" : " [<library>]");
    return 2;
  }
  auto client = Connect();
  json body = {{"source", argv[0]}, {"ref", argv[1]}};
  if (argc == 3) body["library"] = argv[2];  // which Steam library
  const auto reply = Reply(client.Post(is_update ? "/v1/library/update" : "/v1/library/install",
                                       body.dump(), "application/json"));
  if (!reply) return 1;
  std::printf("%s (job %s): watch `mira watch` for library.install.finished\n",
              is_update ? "updating" : "installing", reply->value("job", "").c_str());
  return 0;
}

// Hides or shows owned titles; an installed one's game gets or loses the hidden tag.
int CmdLibraryHide(int argc, char** argv, bool hidden) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: mira library %s <source> <ref>...\n", hidden ? "hide" : "unhide");
    return 2;
  }
  json refs = json::array();
  for (int i = 1; i < argc; ++i) refs.push_back(argv[i]);
  auto client = Connect();
  if (!Reply(client.Post("/v1/library/hidden",
                         json{{"source", argv[0]}, {"refs", refs}, {"hidden", hidden}}.dump(),
                         "application/json")))
    return 1;
  std::puts(hidden ? "hidden" : "shown");
  return 0;
}

int CmdLibrary(int argc, char** argv) {
  if (argc > 0 && (std::string_view(argv[0]) == "hide" || std::string_view(argv[0]) == "unhide")) {
    return CmdLibraryHide(argc - 1, argv + 1, std::string_view(argv[0]) == "hide");
  }
  if (argc > 0 && std::string_view(argv[0]) == "install") {
    return CmdLibraryInstallOrUpdate(argc - 1, argv + 1, false);
  }
  if (argc > 0 && std::string_view(argv[0]) == "update") {
    return CmdLibraryInstallOrUpdate(argc - 1, argv + 1, true);
  }
  if (argc > 0 && std::string_view(argv[0]) == "relocate") {
    if (argc > 1) {
      std::fprintf(stderr, "mira library relocate takes no options; it moves every tracked game\n");
      return 2;
    }
    return CmdLibraryRelocate();
  }
  // `mira library` / `mira library <source>` both list.
  return CmdLibraryList(argc, argv);
}

int CmdDesktopEntriesList() {
  auto client = Connect();
  const std::optional<json> reply = Reply(client.Get("/v1/desktop-entries/candidates"));
  if (!reply) return 1;
  json candidates = *reply;
  if (candidates.empty()) {
    std::puts(
        "(no candidates: every already-installed .desktop entry is either already a game, "
        "Mira's own, or covered by another importer)");
    return 0;
  }
  for (const json& c : candidates) {
    std::printf("%-40s %s\n", c.value("id", "").c_str(), c.value("name", "").c_str());
  }
  return 0;
}

int CmdDesktopEntriesImport(int argc, char** argv) {
  if (argc < 1) {
    std::fprintf(stderr, "usage: mira desktop-entries import <id> [<id>...]\n");
    return 2;
  }
  json ids = json::array();
  for (int i = 0; i < argc; ++i) ids.push_back(argv[i]);

  auto client = Connect();
  const std::optional<json> reply = Reply(
      client.Post("/v1/desktop-entries/import", json{{"ids", ids}}.dump(), "application/json"));
  if (!reply) return 1;
  json summary = *reply;
  std::printf("added: %lld  updated: %lld\n", summary.value("added", 0LL),
              summary.value("updated", 0LL));
  return 0;
}

int CmdDesktopEntries(int argc, char** argv) {
  if (argc > 0 && std::string_view(argv[0]) == "list") return CmdDesktopEntriesList();
  if (argc > 0 && std::string_view(argv[0]) == "import")
    return CmdDesktopEntriesImport(argc - 1, argv + 1);
  std::fprintf(stderr, "usage: mira desktop-entries [list | import <id> [<id>...]]\n");
  return 2;
}

int CmdGameModeStatus() {
  auto client = Connect();
  const std::optional<json> reply = Reply(client.Get("/v1/gamemode/status"));
  if (!reply) return 1;
  json status = *reply;
  std::printf("installed: %s  daemon running: %s\n",
              status.value("installed", false) ? "yes" : "no",
              status.value("daemon_running", false) ? "yes" : "no");
  return 0;
}

int CmdGameMode(int argc, char** argv) {
  if (argc > 0 && std::string_view(argv[0]) == "status") return CmdGameModeStatus();
  std::fprintf(stderr, "usage: mira gamemode status\n");
  return 2;
}

int CmdAchievements(int argc, char** argv) {
  if (argc < 1 || (argc > 1 && std::string_view(argv[1]) != "--refresh")) {
    std::fprintf(stderr,
                 "usage: mira achievements <id> [--refresh]\n"
                 "  lists a Steam, GOG or Epic game's achievements as last checked; --refresh\n"
                 "  asks its store again first.\n");
    return 2;
  }
  const std::string id = argv[0];
  auto client = Connect();
  if (argc > 1) {
    json result;
    if (!AwaitJob(client, client.Post(std::format("/v1/games/{}/achievements/refresh", Seg(id))),
                  result))
      return 1;
  }
  const std::optional<json> reply =
      Reply(client.Get(std::format("/v1/games/{}/achievements", Seg(id))));
  if (!reply) return 1;
  const json set = *reply;
  std::printf("%lld of %lld unlocked\n", static_cast<long long>(set.value("unlocked", 0)),
              static_cast<long long>(set.value("total", 0)));
  for (const json& item : set.value("items", json::array())) {
    std::string details;
    if (const std::int64_t at = item.value("unlocked_at", std::int64_t{0}); at > 0) {
      details = std::format("{:%Y-%m-%d}", std::chrono::sys_seconds(std::chrono::seconds(at)));
    }
    if (const double rarity = item.value("rarity", -1.0); rarity >= 0) {
      details += std::format("{}{:.1f}% of players", details.empty() ? "" : ", ", rarity);
    }
    if (item.value("hidden", false)) details += details.empty() ? "hidden" : ", hidden";
    std::printf("[%c] %s%s\n", item.value("unlocked", false) ? 'x' : ' ',
                item.value("name", std::string()).c_str(),
                details.empty() ? "" : std::format("  ({})", details).c_str());
    if (const std::string text = item.value("description", std::string()); !text.empty())
      std::printf("    %s\n", text.c_str());
  }
  return 0;
}

int CmdSavesRemote(int argc, char** argv) {
  const std::string_view what = argc > 0 ? argv[0] : "status";
  std::string slot = "primary";
  std::map<std::string, std::string> options;
  bool ok = true;
  for (int i = 1; i < argc && ok; ++i) {
    const std::string_view arg = argv[i];
    if (arg == "--mirror")
      slot = "mirror";
    else if (arg == "--password" || arg == "--secret-access-key")
      ok = false;  // arguments are public: these are asked for
    else if (what == "connect" && arg.starts_with("--") && i + 1 < argc)
      options[std::string(arg.substr(2))] = argv[++i];
    else if (what == "connect" && !options.contains("provider"))
      options["provider"] = arg;
    else
      ok = false;
  }
  if (!ok || (what == "connect" && !options.contains("provider")) ||
      (what != "connect" && what != "status" && what != "test" && what != "sync" &&
       what != "disconnect")) {
    std::fprintf(stderr,
                 "usage: mira saves remote [status]\n"
                 "usage: mira saves remote connect <provider> [--mirror] [--name <name>]\n"
                 "           [--folder <folder>] [--ca-file <file>] [--<setting> <value>]...\n"
                 "  onedrive, dropbox: signs in with a browser.\n"
                 "  webdav: --url, --user. sftp: --host, --port, --user, --key-file.\n"
                 "  s3: --endpoint, --region, --access-key-id; --folder starts with the bucket.\n"
                 "  The password or secret is asked for. sftp with no --key-file and an empty\n"
                 "  password uses a key Mira makes.\n"
                 "usage: mira saves remote test|disconnect [--mirror]\n"
                 "usage: mira saves remote sync\n"
                 "  syncs every game now.\n");
    return 2;
  }
  auto client = Connect();
  json result;
  if (what == "connect") {
    const auto take = [&](const char* name) {
      auto found = options.extract(name);
      return found ? found.mapped() : std::string();
    };
    const std::string provider = take("provider");
    const std::string name = take("name");
    json body = {{"provider", provider},
                 {"name", name.empty() ? provider : name},
                 {"folder", take("folder")}};
    if (const std::string file = take("ca-file"); !file.empty())
      body["ca_file"] = std::filesystem::absolute(file).lexically_normal().string();
    json values = json::object();
    for (const auto& [option, given] : options) {
      std::string key = option;
      std::string value = given;
      std::ranges::replace(key, '-', '_');
      if (key == "key_file") value = std::filesystem::absolute(value).lexically_normal().string();
      values[key] = value;
    }
    if (provider == "webdav") values["password"] = ReadSecret("password: ");
    if (provider == "s3") values["secret_access_key"] = ReadSecret("secret access key: ");
    if (provider == "sftp") {
      if (!values.contains("key_file")) {
        if (const std::string password = ReadSecret("password (empty to use a key): ");
            !password.empty()) {
          values["password"] = password;
        } else {
          auto key = client.Post("/v1/saves/remote/ssh-key");
          if (!Ok(key)) {
            PrintError(key);
            return 1;
          }
          const json made = json::parse(key->body, nullptr, false);
          values["key_file"] = made.value("path", std::string());
          std::printf("add this key to the server's authorized_keys:\n%s\n",
                      made.value("public", std::string()).c_str());
        }
      }
      json host = {{"host", values.value("host", std::string())},
                   {"port", values.value("port", std::string())}};
      json keys;
      if (!AwaitJob(client,
                    client.Post("/v1/saves/remote/host-keys", host.dump(), "application/json"),
                    keys))
        return 1;
      std::printf("the server's fingerprints:\n");
      for (const json& print : keys.value("fingerprints", json::array()))
        std::printf("  %s\n", print.get<std::string>().c_str());
      std::fputs("trust this server? [y/N] ", stdout);
      std::fflush(stdout);
      std::string answer;
      std::getline(std::cin, answer);
      if (answer != "y" && answer != "Y") {
        std::fprintf(stderr, "mira: host key not trusted; nothing connected\n");
        return 1;
      }
      body["host_keys"] = keys.value("host_keys", std::string());
    }
    body["values"] = std::move(values);
    auto started = client.Put("/v1/saves/remote/" + slot, body.dump(), "application/json");
    std::string shown;
    if (!AwaitJob(client, started, result, [&](const json& state) {
          const std::string message = state.value("message", std::string());
          if (message.empty() || message == shown) return;
          shown = message;
          std::printf("%s\n", message.c_str());
          std::fflush(stdout);
        }))
      return 1;
    std::puts("connected");
    return 0;
  }
  if (what == "test") {
    if (!AwaitJob(client, client.Post(std::format("/v1/saves/remote/{}/test", slot)), result))
      return 1;
    std::puts("reached and written to");
    return 0;
  }
  if (what == "sync") {
    if (!AwaitJob(client, client.Post("/v1/saves/remote/sync"), result)) return 1;
    std::printf("%d synced\n", result.value("synced", 0));
    const json failed = result.value("failed", json::array());
    for (const json& game : failed)
      std::printf("  %s: %s\n", game.value("id", std::string()).c_str(),
                  game.value("code", std::string()).c_str());
    return failed.empty() ? 0 : 1;
  }
  const std::optional<json> state =
      Reply(what == "disconnect" ? client.Delete("/v1/saves/remote/" + slot)
                                 : client.Get("/v1/saves/remote"));
  if (!state) return 1;
  for (const char* each : {"primary", "mirror"}) {
    const json info = state->value(each, json());
    if (info.is_object())
      std::printf("%s: %s (%s)\n", each, info.value("name", std::string()).c_str(),
                  info.value("provider", std::string()).c_str());
    else
      std::printf("%s: not connected\n", each);
  }
  for (const json& game : state->value("pending", json::array()))
    std::printf("  %s: %s %s\n", game.value("id", std::string()).c_str(),
                game.value("state", std::string()).c_str(),
                game.value("error", std::string()).c_str());
  return 0;
}

int CmdSaves(int argc, char** argv) {
  const std::string_view what = argc > 0 ? argv[0] : "";
  if (what == "remote") return CmdSavesRemote(argc - 1, argv + 1);
  const bool update = what == "manifest" && argc == 2 && std::string_view(argv[1]) == "--update";
  const bool game = argc == 1 && what != "manifest" && what != "search" && !what.empty();
  if (!game &&
      !((what == "manifest" && (argc == 1 || update)) ||
        ((what == "search" || what == "backup") && argc == 2) ||
        ((what == "restore" || what == "delete" || what == "pin" || what == "unpin" ||
          what == "cloud") &&
         argc == 3) ||
        (what == "folder" && (argc == 4 || (argc == 5 && std::string_view(argv[2]) == "add")) &&
         (std::string_view(argv[2]) == "add" || std::string_view(argv[2]) == "remove")))) {
    std::fprintf(
        stderr,
        "usage: mira saves <id>\n"
        "  where a game keeps its saves, what's there, and its backups.\n"
        "usage: mira saves backup <id>\n"
        "  backs up a game's saves now, unless they haven't changed.\n"
        "usage: mira saves restore <id> <backup>\n"
        "  puts a backup's files back, after backing up what's there.\n"
        "usage: mira saves delete <id> <backup>\n"
        "  deletes one backup.\n"
        "usage: mira saves folder <id> add <path> [<name pattern>] | remove <pattern>\n"
        "  adds a file or folder the game keeps saves in (only its files matching the pattern,\n"
        "  such as *.sav, when given), or takes one out by its pattern.\n"
        "usage: mira saves pin|unpin <id> <backup>\n"
        "  keeps a backup however many newer ones are taken, or lets it go again.\n"
        "usage: mira saves cloud <id> check|sync|download|upload\n"
        "  a game's cloud saves, its store's or your remote's: compare, sync the way they're "
        "behind, or\n"
        "  replace one side with the other (backing up first).\n"
        "usage: mira saves remote ...\n"
        "  your own remote for saves; mira saves remote help lists its commands.\n"
        "usage: mira saves manifest [--update]\n"
        "  where the list of save locations comes from and when it was checked;\n"
        "  --update checks it now.\n"
        "usage: mira saves search <name>\n"
        "  entries of that list whose name contains <name>, for saves.manifest_name.\n");
    return 2;
  }
  auto client = Connect();
  if (game) {
    const std::optional<json> reply =
        Reply(client.Get(std::format("/v1/games/{}/saves", Seg(argv[0]))));
    if (!reply) return 1;
    const json saves = *reply;
    std::printf("%s", saves.value("status", std::string()).c_str());
    if (saves["entry"].is_string()) {
      std::printf("  (%s, by %s)", saves["entry"].get<std::string>().c_str(),
                  saves.value("match", std::string()).c_str());
    }
    std::printf("\n");
    for (const json& location : saves.value("locations", json::array())) {
      const std::string problem = location.value("problem", std::string());
      std::printf("  %s\n    %s\n", location.value("pattern", std::string()).c_str(),
                  !problem.empty()
                      ? problem.c_str()
                      : std::format("{} files, {} bytes: {}", location.value("files", 0),
                                    location.value("bytes", std::uint64_t{0}),
                                    location.value("path", std::string()))
                            .c_str());
    }
    if (const json failure = saves.value("last_error", json()); failure.is_object())
      std::printf("last backup failed: %s\n", failure.value("message", std::string()).c_str());
    if (const json cloud = saves.value("cloud", json()); cloud.is_object()) {
      const std::string reason = cloud.value("reason", std::string());
      std::printf("%s cloud: %s%s\n", cloud.value("store", std::string()).c_str(),
                  cloud.value("state", std::string()).c_str(),
                  reason.empty() ? "" : std::format(" ({})", reason).c_str());
    }
    const json snapshots = saves.value("snapshots", json::array());
    if (!snapshots.empty()) std::printf("backups:\n");
    for (const json& snapshot : snapshots) {
      std::printf("  %s  %s, %d files, %llu bytes%s\n", snapshot.value("id", std::string()).c_str(),
                  snapshot.value("reason", std::string()).c_str(), snapshot.value("files", 0),
                  static_cast<unsigned long long>(snapshot.value("bytes", std::uint64_t{0})),
                  snapshot.value("pinned", false) ? ", pinned" : "");
    }
    return 0;
  }
  if (what == "backup") {
    json result;
    if (!AwaitJob(client, client.Post(std::format("/v1/games/{}/saves/backup", Seg(argv[1]))),
                  result))
      return 1;
    const json snapshot = result.value("snapshot", json::object());
    std::printf(result.value("taken", false) ? "backed up as %s\n" : "unchanged since %s\n",
                snapshot.value("id", std::string()).c_str());
    return 0;
  }
  if (what == "restore") {
    json result;
    if (!AwaitJob(client,
                  client.Post(std::format("/v1/games/{}/saves/restore", Seg(argv[1])),
                              json{{"snapshot", argv[2]}}.dump(), "application/json"),
                  result))
      return 1;
    std::printf("restored %s", result.value("restored", std::string()).c_str());
    if (result["undo"].is_string())
      std::printf("; undo with: mira saves restore %s %s", argv[1],
                  result["undo"].get<std::string>().c_str());
    std::printf("\n");
    return 0;
  }
  if (what == "cloud") {
    json result;
    if (!AwaitJob(client,
                  client.Post(std::format("/v1/games/{}/saves/cloud", Seg(argv[1])),
                              json{{"action", argv[2]}}.dump(), "application/json"),
                  result))
      return 1;
    std::printf("%s\n", result.value("state", std::string()).c_str());
    for (const json& location : result.value("locations", json::array())) {
      const std::string moved = location.value("moved", std::string());
      std::printf("  %s  %s%s\n    %s\n", location.value("name", std::string()).c_str(),
                  location.value("state", std::string()).c_str(),
                  moved.empty() ? "" : std::format(" ({}ed)", moved).c_str(),
                  location.value("path", std::string()).c_str());
    }
    return 0;
  }
  if (what == "folder") {
    const bool add = std::string_view(argv[2]) == "add";
    const std::string path =
        add ? std::filesystem::absolute(argv[3]).lexically_normal().string() : std::string(argv[3]);
    json body = {{add ? "add" : "remove", path}};
    if (argc == 5) body["matching"] = argv[4];
    const std::optional<json> answer = Reply(client.Post(
        std::format("/v1/games/{}/saves/folders", Seg(argv[1])), body.dump(), "application/json"));
    if (!answer) return 1;
    for (const json& kept : answer->value("extra_paths", json::array()))
      if (kept.is_string()) std::printf("%s\n", kept.get<std::string>().c_str());
    return 0;
  }
  if (what == "pin" || what == "unpin") {
    if (!Reply(client.Patch(std::format("/v1/games/{}/saves/{}", Seg(argv[1]), Seg(argv[2])),
                            json{{"pinned", what == "pin"}}.dump(), "application/json")))
      return 1;
    return 0;
  }
  if (what == "delete") {
    if (!Reply(client.Delete(std::format("/v1/games/{}/saves/{}", Seg(argv[1]), Seg(argv[2])))))
      return 1;
    return 0;
  }
  if (what == "search") {
    const std::optional<json> reply =
        Reply(client.Get(std::format("/v1/saves/entries?q={}", Seg(argv[1]))));
    if (!reply) return 1;
    for (const json& entry : reply->value("entries", json::array())) {
      const std::string alias = entry.value("alias_of", std::string());
      std::printf("%s%s\n", entry.value("name", std::string()).c_str(),
                  alias.empty() ? "" : std::format("  (same as {})", alias).c_str());
    }
    return 0;
  }
  if (update) {
    json result;
    if (!AwaitJob(client, client.Post("/v1/saves/manifest/update"), result)) return 1;
  }
  const std::optional<json> reply = Reply(client.Get("/v1/saves/manifest"));
  if (!reply) return 1;
  const json state = *reply;
  const auto when = [](std::int64_t at) {
    return at > 0 ? std::format("{:%Y-%m-%d %H:%M}",
                                std::chrono::sys_seconds(std::chrono::seconds(at)))
                  : std::string("never");
  };
  std::printf("%s\n%lld games, downloaded %s, checked %s\n",
              state.value("url", std::string()).c_str(),
              static_cast<long long>(state.value("games", 0)),
              when(state.value("fetched_at", std::int64_t{0})).c_str(),
              when(state.value("checked_at", std::int64_t{0})).c_str());
  return 0;
}

int CmdTricks(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr,
                 "usage: mira tricks <id> <verb>\n"
                 "  runs a winetricks verb (e.g. corefonts, vcrun2019, win10) against this\n"
                 "  game's own prefix. Runs in the background; watch `mira watch` for\n"
                 "  tricks.finished/.failed.\n");
    return 2;
  }
  const std::string id = argv[0];
  const std::string verb = argv[1];

  auto client = Connect();
  const json body = {{"verb", verb}};
  if (!Reply(client.Post(std::format("/v1/games/{}/tricks", Seg(id)), body.dump(),
                         "application/json")))
    return 1;
  std::puts("running: watch `mira watch` for tricks.finished/.failed");
  return 0;
}

int CmdMetadata(int argc, char** argv) {
  if (argc < 1) {
    std::fprintf(stderr,
                 "usage: mira metadata <id> [--refresh]\n"
                 "       mira metadata <id> --matches [QUERY]\n"
                 "       mira metadata <id> --wrong\n"
                 "       mira metadata <id> --match N | --match-id STEAMGRIDDB_ID\n"
                 "  prints cached cover-art/store-info JSON; --refresh re-fetches first.\n"
                 "  --matches lists SteamGridDB's matches for the game's name; --match N takes\n"
                 "  art from the Nth of them instead (0 goes back to the top match). --wrong\n"
                 "  says the art is for the wrong game and moves to the next match.\n");
    return 2;
  }
  const std::string id = argv[0];
  const std::string_view flag = argc > 1 ? argv[1] : "";
  auto client = Connect();

  if (flag == "--refresh") {
    if (!Reply(client.Post(std::format("/v1/games/{}/metadata/refresh", Seg(id))))) return 1;
    std::puts("fetching: watch `mira watch` for game.metadata_ready/.metadata_failed");
    return 0;
  }

  if (flag == "--wrong") {
    const std::optional<json> reply =
        Reply(client.Post(std::format("/v1/games/{}/metadata/wrong-match", Seg(id))));
    if (!reply) return 1;
    const json match = reply->value("match", json::object());
    std::printf("switched to \"%s\" (SteamGridDB %lld), fetching its art\n",
                match.value("name", "").c_str(),
                static_cast<long long>(match.value("id", std::int64_t{0})));
    return 0;
  }

  if (flag == "--matches" || flag == "--match" || flag == "--match-id") {
    std::int64_t chosen_id = -1;
    // A typo must not read as 0, which means "back to the top match".
    const auto number = [&]() -> std::optional<std::int64_t> {
      std::int64_t value = 0;
      const std::string_view text = argc > 2 ? argv[2] : "";
      const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
      if (text.empty() || ec != std::errc() || end != text.data() + text.size())
        return std::nullopt;
      return value;
    };
    if (flag == "--match-id") chosen_id = number().value_or(-1);
    if (flag == "--matches" || flag == "--match") {
      httplib::Params params;
      if (flag == "--matches" && argc > 2) params.emplace("q", argv[2]);
      const std::optional<json> res_reply = Reply(client.Get(
          std::format("/v1/games/{}/metadata/matches", Seg(id)), params, httplib::Headers{}));
      if (!res_reply) return 1;
      const json body = *res_reply;
      const json& matches = body["matches"];
      if (flag == "--matches") {
        const std::int64_t chosen = body.value("chosen", std::int64_t{0});
        int n = 0;
        for (const json& match : matches) {
          const std::int64_t match_id = match.value("id", std::int64_t{0});
          const bool active = chosen == 0 ? n == 0 : chosen == match_id;
          std::printf("%s%2d  %-10lld %s\n", active ? "*" : " ", ++n,
                      static_cast<long long>(match_id), match.value("name", "").c_str());
        }
        if (matches.empty()) std::puts("no matches");
        return 0;
      }
      const std::int64_t n = number().value_or(-1);
      if (n == 0) {
        chosen_id = 0;
      } else if (n < 1 || n > static_cast<std::int64_t>(matches.size())) {
        std::fprintf(stderr, "mira: pick a number from `mira metadata %s --matches`\n", id.c_str());
        return 2;
      } else {
        chosen_id = matches[n - 1].value("id", std::int64_t{0});
      }
    }
    if (chosen_id < 0) {
      std::fprintf(stderr, "usage: mira metadata <id> --match-id STEAMGRIDDB_ID\n");
      return 2;
    }
    if (!Reply(client.Post(std::format("/v1/games/{}/metadata/match", Seg(id)),
                           json{{"steamgriddb_id", chosen_id}}.dump(), "application/json")))
      return 1;
    std::puts("fetching art from the chosen match");
    return 0;
  }

  const std::optional<json> reply =
      Reply(client.Get(std::format("/v1/games/{}/metadata", Seg(id))));
  if (!reply) return 1;
  std::cout << reply->dump(2) << '\n';
  return 0;
}

// GET /v1/hidden's {password, locked}, or null after printing why it failed.
json HiddenState(httplib::Client& client) {
  auto res = client.Get("/v1/hidden");
  if (!Ok(res)) {
    PrintError(res);
    return nullptr;
  }
  return json::parse(res->body);
}

const char* HiddenStateText(const json& state) {
  if (!state.value("password", false)) return "hidden games have no password";
  return state.value("locked", true) ? "hidden games are locked" : "hidden games are unlocked";
}

int CmdHiddenPassword(httplib::Client& client, const json& state, bool remove) {
  const bool had = state.value("password", false);
  if (remove && !had) {
    std::puts("hidden games have no password");
    return 0;
  }
  json body = json::object();
  if (had) body["current"] = ReadSecret("current password: ");
  std::string password;
  if (!remove) {
    password = ReadSecret("new password: ");
    if (password.empty()) {
      std::fprintf(
          stderr,
          "mira: nothing entered (to remove the password: mira hidden password --remove)\n");
      return 2;
    }
    if (ReadSecret("new password again: ") != password) {
      std::fprintf(stderr, "mira: the two passwords differ\n");
      return 2;
    }
  }
  body["password"] = password;
  if (!Reply(client.Put("/v1/hidden/password", body.dump(), "application/json"))) return 1;
  std::puts(remove ? "password removed"
            : had  ? "password changed"
                   : "password set (lock now with `mira hidden lock`)");
  return 0;
}

int CmdHidden(int argc, char** argv) {
  const std::string_view action = argc > 0 ? argv[0] : "status";
  // Only password takes an option, and only --remove.
  const bool extra =
      argc > (action == "password" && argc > 1 && std::string_view(argv[1]) == "--remove" ? 2 : 1);
  if ((action != "status" && action != "unlock" && action != "lock" && action != "password") ||
      extra) {
    std::fprintf(stderr,
                 "usage: mira hidden [status]          whether hidden games are locked\n"
                 "       mira hidden unlock | lock\n"
                 "       mira hidden password [--remove]   set, change or remove the password\n");
    return 2;
  }
  auto client = Connect();
  const json state = HiddenState(client);
  if (state.is_null()) return 1;
  if (action == "status") {
    std::puts(HiddenStateText(state));
    return 0;
  }
  if (action == "password")
    return CmdHiddenPassword(client, state, argc > 1 && std::string_view(argv[1]) == "--remove");
  if (!state.value("password", false) || state.value("locked", true) == (action == "lock")) {
    std::puts(HiddenStateText(state));
    return 0;
  }
  const httplib::Result res =
      action == "lock"
          ? client.Post("/v1/hidden/lock")
          : client.Post("/v1/hidden/unlock", json{{"password", ReadSecret("password: ")}}.dump(),
                        "application/json");
  if (!Ok(res)) {
    PrintError(res);
    return 1;
  }
  std::puts(HiddenStateText(json::parse(res->body)));
  return 0;
}

int CmdList(int argc, char** argv) {
  std::string status_filter, tag_filter;
  for (int i = 0; i < argc; ++i) {
    const std::string_view arg = argv[i];
    if (arg == "--status" && i + 1 < argc)
      status_filter = argv[++i];
    else if (arg == "--tag" && i + 1 < argc)
      tag_filter = argv[++i];
    else {
      std::fprintf(stderr, "mira: unknown list option \"%s\"\n", argv[i]);
      return 2;
    }
  }
  auto client = Connect();
  std::string path = "/v1/games";
  std::string query;
  if (!status_filter.empty()) query += "status=" + Seg(status_filter) + "&";
  if (!tag_filter.empty()) query += "tag=" + Seg(tag_filter) + "&";
  if (!query.empty()) {
    query.pop_back();  // trailing '&'
    path += "?" + query;
  }
  const std::optional<json> reply = Reply(client.Get(path));
  if (!reply) return 1;
  json games = *reply;
  if (tag_filter == "hidden") {
    if (const json state = HiddenState(client);
        state.is_object() && state.value("password", false) && state.value("locked", true))
      std::fputs("hidden games are locked: mira hidden unlock\n", stderr);
  }
  if (games.empty()) {
    std::puts("(no games)");
    return 0;
  }
  for (const json& game : games) {
    std::printf("%-24s %-10s %-8s %s%s\n", game.value("id", "").c_str(),
                game.value("status", "").c_str(), game.value("setup", "").c_str(),
                game.value("name", "").c_str(),
                game.value("platform", "") == "windows" ? "  (windows)" : "");
  }
  return 0;
}

int CmdShow(int argc, char** argv) {
  if (argc < 1) {
    std::fprintf(stderr, "usage: mira show <id> [--effective]\n");
    return 2;
  }
  const std::string id = argv[0];
  const bool effective = argc > 1 && std::string_view(argv[1]) == "--effective";
  if (argc > (effective ? 2 : 1)) {
    std::fprintf(stderr, "usage: mira show <id> [--effective]\n");
    return 2;
  }

  auto client = Connect();
  const std::optional<json> reply =
      Reply(client.Get(effective ? std::format("/v1/games/{}/config", Seg(id))
                                 : std::format("/v1/games/{}", Seg(id))));
  if (!reply) return 1;
  std::cout << reply->dump(2) << '\n';
  return 0;
}

// The config schema, or an empty array when mirad can't say.
json FetchSchema(httplib::Client& client) {
  auto res = client.Get("/v1/config/schema");
  if (!Ok(res)) return json::array();
  json schema = json::parse(res->body, nullptr, false);
  return schema.is_array() ? schema : json::array();
}

// A string setting keeps its text as written; anything else, or an unknown key, parses as JSON.
json SettingValue(const json& schema, const std::string& key, const std::string& text) {
  for (const json& entry : schema) {
    if (entry.value("key", "") == key && entry.value("type", "") == "a string") return text;
  }
  json value = json::parse(text, nullptr, false);
  return value.is_discarded() ? json(text) : value;
}

int CmdSet(int argc, char** argv) {
  if (argc < 1) {
    std::fprintf(stderr,
                 "usage: mira set <id> [--name N] [--exe PATH] [--args ARGS]\n"
                 "                     [--runner kind:name] [--data-dir PATH]\n"
                 "                     [--install-path PATH] [--env KEY=VALUE]...\n"
                 "                     [--tag NAME]... [--untag NAME]...\n"
                 "                     [--override dotted.key=VALUE]... [--unset dotted.key]...\n"
                 "  --tag hidden leaves this game out of `mira list`/GET /v1/games by\n"
                 "  default (still reachable via --tag hidden or `mira show`).\n");
    return 2;
  }
  const std::string id = argv[0];
  json patch = json::object();      // -> PATCH /v1/games/{id}: this game's own fields
  json overrides = json::object();  // -> PATCH /v1/games/{id}/config: overrides of global settings
  json env = json::object();
  std::vector<std::string> add_tags, remove_tags;

  for (int i = 1; i < argc; ++i) {
    const std::string_view arg = argv[i];
    bool missing = false;
    const auto next = [&]() -> std::string {
      if (i + 1 < argc) return argv[++i];
      missing = true;
      return {};
    };
    if (arg == "--name") {
      patch["name"] = next();
    } else if (arg == "--exe") {
      patch["exe_path"] = next();
    } else if (arg == "--args") {
      patch["args"] = next();
    } else if (arg == "--runner") {
      patch["runner_ref"] = next();
    } else if (arg == "--data-dir") {
      patch["data_dir"] = next();
    } else if (arg == "--install-path") {
      patch["install_path"] = next();
    } else if (arg == "--env") {
      const std::string kv = next();
      if (const auto split = mira::strings::SplitOnce(kv, '=')) {
        env[std::string(split->first)] = split->second;
      } else {
        missing = true;
      }
    } else if (arg == "--tag") {
      add_tags.push_back(next());
    } else if (arg == "--untag") {
      remove_tags.push_back(next());
    } else if (arg == "--override") {
      const std::string kv = next();
      if (const auto split = mira::strings::SplitOnce(kv, '=')) {
        overrides[std::string(split->first)] = split->second;  // typed by the schema after Connect
      } else {
        missing = true;
      }
    } else if (arg == "--unset") {
      const std::string key = next();
      if (!missing) overrides[key] = nullptr;
    } else {
      std::fprintf(stderr, "mira: unknown set option \"%s\"\n", argv[i]);
      return 2;
    }
    if (missing) {
      std::fprintf(stderr, "mira: %s needs a value%s\n", std::string(arg).c_str(),
                   arg == "--env" || arg == "--override" ? " as KEY=VALUE" : "");
      return 2;
    }
  }
  auto client = Connect();
  // --env adds to the game's launch.env list, starting it from Settings' list.
  if (!env.empty()) {
    const std::optional<json> reply =
        Reply(client.Get(std::format("/v1/games/{}/config", Seg(id))));
    if (!reply) return 1;
    json list = reply->value("launch.env", json::object()).value("value", json::array());
    for (const auto& [key, value] : env.items())
      mira::config::SetEnvEntry(list, key, value.get<std::string>());
    overrides["launch.env"] = std::move(list);
  }
  if (!overrides.empty()) {
    const json schema = FetchSchema(client);
    for (auto& entry : overrides.items()) {
      if (entry.value().is_string())
        entry.value() = SettingValue(schema, entry.key(), entry.value().get<std::string>());
    }
  }
  bool changed = false;

  // --tag/--untag go through the batch PATCH, which adds and removes on the server instead of
  // replacing the whole list from one read here.
  if (!add_tags.empty() || !remove_tags.empty()) {
    const json body = {
        {"ids", json::array({id})}, {"add_tags", add_tags}, {"remove_tags", remove_tags}};
    if (!Reply(client.Patch("/v1/games", body.dump(), "application/json"))) return 1;
    changed = true;
  }

  if (!patch.empty()) {
    if (!Reply(
            client.Patch(std::format("/v1/games/{}", Seg(id)), patch.dump(), "application/json")))
      return 1;
    changed = true;
  }
  if (!overrides.empty()) {
    if (!Reply(client.Patch(std::format("/v1/games/{}/config", Seg(id)), overrides.dump(),
                            "application/json")))
      return 1;
    changed = true;
  }

  std::puts(changed ? "updated" : "nothing to do");
  return 0;
}

int CmdConfig(int argc, char** argv) {
  if (argc < 1) {
    std::fprintf(stderr, "usage: mira config get|set|list|reset [args...]\n");
    return 2;
  }
  const std::string_view sub = argv[0];
  auto client = Connect();

  if (sub == "list") {
    const std::optional<json> reply = Reply(client.Get("/v1/config/schema"));
    if (!reply) return 1;
    for (const json& entry : *reply) {
      std::printf("%-32s %-8s %-9s %s\n", entry.value("key", "").c_str(),
                  entry.value("type", "").c_str(), entry.value("scope", "").c_str(),
                  entry.value("doc", "").c_str());
    }
    return 0;
  }

  if (sub == "get") {
    if (argc < 2) {
      std::fprintf(stderr, "usage: mira config get <key>\n");
      return 2;
    }
    // Asked for by name, so a secret is printed as stored.
    const std::optional<json> reply = Reply(client.Get("/v1/config?reveal=1"));
    if (!reply) return 1;
    json document = *reply;
    json::json_pointer pointer;
    std::string flat(argv[1]);
    for (char& c : flat) {
      if (c == '.') c = '/';
    }
    pointer = json::json_pointer("/" + flat);
    if (!document.contains(pointer)) {
      std::fprintf(stderr, "mira: unknown setting \"%s\"\n", argv[1]);
      return 1;
    }
    std::cout << document[pointer].dump() << '\n';
    return 0;
  }

  if (sub == "set") {
    if (argc < 3) {
      std::fprintf(stderr, "usage: mira config set <key> <value>\n");
      return 2;
    }
    const json value = SettingValue(FetchSchema(client), argv[1], argv[2]);

    std::string flat(argv[1]);
    json patch = json::object();
    json* cursor = &patch;
    size_t start = 0;
    while (true) {
      const size_t dot = flat.find('.', start);
      const std::string segment = flat.substr(start, dot == std::string::npos ? dot : dot - start);
      if (dot == std::string::npos) {
        (*cursor)[segment] = value;
        break;
      }
      cursor = &(*cursor)[segment];
      start = dot + 1;
    }
    if (!Reply(client.Patch("/v1/config", patch.dump(), "application/json"))) return 1;
    std::puts("ok");
    return 0;
  }

  if (sub == "reset") {
    const bool all = argc > 1 && std::string_view(argv[1]) == "--all";
    if (argc < 2) {
      std::fprintf(stderr, "mira: name the setting to reset, or --all for every one\n");
      return 2;
    }
    const std::string path =
        all ? "/v1/config/reset" : std::format("/v1/config/reset?key={}", Seg(argv[1]));
    if (!Reply(client.Post(path))) return 1;
    std::puts("ok");
    return 0;
  }

  std::fprintf(stderr, "mira: unknown config subcommand \"%.*s\"\n", static_cast<int>(sub.size()),
               sub.data());
  return 2;
}

int CmdWatch() {
  auto client = Connect();
  client.set_read_timeout(std::chrono::hours(24 * 365));  // events can be arbitrarily far apart
  std::string buffer;
  auto res = client.Get("/v1/events", [&](const char* data, size_t length) {
    buffer.append(data, length);
    size_t pos;
    while ((pos = buffer.find("\n\n")) != std::string::npos) {
      std::cout << buffer.substr(0, pos) << "\n---\n";
      std::cout.flush();
      buffer.erase(0, pos + 2);
    }
    return true;
  });
  if (!Ok(res)) {
    PrintError(res);
    return 1;
  }
  return 0;
}

// What Mira uses that isn't installed (an AppImage brings none of it), and the command that
// installs it.
void PrintMissingPackages() {
  const nlohmann::json report = mira::system::Report();
  if (report["missing"].empty() && report["unavailable"].empty()) return;
  std::puts("\nnot installed:");
  for (const nlohmann::json& item : report["missing"]) {
    std::printf("  %-12s %s\n", item.value("package", "").c_str(),
                item.value("purpose", "").c_str());
  }
  for (const nlohmann::json& item : report["unavailable"]) {
    std::printf("  %-12s %s (no package for %s)\n", item.value("tool", "").c_str(),
                item.value("purpose", "").c_str(), report.value("distro", "").c_str());
  }
  std::string install;
  for (const nlohmann::json& part : report["install"])
    install += (install.empty() ? "" : " ") + part.get<std::string>();
  if (install.empty()) {
    if (!report["missing"].empty()) std::puts("install them with your system's package manager");
    return;
  }
  std::printf("install them with:\n  sudo %s\n", install.c_str());
  if (report.value("restart", false)) std::puts("then restart");
}

int CmdSetup(int argc, char** argv) {
  // Local only, like `daemon`: writes user-level files, no mirad involved.
  bool remove = false;
  bool uninstall = false;
  for (int i = 0; i < argc; ++i) {
    const std::string_view arg = argv[i];
    if (arg == "--remove") {
      remove = true;
    } else if (arg == "--uninstall") {
      remove = true;
      uninstall = true;
    } else {
      std::fprintf(stderr, "usage: mira setup [--remove] [--uninstall]\n");
      return 2;
    }
  }

  const mira::setup::SetupPaths paths = mira::setup::DefaultPaths();
  const char* appimage_env = std::getenv("APPIMAGE");
  if (uninstall) {
    // Launched from the menu there's no terminal to ask in, so use whichever
    // dialog tool is installed; refuse if there's none.
    constexpr const char* kQuestion = "Uninstall Mira? Your games, settings and prefixes are kept.";
    if (!isatty(STDIN_FILENO)) {
      const std::string ask = std::format(
          "if command -v zenity >/dev/null; then zenity --question --text='{0}'; "
          "elif command -v kdialog >/dev/null; then kdialog --yesno '{0}'; "
          "elif command -v yad >/dev/null; then yad --text='{0}'; "
          "else exit 2; fi 2>/dev/null",
          kQuestion);
      const int answer = std::system(ask.c_str());
      if (answer != 0 && WIFEXITED(answer) && WEXITSTATUS(answer) == 2) {  // 2: no dialog tool
        std::system(
            "notify-send 'Mira' 'Run \"mira setup --uninstall\" in a terminal to remove Mira.' "
            "2>/dev/null");
        return 1;
      }
      if (answer != 0) return WIFEXITED(answer) && WEXITSTATUS(answer) == 1 ? 0 : 1;  // 1: declined
    } else {
      std::printf("%s [y/N] ", kQuestion);
      std::string answer;
      std::getline(std::cin, answer);
      if (answer != "y" && answer != "Y") return 0;
    }
  }
  if (remove) {
    const auto removed = mira::setup::Remove(paths);
    if (!removed) {
      std::fprintf(stderr, "%s\n", removed.error().message.c_str());
      return 1;
    }
    for (const auto& path : *removed) std::printf("removed %s\n", path.c_str());
    bool removed_appimage = false;
    if (uninstall) {
      std::error_code ec;
      // Where the wrapper extracts to.
      const auto cache =
          mira::paths::EnvOr("XDG_CACHE_HOME", mira::paths::Home() / ".cache") / "mira-appimage";
      const auto count = std::filesystem::remove_all(cache, ec);
      if (ec)
        std::fprintf(stderr, "couldn't remove %s: %s\n", cache.c_str(), ec.message().c_str());
      else if (count > 0)
        removed_appimage = true;
      if (appimage_env && *appimage_env && std::filesystem::remove(appimage_env, ec)) {
        std::printf("removed %s\n", appimage_env);
        removed_appimage = true;
      } else if (ec) {
        std::fprintf(stderr, "couldn't remove %s: %s\n", appimage_env, ec.message().c_str());
        return 1;
      }
    }
    if (removed->empty() && !removed_appimage) std::puts("nothing to remove");
    return 0;
  }

  const char* appimage = appimage_env;
  if (!appimage || !*appimage) {
    std::fprintf(stderr, "mira: run this from the AppImage: ./Mira-x86_64.AppImage setup\n");
    return 1;
  }
  const std::filesystem::path self = std::filesystem::read_symlink("/proc/self/exe");
  const std::filesystem::path icon =
      self.parent_path().parent_path() / "share/icons/hicolor/256x256/apps/mira.png";

  const auto written = mira::setup::Install(paths, appimage, icon);
  if (!written) {
    std::fprintf(stderr, "mira: %s\n", written.error().message.c_str());
    return 1;
  }
  for (const auto& path : *written) std::printf("wrote %s\n", path.c_str());
  std::system(std::format("update-desktop-database -q {} >/dev/null 2>&1",
                          mira::strings::ShellQuote(paths.applications_dir.string()))
                  .c_str());
  // A running mirad points the games' menu entries at the new wrapper.
  if (auto synced = ConnectRunning().Post("/v1/desktop-entries/sync");
      synced && synced->status == 200) {
    std::puts("updated the games' menu entries");
  }

  const char* path_env = std::getenv("PATH");
  if (!path_env || std::string(path_env).find(paths.bin_dir.string()) == std::string::npos) {
    std::printf("note: %s isn't on PATH -- add it to use `mira` from a shell\n",
                paths.bin_dir.c_str());
  }
  PrintMissingPackages();
  return 0;
}

void PrintUsage() {
  std::puts(
      "usage: mira <command> [args...]\n"
      "\n"
      "commands:\n"
      "  status                 check whether Mira is running\n"
      "  setup [--remove|--uninstall]   add mira to PATH and the app menu;\n"
      "                         --uninstall also deletes the AppImage\n"
      "                         (run from the AppImage: Mira-x86_64.AppImage setup)\n"
      "  scan                   scan all library roots now\n"
      "  runners                list installed Proton/Wine builds\n"
      "  runners sources [proton|wine]            list where builds download from\n"
      "  runners catalog [--kind K] [--source ID] list downloadable versions\n"
      "  runners download --kind K --tag TAG [--source ID]   download and install one\n"
      "  runners updates | update <kind:name>     list or install newer builds\n"
      "  runners tools [install umu|winetricks|rclone]   check or install runner helpers\n"
      "  launch <id> [--here|--stream] [--saves keep_local|use_cloud|skip]\n"
      "                         launch a game (or hand it to Steam for a\n"
      "                         Steam game, depending on steam.launch_mode);\n"
      "                         --here or --stream picks which computer it runs on;\n"
      "                         --saves settles a cloud save conflict\n"
      "  stop <id>              stop a running game\n"
      "  stream-serve <id>      launch a game and wait for it; Sunshine runs this\n"
      "  open-url <url>         open a sign-in link in the app it belongs to\n"
      "  run <id> --exe PATH [--args ARGS]        run an arbitrary exe in this\n"
      "                         game's prefix, which is how you run an installer by\n"
      "                         hand\n"
      "  install <id> [--interactive] [--installer PATH]   run its\n"
      "                         installer (silent for Inno/NSIS, otherwise shown)\n"
      "  install <id> --info|--progress           describe the installer / check progress\n"
      "  confirm <id> [--name N] [--exe PATH] [--app|--game] [--installer|--program]\n"
      "          [--steam-appid N]   set up a game that's waiting to be\n"
      "  list [--status S] [--tag T]        list games (hidden-tagged ones excluded\n"
      "                         by default; --tag hidden lists exactly those)\n"
      "  show <id> [--effective] show one game, or its resolved settings\n"
      "  set <id> [flags...]    correct a game's auto-detected configuration\n"
      "  remove <id> [--delete-files] [--delete-prefix] [--delete-metadata] [--purge]\n"
      "  add <install_path> <exe_path> [--name N] [--platform windows|native] [--installer]\n"
      "  relocate <id>           move a game's files into Mira's canonical layout\n"
      "  library relocate        relocate every tracked game (see `mira relocate`)\n"
      "  library hide|unhide <source> <ref>...   hide or show owned titles, installed or not\n"
      "  hidden [status]        whether hidden games are locked\n"
      "  hidden unlock|lock     unlock or lock hidden games (asks for the password)\n"
      "  hidden password [--remove]   set, change or remove the hidden games' password\n"
      "  steam scan             detect installed Steam games\n"
      "  steam status online|invisible   set your Steam friends status\n"
      "  lutris import          import games from Lutris's own database\n"
      "  heroic import          import games Heroic Games Launcher installed\n"
      "  launcher list|install|import|open   Battle.net, Ubisoft Connect and EA app\n"
      "  store [list]           list the stores: Epic, GOG, itch, Amazon Games, Humble Bundle\n"
      "  store <id> status|setup|login|logout|import   one store's tool and account\n"
      "  store itch collections [list|add <link>|remove <id>]\n"
      "  store humble bundles | download <bundle-key> [item-numbers]\n"
      "  desktop-entries list    list already-installed .desktop entries that could become games\n"
      "  desktop-entries import <id> [<id>...]   add the picked ones (covers Flatpak apps too)\n"
      "  gamemode status         check whether GameMode is installed/running\n"
      "  metadata <id> [--refresh | --matches [QUERY] | --wrong | --match N | --match-id ID]\n"
      "                         cached cover-art/store info, or pick its SteamGridDB match\n"
      "  achievements <id> [--refresh]   a Steam, GOG or Epic game's achievements\n"
      "  saves <id>             where a game keeps its saves, and its backups\n"
      "  saves backup <id>      back up a game's saves now\n"
      "  saves restore|delete <id> <backup>   put a backup's files back, or delete it\n"
      "  saves folder <id> add|remove <path> [<pattern>]   a folder the game keeps saves in\n"
      "  saves pin|unpin <id> <backup>   keep a backup past saves.keep, or let it go\n"
      "  saves cloud <id> check|sync|download|upload   a GOG or Epic game's cloud saves\n"
      "  saves manifest [--update] | search <name>   the list of where games keep saves\n"
      "  tricks <id> <verb>     run a winetricks verb against this game's prefix\n"
      "  config get|set|list|reset [args...]\n"
      "  watch                  tail the event stream\n");
}

}  // namespace

int Dispatch(int argc, char** argv) {
  if (argc < 2) {
    PrintUsage();
    return 2;
  }
  const std::string_view command = argv[1];
  char** rest = argv + 2;
  const int rest_argc = argc - 2;

  if (command == "--help" || command == "-h" || command == "help") {
    PrintUsage();
    return 0;
  }
  if (command == "status") return CmdStatus();
  if (command == "scan") return CmdScan();
  if (command == "runners") return CmdRunners(rest_argc, rest);
  if (command == "launch") return CmdLaunch(rest_argc, rest);
  if (command == "stop") return CmdStop(rest_argc, rest);
  if (command == "stream-serve") return CmdStreamServe(rest_argc, rest);
  if (command == "open-url") return CmdOpenUrl(rest_argc, rest);
  if (command == "run") return CmdRun(rest_argc, rest);
  if (command == "install") return CmdInstall(rest_argc, rest);
  if (command == "confirm") return CmdConfirm(rest_argc, rest);
  if (command == "relocate") return CmdRelocate(rest_argc, rest);
  if (command == "remove") return CmdRemove(rest_argc, rest);
  if (command == "add") return CmdAdd(rest_argc, rest);
  if (command == "steam") return CmdSteam(rest_argc, rest);
  if (command == "lutris") return CmdLutris(rest_argc, rest);
  if (command == "heroic") return CmdHeroic(rest_argc, rest);
  if (command == "launcher") return CmdLauncher(rest_argc, rest);
  if (command == "store") return CmdStore(rest_argc, rest);
  if (command == "library") return CmdLibrary(rest_argc, rest);
  if (command == "desktop-entries") return CmdDesktopEntries(rest_argc, rest);
  if (command == "gamemode") return CmdGameMode(rest_argc, rest);
  if (command == "metadata") return CmdMetadata(rest_argc, rest);
  if (command == "achievements") return CmdAchievements(rest_argc, rest);
  if (command == "saves") return CmdSaves(rest_argc, rest);
  if (command == "tricks") return CmdTricks(rest_argc, rest);
  if (command == "setup") return CmdSetup(rest_argc, rest);
  if (command == "list") return CmdList(rest_argc, rest);
  if (command == "hidden") return CmdHidden(rest_argc, rest);
  if (command == "show") return CmdShow(rest_argc, rest);
  if (command == "set") return CmdSet(rest_argc, rest);
  if (command == "config") return CmdConfig(rest_argc, rest);
  if (command == "watch") return CmdWatch();

  std::fprintf(stderr, "mira: unknown command \"%.*s\"\n", static_cast<int>(command.size()),
               command.data());
  PrintUsage();
  return 2;
}

int main(int argc, char** argv) {
  // A reply that isn't the JSON it should be throws out of whichever command read it.
  try {
    return Dispatch(argc, argv);
  } catch (const std::exception& error) {
    std::fprintf(stderr, "mira: unexpected reply from mirad: %s\n", error.what());
    return 1;
  }
}
