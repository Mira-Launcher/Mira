#include "config/Schema.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <string_view>

#include "config/KnownExePatterns.h"
#include "config/RunnerSources.h"
#include "core/Strings.h"
#include "emulators/Emulators.h"
#include "library/ScriptPresets.h"

namespace mira::config {
namespace {

using nlohmann::json;

Constraint Range(double min, double max) {
  Constraint constraint;
  constraint.minimum = min;
  constraint.maximum = max;
  constraint.validate = [min, max](const json& value) -> std::optional<std::string> {
    if (!value.is_number()) return "expected a number";
    const double number = value.get<double>();
    if (number < min || number > max) {
      return std::format("must be between {} and {}", min, max);
    }
    return std::nullopt;
  };
  return constraint;
}

Constraint OneOf(std::vector<std::string> allowed) {
  Constraint constraint;
  constraint.one_of = allowed;
  constraint.validate = [allowed =
                             std::move(allowed)](const json& value) -> std::optional<std::string> {
    if (!value.is_string()) return "expected a string";
    const std::string text = value.get<std::string>();
    if (std::ranges::find(allowed, text) == allowed.end()) {
      std::string list;
      for (const std::string& option : allowed) {
        if (!list.empty()) list += ", ";
        list += option;
      }
      return std::format("must be one of: {}", list);
    }
    return std::nullopt;
  };
  return constraint;
}

// OneOf with what a settings screen calls each value.
Constraint Choices(std::vector<std::pair<std::string, std::string>> choices) {
  std::vector<std::string> values;
  std::vector<std::string> labels;
  for (auto& [value, label] : choices) {
    values.push_back(std::move(value));
    labels.push_back(std::move(label));
  }
  Constraint constraint = OneOf(std::move(values));
  constraint.option_labels = std::move(labels);
  return constraint;
}

// A runner reference is "kind:name", where name may be "latest".
Validator RunnerRef() {
  return [](const json& value) -> std::optional<std::string> {
    if (!value.is_string()) return "expected a string";
    const std::string text = value.get<std::string>();
    if (text.empty()) return "must not be empty";
    if (text.find(':') == std::string::npos) return "must be \"kind:name\", e.g. \"wine:system\"";
    return std::nullopt;
  };
}

// A runner reference or "auto".
Validator AutoOrRunnerRef() {
  return [](const json& value) -> std::optional<std::string> {
    return value == "auto" ? std::nullopt : RunnerRef()(value);
  };
}

// A runner reference, "auto", or empty for "fall back to the default".
Validator OptionalRunnerRef() {
  return [](const json& value) -> std::optional<std::string> {
    if (!value.is_string()) return "expected a string";
    const std::string text = value.get<std::string>();
    if (text.empty() || text == "auto") return std::nullopt;
    return RunnerRef()(value);
  };
}

Validator NonEmptyString() {
  return [](const json& value) -> std::optional<std::string> {
    if (!value.is_string()) return "expected a string";
    if (value.get<std::string>().empty()) return "must not be empty";
    return std::nullopt;
  };
}

// Empty, or a GitHub repository or release link.
Validator GithubUrl() {
  return [](const json& value) -> std::optional<std::string> {
    if (!value.is_string()) return "expected a string";
    const std::string url = value.get<std::string>();
    if (!url.empty() && !strings::ParseGithubUrl(url))
      return "expected a github.com repository or release link";
    return std::nullopt;
  };
}

// tags.folders: each tag names a real folder, so it can't hold a path separator or start with a
// dot, and the state tags never become folders.
Validator FolderTags() {
  return [](const json& value) -> std::optional<std::string> {
    if (!value.is_array()) return "expected an array of tags";
    std::vector<std::string> seen;
    for (const json& tag : value) {
      if (!tag.is_string() || tag.get<std::string>().empty()) return "expected non-empty tags";
      const std::string name = tag.get<std::string>();
      const std::string lower = strings::ToLower(name);
      if (lower == "favorite" || lower == "hidden" || lower == "app") {
        return std::format("\"{}\" can't be a folder tag", name);
      }
      if (name.starts_with('.') || name.find('/') != std::string::npos) {
        return std::format("\"{}\" can't be a folder name: no \"/\", and it can't start with \".\"",
                           name);
      }
      if (std::ranges::contains(seen, lower)) return std::format("\"{}\" is listed twice", name);
      seen.push_back(lower);
    }
    return std::nullopt;
  };
}

// A list whose items are each one of `choices`, at most once.
Constraint PickedFrom(std::vector<Choice> choices) {
  Constraint constraint;
  constraint.choices = choices;
  constraint.validate = [choices =
                             std::move(choices)](const json& value) -> std::optional<std::string> {
    if (!value.is_array()) return "expected an array of strings";
    std::vector<std::string> seen;
    for (const json& item : value) {
      if (!item.is_string()) return "expected an array of strings";
      const std::string text = item.get<std::string>();
      if (std::ranges::find(choices, text, &Choice::value) == choices.end()) {
        std::string list;
        for (const Choice& choice : choices) list += (list.empty() ? "" : ", ") + choice.value;
        return std::format("\"{}\" isn't one of: {}", text, list);
      }
      if (std::ranges::contains(seen, text)) return std::format("\"{}\" is listed twice", text);
      seen.push_back(text);
    }
    return std::nullopt;
  };
  return constraint;
}

std::vector<Choice> StepChoices(const std::vector<library::ScriptStep>& steps) {
  std::vector<Choice> choices;
  for (const library::ScriptStep& step : steps)
    choices.push_back({step.id, step.label, step.doc, step.pair, step.needs_pair});
  return choices;
}

// The source a key belongs to: "steam.root", "launchers.ubisoft.disable_overlay" and
// "runner_sources.legendary.repo" (Epic's tool) do, "scan.max_depth" doesn't.
std::string SourceOf(std::string_view key) {
  static constexpr std::string_view kSources[] = {
      "steam",  "epic",      "gog",     "itch", "humble", "amazon", "lutris",
      "heroic", "battlenet", "ubisoft", "ea",   "office", "adobe",  "free"};
  static constexpr std::pair<std::string_view, std::string_view> kTools[] = {
      {"legendary", "epic"}, {"gog", "gog"},       {"comet", "gog"},
      {"itch", "itch"},      {"humble", "humble"}, {"amazon", "amazon"}};
  if (key.starts_with("runner_sources.")) {
    const std::string_view tool = key.substr(std::string_view("runner_sources.").size());
    for (const auto& [name, source] : kTools)
      if (tool.starts_with(name) && tool.substr(name.size()).starts_with('.'))
        return std::string(source);
    return {};
  }
  if (key.starts_with("launchers.")) key.remove_prefix(std::string_view("launchers.").size());
  if (key.starts_with("emulators.")) key.remove_prefix(std::string_view("emulators.").size());
  const std::string_view head = key.substr(0, key.find('.'));
  if (head.size() == key.size()) return {};
  if (emulators::Find(head) != nullptr) return std::string(head);
  return std::ranges::find(kSources, head) != std::end(kSources) ? std::string(head)
                                                                 : std::string();
}

// Stamps each entry with the section and group it was declared under, so
// neither is repeated on every entry.
class Sections {
 public:
  explicit Sections(std::vector<Entry>& entries) : entries_(entries) {}

  // A group shows as a card of its own, or (InWindow, for a group of rarely changed values) as one
  // row in the card before it whose button opens the group in a window.
  enum class Shown { InCard, InWindow };
  // A group for people who know what they're changing goes on the Advanced page, after its own
  // groups, though it's written beside the settings it belongs with.
  enum class Page { Own, Advanced };

  void Section(std::string name, std::string first_group) {
    category_ = std::move(name);
    advanced_ = false;
    group_ = 0;
    group_label_ = std::move(first_group);
    group_window_ = false;
    group_resettable_ = false;
    item_ = {};
    item_label_ = {};
  }
  void Group(std::string label, Shown shown = Shown::InCard, Page page = Page::Own) {
    ++group_;
    advanced_ = page == Page::Advanced;
    if (advanced_) ++advanced_groups_;
    group_label_ = std::move(label);
    group_window_ = shown == Shown::InWindow;
    group_resettable_ = false;
    item_ = {};
    item_label_ = {};
  }
  // The entries added next belong to one thing, until the next Item, Group or Section.
  void Item(std::string id, std::string label) {
    item_ = std::move(id);
    item_label_ = std::move(label);
  }
  // Marks the current group as one a screen may reset to its defaults in one go.
  void ResetTogether() { group_resettable_ = true; }
  void Add(Entry entry) {
    entry.category = advanced_ ? "Advanced" : category_;
    // Numbered past the Advanced section's own groups, so no two of its groups share a number.
    entry.group = advanced_ ? 1000 + advanced_groups_ : group_;
    entry.group_label = group_label_;
    entry.group_window = group_window_;
    entry.group_resettable = group_resettable_;
    entry.item = item_;
    entry.item_label = item_label_;
    entry.source = SourceOf(entry.key);
    (advanced_ ? advanced_entries_ : entries_).push_back(std::move(entry));
  }
  // A setting for where Mira downloads something from: with the rest of them in one window, opened
  // from the Updates card on the Advanced page, wherever it's written. Its label names what it
  // fetches.
  void AddSource(Entry entry) {
    entry.category = "Advanced";
    entry.group = kSourcesGroup;
    entry.group_label = "Tool downloads";
    entry.group_window = true;
    entry.source = SourceOf(entry.key);
    source_entries_.push_back(std::move(entry));
  }
  // Puts the Page::Advanced groups at the end, where the Advanced page is, and the download sources
  // after Updates there, whose card their row joins.
  void Finish() {
    std::ranges::move(advanced_entries_, std::back_inserter(entries_));
    const auto updates = std::ranges::find_if(
        entries_.rbegin(), entries_.rend(),
        [](const Entry& e) { return e.category == "Advanced" && e.group_label == "Updates"; });
    entries_.insert(updates == entries_.rend() ? entries_.end() : updates.base(),
                    std::make_move_iterator(source_entries_.begin()),
                    std::make_move_iterator(source_entries_.end()));
  }

