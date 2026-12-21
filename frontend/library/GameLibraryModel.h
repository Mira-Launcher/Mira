#pragma once

#include <QAbstractListModel>
#include <QSortFilterProxyModel>
#include <QString>
#include <QTimer>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "../activity/DownloadTracker.h"
#include "../client/Types.h"
#include "LibrarySort.h"

namespace mira_gui {

// The whole library as last heard from mirad, once for the whole window:
// the grid, the source pages and the sidebar all read this one copy through
// their own GameFilterProxy.
//
// Every change is a row insert, update or removal, never a rebuild, so views
// keep their selection and scroll position through it. A row's roles are
// GameTileDelegate's.
class GameLibraryModel : public QAbstractListModel {
  Q_OBJECT

 public:
  explicit GameLibraryModel(QObject* parent = nullptr);

  // A fresh GET /v1/games: becomes the library, as updates, inserts and
  // removals, so views keep their selection through a relist.
  void Replace(const std::vector<GameSummary>& games);
  // Records from an event or a reply: updated in place, or appended.
  void Upsert(const std::vector<GameSummary>& games);
  void Remove(const std::vector<std::string>& ids);
  void RemoveSource(const std::string& source);
  // Ahead of mirad's own game.state, e.g. right after a launch it accepted.
  void SetRunning(const std::string& id, bool running);
  // "Launching" on its tile from the click until its window has had time to show, or until it
  // stops.
  void SetLaunching(const std::string& id, bool launching);
  // What mirad is doing with a game's saves (game.saves_activity), which its tile shows instead
  // of "Launching"; a launch waits for it, so the launching time only starts once it's done.
  void SetSavesDoing(const std::string& id, const std::string& doing);
  // After mirad restarted: a sync it was running sends no end event.
  void ClearSavesDoing();
  std::string SavesDoing(const std::string& id) const;
  bool IsLaunching(const std::string& id) const { return launching_.contains(id); }
  // Repaints one game's row: its cover arrived, or its install moved along.
  void Touch(const std::string& id);

  const GameSummary* Find(const std::string& id) const;
  const std::vector<GameSummary>& Games() const { return games_; }
  // The cached name keys of the game in `row`, or of `game` when it is one of Games(); null for
  // any other copy.
  const NameKeys& KeysAt(int row) const { return keys_[row]; }
  const NameKeys* KeysOf(const GameSummary& game) const;

  // Hidden mode (Ctrl+H): every view lists only hidden games, instead of only the rest.
  bool ShowingHidden() const { return showing_hidden_; }
  void SetShowingHidden(bool showing);
  // Whether `game` belongs in the views under the current mode.
  bool Shown(const GameSummary& game) const { return IsHidden(game) == showing_hidden_; }
  // Sources whose games stay off the library page (Sources › Games in library), shown only on
  // their own pages.
  void SetSourcesOffLibrary(std::set<std::string> sources);
  bool InLibrary(const GameSummary& game) const;
  const std::set<std::string>& SourcesOffLibrary() const { return sources_off_library_; }

  // What recently played lists at `count`: running games first, then the last
  // played, `count` in all, more only when more than `count` run. Only hidden games with
  // `hidden`, else only the rest. Apps only while they run:
  // they are played like any game, but a closed one doesn't take a place here.
  std::vector<const GameSummary*> RecentlyPlayed(int count, bool hidden = false) const;
  QModelIndex IndexOf(const std::string& id) const;

  // A game mid-install: its rail, status line and detail line; nullopt otherwise.
  std::function<std::optional<DownloadTracker::TileProgress>(const std::string& id)>
      install_progress;

  int rowCount(const QModelIndex& parent = QModelIndex()) const override;
  QVariant data(const QModelIndex& index, int role) const override;

 signals:
  // Once per burst of changes (a scan, mirad's replay), after the rows moved.
  void Changed();
  void ShowingHiddenChanged(bool showing);
  void SourcesOffLibraryChanged();

 private:
  void RebuildIndex();
  void NoteChanged();

  void TickLaunching();

  // How long a launch shows as launching: about as long as a Windows app takes to open its window.
  static constexpr qint64 kLaunchingMs = 8000;
  // Past this many separate runs of removed rows, Remove resets the model instead.
  static constexpr int kMaxRemovedRuns = 16;

