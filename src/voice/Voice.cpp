#include "voice/Voice.h"

#include <fcntl.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <format>
#include <fstream>
#include <json.hpp>

#include "achievements/Achievements.h"
#include "core/Command.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/Strings.h"
#include "net/Http.h"
#include "runner/Downloader.h"
#include "runner/Exec.h"

namespace mira::voice {
namespace fs = std::filesystem;

namespace {

constexpr const char* kModelUrl = "https://huggingface.co/ggerganov/whisper.cpp/resolve/main/";

const Model& ChosenModel(const config::Config& config) {
  const std::string id = config.GetString("voice.local_model");
  const auto found = std::ranges::find_if(Models(), [&](const Model& m) { return m.id == id; });
  return found != Models().end() ? *found : Models()[1];
}

fs::path ModelDir() {
  return paths::EnvOr("XDG_CACHE_HOME", paths::Home() / ".cache") / "mira" / "whisper";
}

// One server per settings folder, so a test's mirad never meets the user's.
fs::path RuntimeFile(const config::Config& config, const char* extension) {
  const size_t hash = std::hash<std::string>{}(config.File().parent_path().string());
  return paths::RuntimeDir() / "mira" /
         std::format("whisper-{:08x}.{}", hash & 0xffffffff, extension);
}

bool Accepts(const fs::path& socket_path) {
  const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return false;
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  std::strncpy(address.sun_path, socket_path.c_str(), sizeof(address.sun_path) - 1);
  const bool connected =
      ::connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0;
  ::close(fd);
  return connected;
}

// A server a mirad that was killed left running, found by the pid it wrote.
void StopLeftover(const fs::path& pid_file) {
  std::ifstream in(pid_file);
  pid_t pid = 0;
  if (!(in >> pid) || pid <= 0) return;
  std::error_code ec;
  const fs::path exe = fs::read_symlink(std::format("/proc/{}/exe", pid), ec);
  if (!ec && exe.filename() == "whisper-server") ::kill(pid, SIGTERM);
}

// The last line it wrote, which says why it stopped.
std::string LastLine(const fs::path& file) {
  std::ifstream in(file);
  std::string last;
  for (std::string line; std::getline(in, line);) {
    if (!strings::Trim(line).empty()) last = strings::Trim(line);
  }
  return last;
}

Error Failed(std::string message, std::string fix_key) {
  return Error{.code = "transcribe_failed",
               .message = std::move(message),
               .hint = {},
               .fix = Fix::Setting(std::move(fix_key))};
}

// Sends `wav` as a whisper.cpp server and OpenAI's API both take it, and reads back the text.
Result<std::string> Post(net::Request request, std::string wav, const std::string& model,
                         const Error& unreachable) {
  request.method = "POST";
  request.allow_file = false;
  request.timeout = std::chrono::seconds(60);
  request.form = {{.name = "file", .value = std::move(wav), .filename = "speech.wav"},
                  {.name = "response_format", .value = "json"}};
  if (!model.empty()) request.form.push_back({.name = "model", .value = model});

  Result<net::Response> response = net::Fetch(request);
  if (!response) {
    // curl's reason is long for a client's toast; it's in the log.
    log::Warn("speech to text server {}: {}", request.url, response.error().message);
    return std::unexpected(unreachable);
  }
  const nlohmann::json body = nlohmann::json::parse(response->body, nullptr, false);
  if (response->status < 400 && body.is_object() && body.contains("text") &&
      body["text"].is_string())
    return strings::Trim(body["text"].get<std::string>());

  Error error = unreachable;
  error.message = "The speech to text server answered " + std::to_string(response->status);
  if (body.is_object() && body.contains("error")) {
    const nlohmann::json& detail = body["error"];
    error.message += ": " + (detail.is_object()   ? detail.value("message", detail.dump())
                             : detail.is_string() ? detail.get<std::string>()
                                                  : detail.dump());
  }
  error.hint.clear();
  if (response->status == 401 || response->status == 403) {
    error.hint = "Check the API key.";
    error.fix = Fix::Setting("voice.api_key");
  }
  return std::unexpected(error);
}

}  // namespace

const std::vector<Model>& Models() {
  static const std::vector<Model> models = {
      {"tiny", "ggml-tiny-q5_1.bin", 32152673,
       "818710568da3ca15689e31a743197b520007872ff9576237bda97bd1b469c3d7"},
      {"base", "ggml-base-q5_1.bin", 59707625,
       "422f1ae452ade6f30a004d7e5c6a43195e4433bc370bf23fac9cc591f01a8898"},
      {"small", "ggml-small-q5_1.bin", 190085487,
       "ae85e4a935d7a567bd102fe55afc16bb595bdb618e11b2fc7591bc08120411bb"},
  };
  return models;
}

fs::path ManagedServerPath(const config::Config& config) {
  const auto installed = runner::InstalledToolOf(config, "whisper");
  return installed && fs::exists(installed->binary) ? installed->binary : fs::path();
}

fs::path ManagedModelPath(const config::Config& config) {
  return ModelDir() / ChosenModel(config).file;
}

Result<void> CheckReady(const config::Config& config) {
  const std::string mode = config.GetString("voice.mode");
  if (mode == "managed") {
    if (ManagedServerPath(config).empty() || !fs::exists(ManagedModelPath(config)))
      return Err("voice_not_set_up", "Voice typing isn't set up",
                 "Press Speak in big screen's search to download it.");
    return {};
  }
  const bool server = mode == "server";
  if (server && !config.GetString("voice.url").empty()) return {};
  return std::unexpected(Error{.code = "voice_off",
                               .message = "Voice typing is off",
                               .hint = "Turn it on in Settings › Big screen.",
                               .fix = Fix::Setting(server ? "voice.url" : "voice.mode")});
}

Result<void> SetUp(const config::Config& config, bool update,
                   const std::function<void(int percent, const std::string& message)>& progress) {
  const Model& model = ChosenModel(config);
  // The server is about a tenth of the download, the model the rest.
  if (update || ManagedServerPath(config).empty()) {
    progress(0, "Downloading whisper.cpp");
    const auto releases = runner::ListReleases(config, "whisper");
    if (!releases) return std::unexpected(releases.error());
    if (releases->empty()) return Err("no_release_found", "no whisper.cpp build for this computer");
    const auto installed = runner::InstallToolBinary(config, "whisper", releases->front(),
                                                     "whisper-server", /*require_digest=*/true);
    if (!installed) return std::unexpected(installed.error());
  }
  const fs::path target = ModelDir() / model.file;
  if (!fs::exists(target)) {
    progress(10, "Downloading the speech model");
    std::error_code ec;
    fs::create_directories(ModelDir(), ec);
    const runner::ReleaseAsset asset{.asset_name = model.file,
                                     .download_url = std::string(kModelUrl) + model.file,
                                     .digest = std::string("sha256:") + model.sha256,
                                     .size_bytes = model.bytes};
    const fs::path partial = target.string() + ".part";
    if (auto downloaded = runner::DownloadWithDigest(
            asset, partial, [&](double done) { progress(10 + int(done * 90), ""); });
        !downloaded)
      return std::unexpected(downloaded.error());
    fs::rename(partial, target, ec);
    if (ec) return Err("save_failed", "couldn't save " + target.string());
  }
  // Only the chosen model stays.
  std::error_code ec;
  for (const fs::directory_entry& entry : fs::directory_iterator(ModelDir(), ec)) {
    if (entry.path() != target) fs::remove(entry.path(), ec);
  }
  progress(100, "");
  return {};
}

LocalServer::LocalServer(std::chrono::seconds idle_for) : idle_for_(idle_for) {
  // Asleep until a server starts, then until it has gone unused for idle_for_.
  idle_watch_ = std::jthread([this] {
    std::unique_lock lock(mutex_);
    while (!stopping_) {
      if (pid_ <= 0) {
        wake_.wait(lock);
      } else if (wake_.wait_until(lock, last_used_ + idle_for_) == std::cv_status::timeout &&
                 pid_ > 0 && std::chrono::steady_clock::now() - last_used_ >= idle_for_) {
        StopLocked();
      }
    }
  });
}

LocalServer::~LocalServer() {
  {
    std::lock_guard lock(mutex_);
    stopping_ = true;
    StopLocked();
  }
  wake_.notify_all();
}

bool LocalServer::Running() {
  std::lock_guard lock(mutex_);
  return pid_ > 0 && ::waitpid(pid_, nullptr, WNOHANG) == 0;
}

void LocalServer::StopLocked() {
  if (pid_ <= 0) return;
  ::kill(pid_, SIGTERM);
  for (int i = 0; i < 50 && ::waitpid(pid_, nullptr, WNOHANG) == 0; ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  if (::waitpid(pid_, nullptr, WNOHANG) == 0) {
    ::kill(pid_, SIGKILL);
    ::waitpid(pid_, nullptr, 0);
  }
  log::Info("stopped the speech to text server");
  pid_ = 0;
  std::error_code ec;
  for (const fs::path& file : files_) fs::remove(file, ec);
  files_.clear();
}

Result<void> LocalServer::EnsureRunning(const config::Config& config) {
  const fs::path model = ManagedModelPath(config);
  const fs::path socket_path = RuntimeFile(config, "sock");
  if (pid_ > 0 && model == model_ && ::waitpid(pid_, nullptr, WNOHANG) == 0) return {};
  StopLocked();

  if (auto ready = CheckReady(config); !ready) return ready;
  const fs::path server = ManagedServerPath(config);
  const fs::path pid_file = RuntimeFile(config, "pid");
  const fs::path log_file = RuntimeFile(config, "log");
  std::error_code ec;
  fs::create_directories(socket_path.parent_path(), ec);
  StopLeftover(pid_file);
  fs::remove(socket_path, ec);

  const unsigned cores = std::max(1u, std::thread::hardware_concurrency());
  Command command{.argv = {server.string(), "-m", model.string(), "--host", socket_path.string(),
                           "-t", std::to_string(std::clamp(cores / 2, 1u, 8u)), "-l",
                           achievements::SystemLocale().language},
                  .env = {},
                  .cwd = server.parent_path()};
  const int log_fd = ::open(log_file.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  const Result<pid_t> spawned = runner::SpawnDetached(command, log_fd);
  if (log_fd >= 0) ::close(log_fd);
  if (!spawned) return std::unexpected(spawned.error());
  pid_ = *spawned;
  model_ = model;
  files_ = {socket_path, pid_file, log_file};
  last_used_ = std::chrono::steady_clock::now();
  wake_.notify_all();
  std::ofstream(pid_file) << pid_;

  // It listens once the model is loaded: about a second, longer on a slow disk.
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
  while (!Accepts(socket_path)) {
    if (::waitpid(pid_, nullptr, WNOHANG) != 0 || std::chrono::steady_clock::now() > deadline) {
      const std::string said = LastLine(log_file);
      StopLocked();
      return Err("transcribe_failed",
                 "The speech to text server didn't start" + (said.empty() ? "" : ": " + said));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  log::Info("started the speech to text server ({})", model.filename().string());
  return {};
}

Result<std::string> LocalServer::Transcribe(const config::Config& config, std::string wav) {
  // One recording at a time: the server works through them in turn anyway.
  std::lock_guard lock(mutex_);
  if (auto running = EnsureRunning(config); !running) return std::unexpected(running.error());
  last_used_ = std::chrono::steady_clock::now();
  Result<std::string> text =
      Post({.url = "http://localhost/inference", .unix_socket = RuntimeFile(config, "sock")},
           std::move(wav), {}, Failed("The speech to text server stopped", "voice.mode"));
  last_used_ = std::chrono::steady_clock::now();
  return text;
}

Result<std::string> Transcribe(const config::Config& config, LocalServer& local, std::string wav) {
  if (auto ready = CheckReady(config); !ready) return std::unexpected(ready.error());
  const std::string mode = config.GetString("voice.mode");
  if (mode == "managed") return local.Transcribe(config, std::move(wav));
  net::Request request{.url = config.GetString("voice.url")};
  if (const std::string key = config.GetString("voice.api_key"); !key.empty())
    request.headers.push_back("Authorization: Bearer " + key);
  Error unreachable = Failed("Can't reach the speech to text server", "voice.url");
  unreachable.hint = "Check it's running and its address in Settings › Big screen.";
  return Post(std::move(request), std::move(wav), config.GetString("voice.model"), unreachable);
}

}  // namespace mira::voice
