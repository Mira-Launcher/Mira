#pragma once

#include <sys/types.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <json.hpp>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "core/Result.h"

namespace httplib {
class Client;
}

namespace mira::downloads {

struct FileStatus {
  std::string state;  // active, waiting, paused, error, complete or removed
  std::int64_t total = 0;
  std::int64_t done = 0;
  std::int64_t speed = 0;  // bytes a second
  std::string error;       // when state is error
  int error_code = 0;      // aria2's errorCode, when state is error
};

// aria2's error codes for a network that's down or flaky, or a server that's away for now.
bool IsNetworkError(int aria2_code);

// What Call gives when aria2 answered that it doesn't know the gid (it restarted).
inline constexpr const char* kUnknownGid = "aria2_unknown_gid";

// aria2c, run on demand and talked to over its RPC port. It keeps its own control files beside each
// download, so adding the same file to the same folder later continues it.
class Aria2 {
 public:
  Aria2();
  ~Aria2();
  Aria2(const Aria2&) = delete;
  Aria2& operator=(const Aria2&) = delete;

  // Adds a file, or several addresses for the same one, and returns its gid. `name` overrides the
  // name the server gives it.
  Result<std::string> Add(const std::vector<std::string>& urls, const std::filesystem::path& dir,
                          const std::string& name);
  Result<void> Pause(const std::string& gid);
  Result<void> Resume(const std::string& gid);
  // Stops it and forgets it; its files stay.
  Result<void> Remove(const std::string& gid);
  // Each gid's status, in order, from one request.
  std::vector<Result<FileStatus>> Statuses(const std::vector<std::string>& gids);
  // 0 is no limit.
  Result<void> SetSpeedLimit(std::int64_t bytes_per_second);

 private:
  Result<void> Ensure();
  void Kill();
  Result<nlohmann::json> Call(const std::string& method, nlohmann::json params);
  Result<nlohmann::json> Post(const nlohmann::json& body);

  std::recursive_mutex mutex_;
  pid_t pid_ = -1;
  // Stops in a row, each soon after the last, so one that keeps crashing isn't restarted forever.
  int crashes_ = 0;
  std::chrono::steady_clock::time_point last_crash_;
  int port_ = 0;
  std::string secret_;
  std::int64_t limit_ = 0;
  std::unique_ptr<httplib::Client> client_;  // kept alive between calls
};

}  // namespace mira::downloads
