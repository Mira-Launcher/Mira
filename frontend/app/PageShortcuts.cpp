#include "PageShortcuts.h"

namespace mira_gui::page_shortcuts {
namespace {

constexpr int kTabs = 5;

std::vector<std::string>& Picks() {
  static std::vector<std::string> picks(kCount);
  return picks;
}

}  // namespace

std::vector<Target> Targets(const std::vector<std::pair<QString, QString>>& filters,
                            const std::vector<std::pair<QString, QString>>& sources,
                            const std::vector<std::string>& tags) {
  std::vector<Target> targets;
  for (const auto& [key, label] : filters)
    targets.push_back({"library:" + key.toStdString(), label});
  for (const auto& [id, name] : sources) targets.push_back({"source:" + id.toStdString(), name});
  for (const std::string& tag : tags)
    targets.push_back({"tag:" + tag, "Tag: " + QString::fromStdString(tag)});
  targets.push_back({"tags", "Tags"});
  targets.push_back({"runners", "Runners"});
  targets.push_back({"downloads", "Downloads"});
  return targets;
}

std::vector<std::string> Defaults(const std::vector<std::pair<QString, QString>>& filters,
                                  const std::vector<std::pair<QString, QString>>& sources,
                                  const std::vector<std::string>& tags) {
  std::vector<std::string> defaults;
  for (int i = 0; i < kTabs && i < static_cast<int>(filters.size()); ++i)
    defaults.push_back("library:" + filters[i].first.toStdString());
  for (const auto& [id, name] : sources) {
    if (defaults.size() >= kCount) break;
    defaults.push_back("source:" + id.toStdString());
  }
  for (const std::string& tag : tags) {
    if (defaults.size() >= kCount) break;
    defaults.push_back("tag:" + tag);
  }
  defaults.resize(kCount);
  return defaults;
}

QKeySequence Keys(int index) {
  return QKeySequence(Qt::CTRL | static_cast<Qt::Key>(Qt::Key_1 + index));
}

std::string Default(int index, const std::vector<std::string>& defaults) {
  return index >= 0 && index < static_cast<int>(defaults.size()) ? defaults[index] : std::string();
}

void Load(std::vector<std::string> saved) {
  saved.resize(kCount);
  Picks() = std::move(saved);
}

const std::vector<std::string>& Saved() {
  return Picks();
}

std::string For(int index, const std::vector<std::string>& defaults) {
  if (index < 0 || index >= kCount) return {};
  const std::string& pick = Picks()[index];
  if (pick == kNothing) return {};
  if (!pick.empty()) return pick;
  return Default(index, defaults);
}

}  // namespace mira_gui::page_shortcuts