  std::vector<GameSummary> games_;
  std::vector<NameKeys> keys_;                 // parallel to games_
  std::unordered_map<std::string, int> rows_;  // id -> row
  bool change_pending_ = false;
  bool listed_ = false;  // a list has been applied
  bool showing_hidden_ = false;
  std::set<std::string> sources_off_library_;
  std::unordered_map<std::string, qint64> launching_;         // id -> when it was launched, in ms
  QTimer* launch_tick_ = nullptr;                             // animates the launching tiles' dots
  std::unordered_map<std::string, std::string> saves_doing_;  // id -> game.saves_activity's doing
};

// A user tag across the library: its first spelling, how many games under a filter have it
// (ignoring case), and whether it's a folder tag.
struct LibraryTag {
  QString tag;
  int count = 0;
  bool folder = false;
};

// The library's tags in the Tags page's order, which every list of tags follows: folder tags first,
// in their order (even with no games yet), then the rest by how many games have each, then by
// name. Spelled as first seen; the tags Mira gives a meaning to aren't listed.
std::vector<std::string> TagOrder(const std::vector<GameSummary>& games);

// Where the library lists apps: under All and Apps, only under Apps, or only in a search.
enum class AppsIn { All, AppsTab, Search };

// The tags of the games under filter `key`, hidden ones only with `hidden` and otherwise only the
// rest, for picking from, in TagOrder. The tags Mira gives a meaning to aren't listed.
std::vector<LibraryTag> TagsUnder(const std::vector<GameSummary>& games, const QString& key,
                                  AppsIn apps, bool hidden);

// One view's slice of the library under its hidden mode: a filter key ("all", a status, ...), a
// search, optionally one source, and the sidebar's sort.
class GameFilterProxy : public QSortFilterProxyModel {
  Q_OBJECT

 public:
  explicit GameFilterProxy(GameLibraryModel* library, QObject* parent = nullptr);

  // Whether `game` belongs under filter `key`, whether hidden or not. Shared with the filter
  // counts.
  static bool MatchesKey(const GameSummary& game, const QString& key, AppsIn apps = AppsIn::All);
  // Whether `game` matches every word of `search`: a plain word is in its name or starts one of its
  // tags, a "#word" starts one of its tags. The tags Mira gives a meaning to (pinned, hidden, app)
  // never match, since they have filters of their own.
  // `keys` are the game's cached name keys, when it has them.
  static bool MatchesSearch(const GameSummary& game, const QString& search,
                            const NameKeys* keys = nullptr);
  // Whether `game` has every one of `tags`, ignoring case.
  static bool HasTags(const GameSummary& game, const QStringList& tags);

  void SetFilterKey(const QString& key);
  void SetSearch(const QString& text);
  // Only games with all of these tags; empty for any.
  void SetTags(const QStringList& tags);
  void SetAppsIn(AppsIn apps);
  // Only this source's games; empty for every source.
  void SetSource(const std::string& source);
  // Only these games; none for every game.
  void SetOnly(std::optional<std::set<std::string>> ids);
  // The sidebar's sort.
  void SetSort(const std::string& key, bool descending);
  // Lists only what `filtered` leaves out of a search that this proxy's own filters let through:
  // a search's matches outside a page's filters. Nothing while the search is empty; null lists as
  // usual.
  void SetOutsideOf(const GameFilterProxy* filtered);
  // Whether `game` passes this proxy's filters.
  bool Accepts(const GameSummary& game) const;

  const GameSummary* GameAt(const QModelIndex& index) const;

 protected:
  bool filterAcceptsRow(int source_row, const QModelIndex& source_parent) const override;
  bool lessThan(const QModelIndex& left, const QModelIndex& right) const override;

 private:
  // Applies `change` to the filter's inputs and refilters the rows.
  void ChangeFilter(const std::function<void()>& change);

  GameLibraryModel* library_;
  QString key_ = "all";
  QString search_;
  QStringList tags_;
  AppsIn apps_ = AppsIn::All;
  std::string source_;
  std::optional<std::set<std::string>> only_;
  const GameFilterProxy* outside_of_ = nullptr;
  std::string sort_key_ = "name";
  bool descending_ = false;
};

// Calls `changed` whenever `model`'s rows come, go, reset or reorder, while `context` lives.
void OnRowsChanged(const QAbstractItemModel* model, QObject* context,
                   std::function<void()> changed);

}  // namespace mira_gui
