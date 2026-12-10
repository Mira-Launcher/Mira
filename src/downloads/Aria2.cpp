#include "downloads/Aria2.h"

#include <httplib.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <format>
#include <optional>
#include <random>
#include <thread>

#include "core/Log.h"
#include "runner/Exec.h"
#include "system/Packages.h"

namespace mira::downloads {
namespace {
using nlohmann::json;

std::string RandomHex() {
  std::random_device random;
  return std::format("{:08x}{:08x}{:08x}{:08x}", random(), random(), random(), random());
}

// A port nothing is using now. aria2 could lose it to another program before it binds, and then
// Ensure's wait fails and the next call tries again.
int FreePort() {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return 0;
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t length = sizeof(address);
  int port = 0;
  if (::bind(fd, reinterpret_cast<sockaddr*>(&address), length) == 0 &&
      ::getsockname(fd, reinterpret_cast<sockaddr*>(&address), &length) == 0) {
    port = ntohs(address.sin_port);
  }
  ::close(fd);
  return port;
}

}  // namespace

Aria2::Aria2() = default;

Aria2::~Aria2() {
  std::lock_guard lock(mutex_);
  Kill();
}

void Aria2::Kill() {
  if (pid_ <= 0) return;
  ::kill(pid_, SIGTERM);
  ::waitpid(pid_, nullptr, 0);
  pid_ = -1;
  client_.reset();
}

Result<void> Aria2::Ensure() {
  if (pid_ > 0) {
    int status = 0;
    if (::waitpid(pid_, &status, WNOHANG) == 0) return {};
    log::Warn("aria2 stopped unexpectedly");
    pid_ = -1;
    client_.reset();
    const auto now = std::chrono::steady_clock::now();
    crashes_ = now - last_crash_ < std::chrono::minutes(1) ? crashes_ + 1 : 1;
    last_crash_ = now;
  }
  if (crashes_ >= 3 && std::chrono::steady_clock::now() - last_crash_ < std::chrono::minutes(1))
    return Err("aria2_failed", "aria2 keeps stopping", "Try the download again in a minute.");
  const auto binary = runner::FindOnPath("aria2c");
  if (!binary) {
    // Its fix installs the package, as for any other tool Mira needs.
    if (auto ready = system::RequireFeature("downloads", "Downloading from links"); !ready)
      return std::unexpected(ready.error());
    return Err("aria2_missing", "Mira needs aria2 to download from links",
               "Install aria2 from your package manager.");
  }
  port_ = FreePort();
  if (port_ == 0) return Err("aria2_failed", "couldn't find a free local port for aria2");
  secret_ = RandomHex();
  Command command;
  command.argv = {
      *binary, "--enable-rpc", "--rpc-listen-all=false", std::format("--rpc-listen-port={}", port_),
      "--rpc-secret=" + secret_, std::format("--stop-with-process={}", ::getpid()),
      "--continue=true",
      "--always-resume=false",  // a server that can't resume starts the file over
      "--max-concurrent-downloads=100", "--split=8", "--max-connection-per-server=8",
      "--min-split-size=20M", "--max-tries=5", "--retry-wait=10", "--file-allocation=none",
      // Its write cache aborts aria2 when a server ignores the range of a resume.
      "--disk-cache=0", "--auto-file-renaming=false", "--content-disposition-default-utf8=true",
      "--console-log-level=warn", std::format("--max-overall-download-limit={}", limit_)};
  const auto started = runner::SpawnDetached(command);
  if (!started) return std::unexpected(started.error());
  pid_ = *started;
  client_ = std::make_unique<httplib::Client>("127.0.0.1", port_);
  client_->set_connection_timeout(std::chrono::milliseconds(200));
  client_->set_read_timeout(std::chrono::seconds(5));
  client_->set_keep_alive(true);
  for (int attempt = 0; attempt < 50; ++attempt) {
    if (client_->Get("/")) return {};  // any answer: it's listening
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  Kill();
  return Err("aria2_failed", "aria2 didn't start");
}

Result<json> Aria2::Post(const json& body) {
  const auto response = client_->Post("/jsonrpc", body.dump(), "application/json");
  if (!response) return Err("aria2_unreachable", "couldn't reach aria2");
  json answer = json::parse(response->body, nullptr, false);
  if (!answer.is_object()) return Err("aria2_failed", "aria2 gave an unreadable answer");
  return answer;
}

namespace {
// An answer's error, or nullopt: {code, message} as aria2 sends it.
std::optional<Error> AnswerError(const json& error) {
  if (!error.is_object()) return std::nullopt;
  const std::string message = error.value("message", std::string("aria2 failed"));
  return Error{message.ends_with("is not found") ? kUnknownGid : "aria2_failed", message, {}, {}};
}

FileStatus ToFileStatus(const json& status) {
  const auto number = [&status](const char* key) {
    return std::strtoll(status.value(key, std::string("0")).c_str(), nullptr, 10);
  };
  return FileStatus{.state = status.value("status", std::string()),
                    .total = number("totalLength"),
                    .done = number("completedLength"),
                    .speed = number("downloadSpeed"),
                    .error = status.value("errorMessage", std::string()),
                    .error_code = static_cast<int>(number("errorCode"))};
}
}  // namespace

Result<json> Aria2::Call(const std::string& method, json params) {
  std::lock_guard lock(mutex_);
  if (auto ready = Ensure(); !ready) return std::unexpected(ready.error());
  json args = json::array({"token:" + secret_});
  for (json& param : params) args.push_back(std::move(param));
  const auto answer =
      Post({{"jsonrpc", "2.0"}, {"id", "mira"}, {"method", method}, {"params", args}});
  if (!answer) return std::unexpected(answer.error());
  if (const auto error = AnswerError(answer->value("error", json())))
    return std::unexpected(*error);
  return answer->value("result", json());
}

Result<std::string> Aria2::Add(const std::vector<std::string>& urls,
                               const std::filesystem::path& dir, const std::string& name) {
  json options = {{"dir", dir.string()}};
  if (!name.empty()) options["out"] = name;
  const auto gid = Call("aria2.addUri", json::array({urls, options}));
  if (!gid) return std::unexpected(gid.error());
  return gid->get<std::string>();
}

bool IsNetworkError(int aria2_code) {
  // 1 is what a refused connection ends as ("No URI available"); then timeout, too slow,
  // unfinished, network problem, name resolution, server overloaded.
  return aria2_code == 1 || aria2_code == 2 || aria2_code == 5 || aria2_code == 6 ||
         aria2_code == 7 || aria2_code == 19 || aria2_code == 29;
}

Result<void> Aria2::Pause(const std::string& gid) {
  const auto done = Call("aria2.forcePause", json::array({gid}));
  if (!done) return std::unexpected(done.error());
  return {};
}

Result<void> Aria2::Resume(const std::string& gid) {
  const auto done = Call("aria2.unpause", json::array({gid}));
  if (!done) return std::unexpected(done.error());
  return {};
}

Result<void> Aria2::Remove(const std::string& gid) {
  const auto done = Call("aria2.forceRemove", json::array({gid}));
  // Already gone there is what was wanted.
  if (!done && done.error().code != kUnknownGid) return std::unexpected(done.error());
  return {};
}

std::vector<Result<FileStatus>> Aria2::Statuses(const std::vector<std::string>& gids) {
  if (gids.empty()) return {};
  std::lock_guard lock(mutex_);
  const auto failed = [&](const Error& error) {
    return std::vector<Result<FileStatus>>(gids.size(), std::unexpected(error));
  };
  if (auto ready = Ensure(); !ready) return failed(ready.error());
  // Only what FileStatus reads: the full status carries every piece's bitfield and file list.
  const json keys = {"status",        "totalLength",  "completedLength",
                     "downloadSpeed", "errorMessage", "errorCode"};
  json calls = json::array();
  for (const std::string& gid : gids) {
    calls.push_back({{"methodName", "aria2.tellStatus"},
                     {"params", json::array({"token:" + secret_, gid, keys})}});
  }
  const auto answer = Post({{"jsonrpc", "2.0"},
                            {"id", "mira"},
                            {"method", "system.multicall"},
                            {"params", json::array({calls})}});
  if (!answer) return failed(answer.error());
  if (const auto error = AnswerError(answer->value("error", json()))) return failed(*error);
  const json results = answer->value("result", json());
  if (!results.is_array() || results.size() != gids.size())
    return failed(Error{"aria2_failed", "aria2 gave an unreadable answer", {}, {}});
  std::vector<Result<FileStatus>> out;
  for (const json& result : results) {
    // A call that worked answers [status]; one that failed, {code, message}.
    if (result.is_array() && result.size() == 1 && result[0].is_object()) {
      out.push_back(ToFileStatus(result[0]));
    } else {
      out.push_back(std::unexpected(AnswerError(result).value_or(
          Error{"aria2_failed", "aria2 gave an unreadable answer", {}, {}})));
    }
  }
  return out;
}

Result<void> Aria2::SetSpeedLimit(std::int64_t bytes_per_second) {
  std::lock_guard lock(mutex_);
  limit_ = bytes_per_second;
  if (pid_ <= 0) return {};  // applied when it starts
  const auto done =
      Call("aria2.changeGlobalOption",
           json::array({json{{"max-overall-download-limit", std::to_string(bytes_per_second)}}}));
  if (!done) return std::unexpected(done.error());
  return {};
}

}  // namespace mira::downloads
