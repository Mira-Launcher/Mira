#pragma once

#include <cstdint>
#include <json.hpp>
#include <string>

namespace mira {

// How far along anything long-running is, in one shape for jobs, installs, downloads and saves
// work. `state` is queued, running, paused, finished, failed or cancelled; `total` is 0 when
// unknown; `unit` says what `done` and `total` count ("bytes", "items", or "" when neither).
struct Operation {
  std::string id;       // unique within `kind`
  std::string kind;     // "install", "download", "saves", or a job's own kind ("scan", "relocate")
  std::string game_id;  // the game it's about, when it has one
  std::string state;
  std::int64_t done = 0;
  std::int64_t total = 0;
  std::string unit;
  std::string message;
  bool cancellable = true;
};

inline nlohmann::json OperationJson(const Operation& operation) {
  nlohmann::json out = {{"id", operation.id},           {"kind", operation.kind},
                        {"state", operation.state},     {"done", operation.done},
                        {"total", operation.total},     {"unit", operation.unit},
                        {"message", operation.message}, {"cancellable", operation.cancellable}};
  if (!operation.game_id.empty()) out["game_id"] = operation.game_id;
  return out;
}

}  // namespace mira
