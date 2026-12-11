#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <json.hpp>
#include <string>

#include "core/Result.h"

namespace mira::runner {

// Downloads `url` to `dest`, removing it on failure. A large file takes as long as it needs, and a
// network that drops and comes back is waited out. A file over `max_bytes` (0 = no cap) fails.
Result<void> CurlDownload(const std::string& url, const std::filesystem::path& dest,
                          std::uintmax_t max_bytes = 0);

// Downloads `url` over `dest` when `dest` is missing or older than `max_age`, through a partial
// file so a failed download keeps the old copy. An existing `dest` is asked about with
// If-Modified-Since, and a 304 only renews its time.
Result<void> RefreshDownload(const std::string& url, const std::filesystem::path& dest,
                             std::chrono::hours max_age, std::uintmax_t max_bytes = 0);

// Fetches `url` as text, giving up after `max_time_s`. A `cache_for` above zero keeps a small
// answer on disk (net::Request::cache_for).
Result<std::string> CurlText(const std::string& url, int max_time_s = 30,
                             std::chrono::seconds cache_for = std::chrono::seconds(0));

// Fetches `url` and parses it as JSON, giving up after `max_time_s`. Err("fetch_failed") with what
// came back when it isn't JSON.
Result<nlohmann::json> CurlJson(const std::string& url, int max_time_s = 30,
                                std::chrono::seconds cache_for = std::chrono::seconds(0));

}  // namespace mira::runner
