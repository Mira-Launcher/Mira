#include "runner/Curl.h"

#include <ctime>
#include <format>

#include "core/Strings.h"
#include "net/Http.h"

namespace mira::runner {

Result<void> CurlDownload(const std::string& url, const std::filesystem::path& dest,
                          std::uintmax_t max_bytes) {
  // Waits out a network that drops and comes back (for up to ten minutes), continuing what's on
  // disk; a transfer that stalls under 1 KB/s for a minute ends early.
  net::Request request;
  request.url = strings::EscapeUrl(url);
  request.timeout = std::chrono::seconds(0);
  request.connect_timeout = std::chrono::seconds(20);
  request.max_bytes = max_bytes;
  request.fail_on_error = true;
  request.compressed = false;
  request.retries = 20;
  request.retry_for = std::chrono::minutes(10);
  request.stall_after = std::chrono::seconds(60);
  request.out = dest;
  const auto got = net::Fetch(request);
  if (got) return {};
  std::error_code ec;
  std::filesystem::remove(dest, ec);
  if (got.error().code == "disk_full") return std::unexpected(got.error());
  return Err("download_failed", std::format("couldn't download {}: {}", url, got.error().message),
             kConnectionHint);
}

Result<std::string> CurlText(const std::string& url, int max_time_s,
                             std::chrono::seconds cache_for) {
  net::Request request;
  request.url = strings::EscapeUrl(url);
  request.timeout = std::chrono::seconds(max_time_s);
  request.connect_timeout = std::chrono::seconds(10);
  request.cache_for = cache_for;
  auto got = net::Fetch(request);
  if (!got) return std::unexpected(got.error());
  return std::move(got->body);
}

Result<nlohmann::json> CurlJson(const std::string& url, int max_time_s,
                                std::chrono::seconds cache_for) {
  const Result<std::string> text = CurlText(url, max_time_s, cache_for);
  if (!text) return std::unexpected(text.error());
  nlohmann::json parsed = nlohmann::json::parse(*text, nullptr, false);
  if (parsed.is_discarded()) {
    return Err("fetch_failed", std::format("{} didn't answer with JSON: {}", url, *text),
               kConnectionHint);
  }
  return parsed;
}

Result<void> RefreshDownload(const std::string& url, const std::filesystem::path& dest,
                             std::chrono::hours max_age, std::uintmax_t max_bytes) {
  namespace fs = std::filesystem;
  std::error_code ec;
  const auto modified = fs::last_write_time(dest, ec);
  const bool have = !ec;
  if (have && fs::file_time_type::clock::now() - modified < max_age) return {};
  fs::create_directories(dest.parent_path(), ec);
  const fs::path partial = dest.string() + ".part";
  net::Request request;
  request.url = strings::EscapeUrl(url);
  request.timeout = std::chrono::seconds(0);
  request.connect_timeout = std::chrono::seconds(20);
  request.max_bytes = max_bytes;
  request.fail_on_error = true;
  request.compressed = false;  // a retry continues what's on disk
  request.retries = 20;
  request.retry_for = std::chrono::minutes(10);
  request.stall_after = std::chrono::seconds(60);
  request.out = partial;
  if (have) {
    // The file's own time as an HTTP date.
    const std::time_t when = std::chrono::system_clock::to_time_t(
        std::chrono::clock_cast<std::chrono::system_clock>(modified));
    std::tm utc{};
    gmtime_r(&when, &utc);
    char date[64];
    std::strftime(date, sizeof date, "%a, %d %b %Y %H:%M:%S GMT", &utc);
    request.headers.push_back(std::string("If-Modified-Since: ") + date);
  }
  const auto got = net::Fetch(request);
  if (!got) {
    fs::remove(partial, ec);
    return Err("download_failed", std::format("couldn't download {}: {}", url, got.error().message),
               kConnectionHint);
  }
  if (got->status == 304) {
    fs::remove(partial, ec);
    fs::last_write_time(dest, fs::file_time_type::clock::now(), ec);
    return {};
  }
  fs::rename(partial, dest, ec);
  if (ec)
    return Err("save_failed", std::format("couldn't save {}: {}", dest.string(), ec.message()));
  return {};
}

}  // namespace mira::runner
