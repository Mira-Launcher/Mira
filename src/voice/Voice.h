#pragma once

#include <sys/types.h>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "config/Config.h"
#include "core/Result.h"

// Voice typing: speech to text through whisper.cpp's server, which Mira downloads and mirad runs
// (voice.mode "managed"), or through the user's own server at voice.url ("server").
namespace mira::voice {

// A whisper model Mira downloads from whisper.cpp's own Hugging Face repository.
struct Model {
  const char* id;    // voice.local_model's value
  const char* file;  // "ggml-base-q5_1.bin"
  std::int64_t bytes;
  const char* sha256;
};
const std::vector<Model>& Models();

// whisper.cpp's server as Mira downloaded it; empty when it hasn't.
std::filesystem::path ManagedServerPath(const config::Config& config);
// The chosen model, kept under the cache folder, since it can be downloaded again.
std::filesystem::path ManagedModelPath(const config::Config& config);

// Whether voice typing can run now (the server and model are there, or an address is set), else
// voice_off or voice_not_set_up saying what's missing.
Result<void> CheckReady(const config::Config& config);

// For "managed": downloads whisper.cpp's server when it isn't here (or `update` asks for its newest
// build) and the chosen model when it isn't, checking both against their sha256, and deletes other
// models. `progress` gets 0..100.
Result<void> SetUp(const config::Config& config, bool update,
                   const std::function<void(int percent, const std::string& message)>& progress);

// whisper.cpp's server, started on a private socket for the first recording and stopped once it
// has gone unused for a while, since it keeps its model in memory.
class LocalServer {
 public:
  explicit LocalServer(std::chrono::seconds idle_for = std::chrono::minutes(10));
  ~LocalServer();
  LocalServer(const LocalServer&) = delete;
  LocalServer& operator=(const LocalServer&) = delete;

  Result<std::string> Transcribe(const config::Config& config, std::string wav);
  bool Running();

 private:
  Result<void> EnsureRunning(const config::Config& config);
  void StopLocked();

  std::mutex mutex_;
  std::condition_variable wake_;
  std::chrono::seconds idle_for_;
  pid_t pid_ = 0;
  std::filesystem::path model_;               // what the running server loaded
  std::vector<std::filesystem::path> files_;  // its socket, pid file and log, removed on stop
  std::chrono::steady_clock::time_point last_used_{};
  bool stopping_ = false;
  std::jthread idle_watch_;
};

// What `wav` says, from the server voice.mode picks: Err voice_off, voice_not_set_up or
// transcribe_failed.
Result<std::string> Transcribe(const config::Config& config, LocalServer& local, std::string wav);

}  // namespace mira::voice
