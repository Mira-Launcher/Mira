#include "library/InstallSize.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <format>
#include <json.hpp>
#include <map>
#include <mutex>
#include <regex>

#include "amazon/Nile.h"
#include "api/ErrorCodes.h"
#include "epic/Legendary.h"
#include "gog/Gog.h"
#include "steam/AppCache.h"
#include "steam/SteamDetector.h"

namespace mira::library {
namespace {

using nlohmann::json;

std::mutex cache_mutex;
std::map<std::pair<std::string, std::string>, InstallSize> cache;
// Titles a session can look at; past this one is dropped for each new one, and asked again if
// needed.
constexpr size_t kCacheLimit = 500;

std::optional<InstallSize> SizeIn(const json& value) {
  if (value.is_object()) {
    if (value.contains("download_size") || value.contains("disk_size")) {
      InstallSize size;
      if (value.contains("download_size") && value["download_size"].is_number())
        size.download_bytes = value["download_size"].get<std::int64_t>();
      if (value.contains("disk_size") && value["disk_size"].is_number())
        size.install_bytes = value["disk_size"].get<std::int64_t>();
      return size;
    }
    if (value.contains("*")) {
      if (auto size = SizeIn(value["*"])) return size;
    }
  }
  if (value.is_object() || value.is_array()) {
    for (const json& child : value) {
      if (auto size = SizeIn(child)) return size;
    }
  }
  return std::nullopt;
}

}  // namespace

std::optional<InstallSize> ParseInstallSize(std::string_view output) {
  // The tools log to the same stream; the JSON is what's between the outer braces.
  // A log line before it can hold braces of its own, so each '{' is tried in turn.
  const size_t end = output.rfind('}');
  if (end == std::string_view::npos) return std::nullopt;
  for (size_t begin = output.find('{'); begin < end; begin = output.find('{', begin + 1)) {
    const json parsed = json::parse(output.substr(begin, end - begin + 1), nullptr, false);
    if (!parsed.is_discarded()) return SizeIn(parsed);
  }
  return std::nullopt;
}

Result<InstallSize> FetchInstallSize(const config::Config& config, const std::string& source,
                                     const std::string& ref) {
  if (auto known = KnownInstallSize(source, ref)) return *known;
  const auto remember = [&](const InstallSize& size) {
    std::lock_guard lock(cache_mutex);
    if (cache.size() >= kCacheLimit && !cache.contains({source, ref})) cache.erase(cache.begin());
    cache[{source, ref}] = size;
  };
  if (source == "steam") {
    const auto root = steam::FindSteamRoot(config);
    const auto size = root ? steam::AppSizeFromAppCache(*root, ref) : std::nullopt;
    if (!size) return Err(codes::kSizeUnknown, "Steam didn't say how big " + ref + " is");
    remember({size->download_bytes, size->install_bytes});
    return InstallSize{size->download_bytes, size->install_bytes};
  }
  const auto ask = [&]() -> Result<std::string> {
    if (source == "epic") return epic::RunLegendary(config, {"info", ref, "--json"});
    if (source == "gog") return gog::RunGogdl(config, {"info", ref, "--platform", "windows"});
    if (source == "amazon") return amazon::RunNile(config, {"install", "--info", "--json", ref});
    return Err(codes::kSizeUnsupported,
               source + " doesn't say how big a title is before installing");
  };
  const Result<std::string> output = ask();
  if (!output) return std::unexpected(output.error());
  const auto size = ParseInstallSize(*output);
  if (!size) return Err(codes::kSizeUnknown, "The store didn't say how big " + ref + " is");
  remember(*size);
  return *size;
}

std::int64_t EstimatedInstallBytes(const json& metadata) {
  static const std::regex kTag("<[^>]*>");
  static const std::regex kStorage(
      R"((?:storage|hard\s*(?:drive|disk)(?:\s*space)?|disk\s*space|hdd)\s*:\s*([0-9]+(?:[.,][0-9]+)?)\s*(tb|gb|mb))",
      std::regex::icase);
  if (!metadata.is_object() || !metadata.contains("steam") || !metadata["steam"].is_object())
    return -1;
  const json requirements = metadata["steam"].value("pc_requirements", json::object());
  std::int64_t largest = -1;
  for (const char* level : {"minimum", "recommended"}) {
    if (!requirements.is_object() || !requirements.contains(level) ||
        !requirements[level].is_string())
      continue;
    const std::string text = std::regex_replace(requirements[level].get<std::string>(), kTag, " ");
    std::smatch match;
    if (!std::regex_search(text, match, kStorage)) continue;
    std::string number = match[1].str();
    std::ranges::replace(number, ',', '.');
    const char unit = static_cast<char>(std::tolower(match[2].str().front()));
    // In the units clients show sizes in, so "15 GB" reads back as 15 GB.
    const double scale = std::pow(1024.0, unit == 't' ? 4 : unit == 'g' ? 3 : 2);
    largest = std::max(largest, static_cast<std::int64_t>(std::stod(number) * scale));
  }
  return largest;
}

Result<void> CheckFreeSpace(const config::Config& config, const std::string& source,
                            const std::string& ref, std::filesystem::path dir) {
  const auto size = FetchInstallSize(config, source, ref);
  if (!size) return {};
  const std::int64_t need = size->install_bytes > 0 ? size->install_bytes : size->download_bytes;
  if (need <= 0) return {};
  // The folder may not exist yet; its nearest existing parent is on the same disk.
  std::error_code ec;
  while (!dir.empty() && !std::filesystem::exists(dir, ec) && dir != dir.parent_path())
    dir = dir.parent_path();
  const auto space = std::filesystem::space(dir, ec);
  if (ec || static_cast<std::int64_t>(space.available) >= need) return {};
  return Err("not_enough_space",
             std::format("{} needs {} MB free in {}", ref, need / (1024 * 1024), dir.string()),
             "Free up space, or pick another install folder.");
}

std::optional<InstallSize> KnownInstallSize(const std::string& source, const std::string& ref) {
  std::lock_guard lock(cache_mutex);
  const auto found = cache.find({source, ref});
  if (found == cache.end()) return std::nullopt;
  return found->second;
}

}  // namespace mira::library
