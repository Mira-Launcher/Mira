#include "amazon/Nile.h"

#include <sys/stat.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <format>
#include <fstream>
#include <mutex>
#include <optional>
#include <ranges>
#include <regex>
#include <vector>

#include "core/Json.h"
#include "core/Log.h"
#include "core/StoreErrors.h"
#include "core/Strings.h"
#include "runner/Exec.h"

namespace mira::amazon {
namespace {
namespace fs = std::filesystem;
using nlohmann::json;

fs::path ManagedNilePath(const config::Config& config) {
  return config.File().parent_path() / "tools" / "amazon" / "nile";
}

const runner::StoreTool kTool = {"amazon", "Amazon Games", "nile", "amazon.nile_bin",
                                 ManagedNilePath};

std::mutex pending_mutex;
// Logins begun and not finished (client_id, code_verifier, serial), oldest first.
std::vector<json> pending_logins;
constexpr std::size_t kMaxPending = 5;

}  // namespace

runner::ToolStatus DetectNile(const config::Config& config) {
  return runner::DetectTool(config, kTool);
}

Result<void> InstallNileBinary(const config::Config& config, const runner::ReleaseAsset& asset) {
  auto installed = runner::InstallToolBinary(config, "amazon", asset, "nile");
  if (!installed) return std::unexpected(installed.error());
  return {};
}

fs::path NileConfigDir() {
  for (const char* var : {"NILE_CONFIG_PATH", "XDG_CONFIG_HOME"}) {
    if (const char* value = std::getenv(var); value && *value) return fs::path(value) / "nile";
  }
  const char* home = std::getenv("HOME");
  return fs::path(home ? home : "") / ".config" / "nile";
}

json ReadNileFile(const std::string& name) {
  std::ifstream file(NileConfigDir() / name);
  if (!file) return nullptr;
  const json parsed = json::parse(file, nullptr, false);
  return parsed.is_discarded() ? json(nullptr) : parsed;
}

Result<std::string> RunNile(const config::Config& config, std::vector<std::string> args,
                            const runner::OutputFn& on_output) {
  return runner::RunTool(config, kTool, args, on_output);
}

// nile's error when it couldn't say, rather than reading that as signed out.
static Result<runner::AuthStatus> ReadStatus(const config::Config& config) {
  runner::AuthStatus status;
  status.tool = DetectNile(config);
  if (!status.tool.installed) return status;
  // A stalled network can't hold the status (and the page asking) forever.
  const Result<std::string> output =
      runner::RunTool(config, kTool, {"auth", "--status"}, {}, {}, /*timeout_s=*/30);
  if (!output) return std::unexpected(output.error());
  const json parsed = core::ParseJsonTail(*output);
  if (!parsed.is_object())
    return Err("nile_status_unreadable", "nile's sign-in status wasn't readable");
  status.authenticated = core::JsonBool(parsed, "LoggedIn");
  return status;
}

runner::AuthStatus Status(const config::Config& config) {
  if (auto status = ReadStatus(config)) return *status;
  // nile couldn't say: its session file still there is read as signed in, not as signed out.
  runner::AuthStatus status;
  status.tool = DetectNile(config);
  std::error_code ec;
  status.authenticated = status.tool.installed && fs::exists(NileConfigDir() / "user.json", ec);
  return status;
}

Result<void> CheckReady(const config::Config& config) {
  const auto status = ReadStatus(config);
  if (!status) return std::unexpected(status.error());
  return runner::CheckStoreReady(kTool, *status);
}

Result<std::string> BeginLogin(const config::Config& config) {
  const Result<std::string> output = RunNile(config, {"auth", "--login", "--non-interactive"});
  if (!output) return std::unexpected(output.error());
  const json parsed = core::ParseJsonTail(*output);
  if (!parsed.is_object() || !parsed.contains("url")) {
    return Status(config).authenticated
               ? Err("already_authenticated", "already logged in to Amazon")
               : Err("nile_json_error", "nile didn't return a login URL");
  }
  const std::lock_guard lock(pending_mutex);
  pending_logins.push_back(parsed);
  if (pending_logins.size() > kMaxPending) pending_logins.erase(pending_logins.begin());
  return core::JsonString(parsed, "url");
}

std::optional<std::string> FindCode(std::string_view text) {
  static const std::regex code(R"(openid\.oa2\.authorization_code=([^&\s"']+))");
  std::match_results<std::string_view::const_iterator> match;
  if (!std::regex_search(text.begin(), text.end(), match, code)) return std::nullopt;
  return match[1].str();
}

Result<void> FinishLogin(const config::Config& config, const std::string& redirect) {
  std::vector<json> pending;
  {
    const std::lock_guard lock(pending_mutex);
    pending = pending_logins;
  }
  if (pending.empty()) {
    return Err("no_login_pending", "no Amazon Games sign-in is in progress",
               "Start signing in again.", Fix::Source("amazon", "login"));
  }
  const std::string code =
      FindCode(strings::TrimPasted(redirect)).value_or(strings::TrimPasted(redirect));
  // nile can exit 0 on a refused code; an old sign-in's user.json left as it was says so.
  const json user_before = ReadNileFile("user.json");
  std::optional<Error> failure;
  // The code belongs to one opened page; try the newest first.
  for (auto it = pending.rbegin(); it != pending.rend(); ++it) {
    // Owner-only from the first write: nile's user.json holds the tokens.
    std::optional<runner::ChildUmask> owner_only(0077);
    auto registered = RunNile(
        config, {"register", "--code", code, "--client-id", core::JsonString(*it, "client_id"),
                 "--code-verifier", core::JsonString(*it, "code_verifier"), "--serial",
                 core::JsonString(*it, "serial")});
    owner_only.reset();
    std::error_code ec;
    fs::permissions(NileConfigDir() / "user.json", fs::perms::owner_read | fs::perms::owner_write,
                    ec);
    if (!registered) {
      if (!failure)
        failure = Error{"login_failed",
                        "nile couldn't register this device: " + registered.error().message,
                        "The code may be wrong or expired."};
      continue;
    }
    if (!Status(config).authenticated ||
        (!user_before.is_null() && ReadNileFile("user.json") == user_before)) {
      failure = Error{"login_failed",
                      "nile didn't accept that code. It may be wrong, expired, or already used",
                      {}};
      continue;
    }
    const std::lock_guard lock(pending_mutex);
    pending_logins.clear();
    return {};
  }
  return std::unexpected(*failure);
}

Result<void> Logout(const config::Config& config) {
  std::error_code ec;
  const fs::path dir = NileConfigDir();
  if (DetectNile(config).installed) {
    // Offline, nile can't tell Amazon; signed out here all the same.
    if (auto output = RunNile(config, {"auth", "--logout"}); !output) {
      log::Warn("nile couldn't sign out: {}", output.error().message);
      if (dir.is_absolute()) fs::remove(dir / "user.json", ec);
      if (!dir.is_absolute() || ec) return std::unexpected(output.error());
    }
  } else {
    // Without nile, its session file is all there is to sign out of.
    if (!dir.is_absolute())
      return Err("logout_failed", "couldn't find nile's settings folder to sign out",
                 "Set HOME, or install nile and sign out again.");
    fs::remove(dir / "user.json", ec);
  }
  // The cached library is this account's; the next one fetches its own.
  if (dir.is_absolute()) fs::remove(dir / "library.json", ec);
  return {};
}

}  // namespace mira::amazon
