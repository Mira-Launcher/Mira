#include "runner/Curl.h"

#include <format>

#include "core/Strings.h"
#include "runner/Exec.h"

namespace mira::runner {

Command CurlDownloadCommand(const std::string& url, const std::filesystem::path& dest,
                            std::uintmax_t max_bytes) {
  Command command;
  // -f: an HTTP error must fail here, not get saved as the file. --retry-all-errors: a dropped
  // network shows up as a timeout, a refused or reset connection or a DNS failure, none of which
  // curl retries by default.
  command.argv = {"curl",
                  "-sSLf",
                  "--connect-timeout",
                  "20",
                  "--retry",
                  "20",
                  "--retry-delay",
                  "3",
                  "--retry-max-time",
                  "600",
                  "--retry-all-errors",
                  "--speed-limit",
                  "1024",
                  "--speed-time",
                  "60",
                  "-o",
                  dest.string(),
                  "--url",
                  strings::EscapeUrl(url)};
  if (max_bytes > 0)
    command.argv.insert(command.argv.end(), {"--max-filesize", std::to_string(max_bytes)});
  return command;
}

Result<void> CurlDownload(const std::string& url, const std::filesystem::path& dest,
                          std::uintmax_t max_bytes) {
  const Command command = CurlDownloadCommand(url, dest, max_bytes);
  const Result<ExecResult> result = RunAndWait(command);
  if (result && result->exit_code == 0) return {};
  std::error_code ec;
  std::filesystem::remove(dest, ec);
  if (result && result->exit_code == 23)  // curl's write error
    return Err("disk_full", "not enough disk space to save the download");
  return Err(
      "download_failed",
      std::format("couldn't download {}: {}", url,
                  !result ? result.error().message
                          : std::format("curl exited {}: {}", result->exit_code, result->output)),
      kConnectionHint);
}

Result<std::string> CurlText(const std::string& url, int max_time_s) {
  Command command;
  command.argv = {"curl",
                  "-sSL",
                  "--connect-timeout",
                  "10",
                  "--max-time",
                  std::to_string(max_time_s),
                  "--url",
                  strings::EscapeUrl(url)};
  Result<ExecResult> result = RunAndWait(command);
  if (!result) return std::unexpected(result.error());
  return std::move(result->output);
}

Result<nlohmann::json> CurlJson(const std::string& url, int max_time_s) {
  const Result<std::string> text = CurlText(url, max_time_s);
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
  if (!ec && fs::file_time_type::clock::now() - modified < max_age) return {};
  fs::create_directories(dest.parent_path(), ec);
  const fs::path partial = dest.string() + ".part";
  if (auto got = CurlDownload(url, partial, max_bytes); !got) return got;
  fs::rename(partial, dest, ec);
  if (ec)
    return Err("save_failed", std::format("couldn't save {}: {}", dest.string(), ec.message()));
  return {};
}

}  // namespace mira::runner
