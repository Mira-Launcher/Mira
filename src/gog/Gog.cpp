#include "gog/Gog.h"

#include <sys/stat.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <format>
#include <fstream>
#include <json.hpp>
#include <optional>
#include <ranges>
#include <regex>

#include "core/Json.h"
#include "core/Log.h"
#include "core/StoreErrors.h"
#include "core/Strings.h"
#include "net/Http.h"
#include "runner/Exec.h"

namespace mira::gog {
namespace {
namespace fs = std::filesystem;
using nlohmann::json;

std::optional<json> ReadAuthConfig(const config::Config& config) {
  std::ifstream file(AuthConfigPath(config));
  if (!file) return std::nullopt;
  const json parsed = json::parse(file, nullptr, false);
  if (parsed.is_discarded() || !parsed.is_object() || parsed.empty()) return std::nullopt;

  // gogdl nests the token fields one level down, keyed by client_id:
  // {"<client_id>": {"access_token": ..., ...}}. This isn't documented.
  const json& inner = parsed.begin().value();
  if (!inner.is_object()) return std::nullopt;
  return inner;
}

}  // namespace

std::filesystem::path ManagedGogPath(const config::Config& config) {
  return config.File().parent_path() / "tools" / "gog" / "gogdl";
}

const runner::StoreTool kTool = {"gog", "GOG", "gogdl", "gog.gogdl_bin", ManagedGogPath};

runner::ToolStatus DetectGog(const config::Config& config) {
  return runner::DetectTool(config, kTool);
}

Result<void> InstallGogBinary(const config::Config& config, const runner::ReleaseAsset& asset) {
  // gogdl is a Python zipapp ("#!/usr/bin/env python3" shebang), not a
  // self-contained binary, so a system
  // python3 has to actually be there for it to run at all, unlike
  // Legendary. Checked here rather than only at first use, so
  // "mira gog setup" fails with a clear, actionable error immediately
  // instead of leaving a binary that can't execute.
  if (!runner::FindOnPath("python3")) {
    return Err(
        "python3_missing",
        "gogdl needs a system python3 to run (it's a Python zipapp, not a standalone binary). "
        "Install python3 first");
  }
  auto installed = runner::InstallToolBinary(config, "gog", asset, "gogdl");
  if (!installed) return std::unexpected(installed.error());
  return {};
}

static std::filesystem::path OwnAuthConfigPath(const config::Config& config) {
  return config.File().parent_path() / "gog-auth.json";
}

std::filesystem::path AuthConfigPath(const config::Config& config) {
  const fs::path own = OwnAuthConfigPath(config);
  // Heroic's sign-in, when Mira has none of its own.
  const char* xdg = std::getenv("XDG_CONFIG_HOME");
  const char* home = std::getenv("HOME");
  const fs::path base =
      xdg && *xdg ? fs::path(xdg) : (home && *home ? fs::path(home) : fs::path()) / ".config";
  const fs::path heroic = base / "heroic" / "gog_store" / "auth.json";
  std::error_code ec;
  return !fs::exists(own, ec) && fs::exists(heroic, ec) ? heroic : own;
}

Result<std::string> RunGogdl(const config::Config& config, std::vector<std::string> args,
                             const runner::OutputFn& on_output, int timeout_s) {
  return runner::RunTool(config, kTool, args, on_output,
                         {"--auth-config-path", AuthConfigPath(config).string()}, timeout_s);
}

runner::AuthStatus Status(const config::Config& config) {
  runner::AuthStatus status;
  status.tool = DetectGog(config);
  if (!status.tool.installed) return status;

  const auto stored = ReadAuthConfig(config);
  if (!stored) return status;
  status.authenticated = stored->contains("access_token") &&
                         (*stored)["access_token"].is_string() &&
                         !(*stored)["access_token"].get<std::string>().empty();
  // An expired token is refreshed here (only then is it slow); one GOG refuses means signing in.
  if (status.authenticated) {
    if (const auto token = AccessToken(config); !token && token.error().code == "not_authenticated")
      status.authenticated = false;
  }
  return status;
}

Result<void> CheckReady(const config::Config& config) {
  return runner::CheckStoreReady(kTool, Status(config));
}

std::optional<std::string> FindCode(std::string_view text) {
  static const std::regex code(R"([?&]code=([^&\s"']+))");
  std::match_results<std::string_view::const_iterator> match;
  if (!std::regex_search(text.begin(), text.end(), match, code)) return std::nullopt;
  return match[1].str();
}

Result<void> Login(const config::Config& config, const std::string& pasted) {
  const std::string code =
      FindCode(strings::TrimPasted(pasted)).value_or(strings::TrimPasted(pasted));
  if (code.empty()) return Err("invalid_code", "no code entered");
  // Same posture as epic::Login: verify by re-reading what gogdl actually
  // wrote, not by trusting a nonzero/zero exit code: gogdl's own `auth`
  // handler prints {"error": true} on a rejected code but still exits 0.
  // Owner-only from the first write, not after.
  std::optional<runner::ChildUmask> owner_only(0077);
  const auto output = RunGogdl(config, {"auth", "--code", code});
  owner_only.reset();
  if (!output) return std::unexpected(output.error());
  // An account already signed in still reads as signed in after a refused code.
  if (core::JsonBool(core::ParseJsonTail(*output), "error") || !Status(config).authenticated) {
    return Err("login_failed",
               "gogdl didn't accept that code. It may be wrong, expired, or already used");
  }
  // The access token must not be world-readable.
  std::error_code perm_ec;
  fs::permissions(AuthConfigPath(config), fs::perms::owner_read | fs::perms::owner_write, perm_ec);
  if (perm_ec)
    log::Warn("couldn't make {} owner-only: {}", AuthConfigPath(config).string(),
              perm_ec.message());
  return {};
}

Result<void> Logout(const config::Config& config) {
  std::error_code ec;
  // Only Mira's own sign-in; Heroic's stays Heroic's.
  fs::remove(OwnAuthConfigPath(config), ec);
  if (ec)
    return Err("logout_failed", std::format("couldn't remove {}: {}",
                                            OwnAuthConfigPath(config).string(), ec.message()));
  return {};
}

Result<std::string> AccessToken(const config::Config& config) {
  const auto expired = [](const std::optional<json>& stored) {
    if (!stored || !stored->contains("loginTime") || !(*stored)["loginTime"].is_number() ||
        !stored->contains("expires_in") || !(*stored)["expires_in"].is_number()) {
      return true;
    }
    const double login_time = (*stored)["loginTime"].get<double>();
    const double expires_in = (*stored)["expires_in"].get<double>();
    const double now = static_cast<double>(std::chrono::duration_cast<std::chrono::seconds>(
                                               std::chrono::system_clock::now().time_since_epoch())
                                               .count());
    return now >= login_time + expires_in;
  };
  auto stored = ReadAuthConfig(config);
  if (expired(stored)) {
    // gogdl's own load path refreshes an expired token using its stored
    // refresh_token as a side effect of loading --auth-config-path at all
    // (confirmed in heroic-gogdl's auth.py: is_credential_expired/
    // refresh_credentials run before any subcommand does its own work),
    // so triggering that is as simple as invoking gogdl with no real work to
    // do.
    const auto refreshed = RunGogdl(config, {"auth"}, nullptr, 15);
    if (!refreshed) return std::unexpected(refreshed.error());
    stored = ReadAuthConfig(config);
    // gogdl exits 0 even when the refresh fails. It logs this line only when GOG couldn't be
    // reached; a refused token means signing in again.
    if (stored && expired(stored)) {
      if (refreshed->contains("Failed to refresh credentials"))
        return Err("network_error", "couldn't refresh the GOG sign-in",
                   "Check the internet connection and try again.");
      return StoreNotSignedIn("gog", "GOG");
    }
  }

  if (!stored) {
    // Missing file means signed out; a file that exists but won't parse is unreadable.
    std::error_code ec;
    if (fs::exists(AuthConfigPath(config), ec)) {
      return Err("store_auth_unreadable",
                 std::format("couldn't read {}", AuthConfigPath(config).string()));
    }
    return StoreNotSignedIn("gog", "GOG");
  }
  if (!stored->contains("access_token") || !(*stored)["access_token"].is_string()) {
    return StoreNotSignedIn("gog", "GOG");
  }
  return (*stored)["access_token"].get<std::string>();
}

Result<std::string> GetWithToken(const std::string& token, const std::string& url,
                                 std::chrono::seconds timeout, std::vector<std::string> headers) {
  if (!token.empty()) headers.push_back("Authorization: Bearer " + token);
  net::Request request;
  request.url = url;
  request.headers = std::move(headers);
  request.timeout = timeout;
  request.fail_on_error = true;
  auto got = net::Fetch(request);
  if (!got) return std::unexpected(got.error());
  return std::move(got->body);
}

}  // namespace mira::gog
