#pragma once

#include <QString>
#include <QWidget>
#include <functional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "../activity/DownloadTracker.h"
#include "../client/Types.h"
#include "../components/TileView.h"
#include "GameLibraryModel.h"
#include "OwnedTitles.h"

class QLabel;
class QLineEdit;
class QMenu;
class QModelIndex;
class QScrollArea;
class QStandardItemModel;
class QTimer;
class QVBoxLayout;

namespace mira_gui {

class SearchField;

class ArtworkStore;
class ContinueRow;
class FilterSortPill;
class ZoomSettle;
class GameFilterProxy;
class GameLibraryModel;
class GameTileDelegate;
class LibraryGrid;
class TabRow;
class TileGrid;
class TitleFilterBar;

// The library's own page: a tab row holding the filter tabs, the filter and
// sort pill and the search box, then the Continue playing cards, then the
// grid of every game the filter and search let through.
//
// The whole library is filtered here on the client, which keeps the search
// instant and lets "Playing now" and "Never played" be filters at all.
class LibraryPage : public QWidget {
  Q_OBJECT

 public:
  LibraryPage(GameLibraryModel* library, ArtworkStore* artwork, const std::string& sort_key,
              bool sort_descending, int tile_width, QWidget* parent = nullptr);

  // What frontend.toml says about the tabs, the Continue row and the tiles.
  void ApplyPrefs(const FrontendPrefs& prefs);

  QString FilterKey() const;
  void SetFilterKey(const QString& key);
  // What toggles hidden mode, for the filter menu's Hidden games switch.
  void SetHiddenShortcut(const QString& shortcut);
  // Only the games with `tag`, as picking it alone in the pill's Tags section would; clears the
  // search.
  void ShowTag(const QString& tag);
  // A filter by its key, or the Not installed tab, as its tab would; clears the search.
  void ShowFilter(const QString& key);
  // The filters a Ctrl+digit can show, key and label: the tabs, then the filter menu's others.
  static std::vector<std::pair<QString, QString>> JumpFilters();
  // All games, no tags picked, no search.
  void ClearFilters();
  const std::string& SortKey() const;
  bool SortDescending() const;
  // The Not installed tab's sort, as TitleFilterBar keys it.
  std::string TitleSortKey() const;
  void SetTitleSortKey(const std::string& key);

  void FocusSearch();
  // Esc: clears the search, then the selection.
  void ClearSearchOrSelection();
  // Empties the search; false when there was none.
  bool ClearSearch();
  void ClearSelection();
  // The selected tiles' ids and names, in grid order.
  std::vector<std::pair<std::string, QString>> SelectedGames() const;
  // The one selected tile's id; empty with none or several.
  std::string SelectedId() const;
  // Selects that game alone and scrolls to it; false while it's filtered out.
  bool ShowGame(const std::string& id);
  // A few seconds of `text` over that game's tile.
  void ShowTileNote(const std::string& id, const QString& text);

  // The stores' titles a search also looks through, below the library's own matches.
  void SetOwnedTitles(OwnedTitles* titles);
  // Set by the owner: a store title's running install, nullopt while idle.
  std::function<std::optional<DownloadTracker::TileProgress>(const QString& source,
                                                             const QString& ref)>
      title_progress;
  // Set by the owner: adds Pause, Resume or Cancel while a store title installs; returns whether
  // it did.
  std::function<bool(QMenu& menu, const QString& source, const QString& ref)> install_actions;
  // Redraws the store matches' install states.
  void RefreshOwnedStates();

  int TileWidth() const { return tile_width_; }
  void SetTileWidth(int width);
  // A zoom step is on its way to `width`: the covers on screen are drawn ahead at it, and tiles
  // that change rows there move as Settings says over the step.
  void ZoomTowards(int width);
  // The row its tiles snap to fill, or with `zoom_by_rows` the height their rows fill; room 0 when
  // none show.
  TileRow Row() const;
  // A new cover for `id`, for the Continue row (the tiles follow the model).
  void UpdateCover(const std::string& id);
  // The filter pill and the search box, which mean nothing while the grid is covered.
  void SetControlsEnabled(bool enabled);
  // Where the grid's own shortcuts live, so a text field keeps its keys.
  QWidget* ShortcutScope() const;

