#include "itch/Uploads.h"

#include <algorithm>
#include <charconv>
#include <format>
#include <map>
#include <regex>
#include <sstream>

#include "achievements/Achievements.h"
#include "core/Json.h"
#include "downloads/Links.h"
#include "itch/Butlerd.h"
#include "itch/Itch.h"
#include "runner/Exec.h"

namespace mira::itch {
namespace {
using nlohmann::json;

// itch.io has no flag for these: a page names them so.
bool IsExtra(const Upload& upload) {
  static const std::regex kExtra(
      R"(\b(patch|update|walkthrough|guide|soundtrack|ost|wallpapers?|artbook|translation|mod)\b)",
      std::regex::icase);
  return std::regex_search(upload.display_name, kExtra) ||
         std::regex_search(upload.filename, kExtra);
}

bool IsGame(const Upload& upload) {
  return upload.type == "default" || upload.type == "html";
}

bool OnItch(const Upload& upload) {
  return upload.storage != "external";
}

enum class Kind { kLinux, kWindows, kHtml };

bool Fits(const Upload& upload, Kind kind) {
  switch (kind) {
    case Kind::kLinux:
      return upload.for_linux;
    case Kind::kWindows:
      return upload.for_windows;
    case Kind::kHtml:
      return upload.type == "html";
  }
  return false;
}

// The full game before a demo, each in itch.io's order. A patch or the like only counts when it's
// the only build of the game.
std::vector<Upload> Matching(const std::vector<Upload>& uploads, bool on_itch, Kind kind) {
  const bool has_game = std::ranges::any_of(
      uploads, [](const Upload& upload) { return IsGame(upload) && !IsExtra(upload); });
  for (const bool demo : {false, true}) {
    std::vector<Upload> out;
    for (const Upload& upload : uploads) {
      if (IsGame(upload) && OnItch(upload) == on_itch && upload.demo == demo &&
          Fits(upload, kind) && (!IsExtra(upload) || !has_game))
        out.push_back(upload);
    }
    if (!out.empty()) return out;
  }
  return {};
}

}  // namespace

std::vector<Upload> ParseUploads(const json& uploads) {
  std::vector<Upload> out;
  if (!uploads.is_array()) return out;
  for (const json& item : uploads) {
    if (!item.is_object()) continue;
    const json platforms = core::JsonObject(item, "platforms");
    out.push_back({.id = core::JsonInt(item, "id"),
                   .storage = core::JsonString(item, "storage"),
                   .host = core::JsonString(item, "host"),
                   .type = core::JsonString(item, "type", "default"),
                   .display_name = core::JsonString(item, "displayName"),
                   .filename = core::JsonString(item, "filename"),
                   .updated_at = core::JsonString(item, "updatedAt"),
                   .for_linux = platforms.contains("linux"),
                   .for_windows = platforms.contains("windows"),
                   .demo = item.value("demo", false),
                   .raw = item});
  }
  return out;
}

std::string SiteName(const std::string& host) {
  static const std::map<std::string, std::string, std::less<>> kNames = {
      {"pixeldrain.com", "Pixeldrain"},
      {"mediafire.com", "MediaFire"},
      {"mega.nz", "MEGA"},
      {"mega.io", "MEGA"},
      {"drive.google.com", "Google Drive"},
      {"dropbox.com", "Dropbox"},
      {"gofile.io", "Gofile"}};
  const std::string bare = host.starts_with("www.") ? host.substr(4) : host;
  const auto known = kNames.find(bare);
  return known != kNames.end() ? known->second : bare;
}

std::string ExternalSite(const config::Config& config, const Upload& upload) {
  if (!downloads::IsForwardingHost(upload.host)) return SiteName(upload.host);
  const Result<std::string> link = ExternalLink(config, upload.id, std::nullopt);
  if (!link) return "";
  const std::string host = downloads::HostOf(downloads::FinalAddress(*link));
  return downloads::IsForwardingHost(host) ? "" : SiteName(host);
}

InstallPlan PlanInstall(const std::vector<Upload>& uploads) {
  InstallPlan plan;
  // A Linux build, hosted or external, before any Windows or HTML one.
  const auto hosted = [&](Kind kind) {
    std::vector<Upload> found = Matching(uploads, /*on_itch=*/true, kind);
    if (found.empty()) return false;
    plan.hosted = found.front();
    plan.for_linux = kind == Kind::kLinux;
    return true;
  };
  const auto external = [&](Kind kind) {
    plan.external = Matching(uploads, /*on_itch=*/false, kind);
    plan.for_linux = kind == Kind::kLinux;
    return !plan.external.empty();
  };
  if (hosted(Kind::kLinux) || external(Kind::kLinux) || hosted(Kind::kWindows) ||
      hosted(Kind::kHtml) || external(Kind::kWindows)) {
    return plan;
  }
  plan.for_linux = false;
  return plan;
}

Result<std::int64_t> GameNumber(const std::string& ref) {
  std::int64_t number = 0;
  const auto [end, parsed] = std::from_chars(ref.data(), ref.data() + ref.size(), number);
  if (parsed != std::errc() || end != ref.data() + ref.size() || number <= 0) {
    return Err("invalid_ref", "an itch.io game id is a number");
  }
  return number;
}

Result<InstallPlan> PlanFor(const config::Config& config, std::int64_t game, bool fresh) {
  const Result<json> listed = Call(config, "Fetch.GameUploads",
                                   {{"gameId", game}, {"compatible", false}, {"fresh", fresh}});
  if (!listed) return std::unexpected(listed.error());
  return PlanInstall(ParseUploads(core::JsonArray(*listed, "uploads")));
}

std::optional<std::int64_t> DownloadKeyId(const config::Config& config, std::int64_t profile_id,
                                          std::int64_t game) {
  const Result<std::vector<json>> keys =
      FetchAllPages(config, "Fetch.ProfileOwnedKeys", {{"profileId", profile_id}});
  if (!keys) return std::nullopt;
  for (const json& key : *keys) {
    if (core::JsonInt(key, "gameId") == game) return core::JsonInt(key, "id");
  }
  return std::nullopt;
}

Result<std::string> ExternalLink(const config::Config& config, std::int64_t upload_id,
                                 std::optional<std::int64_t> download_key_id) {
  const Result<std::string> key = ApiKey(config);
  if (!key) return std::unexpected(key.error());
  std::string url =
      std::format("{}/uploads/{}/download",
                  achievements::Endpoint("ITCH_API", "https://api.itch.io"), upload_id);
  if (download_key_id) url += std::format("?download_key_id={}", *download_key_id);
  // The answer is a redirect to the other site; it isn't followed.
  const auto result = runner::RunCurlWithSecrets(
      {"-s", "-o", "/dev/null", "--max-time", "20", "-w", "%{http_code}\n%{redirect_url}"},
      runner::CurlConfigLine("header", "Authorization: Bearer " + *key) +
          runner::CurlConfigLine("url", url));
  if (!result || result->exit_code != 0)
    return Err("store_unreachable", "couldn't reach itch.io", "Check the internet connection.");
  std::istringstream lines(result->output);
  std::string status;
  std::string link;
  std::getline(lines, status);
  std::getline(lines, link);
  if (!status.starts_with("30") || link.empty())
    return Err("itch_link_failed",
               std::format("itch.io didn't give the address of build {} (HTTP {})", upload_id,
                           status.empty() ? "no answer" : status));
  return link;
}

}  // namespace mira::itch
