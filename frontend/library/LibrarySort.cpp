#include "LibrarySort.h"

#include <QCollator>
#include <algorithm>
#include <cctype>
#include <limits>

namespace mira_gui {
namespace {

// Names compare by letters first, then in the user's language's order, ignoring case: "blue
// prince" sorts next to "Blue Prince", since names come from folder names, whose capitalisation
// means nothing.
const QCollator& NameCollator() {
  thread_local const QCollator collator = [] {
    QCollator made;
    made.setCaseSensitivity(Qt::CaseInsensitive);
    return made;
  }();
  return collator;
}

int CompareNames(const NameKeys& a, const NameKeys& b) {
  if (const int by_letters = a.letters.compare(b.letters)) return by_letters;
  return a.exact.compare(b.exact);
}

// A game that has never been played sorts as older than any that has, in
// both directions: "never" is not a date, and treating it as 0 would put
// it next to 1970 rather than at the end.
std::int64_t LastPlayedRank(const GameSummary& game) {
  return game.last_played_at.value_or(std::numeric_limits<std::int64_t>::min());
}

}  // namespace

// `text` without accents and case, so "Éclair" sorts by E under any locale, the C one included.
QString FoldedName(const QString& text) {
  QString key;
  for (const QChar c : text.normalized(QString::NormalizationForm_KD))
    if (c.category() != QChar::Mark_NonSpacing) key += c;
  return key.toCaseFolded();
}

NameKeys MakeNameKeys(const std::string& name) {
  const QString text = QString::fromStdString(name);
  QString folded = FoldedName(text);
  const QCollator& collator = NameCollator();
  QCollatorSortKey letters = collator.sortKey(folded);
  return {std::move(folded), std::move(letters), collator.sortKey(text)};
}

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
  return GameLess(a, b, key, descending, MakeNameKeys(a.name), MakeNameKeys(b.name));
}

bool GameLess(const GameSummary& a, const GameSummary& b, const std::string& key, bool descending,
              const NameKeys& ka, const NameKeys& kb) {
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
    const int by_name = CompareNames(ka, kb);
    if (by_name != 0) return ordered(by_name, 0);
  }
  return CompareNames(ka, kb) < 0;
}

void SortGames(std::vector<GameSummary>& games, const std::string& key, bool descending) {
  std::stable_sort(games.begin(), games.end(), [&](const GameSummary& a, const GameSummary& b) {
    return GameLess(a, b, key, descending);
  });
}

}  // namespace mira_gui
