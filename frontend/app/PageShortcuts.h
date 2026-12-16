#pragma once

#include <QKeySequence>
#include <QString>
#include <string>
#include <utility>
#include <vector>

namespace mira_gui::page_shortcuts {

// Ctrl+1 to Ctrl+9.
inline constexpr int kCount = 9;
// A saved choice of no page at all; "" keeps the default.
inline constexpr const char* kNothing = "none";

// A page a Ctrl+digit can open: "library:<filter key>", "source:<id>", "tag:<name>", or "tags",
// "runners", "downloads".
struct Target {
  std::string id;
  QString label;
};

// What a Ctrl+digit can open, in the order its dropdown lists them: the library's `filters` (key
// and label, its tabs first), the sidebar's `sources` (id and name, in its order), each of `tags`,
// then the Tags, Runners and Downloads pages.
std::vector<Target> Targets(const std::vector<std::pair<QString, QString>>& filters,
                            const std::vector<std::pair<QString, QString>>& sources,
                            const std::vector<std::string>& tags);

// What each Ctrl+digit opens until one is picked: Ctrl+1 to Ctrl+5 the library's first five
// `filters` (its tabs), then the sidebar's first `sources`, then `tags` when there aren't four
// sources, then nothing ("").
std::vector<std::string> Defaults(const std::vector<std::pair<QString, QString>>& filters,
                                  const std::vector<std::pair<QString, QString>>& sources,
                                  const std::vector<std::string>& tags);

// Ctrl+(index + 1).
QKeySequence Keys(int index);

// What Ctrl+(index + 1) opens by default, given `defaults`: a Target id, or "" for nothing.
std::string Default(int index, const std::vector<std::string>& defaults);

// The picks frontend.toml holds, one per digit: "" for the default, kNothing for none.
void Load(std::vector<std::string> saved);
const std::vector<std::string>& Saved();

// What Ctrl+(index + 1) opens, given today's `defaults`: a Target id, or "" for nothing.
std::string For(int index, const std::vector<std::string>& defaults);

}  // namespace mira_gui::page_shortcuts