 signals:
  void FilterChanged();
  void SortChanged();
  void SelectionChanged();
  void GameActivated(std::string id);  // a tile's double click
  // Install pressed on a store match (the store picked, when several sell it).
  void InstallTitleRequested(const QString& source, const QString& ref);
  // Change cover on a not-installed title.
  void TitleCoverRequested(const QString& source, const QString& ref, const QString& name);
  void PlayRequested(std::string id);  // a Continue playing card
  void GameMenuRequested(std::string id, QPoint global_pos);
  void BatchMenuRequested(std::vector<std::string> ids, QPoint global_pos);
  // A tile's hover card after its dwell (`anchor` is global), and its end.
  void HoverRequested(const std::string& id, const QRect& anchor);
  void HoverEnded();
  // Ctrl+wheel over the grid, one step per notch, positive to grow.
  void ZoomStepped(int steps);
  // With `zoom_by_rows`, the height its rows fill changed.
  void RowRoomChanged();

 protected:
  bool eventFilter(QObject* watched, QEvent* event) override;

 private:
  QWidget* BuildHeader(const std::string& sort_key, bool sort_descending);
  void ApplyFilter();
  void LibraryChanged();
  void UpdateCounts();
  void UpdateEmptyState();
  void RefreshContinue();
  void ShowContextMenu(const QPoint& pos);
  void Hover(const QModelIndex& index);
  QSize TileSize() const;
  void ApplyLayoutTokens();
  // A search's library matches that the tab, filter or tags leave out, under their own heading.
  QWidget* BuildOutsideSection(const std::string& sort_key, bool sort_descending);
  void UpdateOutside();
  QWidget* BuildOwnedSection();
  // Lists the store titles matching the search, and sizes the grid for it.
  void UpdateOwnedMatches();
  // While store matches show under it, the grid is as tall as its tiles and the page scrolls.
  void FitGrid();
  void InstallMatch(const QModelIndex& index, const QPoint& global_pos);
  // Everything under the tab bar (and the title filters), where a drag-select may start.
  QRect CoverArea() const;
  // A not-installed tile's menu: install (from each store that sells it) and hide or unhide.
  void ShowTitleMenu(const QModelIndex& index, const QPoint& global_pos);
  // The Not installed tab: every store's titles that aren't installed, in place of the library's
  // games.
  void SetNotInstalled(bool on);

  GameLibraryModel* library_ = nullptr;
  ArtworkStore* artwork_ = nullptr;
  GameFilterProxy* games_ = nullptr;
  TabRow* tabs_ = nullptr;
  FilterSortPill* pill_ = nullptr;
  SearchField* search_ = nullptr;
  QTimer* search_timer_ = nullptr;  // waits for typing to pause before ApplyFilter
  bool holding_filter_ = false;     // ClearFilters applies once, after its resets
  ContinueRow* continue_row_ = nullptr;
  LibraryGrid* grid_ = nullptr;
  GameTileDelegate* delegate_ = nullptr;
  QLabel* empty_hint_ = nullptr;
  QScrollArea* scroll_ = nullptr;  // scrolls only while store matches show
  QVBoxLayout* content_layout_ = nullptr;
  QWidget* outside_section_ = nullptr;
  QLabel* outside_heading_ = nullptr;
  GameFilterProxy* outside_games_ = nullptr;
  TileGrid* outside_grid_ = nullptr;
  QWidget* owned_section_ = nullptr;
  QLabel* owned_heading_ = nullptr;
  TileGrid* owned_grid_ = nullptr;
  QStandardItemModel* owned_model_ = nullptr;
  OwnedTitles* owned_titles_ = nullptr;
  std::vector<OwnedMatch> owned_matches_;
  // What UpdateOwnedMatches works out without the search text: the titles of the hidden mode, their
  // groups, and the stores of every title.
  struct OwnedCache {
    bool valid = false;
    bool hidden = false;
    std::vector<StoreTitle> titles;
    std::vector<OwnedMatch> grouped;
    std::vector<QString> stores;
  } owned_cache_;
  std::set<QString> covers_asked_;  // "<source>-<ref>" whose cover fetch was queued
  int tile_width_ = 0;
  ZoomSettle* zoom_settle_ = nullptr;
  bool zoom_by_rows_ = false;
  bool continue_row_enabled_ = true;
  int continue_count_ = 3;
  bool continue_apps_ = false;
  AppsIn apps_ = AppsIn::All;
  bool not_installed_ = false;
  bool dragging_ = false;  // a drag-select started outside the grid's tiles
  QString hidden_shortcut_;
  TitleFilterBar* title_filters_ = nullptr;
};

}  // namespace mira_gui