 private:
  std::string item_;
  std::string item_label_;
  std::vector<Entry>& entries_;
  std::vector<Entry> advanced_entries_;
  std::vector<Entry> source_entries_;
  static constexpr int kSourcesGroup = 999;
  bool advanced_ = false;
  int advanced_groups_ = 0;
  std::string category_;
  int group_ = 0;
  std::string group_label_;
  bool group_window_ = false;
  bool group_resettable_ = false;
};

}  // namespace

Schema::Schema() {
  // Settings screens show these exactly in the order written here.
  //   s.Section("Name", "First group")  starts a category.
  //   s.Group("Title")  starts a group, a card of its rows.
  //   s.Group("Title", Sections::Shown::InWindow)
  //     makes it one row that opens them; Sections::Page::Advanced as a third argument puts it on
  //     the Advanced page.
  //   s.Item("id", "Name")  the settings added next are one thing's (an emulator, a store): a row
  //     whose gear opens them in a window.
  //   s.ResetTogether()  lets a screen reset the current group to its defaults in one go.
  //   .key    the name on disk and in the API. Never rename it.
  //   .label  the name a settings screen shows, in sentence case.
  //   .scope  PerGame only if the daemon reads it through config::Resolver.
  Sections s(entries_);

  // --- Library -----------------------------------------------------------
  s.Section("Library", "Folders");

  s.Add({.key = "mira_folders",
         .label = "Mira folders",
         .type = Type::StringArray,
         .default_value = json::array({"~/Mira"}),
         .doc =
             "Folders holding Mira's Games, Applications and other folders, one per disk. A game, "
             "app, ROM or archive dropped straight into one is sorted into place, and Mira asks "
             "when it can't tell where it goes.",
         .path = PathKind::Folder,
         .keywords = "library location drive install path games folder"});

  s.Add({.key = "library.auto_drives",
         .label = "Use every drive",
         .type = Type::Bool,
         .default_value = true,
         .doc = "Gives each internal drive with 20 GB or more free a Mira folder of its own when "
                "Mira starts. One you remove from the list isn't added again.",
         .keywords = "disk partition mount"});

  s.Add({.key = "default_mira_folder",
         .label = "Default Mira folder",
         .type = Type::String,
         .default_value = "",
         .doc = "Where downloads go unless you pick another. Empty is the one on your boot drive.",
         .path = PathKind::Folder,
         .keywords = "drive disk download location"});

  s.Add({.key = "other_folders",
         .label = "Other folders to watch",
         .type = Type::StringArray,
         .default_value = json::array(),
         .doc = "Folders outside your Mira folders that Mira also watches for new games and apps, "
                "such as a games folder you already keep elsewhere. Games and Applications in each "
                "Mira folder are always watched. Drop a game's folder into one to add it. A "
                "missing folder in your home folder is created.",
         .path = PathKind::Folder,
         .keywords = "library folders roots watch scan"});

  s.Add({.key = "prefix_root",
         .label = "Prefix folder",
         .type = Type::String,
         .default_value = "",
         .doc = "The folder where each game's Wine or Proton prefix is created. Empty is prefixes "
                "in the default Mira folder. With \"Keep every prefix in the prefix folder\" off, "
                "a game on another disk gets its prefix in the prefixes folder of that disk's Mira "
                "folder, or in a prefix folder inside its own folder when that disk has none. Mira "
                "never scans them for games.",
         .path = PathKind::Folder,
         .old_defaults = {"~/Mira/prefixes"},
         .config_only = true});

  s.Add({.key = "relocate.install_root",
         .label = "Move destination folder",
         .type = Type::String,
         .default_value = "",
         .doc = "The library folder that moved games go into. Empty is Games in the default Mira "
                "folder, or the first library folder when that isn't one.",
         .path = PathKind::Folder,
         .config_only = true});

  s.Group("Missing games");

  s.Add({.key = "library.remove_missing",
         .label = "Remove missing games",
         .type = Type::Bool,
         .default_value = false,
         .doc =
             "Remove a game from the library when its folder disappears, instead of marking it "
             "missing. A missing game keeps its settings and playtime in case a drive or network "
             "share is only offline. Mira never deletes game files either way.",
         .keywords = "deleted uninstalled offline drive unplugged",
         .warning = "A game whose folder can't be found leaves the library with its settings and "
                    "playtime, instead of being marked missing. Its files are never deleted."});

  s.Group("Hidden games");

  s.Add({.key = "hidden.lock_after_minutes",
         .label = "Lock hidden games after being idle",
         .type = Type::Int,
         .default_value = 15,
         .doc = "With a password set, lock hidden games again once Mira has been left alone this "
                "long, which also leaves hidden mode. Time spent playing a game doesn't count. 0 "
                "keeps them unlocked until hidden mode is left (with Lock hidden games when "
                "leaving hidden mode on) or Mira quits.",
         .constraint = Range(0, 1440),
         .keywords = "password",
         .unit = "min"});

  s.Add({.key = "hidden.lock_on_leave",
         .label = "Lock hidden games when leaving hidden mode",
         .type = Type::Bool,
         .default_value = true,
         .doc = "With a password set, leaving hidden mode locks hidden games again, so turning it "
                "back on asks for the password.",
         .keywords = "password"});

  s.Group("Achievements", Sections::Shown::InCard, Sections::Page::Advanced);

  s.Add({.key = "achievements.enabled",
         .label = "Show achievements",
         .type = Type::Bool,
         .default_value = true,
         .doc = "Read achievements for Steam, GOG and Epic games and check them again after you "
                "play. Steam's come from its files on this computer; GOG and Epic ask the store "
                "with your sign-in.",
         .keywords = "trophies unlocked rarity"});

  // --- Tags --------------------------------------------------------------
  s.Section("Tags", "Tags");

  s.Add({.key = "tags.folders",
         .label = "Tags with their own folders",
         .type = Type::StringArray,
         .default_value = json::array(),
         .doc = "Tags that get a folder in each library folder sorted by tag. A game goes into the "
                "folder of the first of its own tags listed here, and a hidden game into .hidden "
                "inside the library folder. Moving a game's folder by hand changes its tags to "
                "match.",
         .constraint = FolderTags(),
         .keywords = "categories organize sort"});

  s.Add({.key = "tags.sorted_roots",
         .label = "Library folders to sort by tag",
         .type = Type::StringArray,
         .default_value = json::array(),
         .doc = "Library folders whose games are sorted into folders by tag. A folder not listed "
                "is never touched.",
         .path = PathKind::Folder});

  s.Add({.key = "tags.steam",
         .label = "Get tags from Steam",
         .type = Type::Bool,
         .default_value = true,
         .doc =
             "Fetch each game's Steam tags with its other store info, to suggest tags on the Tags "
             "page. Needs no key."});

  s.Add({.key = "tags.steam_new_games",
         .label = "Tag new games from Steam",
         .type = Type::Bool,
         .default_value = true,
         .doc = "When a game is added, it gets each of your tags that it has on Steam. Steam tags "
                "you haven't added yourself are never added, and existing games are not "
                "retagged.",
         .depends_on = {.key = "tags.steam"}});

  // --- Launching ---------------------------------------------------------
  s.Section("Launching", "Display");
  s.ResetTogether();

  s.Add({.key = "display.resolution",
         .label = "Resolution",
         .type = Type::String,
         .default_value = "",
         .scope = Scope::PerGame,
         .doc = "Switches the primary monitor to one of its modes while the game runs, and back "
                "after. Set by hand, it is WIDTHxHEIGHT or WIDTHxHEIGHT@HZ, for example "
                "\"1920x1080@120\". Needs Plasma on Wayland.",
         .keywords = "display monitor refresh rate mode"});

  s.Add({.key = "display.hdr",
         .label = "HDR",
         .type = Type::Bool,
         .default_value = false,
         .scope = Scope::PerGame,
         .doc =
             "Has Proton pass the game's HDR through. Needs an HDR monitor, a Wayland desktop "
             "and the game's own HDR option turned on. Plasma turns the primary monitor's HDR on "
             "while the game runs and off again after; on another desktop, turn it on yourself.",
         .keywords = "high dynamic range display monitor"});

  s.Add({.key = "gamescope.enabled",
         .label = "Run in gamescope",
         .type = Type::Bool,
         .default_value = false,
         .scope = Scope::PerGame,
         .doc = "Runs the game inside gamescope, full screen at the screen's resolution, so it can "
                "render smaller and be upscaled. For games Mira starts itself, not through Steam. "
                "Needs gamescope installed.",
         .keywords = "compositor steamos fsr upscale scaling"});

  s.Add({.key = "gamescope.game_size",
         .label = "Render resolution",
         .type = Type::String,
         .default_value = "",
         .scope = Scope::PerGame,
         .doc = "The resolution the game renders at inside gamescope, for example \"1920x1080\". "
                "Empty renders at the screen's.",
         .keywords = "render internal resolution",
         .depends_on = {.key = "gamescope.enabled"}});

  s.Add({.key = "gamescope.upscaler",
         .label = "Upscaling",
         .type = Type::String,
         .default_value = "linear",
         .scope = Scope::PerGame,
         .doc = "How gamescope enlarges a smaller game resolution: \"linear\" smooth, \"fsr\" "
                "AMD FidelityFX sharpening, \"nis\" NVIDIA Image Scaling, \"nearest\" or "
                "\"pixel\" sharp pixels for pixel art.",
         .constraint = OneOf({"linear", "fsr", "nis", "nearest", "pixel"}),
         .depends_on = {.key = "gamescope.enabled"}});

  s.Add({.key = "gamescope.fps_limit",
         .label = "Frame rate limit in gamescope",
         .type = Type::Int,
         .default_value = 0,
         .scope = Scope::PerGame,
         .doc = "Caps the game at this many frames a second. 0 uses the screen's refresh rate.",
         .constraint = Range(0, 1000),
         .keywords = "fps cap framerate",
         .depends_on = {.key = "gamescope.enabled"}});

  s.Add({.key = "gamescope.args",
         .label = "More gamescope options",
         .type = Type::String,
         .default_value = "",
         .scope = Scope::PerGame,
         .doc = "Other gamescope options, for example \"--hdr-enabled\" or "
                "\"--adaptive-sync\". Split like a command line.",
         .depends_on = {.key = "gamescope.enabled"}});

  s.Group("Proton");
  s.ResetTogether();

  s.Add({.key = "launch.proton_wayland",
         .label = "Native Wayland",
         .type = Type::Bool,
         .default_value = false,
         .scope = Scope::PerGame,
         .doc = "On a Wayland desktop, Proton draws the game through its own Wayland driver "
                "instead of XWayland. Some launchers, overlays and mouse capture still misbehave "
                "with it, so it's for games that run better that way. HDR always uses it.",
         .keywords = "wayland xwayland x11 proton display",
         .applies = {.platforms = {"windows"}}});

  s.Add({.key = "launch.nvapi",
         .label = "NVIDIA DLSS and Reflex",
         .type = Type::Bool,
         .default_value = true,
         .scope = Scope::PerGame,
         .doc = "Let the game use NVIDIA's DLSS, Reflex and other NVAPI features, which Proton "
                "turns on by default. Turn off for a game that crashes or looks wrong with them. "
                "Only matters with an NVIDIA GPU.",
         .keywords = "nvidia nvapi dlss reflex gpu",
         .applies = {.platforms = {"windows"}}});

  s.Add({.key = "launch.upscaler_upgrade",
         .label = "Newest DLSS and FSR",
         .type = Type::Bool,
         .default_value = true,
         .scope = Scope::PerGame,
         .doc = "Proton swaps the game's DLSS and frame generation for the newest on an NVIDIA "
                "GPU, and FSR 3.1 for FSR 4 on a Radeon RX 9000. Skipped for games with "
                "anti-cheat. Needs GE-Proton or another Proton with these upgrades.",
         .keywords = "dlss fsr fsr4 upscaling nvidia amd radeon upgrade",
         .applies = {.platforms = {"windows"}}});

  s.Add({.key = "launch.hide_nvidia",
         .label = "Hide the NVIDIA GPU",
         .type = Type::Bool,
         .default_value = false,
         .scope = Scope::PerGame,
         .doc = "Report an NVIDIA GPU to the game as an AMD one, for a game that refuses to run or "
                "picks broken settings on NVIDIA under Proton. Turns DLSS off. Only matters with "
                "an NVIDIA GPU.",
         .keywords = "nvidia gpu spoof amd vendor",
         .applies = {.platforms = {"windows"}},
         .warning = "Every Windows game is told your NVIDIA GPU is an AMD one. That turns DLSS off "
                    "and can break games that run fine now."});

  s.Add(
      {.key = "launch.follow_system_theme",
       .label = "Follow the system theme",
       .type = Type::Bool,
       .default_value = true,
       .scope = Scope::PerGame,
       .doc =
           "Before a Windows game or app starts, set Windows' light or dark mode in its prefix to "
           "match your desktop, so programs such as Microsoft 365 that follow the system theme "
           "match it too.",
       .applies = {.platforms = {"windows"}}});

  s.Group("Performance and overlay");
  s.ResetTogether();

  s.Add({.key = "launch.fps_limit",
         .label = "Frame rate limit",
         .type = Type::Int,
         .default_value = 0,
         .scope = Scope::PerGame,
         .doc = "Caps the game's frames per second, for DirectX games run through DXVK or "
                "vkd3d-proton. 0 is no limit.",
         .constraint = Range(0, 1000),
         .keywords = "fps cap frame limiter framerate",
         .applies = {.platforms = {"windows"}}});

  s.Add({.key = "launch.gpu",
         .label = "GPU",
         .type = Type::String,
         .default_value = "",
         .scope = Scope::PerGame,
         .doc = "Which graphics card the game runs on, for a PC with two (most gaming laptops). "
                "Dedicated is faster; integrated uses less battery. Does nothing on a PC with one.",
         .constraint =
             Choices({{"", "Auto"}, {"dedicated", "Dedicated"}, {"integrated", "Integrated"}}),
         .keywords = "graphics card prime nvidia optimus hybrid laptop discrete"});

  s.Add({.key = "launch.ray_tracing",
         .label = "Ray tracing",
         .type = Type::String,
         .default_value = "",
         .scope = Scope::PerGame,
         .doc = "Auto turns DirectX 12 ray tracing off when the game runs on an integrated GPU, "
                "too slow for it, and leaves it to the game otherwise. A game that needs ray "
                "tracing won't start with it off.",
         .constraint = Choices({{"", "Auto"}, {"on", "On"}, {"off", "Off"}}),
         .keywords = "rt dxr raytracing vkd3d integrated",
         .applies = {.platforms = {"windows"}}});

  s.Add({.key = "launch.gamemode",
         .label = "Use GameMode",
         .type = Type::Bool,
         .default_value = true,
         .scope = Scope::PerGame,
         .doc = "Turn on Feral GameMode, which boosts performance, while a game runs. This works "
                "without adding gamemoderun as a command wrapper. Does nothing if GameMode is not "
                "installed or not running.",
         .keywords = "gamemoderun cpu governor feral performance",
         .old_defaults = {false}});

  s.Add(
      {.key = "launch.shader_cache",
       .label = "Large shader cache",
       .type = Type::Bool,
       .default_value = true,
       .scope = Scope::PerGame,
       .doc =
           "Keep up to 10 GB of the game's compiled shaders instead of the drivers' usual 1 GB, "
           "so they aren't built again mid-game, which stutters. Wine and native games also get a "
           "cache folder of their own; Proton keeps its cache in the prefix. Doesn't reach Steam "
           "games launched through the Steam client.",
       .keywords = "stutter dxvk vkd3d shaders compile"});

  s.Add(
      {.key = "launch.mangohud",
       .label = "Show MangoHud",
       .type = Type::Bool,
       .default_value = false,
       .scope = Scope::PerGame,
       .doc =
           "Show MangoHud's FPS and performance overlay in games; Right Shift + F12 hides it. Off "
           "for a game also drops MANGOHUD from the launch environment, for a game it breaks. "
           "Needs MangoHud installed, and doesn't reach Steam games launched through the Steam "
           "client.",
       .keywords = "fps counter overlay hud performance"});

  s.Add({.key = "launch.mangohud_layout",
         .label = "MangoHud layout",
         .type = Type::String,
         .default_value = "full",
         .scope = Scope::PerGame,
         .doc =
             "What the overlay shows: \"fps\" only the frame rate, \"horizontal\" a one-line bar, "
             "\"extended\" or \"detailed\" more readings, \"full\" MangoHud's own layout.",
         .constraint = Choices({{"full", "Full"},
                                {"fps", "Frame rate only"},
                                {"horizontal", "One line"},
                                {"extended", "Extended"},
                                {"detailed", "Detailed"}}),
         .keywords = "fps counter overlay hud",
         .depends_on = {.key = "launch.mangohud"}});

  s.Group("Streaming");

  s.Add({.key = "stream.serve_games",
         .label = "Stream this computer's games to others",
         .type = Type::Bool,
         .default_value = false,
         .scope = Scope::PerGame,
         .doc = "Add this computer's games to Sunshine, so Moonlight on another computer can start "
                "them. Install and pair Sunshine and Moonlight yourself first: Mira only adds and "
                "removes its own games. Hidden games and apps are left out.",
         .game_doc = "Offer this game to other computers through Sunshine.",
         .keywords = "sunshine moonlight remote play host server"});

  s.Add({.key = "stream.server",
         .label = "Stream games from",
         .type = Type::String,
         .default_value = "",
         .doc = "The name or address of the computer to stream from, as Moonlight knows it. Its "
                "games then show in your library and play here through Moonlight. Install and pair "
                "Moonlight yourself first, and set the resolution and quality there.",
         .link = "https://github.com/moonlight-stream/moonlight-docs/wiki/Setup-Guide",
         .keywords = "sunshine moonlight remote play client host desktop"});

  s.Add({.key = "stream.app",
         .label = "Name on the streaming computer",
         .type = Type::String,
         .default_value = "",
         .scope = Scope::GameOnly,
         .doc = "What this game is called on the computer you stream from, when the names differ. "
                "Empty matches it by this game's own name.",
         .keywords = "sunshine moonlight remote play link match"});

  s.Add({.key = "stream.play",
         .label = "Play streams it",
         .type = Type::Bool,
         .default_value = false,
         .scope = Scope::GameOnly,
         .doc = "Whether Play streams this game rather than starting the copy here. Follows the "
                "one last picked.",
         .config_only = true});

  s.Group("Environment", Sections::Shown::InCard, Sections::Page::Advanced);
  s.ResetTogether();

  s.Add(
      {.key = "command_wrappers",
       .label = "Command wrappers",
       .type = Type::StringArray,
       .default_value = json::array(),
       .scope = Scope::PerGame,
       .doc =
           "Programs that wrap the game's launch command, for example \"gamescope -W 2560 -H "
           "1440 -f\" or \"obs-gamecapture\". The first entry is the outermost wrapper. Each entry "
           "is split on spaces, so quotes do not work. If a wrapper is not installed, the "
           "launch fails with an error that names it.",
       .game_doc = "Programs that wrap this game's launch command. This list replaces the "
                   "global one for this game. The first entry is the outermost wrapper.",
       .keywords = "launch options %command% wrapper prefix"});

  s.Add({.key = "launch.env",
         .label = "Environment variables",
         .type = Type::StringArray,
         .default_value = json::array(),
         .scope = Scope::PerGame,
         .doc = "Environment variables (KEY=VALUE) set for every game, for example "
                "\"PROTON_USE_WINED3D=1\" or \"SDL_VIDEODRIVER=x11\". A game given a list of its "
                "own uses that one instead. They do not apply to Steam games launched through the "
                "Steam client.",
         .game_doc = "Environment variables (KEY=VALUE) for this game, for example "
                     "\"PROTON_USE_WINED3D=1\". Once changed here, this list replaces the one in "
                     "Settings for this game.",
         .keywords = "launch options env vars variables"});

  s.Group("Stopping and logs", Sections::Shown::InCard, Sections::Page::Advanced);
  s.ResetTogether();

  s.Add({.key = "launch.stop_timeout_s",
         .label = "Wait before force-stopping",
         .type = Type::Int,
         .default_value = 10,
         .doc = "How long a game has to quit after you stop it before Mira force-kills it. This "
                "applies to the whole chain of launcher processes, not only the game.",
         .constraint = Range(0, 600),
         .keywords = "kill force quit hang frozen stop",
         .unit = "s"});

  s.Add({.key = "launch.proton_log",
         .label = "Write a Proton log",
         .type = Type::Bool,
         .default_value = false,
         .scope = Scope::PerGame,
         .doc = "Have Proton write a detailed log of each run (PROTON_LOG), for working out why a "
                "game won't start. The game menu opens the newest one. Logs get large.",
         .keywords = "debug crash troubleshoot logs",
         .applies = {.platforms = {"windows"}}});

  s.Add({.key = "launch.log_max_mb",
         .label = "Maximum log size",
         .type = Type::Int,
         .default_value = 64,
         .scope = Scope::PerGame,
         .doc = "The largest a game's log file may be. When a new session starts, the previous "
                "log is deleted if it is over this size, so each game uses at most about twice "
                "this much disk.",
         .constraint = Range(1, 1024),
         .unit = "MB"});

  s.Group("Scripts", Sections::Shown::InCard, Sections::Page::Advanced);
  s.ResetTogether();

  s.Add({.key = "launch.pre_script",
         .label = "Pre-launch script",
         .type = Type::String,
         .default_value = "",
         .scope = Scope::PerGame,
         .doc = "Shell commands, or the path of a script, that run before a game starts, for "
                "example to mount a network drive. The game waits for them. If they fail, the "
                "launch is cancelled and shows their output. Empty disables it.",
         .keywords = "hook command before launch"});

  s.Add({.key = "launch.pre_steps",
         .label = "Pre-launch steps",
         .type = Type::StringArray,
         .default_value = json::array(),
         .scope = Scope::PerGame,
         .doc = "Ready-made steps that run before a game starts, after the pre-launch script. A "
                "step that fails never cancels the launch.",
         .constraint = PickedFrom(StepChoices(library::PreLaunchSteps())),
         .keywords = "preset steam invisible status power profile performance",
         .shown_in = "launch.pre_script",
         .paired_key = "launch.post_steps"});

  s.Add({.key = "launch.pre_timeout_s",
         .label = "Pre-launch timeout",
         .type = Type::Int,
         .default_value = 30,
         .scope = Scope::PerGame,
         .doc = "How long the pre-launch script may run before the launch is cancelled. This stops "
                "a stuck script from blocking the game.",
         .constraint = Range(1, 600),
         .unit = "s",
         .depends_on = {.key = "launch.pre_script"}});

  s.Add({.key = "launch.post_script",
         .label = "Post-exit script",
         .type = Type::String,
         .default_value = "",
         .scope = Scope::PerGame,
         .doc = "Shell commands, or the path of a script, that run after a game exits, however it "
                "ended, for example to unmount a network drive. They run in the background and "
                "their result does not affect playtime or crash tracking. For Steam games "
                "launched through the Steam client, they only run when process tracking is on.",
         .keywords = "hook command after exit"});

  s.Add({.key = "launch.post_steps",
         .label = "Post-exit steps",
         .type = Type::StringArray,
         .default_value = json::array(),
         .scope = Scope::PerGame,
         .doc = "Ready-made steps that run after a game exits, after the post-exit script, "
                "wherever that runs.",
         .constraint = PickedFrom(StepChoices(library::PostExitSteps())),
         .keywords = "preset steam online status power profile restore",
         .shown_in = "launch.post_script",
         .paired_key = "launch.pre_steps"});

  s.Add({.key = "launch.post_timeout_s",
         .label = "Post-exit timeout",
         .type = Type::Int,
         .default_value = 30,
         .scope = Scope::PerGame,
         .doc = "How long the post-exit script may run before Mira force-kills it.",
         .constraint = Range(1, 600),
         .unit = "s",
         .depends_on = {.key = "launch.post_script"}});

  // --- Runners -----------------------------------------------------------
  s.Section("Runners", "Default runners");

  s.Add({.key = "default_runner.windows",
         .label = "Default Wine/Proton runner",
         .type = Type::String,
         .default_value = "auto",
         .doc =
             "The runner for Windows games, written as \"kind:name\", for example "
             "\"proton:GE-Proton11-7\" or \"wine:system\". A name of \"latest\" picks the newest "
             "installed build. \"auto\" picks per game: a Proton build with the game's fix, else "
             "the Proton Steam uses for it, else UMU-Proton, else Wine when no Proton is "
             "installed. A game keeps the build it was set up with, except that one auto picked "
             "moves to a build with its fix.",
         .constraint = AutoOrRunnerRef(),
         .is_runner_ref = true,
         .runner_kinds = {"proton", "wine"},
         .keywords = "wine proton version compatibility tool default"});

  s.Add({.key = "default_runner.web",
         .label = "Browser for HTML games",
         .type = Type::String,
         .default_value = "auto",
         .doc = "The browser HTML games open in, written as \"browser:name\", for example "
                "\"browser:firefox\". \"auto\" picks an installed browser, preferring Chromium's "
                "family (Chromium, Chrome, Brave, Helium), which opens a game as an app window.",
         .constraint = AutoOrRunnerRef(),
         .is_runner_ref = true,
         .runner_kinds = {"browser"}});

  s.Add({.key = "web.fullscreen",
         .label = "Open HTML games full screen",
         .type = Type::Bool,
         .default_value = false,
         .scope = Scope::PerGame,
         .doc = "HTML games open full screen. In Firefox that's its kiosk mode, which has no "
                "close button: quit with Alt+F4 or Mira's Stop.",
         .applies = {.platforms = {"web"}}});

  // Each store's own runner sits with the store (Sources).
  s.Group("Launchers, apps and installers", Sections::Shown::InWindow);

  s.Add({.key = "launchers.runner",
         .label = "Launcher runner",
         .type = Type::String,
         .default_value = "",
         .doc = "The runner for a store launcher's prefix, for example \"proton:GE-Proton11-7\". "
                "Empty uses the default Wine/Proton runner. Games the launcher installs use the "
                "same runner.",
         .constraint = OptionalRunnerRef(),
         .is_runner_ref = true});

  s.Add({.key = "launchers.app_runner",
         .label = "Windows app runner",
         .type = Type::String,
         .default_value = "",
         .doc = "The runner for a Windows app's prefix (Fusion, AutoCAD, QuickBooks). Empty uses "
                "the default Wine/Proton runner. A build picked here that isn't installed is "
                "downloaded when the app is installed.",
         .constraint = OptionalRunnerRef(),
         .is_runner_ref = true,
         .old_defaults = {"auto"}});

  s.Add({.key = "install.runner",
         .label = "Installer runner",
         .type = Type::String,
         .default_value = "",
         .doc =
             "The runner that runs installers, for example \"proton:GE-Proton11-7\" or "
             "\"wine:latest\". Empty uses the default Wine/Proton runner. The game itself stays on "
             "the default afterward unless a runner is set for it.",
         .constraint = OptionalRunnerRef(),
         .is_runner_ref = true});

  s.Group("Compatibility");

  s.Add({.key = "umu.match",
         .label = "Find games in the umu database",
         .type = Type::Bool,
         .default_value = true,
         .doc = "Match Windows games to the umu database by their store id, or else their exact "
                "title, so Proton applies their protonfixes. The database is downloaded weekly; "
                "nothing about your games is sent.",
         .keywords = "protonfixes fixes"});

  s.Add({.key = "anticheat.check",
         .label = "Warn about anti-cheat",
         .type = Type::Bool,
         .default_value = true,
         .doc = "Show whether a game's anti-cheat works on Linux, from AreWeAntiCheatYet, and warn "
                "when one that doesn't is launched. The list is downloaded weekly."});

  s.Add({.key = "anticheat.runtimes",
         .label = "Anti-cheat support outside Steam",
         .type = Type::Bool,
         .default_value = true,
         .doc = "Give Proton its Easy Anti-Cheat and BattlEye runtimes for games not run through "
                "Steam, so a game whose anti-cheat allows Linux can play online. Uses Steam's copy "
                "when it has one, else downloads it once."});

  s.AddSource({.key = "umu.database_url",
               .label = "umu database",
               .type = Type::String,
               .default_value =
                   "https://raw.githubusercontent.com/Open-Wine-Components/umu-database/"
                   "main/umu-database.csv",
               .doc = "Where the umu database is downloaded from."});

  s.AddSource({.key = "anticheat.database_url",
               .label = "AreWeAntiCheatYet list",
               .type = Type::String,
               .default_value =
                   "https://raw.githubusercontent.com/AreWeAntiCheatYet/AreWeAntiCheatYet/"
                   "master/games.json",
               .doc = "Where the AreWeAntiCheatYet list is downloaded from."});

  s.AddSource(
      {.key = "anticheat.eac_runtime_url",
       .label = "Easy Anti-Cheat runtime",
       .type = Type::String,
       .default_value = std::string(runner_sources::kEacRuntimeUrl),
       .doc = "Where Proton's Easy Anti-Cheat runtime is downloaded from when Steam doesn't have "
              "it. The default download's checksum is checked."});

  s.AddSource(
      {.key = "anticheat.battleye_runtime_url",
       .label = "BattlEye runtime",
       .type = Type::String,
       .default_value = std::string(runner_sources::kBattlEyeRuntimeUrl),
       .doc = "Where Proton's BattlEye runtime is downloaded from when Steam doesn't have it. The "
              "default download's checksum is checked."});

  s.Group("Finding runners");
  s.ResetTogether();

  s.Add({.key = "runners.browser_firefox",
         .label = "Play web games in Firefox",
         .type = Type::Bool,
         .default_value = false,
         .doc = "When only Firefox or a browser based on it is installed, play web games in it "
                "instead of being asked to install Chromium, which opens them in a window of their "
                "own."});

  s.Add({.key = "runners.download_when_missing",
         .label = "Download a runner when none is installed",
         .type = Type::Bool,
         .default_value = true,
         .doc = "When Mira starts with no Wine or Proton runner, download the newest UMU-Proton."});

  s.Add({.key = "runner_scan_common_dirs",
         .label = "Scan common runner folders",
         .type = Type::Bool,
         .default_value = true,
         .doc =
             "Also look for Proton and Wine builds where Steam, your distro, Heroic, Bottles and "
             "Lutris keep them, in addition to the search paths below."});

  s.Add({.key = "runner_search_paths",
         .label = "Proton search folders",
         .type = Type::StringArray,
         .default_value = json::array({"~/.steam/steam/compatibilitytools.d",
                                       "~/.local/share/Steam/compatibilitytools.d",
                                       "~/.local/share/mira/runners"}),
         .doc = "Folders searched for installed Proton builds. New downloads go into the first.",
         .path = PathKind::Folder});

  s.Add({.key = "wine_search_paths",
         .label = "Wine search folders",
         .type = Type::StringArray,
         .default_value = json::array({"~/.local/share/lutris/runners/wine"}),
         .doc = "Folders searched for Wine builds, each containing bin/wine. The system Wine on "
                "your PATH is also used. New downloads go into the first.",
         .path = PathKind::Folder});

  s.AddSource({.key = "runner_sources.proton_ge.repo",
               .label = "Proton-GE repository",
               .type = Type::String,
               .default_value = std::string(runner_sources::kProtonGERepo),
               .doc = "The GitHub repository (\"owner/repo\") that Proton-GE is downloaded from."});

  s.AddSource(
      {.key = "runner_sources.proton_ge.asset_pattern",
       .label = "Proton-GE file pattern",
       .type = Type::String,
       .default_value = std::string(runner_sources::kProtonGEAssetPattern),
       .doc = "A glob pattern that picks which file of a release to download. The default skips "
              "non-x86_64 builds and checksum files."});

  s.AddSource(
      {.key = "runner_sources.wine.repo",
       .label = "Wine repository",
       .type = Type::String,
       .default_value = std::string(runner_sources::kKron4ekRepo),
       .doc = "The GitHub repository (\"owner/repo\") that Wine is downloaded from when a game "
              "needs it, Kron4ek's Wine-Builds by default."});

  s.AddSource({.key = "runner_sources.wine.asset_pattern",
               .label = "Wine file pattern",
               .type = Type::String,
               .default_value = std::string(runner_sources::kWineAssetPattern),
               .doc =
                   "A glob pattern that picks which file of a release to download. The default is "
                   "the staging-tkg build for 64-bit systems."});

  // --- Emulators ---------------------------------------------------------
  s.Section("Emulators", "General");

  s.Add({.key = "emulators.roms_root",
         .label = "Games folder",
         .type = Type::String,
         .default_value = "",
         .doc = "Each emulator keeps its games in a folder of its own here, which Mira watches. "
                "Empty is Roms in the default Mira folder.",
         .path = PathKind::Folder,
         .old_defaults = {"~/Mira/Roms"},
         .config_only = true});

  s.Add({.key = "emulators.fullscreen",
         .label = "Full screen",
         .type = Type::Bool,
         .default_value = true,
         .doc = "Emulators start their games full screen.",
         .config_only = true});

  s.Group("Emulator games", Sections::Shown::InCard, Sections::Page::Advanced);
  s.Add({.key = "emulators.move_added",
         .label = "Move added games",
         .type = Type::Bool,
         .default_value = false,
         .doc = "Games you add to an emulator are moved into its folder. Off copies them, leaving "
                "the originals.",
         .keywords = "roms copy move"});

  for (const emulators::Maker& maker : emulators::Makers()) {
    s.Group(std::string(maker.name));
    for (const std::string_view id : maker.emulators) {
      const emulators::Emulator* found = emulators::Find(id);
      if (found == nullptr) continue;
      const emulators::Emulator& emulator = *found;
      s.Item(emulator.id, emulator.name);
      s.Add({.key = std::format("emulators.{}.bin", emulator.id),
             .label = "Program",
             .type = Type::String,
             .default_value = "",
             .doc = std::format(
                 "The {} to run. Empty uses the copy Mira downloaded, then the one on your PATH.",
                 emulator.name),
             .path = PathKind::File});
      s.Add({.key = std::format("emulators.{}.game_dirs", emulator.id),
             .label = "Games kept in place",
             .type = Type::StringArray,
             .default_value = json::array(),
             .doc = std::format(
                 "Folders of {} games Mira tracks where they are, besides its own games folder.",
                 emulator.name),
             .path = PathKind::Folder});
      s.Add({.key = std::format("emulators.{}.add_mode", emulator.id),
             .label = "Adding games",
             .type = Type::String,
             .default_value = "default",
             .doc = "Whether games added to this emulator are moved or copied into its folder. As "
                    "in General follows Move added games.",
             .constraint =
                 Choices({{"default", "As in General"}, {"move", "Move"}, {"copy", "Copy"}})});
      if (!emulators::Downloads(emulator)) continue;
      s.Add({.key = std::format("emulators.{}.repo", emulator.id),
             .label = "Download source",
             .type = Type::String,
             .default_value = emulators::DefaultSource(emulator),
             .doc = std::format(
                 "Where {} is downloaded from: a GitHub repository (\"owner/repo\", or its link) "
                 "such as a fork, or a Forgejo or GitLab releases API link. Its next update comes "
                 "from there.",
                 emulator.name)});
    }
  }

  // --- Sources -----------------------------------------------------------
  s.Section("Sources", "Stores and launchers");

  s.Item("steam", "Steam");

  s.Add({.key = "steam.root",
         .label = "Steam folder",
         .type = Type::String,
         .default_value = "",
         .doc = "Steam's install folder. Empty looks in ~/.steam/steam, then ~/.local/share/Steam, "
                "then Flathub's Steam.",
         .path = PathKind::Folder});

  s.Add({.key = "steam.launch_mode",
         .label = "Launch mode",
         .type = Type::String,
         .default_value = "steam",
         .scope = Scope::PerGame,
         .doc = "How Steam games launch. \"steam\" asks the Steam client to start the game, which "
                "keeps achievements and the overlay working. Mira then follows the game by its "
                "process instead of tracking exits and crashes. \"direct\" makes Mira start the "
                "game itself with the Proton build and prefix Steam set up, with full tracking of "
                "stops, crashes and playtime.",
         .constraint = Choices({{"steam", "Through Steam"}, {"direct", "Directly"}}),
         .keywords = "direct steam client tracking",
         .applies = {.sources = {"steam"}}});

  s.Add({.key = "steam.proton",
         .label = "Proton",
         .type = Type::String,
         .default_value = "",
         .scope = Scope::PerGame,
         .doc = "The Proton build a Steam game launched directly runs with, in the prefix Steam "
                "set up. Empty uses the build Steam set up the prefix with. Launches through Steam "
                "use Steam's own choice.",
         .constraint = OptionalRunnerRef(),
         .is_runner_ref = true,
         .runner_kinds = {"proton"},
         .zero_text = "As Steam set it",
         .applies = {.sources = {"steam"}, .platforms = {"windows"}},
         .depends_on = {.key = "steam.launch_mode", .value = "direct"}});

  s.Add({.key = "steam.launch_silent",
         .label = "Keep Steam's window closed",
         .type = Type::Bool,
         .default_value = true,
         .scope = Scope::PerGame,
         .doc = "For games launched through the Steam client, start Steam with -silent so a Steam "
                "that wasn't running stays in the background instead of opening its window.",
         .applies = {.sources = {"steam"}},
         .depends_on = {.key = "steam.launch_mode", .value = "steam"}});

  s.Add({.key = "steam.track_process",
         .label = "Track the game's process",
         .type = Type::Bool,
         .default_value = true,
         .scope = Scope::PerGame,
         .doc = "For games launched through the Steam client, watch for the game's process so "
                "Mira shows it as running and records playtime. Crashes and exit codes are not "
                "detected. When off, the game still launches, but Mira does not show it as "
                "running.",
         .applies = {.sources = {"steam"}},
         .depends_on = {.key = "steam.launch_mode", .value = "steam"},
         .config_only = true});

  s.Add({.key = "steam.sync_art",
         .label = "Use the art picked in Mira in Steam",
         .type = Type::Bool,
         .default_value = false,
         .doc = "Show the cover, hero, logo and icon picked in Mira for a Steam game in Steam's "
                "library and Big Picture too. Art set in Steam itself is put back when a pick is "
                "removed or this is turned off. Steam shows changes after it restarts.",
         .keywords = "artwork grid custom"});

  s.Add({.key = "steam.import_playtime",
         .label = "Import playtime and last played",
         .type = Type::Bool,
         .default_value = true,
         .doc =
             "When scanning Steam, use Steam's playtime and last played date for a game when "
             "they are higher or later than what Mira recorded, so games started from Steam "
             "itself count too. Read from Steam's files for the account signed in last, or the "
             "Steam ID below. With the Steam Web API key, playtime also includes other computers.",
         .keywords = "recently played last played date"});

  s.Add({.key = "steam.web_api_key",
         .label = "Steam Web API key",
         .type = Type::String,
         .default_value = "",
         .doc = "Optional. A free key from steamcommunity.com/dev/apikey; any domain name works "
                "there, such as localhost. Without it Mira lists your games from Steam's files on "
                "this computer. With it and your Steam ID, the list comes from Steam's servers and "
                "playtime includes your other computers.",
         .is_secret = true,
         .link = "https://steamcommunity.com/dev/apikey",
         .keywords = "token owned games"});

  s.Add({.key = "steam.steamid64",
         .label = "Steam ID (64-bit)",
         .type = Type::String,
         .default_value = "",
         .doc = "Your 64-bit Steam ID (17 digits), or your Steam profile link or name; a name or "
                "custom link needs the Steam Web API key to look up. Empty uses the account Steam "
                "here signs in with. It picks whose playtime to read when several Steam accounts "
                "use this computer.",
         .link = "https://store.steampowered.com/account/",
         .keywords = "steamid account user number"});

  s.Item("epic", "Epic Games");

  s.Add({.key = "epic.runner",
         .label = "Runner",
         .type = Type::String,
         .default_value = "",
         .doc = "The runner for Epic Games games that have no runner of their own. Empty uses the "
                "default Wine/Proton runner.",
         .constraint = OptionalRunnerRef(),
         .is_runner_ref = true});

  s.Add({.key = "epic.legendary_bin",
         .label = "Legendary binary",
         .type = Type::String,
         .default_value = "",
         .doc = "Path to the legendary binary. Empty uses the copy Mira downloaded, then the one "
                "on your PATH.",
         .path = PathKind::File});

  s.AddSource({.key = "runner_sources.legendary.repo",
               .label = "Legendary repository",
               .type = Type::String,
               .default_value = std::string(runner_sources::kLegendaryRepo),
               .doc = "The GitHub repository (\"owner/repo\") that Legendary is downloaded from.",
               .old_defaults = {"derrod/legendary"}});

  s.AddSource({.key = "runner_sources.legendary.asset_pattern",
               .label = "Legendary file pattern",
               .type = Type::String,
               .default_value = std::string(runner_sources::kLegendaryAssetPattern),
               .doc =
                   "A glob pattern that picks which file of a release to download. Legendary ships "
                   "as a single file per processor, not an archive.",
               .old_defaults = {"legendary"}});

  s.Add({.key = "epic.install_root",
         .label = "Install folder",
         .type = Type::String,
         .default_value = "",
         .doc = "The folder Epic games are installed into, with one subfolder per game. Mira "
                "never scans it for games, so it can be inside a library folder. "
                "Empty is Games/Epic in the default Mira folder.",
         .path = PathKind::Folder,
         .old_defaults = {"~/Mira/Games/Epic", "~/.local/share/mira/epic"},
         .config_only = true});

  s.Add({.key = "epic.eos_overlay",
         .label = "Epic Online Services overlay",
         .type = Type::Bool,
         .default_value = true,
         .scope = Scope::PerGame,
         .doc = "Download Epic's in-game overlay and turn it on for Windows Epic games. Some games "
                "need it to finish signing in: the first time one does, Epic asks in the overlay "
                "whether the game may use your account.",
         .keywords = "eos overlay epic online services sign in login friends",
         .applies = {.sources = {"epic"}, .platforms = {"windows"}}});

  s.Add({.key = "epic.signin_timeout_s",
         .label = "Longest wait for sign-in before playing",
         .type = Type::Int,
         .default_value = 10,
         .doc = "When Legendary takes longer than this to sign a game in, Mira asks it once more "
                "offline, then starts the game without Epic's sign-in.",
         .constraint = Range(1, 120),
         .keywords = "epic legendary sign in login timeout offline",
         .unit = "s"});

  s.Add({.key = "epic.sync_playtime",
         .label = "Sync playtime with Epic",
         .type = Type::Bool,
         .default_value = true,
         .doc = "Adds the time Epic counted for a game (in the Epic Games Launcher or on other "
                "computers) when Epic games are imported, and sends Epic the time played in Mira "
                "after each session.",
         .keywords = "epic playtime hours played import sync upload"});

  s.Item("gog", "GOG");

  s.Add({.key = "gog.runner",
         .label = "Runner",
         .type = Type::String,
         .default_value = "",
         .doc = "The runner for GOG games that have no runner of their own. Empty uses the "
                "default Wine/Proton runner.",
         .constraint = OptionalRunnerRef(),
         .is_runner_ref = true});

  s.Add({.key = "gog.gogdl_bin",
         .label = "gogdl binary",
         .type = Type::String,
         .default_value = "",
         .doc = "Path to the gogdl binary. Empty uses the copy Mira downloaded, then the one on "
                "your PATH.",
         .path = PathKind::File});

  s.AddSource({.key = "runner_sources.gog.repo",
               .label = "gogdl repository",
               .type = Type::String,
               .default_value = std::string(runner_sources::kGogdlRepo),
               .doc = "The GitHub repository (\"owner/repo\") that gogdl is downloaded from."});

  s.AddSource(
      {.key = "runner_sources.gog.asset_pattern",
       .label = "gogdl file pattern",
       .type = Type::String,
       .default_value = std::string(runner_sources::kGogdlAssetPattern),
       .doc = "A glob pattern that picks which file of a release to download. gogdl ships as a "
              "single Linux binary, not an archive."});

  s.Add({.key = "gog.comet_bin",
         .label = "comet binary",
         .type = Type::String,
         .default_value = "",
         .doc = "Path to the comet binary. Empty uses the copy Mira downloaded, then the one on "
                "your PATH.",
         .path = PathKind::File});

  s.AddSource({.key = "runner_sources.comet.repo",
               .label = "comet repository",
               .type = Type::String,
               .default_value = std::string(runner_sources::kCometRepo),
               .doc = "The GitHub repository (\"owner/repo\") that comet is downloaded from."});

  s.AddSource(
      {.key = "runner_sources.comet.asset_pattern",
       .label = "comet file pattern",
       .type = Type::String,
       .default_value = std::string(runner_sources::kCometAssetPattern),
       .doc = "A glob pattern that picks which file of a release to download. comet ships as a "
              "single Linux binary for each processor type."});

  s.Add({.key = "gog.install_root",
         .label = "Install folder",
         .type = Type::String,
         .default_value = "",
         .doc = "The folder GOG games are installed into, with one subfolder per game. Mira never "
                "scans it for games, so it can be inside a library folder. "
                "Empty is Games/GOG in the default Mira folder.",
         .path = PathKind::Folder,
         .old_defaults = {"~/Mira/Games/GOG", "~/Games/GOG", "~/.local/share/mira/gog"},
         .config_only = true});

  s.Add({.key = "gog.install_dlc",
         .label = "Install DLC with games",
         .type = Type::Bool,
         .default_value = true,
         .doc = "Install the DLC you own for a GOG game along with it. Updating a game also adds "
                "DLC bought since it was installed.",
         .keywords = "dlc expansion add-on"});

  s.Add({.key = "gog.language",
         .label = "Game language",
         .type = Type::String,
         .default_value = "",
         .doc = "The language GOG games are downloaded in, as a code like en-US or de-DE. Empty "
                "follows the system language.",
         .keywords = "locale lang"});

  s.Add({.key = "gog.comet",
         .label = "Unlock achievements",
         .type = Type::Bool,
         .default_value = true,
         .scope = Scope::PerGame,
         .doc = "Run comet beside GOG games, standing in for GOG Galaxy, so the achievements you "
                "earn unlock on your GOG account.",
         .keywords = "comet galaxy achievements",
         .applies = {.sources = {"gog"}}});

  s.Item("itch", "itch.io");

  s.Add({.key = "itch.runner",
         .label = "Runner",
         .type = Type::String,
         .default_value = "",
         .doc = "The runner for itch.io games that have no runner of their own. Empty uses the "
                "default Wine/Proton runner.",
         .constraint = OptionalRunnerRef(),
         .is_runner_ref = true});

  s.Add({.key = "itch.butler_bin",
         .label = "butler binary",
         .type = Type::String,
         .default_value = "",
         .doc = "Path to the butler binary. Empty uses the copy Mira downloaded, then the one on "
                "your PATH.",
         .path = PathKind::File});

  s.AddSource({.key = "runner_sources.itch.repo",
               .label = "butler repository",
               .type = Type::String,
               .default_value = std::string(runner_sources::kButlerRepo),
               .doc = "The GitHub repository (\"owner/repo\") that butler is downloaded from."});

  s.AddSource(
      {.key = "runner_sources.itch.asset_pattern",
       .label = "butler file pattern",
       .type = Type::String,
       .default_value = std::string(runner_sources::kButlerAssetPattern),
       .doc = "A glob pattern that picks which file of a release to download. butler ships as a "
              "zip that includes the libraries it needs."});

  s.Add({.key = "itch.collections",
         .label = "Collections",
         .type = Type::StringArray,
         .default_value = json::array(),
         .doc =
             "Extra itch.io collections to show, added by id or by link (https://itch.io/c/...). "
             "Your own collections always show. You cannot install a paid game you do not "
             "own."});

  s.Add({.key = "itch.games",
         .label = "Games added by link",
         .type = Type::StringArray,
         .default_value = json::array(),
         .doc = "Free itch.io games added by pasting their link into Download from links, by "
                "itch.io game id.",
         .config_only = true});

  s.Add({.key = "itch.install_root",
         .label = "Install folder",
         .type = Type::String,
         .default_value = "",
         .doc = "The folder itch.io games are installed into. Mira never scans it for games, so "
                "it can be inside a library folder. "
                "Empty is Games/Itch in the default Mira folder.",
         .path = PathKind::Folder,
         .old_defaults = {"~/Mira/Games/Itch", "~/.local/share/mira/itch"},
         .config_only = true});

  s.Item("free", "Free games");

  s.Add({.key = "free.install_root",
         .label = "Install folder",
         .type = Type::String,
         .default_value = "",
         .doc = "The folder free games are installed into. Mira never scans it for games, so it "
                "can be inside a library folder. Empty is Games/Free in the default Mira folder.",
         .path = PathKind::Folder,
         .config_only = true});

  s.AddSource(
      {.key = "free.manifest_url",
       .label = "Free games list",
       .type = Type::String,
       .default_value = "https://raw.githubusercontent.com/Mira-Launcher/Mira/main/data/"
                        "free-games.json",
       .doc = "Where the list of free games is downloaded from, once a day. Empty uses the list "
              "built into Mira."});

  s.Item("humble", "Humble Bundle");

  s.Add({.key = "humble.humble_cli_bin",
         .label = "humble-cli binary",
         .type = Type::String,
         .default_value = "",
         .doc = "Path to the humble-cli binary. Empty uses the copy Mira downloaded, then the one "
                "on your PATH.",
         .path = PathKind::File});

  s.AddSource(
      {.key = "runner_sources.humble.repo",
       .label = "humble-cli repository",
       .type = Type::String,
       .default_value = std::string(runner_sources::kHumbleCliRepo),
       .doc = "The GitHub repository (\"owner/repo\") that humble-cli is downloaded from."});

  s.AddSource({.key = "runner_sources.humble.asset_pattern",
               .label = "humble-cli file pattern",
               .type = Type::String,
               .default_value = std::string(runner_sources::kHumbleCliAssetPattern),
               .doc = "A glob pattern that picks which file of a release to download."});

  s.Add({.key = "humble.download_root",
         .label = "Download folder",
         .type = Type::String,
         .default_value = "",
         .doc = "The folder Humble Bundle downloads go into, with one subfolder per bundle. Mira "
                "never scans it for games, so it can be inside a library folder. Empty is "
                "Games/Humble in the default Mira folder.",
         .path = PathKind::Folder,
         .old_defaults = {"~/Downloads/HumbleBundle"}});

  s.Item("amazon", "Amazon Games");

  s.Add({.key = "amazon.runner",
         .label = "Runner",
         .type = Type::String,
         .default_value = "",
         .doc =
             "The runner for Amazon Games games that have no runner of their own. Empty uses the "
             "default Wine/Proton runner.",
         .constraint = OptionalRunnerRef(),
         .is_runner_ref = true});

  s.Add({.key = "amazon.nile_bin",
         .label = "nile binary",
         .type = Type::String,
         .default_value = "",
         .doc = "Path to the nile binary. Empty uses the copy Mira downloaded, then the one on "
                "your PATH.",
         .path = PathKind::File});

  s.AddSource({.key = "runner_sources.amazon.repo",
               .label = "nile repository",
               .type = Type::String,
               .default_value = std::string(runner_sources::kNileRepo),
               .doc = "The GitHub repository (\"owner/repo\") that nile is downloaded from."});

  s.AddSource({.key = "runner_sources.amazon.asset_pattern",
               .label = "nile file pattern",
               .type = Type::String,
               .default_value = std::string(runner_sources::kNileAssetPattern),
               .doc = "A glob pattern that picks which file of a release to download."});

  s.Add({.key = "amazon.install_root",
         .label = "Install folder",
         .type = Type::String,
         .default_value = "",
         .doc = "The folder Amazon games are installed into, with one subfolder per game. Mira "
                "never scans it for games, so it can be inside a library folder. "
                "Empty is Games/Amazon in the default Mira folder.",
         .path = PathKind::Folder,
         .old_defaults = {"~/Mira/Games/Amazon", "~/.local/share/mira/amazon"},
         .config_only = true});

  s.Item("battlenet", "Battle.net");

  s.Add({.key = "launchers.battlenet.disable_hw_accel",
         .label = "Disable Battle.net hardware acceleration",
         .type = Type::Bool,
         .default_value = true,
         .doc = "Turn off Battle.net's hardware acceleration when installing it; its UI renders "
                "blank under "
                "Wine otherwise."});

  s.Item("ubisoft", "Ubisoft Connect");

  s.Add({.key = "launchers.ubisoft.disable_overlay",
         .label = "Disable the Ubisoft overlay",
         .type = Type::Bool,
         .default_value = true,
         .doc = "Turn off the Ubisoft Connect overlay when installing it. The overlay often breaks "
                "games under Wine."});

  s.Item("office", "Microsoft 365");

  s.Add({.key = "launchers.office.plan",
         .label = "Microsoft 365 plan",
         .type = Type::String,
         .default_value = "O365HomePremRetail",
         .doc = "The Office edition to install, which must match your subscription: "
                "O365HomePremRetail for "
                "Microsoft 365 Personal or Family, O365BusinessRetail for Business plans, "
                "O365ProPlusRetail "
                "for Apps for enterprise.",
         .constraint = Choices({{"O365HomePremRetail", "Personal or Family"},
                                {"O365BusinessRetail", "Business"},
                                {"O365ProPlusRetail", "Apps for enterprise"}})});

  s.Item("adobe", "Adobe Creative Cloud");

  s.AddSource({.key = "launchers.adobe.adobewine_url",
               .label = "AdobeWine download",
               .type = Type::String,
               .default_value = "",
               .doc =
                   "A GitHub link to take AdobeWine from instead of le-birnes/AdobeWine's newest "
                   "release: a fork's "
                   "repository for its newest release, or one release's page. Used when Creative "
                   "Cloud is installed; "
                   "install it again to switch.",
               .constraint = GithubUrl()});

  s.Item("lutris", "Lutris");

  s.Add({.key = "lutris.data_dir",
         .label = "Data folder",
         .type = Type::String,
         .default_value = "",
         .doc = "The folder where Lutris keeps its database and game configs. Empty looks in "
                "$XDG_DATA_HOME/lutris, then ~/.local/share/lutris.",
         .path = PathKind::Folder});

  s.Add(
      {.key = "lutris.import_art",
       .label = "Use Lutris artwork",
       .type = Type::Bool,
       .default_value = true,
       .doc = "Use the cover, banner and icon that Lutris already downloaded for imported games."});

  s.Item("heroic", "Heroic");

  s.Add({.key = "heroic.config_dir",
         .label = "Config folder",
         .type = Type::String,
         .default_value = "",
         .doc = "The folder where Heroic Games Launcher keeps its settings and installed games. "
                "Empty looks in $XDG_CONFIG_HOME/heroic, then Heroic's Flatpak folder.",
         .path = PathKind::Folder});

  s.Group("Launchers and Windows apps");

  s.Add({.key = "launchers.auto_import",
         .label = "Import launcher games on scan",
         .type = Type::Bool,
         .default_value = true,
         .doc = "On every scan, import games installed through Battle.net, Ubisoft Connect or the "
                "EA app, and Microsoft 365 apps."});

  s.Add({.key = "launchers.detect_timeout_s",
         .label = "Longest wait for a launcher to start a game",
         .type = Type::Int,
         .default_value = 300,
         .doc = "How long to wait for a launcher to start a game, which may involve updates or a "
                "login, before Mira stops tracking it.",
         .constraint = Range(10, 3600),
         .unit = "s"});

  s.AddSource(
      {.key = "launchers.shims_url",
       .label = "Windows app shims download",
       .type = Type::String,
       .default_value =
           "https://github.com/Mira-Launcher/Mira-winapp-shims/releases/latest/download/"
           "mira-winapp-shims.tar.gz",
       .doc = "Where Mira downloads the mira-winapp-shims DLLs that Microsoft 365 and Autodesk's "
              "apps need "
              "under Wine."});

  s.Add({.key = "launchers.shims_dir",
         .label = "Windows app shims folder",
         .type = Type::String,
         .default_value = "",
         .doc = "A folder of mira-winapp-shims DLLs to use instead of downloading them, such as "
                "your own "
                "build. Empty downloads them.",
         .path = PathKind::Folder});

  // --- Downloads and installers ------------------------------------------
  s.Section("Downloads and installers", "Downloads");

  s.Add({.key = "downloads.speed_limit_mb",
         .label = "Speed limit",
         .type = Type::Int,
         .default_value = 0,
         .doc = "The most link downloads may use together. 0 is no limit. Store downloads (Epic, "
                "GOG, Amazon, itch.io and Humble) aren't limited: their download tools have no "
                "speed limit of their own.",
         .constraint = Range(0, 100000),
         .keywords = "bandwidth throttle cap",
         .unit = "MB/s"});

  s.Add({.key = "downloads.parallel",
         .label = "Downloads at once",
         .type = Type::Int,
         .default_value = 2,
         .doc = "How many games download from links at the same time.",
         .constraint = Range(1, 10),
         .keywords = "parallel concurrent simultaneous queue"});

  s.Add({.key = "downloads.keep_archives",
         .label = "Keep downloaded archives",
         .type = Type::Bool,
         .default_value = false,
         .doc = "Moves a downloaded game's archives to Archives in the Mira folder instead of "
                "deleting them once they're extracted.",
         .keywords = "zip rar 7z extract delete"});

  s.Add({.key = "downloads.torbox_key",
         .label = "TorBox API key",
         .type = Type::String,
         .default_value = "",
         .doc = "Optional. With a key, Mira gets torrents through TorBox, uses it for anything it "
                "already has ready, and falls back to it when a link can't be downloaded directly.",
         .is_secret = true,
         .link = "https://torbox.app/settings",
         .keywords = "debrid service torrent magnet token"});

  s.Add({.key = "downloads.torbox_for_hosts",
         .label = "Route file hosters' downloads through TorBox",
         .type = Type::Bool,
         .default_value = false,
         .doc = "Links to file hosts such as MediaFire, MEGA and Pixeldrain download through "
                "TorBox first, past the hosts' speed and daily limits. Direct links and store "
                "downloads stay direct.",
         .keywords = "debrid pixeldrain mediafire mega limit slow",
         .depends_on = {.key = "downloads.torbox_key", .fold = true}});

  s.Group("Installers");

  s.Add({.key = "install.folder_naming",
         .label = "Name game folders by",
         .type = Type::String,
         .default_value = "title",
         .doc = "How the folder of a game installed from Epic, GOG, Amazon or itch.io is named: "
                "by its title (\"Hollow Knight\") or by its ID in the store. Only new installs "
                "are affected.",
         .constraint = Choices({{"title", "Title"}, {"id", "Store ID"}}),
         .keywords = "folder name install directory id gog epic amazon itch"});

  s.Add({.key = "auto_setup",
         .label = "Set up new games automatically",
         .type = Type::Bool,
         .default_value = true,
         .doc = "Set up new games automatically when they are found. When off, new games wait "
                "until you configure them.",
         .config_only = true});

  s.Add({.key = "downloads.auto_install",
         .label = "Run installers automatically",
         .type = Type::Bool,
         .default_value = true,
         .doc = "Runs a downloaded game's installer on its own once it's in the library, when Mira "
                "can run that kind of installer unattended.",
         .keywords = "setup exe silent automatic"});

  s.Add({.key = "install.retry_failed",
         .label = "Retry failed installs",
         .type = Type::Bool,
         .default_value = false,
         .doc = "Retry a failed automatic install on every scan, instead of waiting for you to "
                "run it again."});

  s.Add({.key = "install.show_progress",
         .label = "Show installer progress",
         .type = Type::Bool,
         .default_value = true,
         .doc = "Show the progress window of Inno Setup installers during a silent install. It "
                "still asks no questions. NSIS installers have no such window.",
         .old_defaults = {false}});

  s.Group("Installer arguments", Sections::Shown::InCard, Sections::Page::Advanced);
  s.ResetTogether();

  s.Add({.key = "install.inno_args",
         .label = "Inno Setup arguments",
         .type = Type::String,
         .default_value = "/VERYSILENT /SUPPRESSMSGBOXES /NORESTART /SP-",
         .doc = "Command line arguments for a silent Inno Setup install, such as GOG offline "
                "installers. Mira adds /DIR itself."});

  s.Add({.key = "install.nsis_args",
         .label = "NSIS arguments",
         .type = Type::String,
         .default_value = "/S",
         .doc = "Command line arguments for a silent NSIS install. Mira adds /D itself."});

  s.Add({.key = "install.msi_args",
         .label = "MSI arguments",
         .type = Type::String,
         .default_value = "/qn",
         .doc = "Command line arguments for a silent MSI install with msiexec. Mira adds TARGETDIR "
                "itself."});

  // --- Saves -------------------------------------------------------------
  s.Section("Saves", "Backups");

  s.Add({.key = "saves.enabled",
         .label = "Back up saves after playing",
         .type = Type::Bool,
         .default_value = true,
         .scope = Scope::PerGame,
         .doc = "Keep a copy of a game's saves each time you stop playing it, so you can go back "
                "to an earlier one. Only saves kept as files are copied; a few games keep theirs "
                "in the Windows registry instead. Off, Mira leaves the game's saves alone: no "
                "cloud or remote sync either.",
         .keywords = "backup snapshot restore",
         .warning = "Mira stops keeping copies of your saves after you play, so a save that gets "
                    "broken or overwritten can't be brought back. Cloud and remote sync of saves "
                    "stop too. Backups already made are kept."});

  s.Add({.key = "saves.keep",
         .label = "Backups kept per game",
         .type = Type::Int,
         .default_value = 10,
         .scope = Scope::PerGame,
         .doc = "How many backups of a game's saves Mira keeps; the oldest goes when a new one is "
                "taken. Copies Mira makes before restoring or downloading saves are kept on top "
                "of these.",
         .constraint = Range(1, 100),
         .keywords = "backup snapshot retention",
         .depends_on = {.key = "saves.enabled", .fold = true}});

  s.Add({.key = "saves.backup_root",
         .label = "Backup folder",
         .type = Type::String,
         .default_value = "",
         .doc = "Where backups of saves go. Empty keeps them in a saves folder inside the default "
                "Mira folder. Backups made before a change stay where they are.",
         .path = PathKind::Folder,
         .keywords = "backup location"});

  s.Group("Cloud saves");

  s.Add({.key = "saves.cloud",
         .label = "Sync GOG and Epic saves with their cloud",
         .type = Type::Bool,
         .default_value = true,
         .scope = Scope::PerGame,
         .doc = "Keep the saves of GOG and Epic games in step with the store's cloud, as Galaxy "
                "and the Epic launcher do. Saves are backed up before anything is downloaded "
                "over them.",
         .keywords = "cloud sync gog epic",
         .applies = {.sources = {"gog", "epic"}},
         .depends_on = {.key = "saves.enabled", .fold = true}});

  s.Add({.key = "saves.sync_before_play",
         .label = "Check for newer saves before playing",
         .type = Type::Bool,
         .default_value = true,
         .scope = Scope::PerGame,
         .doc = "Before a game starts, look in its store's cloud or your remote for saves made "
                "on another computer and download them. Off, games start straight away with the "
                "saves on this computer, for when it's the only one you play on; they're still "
                "uploaded after you play, and saves changed elsewhere meanwhile are kept as a "
                "conflict, never overwritten.",
         .keywords = "cloud sync download launch startup wait only computer",
         .depends_on = {.key = "saves.enabled", .fold = true}});

  s.Add({.key = "saves.remote",
         .label = "Sync saves with your own remote",
         .type = Type::Bool,
         .default_value = true,
         .scope = Scope::PerGame,
         .doc = "When a remote is connected, sync saves with it when a game starts and closes. "
                "Games whose store's cloud keeps their saves are left to it.",
         .keywords = "cloud sync remote nas onedrive dropbox webdav ssh s3",
         .depends_on = {.key = "saves.enabled", .fold = true}});

  s.Add({.key = "saves.remote_key",
         .label = "Remote folder",
         .type = Type::String,
         .default_value = "",
         .scope = Scope::GameOnly,
         .doc = "The game's folder on your remote, when the same game is named differently on "
                "another computer. Empty lets Mira name it.",
         .keywords = "cloud sync remote folder"});

  s.Add({.key = "saves.remote_keep",
         .label = "Versions kept on the remote",
         .type = Type::Int,
         .default_value = 5,
         .doc = "How many versions of each game's saves stay on the remote. Versions in a "
                "conflict are always kept.",
         .constraint = Range(1, 100),
         .keywords = "cloud sync remote history",
         .depends_on = {.key = "saves.remote"}});

  s.Group("Saves", Sections::Shown::InCard, Sections::Page::Advanced);

  s.Add({.key = "saves.skip_cloud",
         .label = "Leave Steam Cloud games to Steam",
         .type = Type::Bool,
         .default_value = true,
         .scope = Scope::PerGame,
         .doc = "Don't back up the saves of Steam games that Steam starts and keeps in Steam "
                "Cloud.",
         .keywords = "backup steam cloud",
         .applies = {.sources = {"steam"}},
         .depends_on = {.key = "saves.enabled", .fold = true}});

  s.Add({.key = "saves.rclone_bin",
         .label = "rclone binary",
         .type = Type::String,
         .default_value = "",
         .doc = "Path to the rclone binary. Empty uses the copy Mira downloaded, then the one on "
                "your PATH.",
         .path = PathKind::File,
         .keywords = "cloud sync rclone"});

  s.Add({.key = "saves.max_mb",
         .label = "Largest backup or sync",
         .type = Type::Int,
         .default_value = 512,
         .scope = Scope::PerGame,
         .doc = "A game whose saves are bigger than this isn't backed up or synced, since its "
                "save locations most likely take more than saves.",
         .constraint = Range(1, 102400),
         .keywords = "backup size limit",
         .unit = "MB",
         .depends_on = {.key = "saves.enabled", .fold = true},
         .old_defaults = {1024}});

  s.Add({.key = "saves.extra_paths",
         .label = "More save locations",
         .type = Type::StringArray,
         .default_value = json::array(),
         .scope = Scope::GameOnly,
         .doc = "Files or folders this game keeps saves in that Mira doesn't know about. "
                "Wildcards (*) work, and so do the save locations list's folder names, such as "
                "<base> for the game's folder, <prefix> for its Wine prefix or <winAppData> for "
                "its prefix's AppData/Roaming. A folder inside one of these is saved that way, "
                "so it follows the game when it moves.",
         .keywords = "backup custom"});

  s.Add({.key = "saves.cloud_timeout_s",
         .label = "Longest wait for the cloud before playing",
         .type = Type::Int,
         .default_value = 20,
         .doc =
             "When checking the cloud takes longer than this, or the store can't be reached, the "
             "game starts with the saves on this computer. They're synced after you play.",
         .constraint = Range(1, 300),
         .keywords = "cloud sync timeout offline",
         .unit = "s",
         .depends_on = {.key = "saves.sync_before_play"}});

  s.AddSource({.key = "saves.manifest_url",
               .label = "Save manifest URL",
               .type = Type::String,
               .default_value =
                   "https://raw.githubusercontent.com/mtkennerly/ludusavi-manifest/master/data/"
                   "manifest.yaml",
               .doc =
                   "Where Mira downloads the save manifest, the list of where each game keeps its "
                   "saves. It's checked for changes at most once a day, and only while something "
                   "needs it.",
               .constraint = NonEmptyString(),
               .keywords = "ludusavi manifest save locations list"});

  s.Add({.key = "saves.manifest_name",
         .label = "Save manifest entry",
         .type = Type::String,
         .default_value = "",
         .scope = Scope::GameOnly,
         .doc = "The entry of the save manifest this game's saves are found through. Empty "
                "finds it by the game's Steam, GOG or Lutris ID, then by its exact name.",
         .keywords = "ludusavi manifest"});

  // --- Art and store info ------------------------------------------------
  s.Section("Art and store info", "Store info");

  s.Add({.key = "metadata.fetch",
         .label = "Fetch art and store info",
         .type = Type::Bool,
         .default_value = true,
         .doc = "Fetch cover art and details (description, genre, ProtonDB rating) for games when "
                "they're found and at startup. Off keeps Mira offline, as its tests do; a game "
                "still fetches when its name or game ID changes or its refresh is asked for.",
         .config_only = true});

  s.Add({.key = "metadata.steam_appid",
         .label = "Steam game ID",
         .type = Type::Int,
         .default_value = 0,
         .scope = Scope::GameOnly,
         .doc = "The Steam game this is, by the number in its store.steampowered.com/app/ "
                "address. Its art, ProtonDB rating, reviews, saves, Proton fixes and anti-cheat "
                "status all follow it. 0 lets Mira work it out from the store, its files, the umu "
                "database or its name; -1 says it isn't on Steam.",
         .constraint = Range(-1, 1e12),
         .keywords = "steam app id appid protondb reviews match wrong identify",
         .zero_text = "Automatic",
         .applies = {.except_sources = {"steam"}}});

  s.Add(
      {.key = "metadata.steam_by_name",
       .label = "Match other games to Steam by name",
       .type = Type::Bool,
       .default_value = true,
       .doc =
           "For a game Mira can't otherwise place, take it for the Steam game of exactly its "
           "name (case and punctuation are ignored): its art, ProtonDB rating, reviews, tags, "
           "Proton fixes and anti-cheat status. A Steam game ID set in a game's settings replaces "
           "the match. Each lookup sends the game's name to Steam's public search."});

  s.Add({.key = "metadata.title_details",
         .label = "Details for games not installed",
         .type = Type::Bool,
         .default_value = true,
         .doc = "For games in a store library that are not installed, also fetch the description, "
                "reviews and ProtonDB rating, not only the cover.",
         .keywords = "description reviews protondb"});

  s.Add({.key = "metadata.refresh_days",
         .label = "Refresh details after",
         .type = Type::Int,
         .default_value = 30,
         .doc = "Fetch a game's details again once they are this many days old, so ProtonDB "
                "ratings and reviews stay current. Art is kept. 0 never refreshes them.",
         .constraint = Range(0, 365),
         .unit = "days"});

  s.Group("Art");

  s.Add({.key = "steamgriddb.api_key",
         .label = "SteamGridDB API key",
         .type = Type::String,
         .default_value = "",
         .doc =
             "A free key from steamgriddb.com. Games that are not from Steam need it to get cover "
             "art. Steam games never do.",
         .is_secret = true,
         .link = "https://www.steamgriddb.com/profile/preferences/api",
         .keywords = "sgdb cover art token covers grid images"});

  s.Add({.key = "metadata.steamgriddb_id",
         .label = "SteamGridDB game ID",
         .type = Type::Int,
         .default_value = 0,
         .scope = Scope::GameOnly,
         .doc = "The SteamGridDB game this game's art comes from, for art only. 0 finds it by the "
                "Steam game this is, else the top search result for its name. Enter the ID from "
                "the game's steamgriddb.com page address when that's the wrong game; -1 says it "
                "isn't on SteamGridDB.",
         .constraint = Range(-1, 1e12),
         .keywords = "sgdb",
         .zero_text = "Automatic"});

  s.Add({.key = "steamgriddb.nsfw",
         .label = "Include adult art",
         .type = Type::Bool,
         .default_value = false,
         .doc = "Also show art that SteamGridDB marks as adult in the art picker, with a label. "
                "Mira never picks it automatically.",
         .keywords = "sgdb"});

  s.Add({.key = "metadata.art_size",
         .label = "Art resolution",
         .type = Type::String,
         .default_value = "auto",
         .doc = "The resolution downloaded art is kept at. Auto keeps it at High, or Original when "
                "a 4K or larger screen is connected. Compact uses about half the disk space of "
                "High. Original keeps art as downloaded.",
         .constraint = Choices({{"auto", "Automatic"},
                                {"compact", "Compact"},
                                {"high", "High"},
                                {"original", "Original"}}),
         .keywords = "quality resolution disk space cover hero 4k",
         .old_defaults = {"high"}});

  // --- Application menu --------------------------------------------------
  s.Section("Application menu", "Menu entries");

  s.Add({.key = "desktop_entries.enabled",
         .label = "Add games to the application menu",
         .type = Type::Bool,
         .default_value = true,
         .scope = Scope::PerGame,
         .doc = "Add each ready game to your application menu, so you can launch it like any "
                "other app. Turn this off to keep Mira's games out of your menu.",
         .game_doc = "Add this game to your application menu.",
         .keywords = "desktop shortcut start menu launcher entries"});

  s.Add({.key = "desktop_entries.hidden_games",
         .label = "Add hidden games to the menu",
         .type = Type::Bool,
         .default_value = false,
         .doc = "Give hidden games menu entries too. Off, a hidden game gets none: hiding a game "
                "removes its entry and showing it again adds it back.",
         .depends_on = {.key = "desktop_entries.enabled", .fold = true}});

  s.Add({.key = "desktop_entries.directory",
         .label = "Menu entries folder",
         .type = Type::String,
         .default_value = "~/.local/share/applications",
         .doc = "The folder Mira writes its menu entries to. Mira only changes the files it "
                "created itself.",
         .path = PathKind::Folder});

  s.Add({.key = "desktop_entries.categories",
         .label = "Menu categories",
         .type = Type::String,
         .default_value = "Game;",
         .scope = Scope::PerGame,
         .doc = "The desktop menu categories for new entries, separated by semicolons. They decide "
                "where the entries appear in your menu.",
         .depends_on = {.key = "desktop_entries.enabled", .fold = true}});

  s.Group("Importing");

  s.Add({.key = "desktop_import.extra_dirs",
         .label = "Extra application folders",
         .type = Type::StringArray,
         .default_value = json::array(),
         .doc = "Extra folders to search for menu entries, in addition to the standard "
                "application folders and the Flatpak export folders.",
         .path = PathKind::Folder});

  // --- Scanning ----------------------------------------------------------
  s.Section("Scanning", "Scanning");
  s.ResetTogether();

  s.Add({.key = "scan.delay_s",
         .label = "Wait before scanning a new folder",
         .type = Type::Double,
         .default_value = 3,
         .doc = "How long a new folder must stay unchanged before Mira scans it. Raise this if "
                "games arrive over a slow network share.",
         .constraint = Range(0, 600),
         .keywords = "debounce wait",
         .unit = "s"});

  s.Add({.key = "scan.max_depth",
         .label = "Folder levels searched for programs",
         .type = Type::Int,
         .default_value = 4,
         .doc = "How many folder levels deep to search a game folder for executables.",
         .constraint = Range(1, 16),
         .keywords = "subfolders levels deep"});

  s.Add({.key = "scan.ignore_globs",
         .label = "Ignored paths",
         .type = Type::StringArray,
         .default_value =
             json::array({".*", "*/Redist*", "*/DirectX*", "*/_CommonRedist*", "*/DotNet*"}),
         .doc = "Paths matching these glob patterns are never treated as games.",
         .keywords = "exclude skip ignore"});

  s.Group("Finding game executables");
  s.ResetTogether();

  s.Add({.key = "detect.deny_name_patterns",
         .label = "Non-game name patterns",
         .type = Type::StringArray,
         .default_value = json(known_exe_patterns::kDeny),
         .doc = "Executables matching these glob patterns are left out of a game's programs, "
                "because they are helpers or uninstallers, not the game. One is offered only "
                "when a folder has no other program.",
         .keywords = "exclude uninstaller launcher exe",
         .old_defaults = {
             json::array({"unins*", "setup*", "vcredist*", "dxsetup*", "*crashreport*", "dotnet*",
                          "directx*", "*redist*", "touchup*", "*launcher_installer*"}),
             json::array({"unins*", "setup*", "vcredist*", "dxsetup*", "dotnet*", "directx*",
                          "*redist*", "touchup*", "*crashreport*", "*cefsubprocess*",
                          "*crashhandler*", "*launcher_installer*", "*webhelper*", "upc.exe",
                          "*anticheat*", "battleye*"})}});

  s.Add({.key = "detect.rules",
         .label = "Detection scoring rules",
         .type = Type::StringArray,
         .default_value =
             json::array({"deny_patterns", "name_similarity", "engine", "helpers", "depth", "size",
                          "build", "shallowest", "program_info", "starters"}),
         .doc = "The rules that score candidate executables to find the game's main executable. "
                "Remove a rule to turn it off.",
         .old_defaults = {json::array({"deny_patterns", "name_similarity", "depth", "shallowest"})},
         .config_only = true});

  s.Add({.key = "detect.name_match_bonus",
         .label = "Name match bonus",
         .type = Type::Double,
         .default_value = 3.0,
         .doc = "Score added when an executable's name is similar to its folder's name.",
         .constraint = Range(0.0, 100.0),
         .config_only = true});

  s.Add(
      {.key = "detect.depth_penalty",
       .label = "Depth penalty",
       .type = Type::Double,
       .default_value = 0.5,
       .doc = "Score subtracted for each folder level, so executables near the top are preferred.",
       .constraint = Range(0.0, 100.0),
       .config_only = true});

  s.Group("Finding installers");
  s.ResetTogether();

  s.Add({.key = "detect.installer_name_patterns",
         .label = "Installer name patterns",
         .type = Type::StringArray,
         .default_value = json(known_exe_patterns::kInstaller),
         .doc = "Glob patterns for installer names. A match is offered as an installer "
                "when the game is set up, where you can say otherwise."});

  s.Add(
      {.key = "install.detect_dirs",
       .label = "Install detection folders",
       .type = Type::StringArray,
       .default_value = json::array({"Program Files", "Program Files (x86)", "GOG Games", "Games"}),
       .doc = "Folders inside the prefix's drive_c where Mira looks for the installed game, when "
              "the installer did not use the game folder. A * stands for any folder."});

  // --- Advanced ----------------------------------------------------------
  s.Section("Interface", "General");

  s.Add({.key = "updates.check",
         .label = "Check for updates",
         .type = Type::Bool,
         .default_value = true,
         .doc = "Mira looks for newer releases of itself and of the emulators, store tools and "
                "runners it downloaded.",
         .keywords = "update version new release"});

  s.Section("Big screen", "Voice typing");

  s.Add({.key = "voice.mode",
         .label = "Voice typing",
         .type = Type::String,
         .default_value = "off",
         .doc = "Type big screen's search by saying it. Managed by Mira downloads whisper.cpp and "
                "a speech model the first time you use it, keeps them updated, and runs them only "
                "while you use them; what you say stays on this computer. Your server sends it to "
                "a speech to text server you run, here or elsewhere, or sign up for.",
         .constraint =
             Choices({{"off", "Off"}, {"managed", "Managed by Mira"}, {"server", "Your server"}}),
         .keywords = "voice speech dictation microphone mic whisper transcribe stt"});

  s.Add({.key = "voice.local_model",
         .label = "Speech model",
         .type = Type::String,
         .default_value = "base",
         .doc = "The whisper model used on this computer. A larger one hears names better but "
                "takes longer and uses more memory. Changing it downloads the new one next time.",
         .constraint = Choices(
             {{"tiny", "Tiny (32 MB)"}, {"base", "Base (60 MB)"}, {"small", "Small (190 MB)"}}),
         .keywords = "voice speech whisper",
         .depends_on = {.key = "voice.mode", .value = "managed", .fold = true}});

  s.Add({.key = "voice.url",
         .label = "Server address",
         .type = Type::String,
         .default_value = "",
         .doc = "Where what you say is sent. A whisper.cpp server's address ends in /inference "
                "(http://127.0.0.1:8080/inference); a server with OpenAI's API in "
                "/v1/audio/transcriptions.",
         .keywords = "voice speech whisper transcribe stt",
         .depends_on = {.key = "voice.mode", .value = "server", .fold = true}});

  s.Add({.key = "voice.api_key",
         .label = "API key",
         .type = Type::String,
         .default_value = "",
         .doc = "Optional. Sent as a bearer token, for a server that asks for one.",
         .is_secret = true,
         .keywords = "voice speech token",
         .depends_on = {.key = "voice.mode", .value = "server", .fold = true}});

  s.Add({.key = "voice.model",
         .label = "Model",
         .type = Type::String,
         .default_value = "",
         .doc = "Optional. The model name the server is asked for, such as whisper-1. A "
                "whisper.cpp server uses the model it was started with.",
         .keywords = "voice speech whisper",
         .depends_on = {.key = "voice.mode", .value = "server", .fold = true}});

  s.Section("Advanced", "Updates");

  s.Add({.key = "updates.every_commit",
         .label = "Get development builds",
         .type = Type::Bool,
         .default_value = false,
         .doc = "Not recommended. Mira updates to the build of each change made to it, not only to "
                "releases. These builds are untested and can break your library, so use them only "
                "to try a fix before it's released.",
         .keywords = "dev nightly unstable beta channel",
         .warning = "Development builds are untested and can break your library."});

  s.Section("Advanced", "Prefixes");

  s.Add({.key = "prefix_naming",
         .label = "Prefix folder naming",
         .type = Type::String,
         .default_value = "name",
         .doc = "A prefix is the Windows folder a Windows game runs in, one per game. This is "
                "how a new one is named. \"name\" uses the game's title (for example "
                "\"celeste\", or \"celeste-2\" if that is taken). \"id\" uses the game's id (for "
                "example \"gog-1207660413\"). Only new games are affected. Existing games keep "
                "their folder until you move them.",
         .constraint = Choices({{"name", "Game name"}, {"id", "Game ID"}}),
         .keywords = "wine prefix folder name"});

  s.Add({.key = "prefixes_in_one_folder",
         .label = "Keep every prefix in the prefix folder",
         .type = Type::Bool,
         .default_value = true,
         .doc = "Every game's prefix goes in the prefix folder, wherever the game is, so prefixes "
                "stay on your fast drive and Windows games start quicker. Off, a game on another "
                "drive gets its prefix on that drive, so the drive holds whole games. Applies to "
                "new prefixes and to moves.",
         .keywords = "prefix drive disk ssd hdd"});

  s.Group("Background service");
  s.ResetTogether();

  s.Add({.key = "log.level",
         .label = "Log level",
         .type = Type::String,
         .default_value = "info",
         .doc = "How much Mira's background service logs: debug, info, warn or error.",
         .constraint = Choices(
             {{"debug", "Debug"}, {"info", "Info"}, {"warn", "Warnings"}, {"error", "Errors"}}),
         .keywords = "debug verbose logs"});

  s.Add({.key = "socket_path",
         .label = "Socket path",
         .type = Type::String,
         .default_value = "$XDG_RUNTIME_DIR/mira/mirad.sock",
         .doc = "The socket the daemon listens on. The frontend and the command line tool must "
                "use the same path.",
         .constraint = NonEmptyString(),
         .config_only = true});

  s.Finish();
}

const Schema& Schema::Instance() {
  static const Schema instance;
  return instance;
}

bool Applies::Matches(std::string_view source, std::string_view platform,
                      std::string_view runner_ref) const {
  const auto in = [](const std::vector<std::string>& list, std::string_view value) {
    return std::ranges::contains(list, value);
  };
  const std::string_view runner_kind = runner_ref.substr(0, runner_ref.find(':'));
  // A game that's only on the stream server runs there, by that computer's settings.
  if (source == "stream" && !in(sources, source)) return false;
  return (sources.empty() || in(sources, source)) && !in(except_sources, source) &&
         (platforms.empty() || in(platforms, platform)) &&
         (runners.empty() || in(runners, runner_kind));
}

bool DependsOn::Met(const json& current) const {
  if (!value.is_null()) return current == value;
  if (current.is_boolean()) return current.get<bool>();
  if (current.is_number()) return current.get<double>() != 0;
  // json::empty() is false for any string, so a string is checked as one.
  if (current.is_string()) return !current.get_ref<const std::string&>().empty();
  if (current.is_array() || current.is_object()) return !current.empty();
  return false;
}

const Entry* Schema::Find(std::string_view key) const {
  const auto it = std::ranges::find(entries_, key, &Entry::key);
  return it == entries_.end() ? nullptr : &*it;
}

nlohmann::json::json_pointer Schema::Pointer(std::string_view dotted_key) {
  std::string pointer;
  for (const char c : dotted_key) pointer += (c == '.') ? '/' : c;
  return nlohmann::json::json_pointer("/" + pointer);
}

json Schema::Defaults() const {
  json document = json::object();
  for (const Entry& entry : entries_) document[Pointer(entry.key)] = entry.default_value;
  return document;
}

std::optional<std::string> Schema::Validate(std::string_view key, const json& value) const {
  const Entry* entry = Find(key);
  if (entry == nullptr) return std::format("unknown setting \"{}\"", key);

  const bool type_ok = [&] {
    switch (entry->type) {
      case Type::Bool:
        return value.is_boolean();
      case Type::Int:
        return value.is_number_integer();
      case Type::Double:  // nan and inf are TOML numbers, but no setting means them
        return value.is_number() && std::isfinite(value.get<double>());
      case Type::String:
        return value.is_string();
      case Type::StringArray:
        return value.is_array() &&
               std::ranges::all_of(value, [](const json& item) { return item.is_string(); });
      case Type::Object:
        return value.is_object();
    }
    return false;
  }();
  if (!type_ok) return std::format("expected {}", ToString(entry->type));

  if (entry->constraint) return entry->constraint.validate(value);
  return std::nullopt;
}

std::string_view ToString(Scope scope) {
  switch (scope) {
    case Scope::Global:
      return "global";
    case Scope::PerGame:
      return "per_game";
    case Scope::GameOnly:
      return "game_only";
  }
  return "global";
}

std::string_view ToString(Type type) {
  switch (type) {
    case Type::Bool:
      return "a boolean";
    case Type::Int:
      return "an integer";
    case Type::Double:
      return "a number";
    case Type::String:
      return "a string";
    case Type::StringArray:
      return "an array of strings";
    case Type::Object:
      return "an object";
  }
  return "a value";
}

}  // namespace mira::config
