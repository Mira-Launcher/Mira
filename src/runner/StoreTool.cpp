#include "runner/StoreTool.h"

#include <unistd.h>

#include <algorithm>
#include <format>

#include "core/StoreErrors.h"
#include "runner/Downloader.h"

namespace mira::runner {
namespace fs = std::filesystem;

nlohmann::json ToJson(const ToolStatus& status) {
  return {{"installed", status.installed},
          {"source", status.source},
          {"path", status.path},
          {"version", status.version}};
}

namespace {
bool Runnable(const fs::path& path) {
  std::error_code ec;
  return fs::is_regular_file(path, ec) && access(path.c_str(), X_OK) == 0;
}
}  // namespace

ToolStatus DetectTool(const config::Config& config, const StoreTool& tool) {
  const auto found = [](const char* source, const std::string& path) {
    return ToolStatus{
        .installed = true, .source = source, .path = path, .version = ToolVersion(path)};
  };
  const fs::path override_path = config.GetPath(tool.override_key);  // `~/bin/legendary` too
  if (!override_path.empty() && Runnable(override_path))
    return found("override", override_path.string());
  const fs::path managed = tool.managed_path(config);
  if (Runnable(managed)) {
    // The release Mira downloaded names the version; `--version` output is free-form
    // (`legendary version "0.21.1", codename "Lowlife"`).
    const fs::path folder = managed.lexically_relative(config.File().parent_path() / "tools");
    if (!folder.empty() && *folder.begin() != "..") {
      if (const auto record = InstalledToolOf(config, folder.begin()->string());
          record && record->binary == managed)
        return {.installed = true,
                .source = "managed",
                .path = managed.string(),
                .version = record->tag};
    }
    return found("managed", managed.string());
  }
  if (const auto on_path = FindOnPath(tool.binary)) return found("path", *on_path);
  return {};
}

Result<void> CheckStoreReady(const StoreTool& tool, const AuthStatus& status) {
  if (!status.tool.installed) return StoreToolMissing(tool.store, tool.store_name, tool.binary);
  if (!status.authenticated) return StoreNotSignedIn(tool.store, tool.store_name);
  return {};
}

Result<std::string> RunTool(const config::Config& config, const StoreTool& tool,
                            const std::vector<std::string>& args, const OutputFn& on_output,
                            const std::vector<std::string>& leading, int timeout_s) {
  const ToolStatus status = DetectTool(config, tool);
  if (!status.installed) return StoreToolMissing(tool.store, tool.store_name, tool.binary);

  Command command;
  command.argv = {status.path};
  command.argv.insert(command.argv.end(), leading.begin(), leading.end());
  command.argv.insert(command.argv.end(), args.begin(), args.end());
  command.timeout_s = timeout_s;
  const Result<ExecResult> result = RunAndWait(command, on_output);
  if (!result) return std::unexpected(result.error());
  if (result->exit_code != 0) {
    std::string code = std::format("{}_failed", tool.binary);
    std::ranges::replace(code, '-', '_');
    return Err(std::move(code),
               std::format("{} exited {}: {}", tool.binary, result->exit_code, result->output));
  }
  return result->output;
}

}  // namespace mira::runner
