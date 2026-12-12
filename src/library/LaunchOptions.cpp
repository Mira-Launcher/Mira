#include "library/LaunchOptions.h"

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <format>
#include <set>

#include "core/Files.h"
#include "core/Paths.h"
#include "core/Strings.h"

namespace mira::library {
using nlohmann::json;
namespace {

constexpr std::pair<LaunchMode, std::string_view> kModes[] = {
    {LaunchMode::Play, "play"}, {LaunchMode::Alongside, "alongside"}, {LaunchMode::Tool, "tool"}};

std::optional<LaunchMode> ModeFromString(std::string_view text) {
  for (const auto& [mode, name] : kModes) {
    if (name == text) return mode;
  }
  return std::nullopt;
}

// The text of the first <tag> in `xml`.
std::string XmlText(std::string_view xml, std::string_view tag) {
  const std::string open = std::format("<{}>", tag);
  const size_t start = xml.find(open);
  if (start == std::string_view::npos) return "";
  const size_t end = xml.find('<', start + open.size());
  if (end == std::string_view::npos) return "";
  return std::string(xml.substr(start + open.size(), end - start - open.size()));
}

// Dotted version numbers compared part by part; a pre-release suffix is ignored.
bool VersionLess(std::string_view a, std::string_view b) {
  while (!a.empty() || !b.empty()) {
    int x = 0;
    int y = 0;
    const auto ax = std::from_chars(a.data(), a.data() + a.size(), x);
    const auto by = std::from_chars(b.data(), b.data() + b.size(), y);
    if (x != y) return x < y;
    a = ax.ptr < a.data() + a.size() && *ax.ptr == '.' ? a.substr(ax.ptr - a.data() + 1) : "";
    b = by.ptr < b.data() + b.size() && *by.ptr == '.' ? b.substr(by.ptr - b.data() + 1) : "";
  }
  return false;
}

}  // namespace

std::vector<LaunchOption> LaunchOptions(const model::Game& game) {
  std::vector<LaunchOption> options;
  const auto list = game.launch.find("options");
  if (list == game.launch.end() || !list->is_array()) return options;
  for (const json& entry : *list) {
    if (!entry.is_object()) continue;
    if (LaunchProblem({{"options", json::array({entry})}}))
      continue;  // skips malformed ones from old metadata
    LaunchOption option;
    option.id = entry.value("id", std::string());
    option.name = entry.value("name", std::string());
    option.mode =
        ModeFromString(entry.value("mode", std::string("play"))).value_or(LaunchMode::Play);
    option.exe = entry.value("exe", std::string());
    option.args = entry.value("args", std::string());
    option.native = entry.value("native", false);
    if (const auto sign_in = entry.find("sign_in"); sign_in != entry.end() && sign_in->is_boolean())
      option.sign_in = sign_in->get<bool>();
    if (!option.id.empty() && !option.exe.empty()) options.push_back(std::move(option));
  }
  return options;
}

std::optional<LaunchOption> FindLaunchOption(const model::Game& game, std::string_view id) {
  for (LaunchOption& option : LaunchOptions(game)) {
    if (option.id == id) return std::move(option);
  }
  return std::nullopt;
}

std::optional<LaunchOption> DefaultLaunch(const model::Game& game) {
  const auto it = game.launch.find("default");
  if (it == game.launch.end() || !it->is_string() || it->get<std::string>().empty())
    return std::nullopt;
  const std::string id = *it;
  auto option = FindLaunchOption(game, id);
  if (option && option->mode != LaunchMode::Play) return std::nullopt;
  return option;
}

bool SignsIn(const model::Game& game, const LaunchOption& option) {
  if (option.sign_in) return *option.sign_in;
  if (game.install_path.empty()) return false;
  namespace fs = std::filesystem;
  const fs::path dir = fs::path(game.install_path).lexically_normal();
  const fs::path exe = (dir / FillLaunchPlaceholders(option.exe, game, false)).lexically_normal();
  const fs::path inside = exe.lexically_relative(dir);
  return !inside.empty() && *inside.begin() != "..";
}

std::optional<std::string> LaunchProblem(const json& launch) {
  if (!launch.is_object()) return "\"launch\" must be an object";
  if (launch.contains("default") && !launch["default"].is_string())
    return "\"launch.default\" must be a string";
  if (launch.contains("only") && !launch["only"].is_boolean())
    return "\"launch.only\" must be true or false";
  if (!launch.contains("options")) return std::nullopt;
  if (!launch["options"].is_array()) return "\"launch.options\" must be an array";
  std::set<std::string> ids;
  for (const json& option : launch["options"]) {
    if (!option.is_object()) return "each launch option must be an object";
    for (const char* key : {"id", "name", "mode", "exe", "args"}) {
      if (option.contains(key) && !option[key].is_string())
        return std::format("a launch option's \"{}\" must be a string", key);
    }
    for (const char* key : {"native", "sign_in"}) {
      if (option.contains(key) && !option[key].is_boolean())
        return std::format("a launch option's \"{}\" must be true or false", key);
    }
    if (option.value("name", std::string()).empty()) return "each launch option needs a name";
    if (option.value("exe", std::string()).empty()) return "each launch option needs an exe";
    if (!ModeFromString(option.value("mode", std::string("play")))) {
      return "a launch option's \"mode\" must be \"play\", \"alongside\" or \"tool\"";
    }
    const std::string id = option.value("id", std::string());
    if (id == kGameLaunch) return std::format("\"{}\" names the game's own launch", kGameLaunch);
    if (!id.empty() && !ids.insert(id).second)
      return std::format("two launch options are \"{}\"", id);
  }
  return std::nullopt;
}

json WithLaunchIds(json launch) {
  if (!launch.contains("options") || !launch["options"].is_array()) return launch;
  std::set<std::string> taken = {std::string(kGameLaunch)};
  for (const json& option : launch["options"]) taken.insert(option.value("id", std::string()));
  for (json& option : launch["options"]) {
    if (!option.value("id", std::string()).empty()) continue;
    std::string base = strings::Slugify(option.value("name", std::string()));
    if (base.empty()) base = "option";
    std::string id = base;
    for (int n = 2; taken.contains(id); ++n) id = std::format("{}-{}", base, n);
    taken.insert(id);
    option["id"] = id;
  }
  return launch;
}

std::string FillLaunchPlaceholders(std::string_view text, const model::Game& game,
                                   bool wine_paths) {
  const auto path = [&](const std::string& value) {
    return wine_paths && !value.empty() ? paths::ZDrivePath(value) : value;
  };
  const std::string exe = game.exe_path.empty()
                              ? std::string()
                              : (std::filesystem::path(game.install_path) / game.exe_path).string();
  std::string out(text);
  for (const auto& [name, value] :
       {std::pair<std::string_view, std::string>{"{game_dir}", path(game.install_path)},
        {"{game_exe}", path(exe)},
        {"{prefix}", path(game.data_dir)}}) {
    for (size_t at = out.find(name); at != std::string::npos;
         at = out.find(name, at + value.size())) {
      out.replace(at, name.size(), value);
    }
  }
  return out;
}

std::optional<std::filesystem::path> PendingSelfUpdate(const std::filesystem::path& exe) {
  namespace fs = std::filesystem;
  const fs::path current = exe.parent_path();
  const fs::path root = current.parent_path();
  std::error_code ec;
  if (current.filename() != "current" || !fs::is_regular_file(root / "Update.exe", ec))
    return std::nullopt;
  const std::string nuspec = files::ReadFile(current / "sq.version").value_or("");
  const std::string id = XmlText(nuspec, "id");
  std::string newest = XmlText(nuspec, "version");
  if (id.empty() || newest.empty()) return std::nullopt;
  const std::string head = id + "-";
  constexpr std::string_view kTail = "-full.nupkg";
  std::optional<fs::path> package;
  for (const fs::directory_entry& entry : fs::directory_iterator(root / "packages", ec)) {
    const std::string name = entry.path().filename().string();
    if (!name.starts_with(head) || !name.ends_with(kTail)) continue;
    const std::string version = name.substr(head.size(), name.size() - head.size() - kTail.size());
    if (VersionLess(newest, version)) {
      newest = version;
      package = entry.path();
    }
  }
  return package;
}

}  // namespace mira::library
