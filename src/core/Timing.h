#pragma once

#include <chrono>
#include <cstdlib>

namespace mira::core {

// `wait`, or a tenth of it under the test runner (MIRA_FAST_WAITS set), for polls and pauses
// whose length only matters to a person.
template <typename Rep, typename Period>
std::chrono::milliseconds Waited(std::chrono::duration<Rep, Period> wait) {
  static const bool fast = std::getenv("MIRA_FAST_WAITS") != nullptr;
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(wait);
  return fast ? ms / 10 : ms;
}

}  // namespace mira::core
