#include "LibrarySort.h"

#include <QCollator>
#include <algorithm>
#include <cctype>
#include <limits>

namespace mira_gui {
namespace {

// `text` without accents and case, so "Éclair" sorts by E under any locale, the C one included.
QString SortKey(const QString& text) {
  QString key;
  for (const QChar c : text.normalized(QString::NormalizationForm_KD))
    if (c.category() != QChar::Mark_NonSpacing) key += c;
  return key.toCaseFolded();
}

// By letters first, then in the user's language's order, ignoring case: "blue prince" sorts next
// to "Blue Prince", since names come from folder names, whose capitalisation means nothing.
int CompareNames(const std::string& left, const std::string& right) {
  thread_local const QCollator collator = [] {
    QCollator made;
    made.setCaseSensitivity(Qt::CaseInsensitive);
    return made;
  }();
  const QString a = QString::fromStdString(left);
  const QString b = QString::fromStdString(right);
  if (const int by_letters = collator.compare(SortKey(a), SortKey(b))) return by_letters;
  return collator.compare(a, b);
}

// A game that has never been played sorts as older than any that has, in
// both directions: "never" is not a date, and treating it as 0 would put
// it next to 1970 rather than at the end.
std::int64_t LastPlayedRank(const GameSummary& game) {
  return game.last_played_at.value_or(std::numeric_limits<std::int64_t>::min());
}

}  // namespace

const std::vector<SortOption>& SortOptions() {
  static const std::vector<SortOption> options = {
      {"name", "Name"},
      {"last_played", "Last played"},
      {"playtime", "Playtime"},
      {"status", "Status"},
  };
  return options;
}

bool GameLess(const GameSummary& a, const GameSummary& b, const std::string& key, bool descending) {
  // `descending` inverts the primary key only; the name tiebreak always
  // reads A to Z. Reversing the whole result instead would flip the
  // tiebreak too, so games sharing a timestamp would come out Z to A.
  const auto ordered = [descending](auto left, auto right) {
    return descending ? right < left : left < right;
  };
  if (key == "last_played") {
    const std::int64_t ra = LastPlayedRank(a);
    const std::int64_t rb = LastPlayedRank(b);
    if (ra != rb) return ordered(ra, rb);
  } else if (key == "playtime") {
    if (a.play_seconds != b.play_seconds) return ordered(a.play_seconds, b.play_seconds);
  } else if (key == "status") {
    if (a.status != b.status) return ordered(a.status, b.status);
  } else {
    const int by_name = CompareNames(a.name, b.name);
    if (by_name != 0) return ordered(by_name, 0);
  }
  return CompareNames(a.name, b.name) < 0;
}

void SortGames(std::vector<GameSummary>& games, const std::string& key, bool descending) {
  std::stable_sort(games.begin(), games.end(), [&](const GameSummary& a, const GameSummary& b) {
    return GameLess(a, b, key, descending);
  });
}

}  // namespace mira_gui
