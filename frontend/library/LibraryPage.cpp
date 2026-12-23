#include "LibraryPage.h"

#include <QCursor>
#include <QDesktopServices>
#include <QItemSelectionModel>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMouseEvent>
#include <QResizeEvent>
#include <QScopedValueRollback>
#include <QScrollArea>
#include <QScrollBar>
#include <QStandardItemModel>
#include <QTimer>
#include <QVBoxLayout>
#include <QWheelEvent>
#include <algorithm>
#include <map>
#include <optional>

#include "../app/Notify.h"
#include "../client/api/Stores.h"
#include "../components/Labels.h"
#include "../components/MenuPlacement.h"
#include "../components/Metrics.h"
#include "../components/Scrolling.h"
#include "../components/SearchField.h"
#include "../components/SpatialNav.h"
#include "../components/TabRow.h"
#include "../components/Text.h"
#include "../components/TileView.h"
#include "../sources/Sources.h"
#include "../theme/Theme.h"
#include "ArtworkStore.h"
#include "ContinueRow.h"
#include "FilterSortPill.h"
#include "GameLibraryModel.h"
#include "GameTileDelegate.h"
#include "TileGrid.h"
#include "TitleFilterBar.h"
#include "ZoomSettle.h"

namespace mira_gui {

// Ctrl+wheel resizes tiles instead of scrolling.
class LibraryGrid : public TileView {
 public:
  using TileView::TileView;

  // One call per notch, positive to grow.
  std::function<void(int steps)> on_ctrl_wheel;
  // Sized to its tiles inside the page's scroll (see LibraryPage::FitGrid), so the wheel is the
  // page's.
  bool page_scrolls = false;

 protected:
  void wheelEvent(QWheelEvent* event) override {
    if (event->modifiers() & Qt::ControlModifier) {
      // angleDelta() is in eighths of a degree; a notch is 15 degrees (120).
      const int steps = event->angleDelta().y() / QWheelEvent::DefaultDeltasPerStep;
      if (steps != 0 && on_ctrl_wheel) on_ctrl_wheel(steps);
      event->accept();
      return;
    }
    if (page_scrolls) {
      StopHover();
      event->ignore();
      return;
    }
    TileView::wheelEvent(event);
  }
};

namespace {

constexpr const char* kNotInstalled = "not_installed";

// The filters the tab row offers, with its own shorter labels; the rest are only in the filter
// menu.
const std::pair<const char*, const char*> kFilterTabs[] = {
    {"all", "All"},
    {"games", "Games"},
    {"apps", "Apps"},
    {"ready", "Installed"},
};

}  // namespace

LibraryPage::LibraryPage(GameLibraryModel* library, ArtworkStore* artwork,
                         const std::string& sort_key, bool sort_descending, int tile_width,
                         QWidget* parent)
    : QWidget(parent), library_(library), artwork_(artwork), tile_width_(tile_width) {
  games_ = new GameFilterProxy(library_, this);
  games_->SetSort(sort_key, sort_descending);
  zoom_settle_ = new ZoomSettle(this, artwork_, GameTileDelegate::CoverWidth(tile_width_), [this] {
    grid_->viewport()->update();
    outside_grid_->viewport()->update();
    owned_grid_->viewport()->update();
  });

  auto* layout = new QVBoxLayout(this);
  // Plus the grid's own padding and tile inset, lines up with the header; the right side reaches
  // the window's edge like the top bar.
  layout->setContentsMargins(11, 0, 0, 0);
  layout->setSpacing(6);
  layout->addWidget(BuildHeader(sort_key, sort_descending));

  grid_ = new LibraryGrid(this);
  grid_->setObjectName("library_grid");
  delegate_ = new GameTileDelegate(grid_, TileSize(), artwork_);
  grid_->setItemDelegate(delegate_);
  grid_->setModel(games_);
  grid_->setViewMode(QListView::IconMode);
  grid_->setResizeMode(QListView::Adjust);
  grid_->setMovement(QListView::Static);
  grid_->setUniformItemSizes(true);
  grid_->setSpacing(0);
  grid_->setGridSize(TileSize());
  grid_->setEditTriggers(QAbstractItemView::NoEditTriggers);
  grid_->setFrameShape(QFrame::NoFrame);
  grid_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
  // Default QListView scrolling moves one item per wheel tick, a visible
  // jump for a 250px tile. Per-pixel smooths it; not also grabbing a
  // QScroller drag gesture, which would fight single-click-select.
  grid_->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
  grid_->setContextMenuPolicy(Qt::CustomContextMenu);
  connect(grid_, &QListView::customContextMenuRequested, this, &LibraryPage::ShowContextMenu);
  connect(grid_, &QAbstractItemView::doubleClicked, this, [this](const QModelIndex& index) {
    if (const GameSummary* game = games_->GameAt(index)) emit GameActivated(game->id);
  });
  connect(grid_->selectionModel(), &QItemSelectionModel::selectionChanged, this,
          &LibraryPage::SelectionChanged);
  grid_->on_hover = [this](const QModelIndex& index) { Hover(index); };
  grid_->on_ctrl_wheel = [this](int steps) { emit ZoomStepped(steps); };
  ApplyLayoutTokens();
  // The padding around the tiles is background too; see eventFilter.
  grid_->installEventFilter(this);
  // A drag from outside the tiles shows from where it started.
  grid_->SetBandHost(this, nullptr);
  grid_->band_area = [this] { return CoverArea(); };
  installEventFilter(this);

  // The grid fills this and scrolls itself, until a search also lists store
  // titles below it: then the grid fits its tiles and this scrolls both.
  scroll_ = new QScrollArea(this);
  scroll_->setObjectName("library_scroll");
  scroll_->setWidgetResizable(true);
  scroll_->setFrameShape(QFrame::NoFrame);
  scroll_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
  auto* content = new QWidget(scroll_);
  auto* content_layout = new QVBoxLayout(content);
  content_layout->setContentsMargins(0, 0, 0, 0);
  content_layout->setSpacing(6);
  content_layout->addWidget(grid_, /*stretch=*/1);
  empty_hint_ = new QLabel(content);
  empty_hint_->setAlignment(Qt::AlignCenter);
  empty_hint_->setContentsMargins(0, 2 * theme::Current().grid_margin, 0, 0);
  SetTextStyle(empty_hint_, text::kDetail);
  empty_hint_->setVisible(false);
  content_layout->addWidget(empty_hint_);
  content_layout->addWidget(BuildOutsideSection(sort_key, sort_descending));
  content_layout->addWidget(BuildOwnedSection());
  content_layout->addStretch(
      0);  // takes the spare height while the grid fits its tiles; see FitGrid
  content_layout_ = content_layout;
  scroll_->setWidget(content);
  scroll_->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);  // see FitGrid
  layout->addWidget(scroll_, /*stretch=*/1);

  connect(library_, &GameLibraryModel::Changed, this, &LibraryPage::LibraryChanged);
  connect(library_, &GameLibraryModel::ShowingHiddenChanged, this, [this](bool showing) {
    pill_->SetShowingHidden(showing, hidden_shortcut_);
    grid_->clearSelection();  // none of the selected games are listed any more
    UpdateOwnedMatches();
    LibraryChanged();
  });
  connect(library_, &GameLibraryModel::SourcesOffLibraryChanged, this, [this] {
    grid_->clearSelection();
    LibraryChanged();
  });
  // The tiles are painted, so the stylesheet can't restyle them.
  connect(theme::Notifier::Instance(), &theme::Notifier::Changed, this, [this] {
    ApplyLayoutTokens();
    grid_->viewport()->update();
  });
}

QWidget* LibraryPage::BuildHeader(const std::string& sort_key, bool sort_descending) {
  auto* top = new QWidget(this);
  spatial_nav::TabLast(top);  // the tiles come first, then what filters them
  auto* layout = new QVBoxLayout(top);
  // The search field's right edge lines up with the window's close button.
  layout->setContentsMargins(kPageStart - 11, kPageTop, kTopBarEnd, 0);  // the page's 11 before it
  layout->setSpacing(14);

  tabs_ = new TabRow(top);
  for (const auto& [key, label] : kFilterTabs) tabs_->AddTab(key, label);
  // Not a filter of the library's games: every store's titles that aren't installed.
  tabs_->AddTab(kNotInstalled, "Not installed");
  tabs_->SetCurrent("all");
  connect(tabs_, &TabRow::CurrentChanged, this, [this](const QString& key) {
    if (key == kNotInstalled) {
      SetNotInstalled(true);
      return;
    }
    SetNotInstalled(false);
    SetFilterKey(key);
  });

  pill_ = new FilterSortPill(sort_key, sort_descending, top);
  connect(pill_, &FilterSortPill::FilterChanged, this, [this] {
    tabs_->SetCurrent(FilterKey());
    SetNotInstalled(false);
    ApplyFilter();
    emit FilterChanged();
  });
  connect(pill_, &FilterSortPill::SortChanged, this, [this] {
    games_->SetSort(pill_->SortKey(), pill_->SortDescending());
    outside_games_->SetSort(pill_->SortKey(), pill_->SortDescending());
    grid_->scrollToTop();
    emit SortChanged();
  });
  connect(pill_, &FilterSortPill::TagsChanged, this, &LibraryPage::ApplyFilter);
  connect(pill_, &FilterSortPill::ClearClicked, this, &LibraryPage::ClearFilters);
  connect(pill_, &FilterSortPill::HiddenToggled, this,
          [this] { library_->SetShowingHidden(!library_->ShowingHidden()); });
  tabs_->SetTrailing(pill_);
  search_ = new SearchField("Search…", top);
  search_->setObjectName("library_search");
  search_timer_ = new QTimer(this);
  search_timer_->setSingleShot(true);
  search_timer_->setInterval(150);
  connect(search_timer_, &QTimer::timeout, this, &LibraryPage::ApplyFilter);
  connect(search_, &QLineEdit::textChanged, search_timer_, qOverload<>(&QTimer::start));
  // Enter goes to the first game found, where Enter again plays or installs it.
  connect(search_, &QLineEdit::returnPressed, this, [this] {
    if (search_timer_->isActive()) {
      search_timer_->stop();
      ApplyFilter();
    }
    for (QAbstractItemView* view :
         {static_cast<QAbstractItemView*>(grid_), static_cast<QAbstractItemView*>(owned_grid_)}) {
      if (!view->isVisible() || view->model()->rowCount() == 0) continue;
      const QModelIndex first = view->model()->index(0, 0);
      view->setFocus(Qt::OtherFocusReason);
      view->selectionModel()->setCurrentIndex(first, QItemSelectionModel::ClearAndSelect);
      view->scrollTo(first);
      return;
    }
  });
  tabs_->SetSearch(search_);
  layout->addWidget(tabs_);

  title_filters_ = new TitleFilterBar(top);
  title_filters_->setVisible(false);
  connect(title_filters_, &TitleFilterBar::Changed, this, [this] {
    scroll_->verticalScrollBar()->setValue(0);
    UpdateOwnedMatches();
  });
  connect(title_filters_, &TitleFilterBar::SortChanged, this, &LibraryPage::SortChanged);
  layout->addWidget(title_filters_);

  continue_row_ = new ContinueRow(artwork_, library_, top);
  continue_row_->setVisible(false);
  connect(continue_row_, &ContinueRow::PlayToggled, this,
          [this](const QString& id) { emit PlayRequested(id.toStdString()); });
  connect(continue_row_, &ContinueRow::MenuRequested, this,
          [this](const QString& id, const QPoint& pos) {
            emit GameMenuRequested(id.toStdString(), pos);
          });
  layout->addWidget(continue_row_);
  return top;
}

void LibraryPage::ApplyPrefs(const FrontendPrefs& prefs) {
  tabs_->SetTabsVisible(prefs.library_filter_tabs.value_or(true));
  continue_row_enabled_ = prefs.library_continue_row.value_or(true);
  continue_count_ = prefs.library_continue_count.value_or(3);
  continue_apps_ = prefs.library_continue_apps.value_or(false);
  const std::string shown = prefs.library_apps_shown.value_or("all");
  apps_ = shown == "search" ? AppsIn::Search : shown == "tab" ? AppsIn::AppsTab : AppsIn::All;
  games_->SetAppsIn(apps_);
  outside_games_->SetAppsIn(apps_);
  tabs_->SetTabOffered("apps", apps_ != AppsIn::Search);
  pill_->SetFilterOffered("apps", apps_ != AppsIn::Search);
  if (apps_ == AppsIn::Search && FilterKey() == "apps") SetFilterKey("all");
  UpdateCounts();  // the counts follow apps_
  delegate_->SetShowStatus(prefs.tile_status.value_or(true));
  delegate_->SetShowSource(prefs.tile_source_mark.value_or(true));
  grid_->SetDragSelectEnabled(prefs.drag_select.value_or(true));
  zoom_by_rows_ = prefs.zoom_by_rows.value_or(false);
  ApplyFilter();
}

QString LibraryPage::FilterKey() const {
  return pill_->FilterKey();
}

void LibraryPage::SetFilterKey(const QString& key) {
  if (const int row = pill_->FilterRow(key); row >= 0) pill_->SetFilterRow(row);
}

void LibraryPage::SetHiddenShortcut(const QString& shortcut) {
  hidden_shortcut_ = shortcut;
  pill_->SetShowingHidden(library_->ShowingHidden(), shortcut);
}

const std::string& LibraryPage::SortKey() const {
  return pill_->SortKey();
}

std::string LibraryPage::TitleSortKey() const {
  return title_filters_->SortKey();
}

void LibraryPage::SetTitleSortKey(const std::string& key) {
  title_filters_->SetSortKey(key);
}

bool LibraryPage::SortDescending() const {
  return pill_->SortDescending();
}

void LibraryPage::FocusSearch() {
  tabs_->OpenSearch();  // a narrow window shows only its button
  search_->setFocus(Qt::ShortcutFocusReason);
  search_->selectAll();
}

void LibraryPage::ClearSearchOrSelection() {
  if (!ClearSearch()) ClearSelection();
}

bool LibraryPage::ClearSearch() {
  if (search_->text().isEmpty()) return false;
  search_->clear();
  return true;
}

void LibraryPage::ClearSelection() {
  grid_->clearSelection();
  grid_->setCurrentIndex(QModelIndex());
}

std::vector<std::pair<std::string, QString>> LibraryPage::SelectedGames() const {
  // In grid order, not the order they were picked in.
  QModelIndexList rows = grid_->selectionModel()->selectedIndexes();
  std::ranges::sort(rows,
                    [](const QModelIndex& a, const QModelIndex& b) { return a.row() < b.row(); });
  std::vector<std::pair<std::string, QString>> games;
  for (const QModelIndex& index : rows) {
    games.emplace_back(index.data(GameTileDelegate::IdRole).toString().toStdString(),
                       index.data(GameTileDelegate::NameRole).toString());
  }
  return games;
}

std::string LibraryPage::SelectedId() const {
  const QModelIndexList rows = grid_->selectionModel()->selectedIndexes();
  return rows.size() == 1 ? rows.front().data(GameTileDelegate::IdRole).toString().toStdString()
                          : std::string();
}

void LibraryPage::ShowTileNote(const std::string& id, const QString& text) {
  GameTileDelegate::ShowNote(grid_, QString::fromStdString(id), text);
}

bool LibraryPage::ShowGame(const std::string& id) {
  const QModelIndex tile = games_->mapFromSource(library_->IndexOf(id));
  if (!tile.isValid()) return false;
  grid_->setCurrentIndex(tile);  // ClearAndSelect: this game alone
  grid_->scrollTo(tile, QAbstractItemView::PositionAtCenter);
  return true;
}

QSize LibraryPage::TileSize() const {
  // 2:3 portrait cover ratio, plus room for the title band over the bottom.
  return QSize(tile_width_, TileHeight(tile_width_, zoom_by_rows_ ? Row() : TileRow{}));
}

void LibraryPage::SetTileWidth(int width) {
  // The same width can take a new height, zooming by rows in a resized grid.
  if (width == tile_width_ && grid_->gridSize() == TileSize()) return;
  tile_width_ = width;
  zoom_settle_->Step(GameTileDelegate::CoverWidth(width));
  delegate_->SetTileSize(TileSize());
  grid_->SetGridSize(TileSize());
  outside_grid_->SetTileSize(TileSize());
  owned_grid_->SetTileSize(TileSize());
  FitGrid();
  // So the not-installed titles move with the covers above them in the same frame.
  SettleLayout(scroll_->widget());
}

void LibraryPage::ZoomTowards(int width) {
  const QSize tile(width, TileHeight(width, zoom_by_rows_ ? Row() : TileRow{}));
  zoom_settle_->Prefetched(GameTileDelegate::CoverWidth(width));
  for (TileView* grid : std::initializer_list<TileView*>{grid_, outside_grid_, owned_grid_}) {
    GameTileDelegate::PrefetchShown(grid, artwork_, tile);
    grid->ZoomTowards(tile);
  }
}

TileRow LibraryPage::Row() const {
  if (zoom_by_rows_ &&
      (grid_->isVisible() || outside_grid_->isVisible() || owned_grid_->isVisible())) {
    // The grid's own height while it scrolls itself, else the page's, which then scrolls; less the
    // grid's padding either way. Not its viewport's: that grows when TileView trims the padding.
    const bool own = grid_->isVisible() && !grid_->page_scrolls;
    const int height = own ? grid_->height() : scroll_->viewport()->height();
    const int padding = theme::Current().grid_margin + grid_->frameWidth();
    return {height - 2 * padding, 0, true};
  }
  if (grid_->isVisible()) return grid_->Row();
  if (outside_grid_->isVisible()) return outside_grid_->Row();
  if (owned_grid_->isVisible()) return owned_grid_->Row();
  return {};
}

void LibraryPage::UpdateCover(const std::string& id) {
  continue_row_->RefreshCover(id);
}

void LibraryPage::SetControlsEnabled(bool enabled) {
  // Disabling the pill blocks its popover too.
  pill_->setEnabled(enabled);
  search_->setEnabled(enabled);
}

QWidget* LibraryPage::ShortcutScope() const {
  return grid_;
}

bool LibraryPage::eventFilter(QObject* watched, QEvent* event) {
  if (watched == owned_grid_ && event->type() == QEvent::KeyPress) {
    const auto* key = static_cast<QKeyEvent*>(event);
    const QModelIndex current = owned_grid_->currentIndex();
    if ((key->key() == Qt::Key_Return || key->key() == Qt::Key_Enter) &&
        (key->modifiers() & ~Qt::KeypadModifier) == Qt::NoModifier && current.isValid()) {
      InstallMatch(current, owned_grid_->viewport()->mapToGlobal(
                                owned_grid_->visualRect(current).topRight()));
      return true;
    }
  }
  // A new width wraps the tiles into a different number of rows.
  if (watched == grid_ && event->type() == QEvent::Resize && grid_->page_scrolls) {
    const auto* resize = static_cast<QResizeEvent*>(event);
    if (resize->size().width() != resize->oldSize().width())
      QTimer::singleShot(0, this, &LibraryPage::FitGrid);
  }
  if (watched == this && event->type() == QEvent::Resize && zoom_by_rows_) {
    const auto* resize = static_cast<QResizeEvent*>(event);
    if (resize->size().height() != resize->oldSize().height())
      QTimer::singleShot(0, this, [this] { emit RowRoomChanged(); });  // once the grid is laid out
  }
  // Clicks in the grid's own padding (outside its viewport) or around it deselect.
  if ((watched == grid_ || watched == this) && event->type() == QEvent::MouseButtonPress &&
      static_cast<QMouseEvent*>(event)->button() == Qt::LeftButton) {
    ClearSelection();
  }
  // Presses nothing under the tab bar takes (the grid's padding, the space around Continue
  // playing) reach the page: a drag-select starts there too, as if from the grid's empty space.
  const QEvent::Type type = event->type();
  if (watched == this && (type == QEvent::MouseButtonPress || type == QEvent::MouseMove ||
                          type == QEvent::MouseButtonRelease)) {
    const auto* mouse = static_cast<QMouseEvent*>(event);
    const QPoint pos = mouse->position().toPoint();
    const QPoint in_grid = grid_->viewport()->mapFrom(this, pos);
    if (type == QEvent::MouseButtonPress && mouse->button() == Qt::LeftButton &&
        grid_->isVisible() && CoverArea().contains(pos)) {
      grid_->BeginDragAt(in_grid, mouse->modifiers());
      dragging_ = true;
    } else if (dragging_ && event->type() == QEvent::MouseMove) {
      grid_->MoveDragTo(in_grid);
    } else if (dragging_ && event->type() == QEvent::MouseButtonRelease) {
      grid_->FinishDrag();
      dragging_ = false;
    }
  }
  return QWidget::eventFilter(watched, event);
}

QRect LibraryPage::CoverArea() const {
  const QWidget* above =
      title_filters_->isVisible() ? static_cast<QWidget*>(title_filters_) : tabs_;
  const int top = above->mapTo(this, QPoint(0, above->height())).y();
  return QRect(0, top, width(), height() - top);
}

QWidget* LibraryPage::BuildOutsideSection(const std::string& sort_key, bool sort_descending) {
  outside_section_ = new QWidget(this);
  outside_section_->setVisible(false);
  auto* layout = new QVBoxLayout(outside_section_);
  const int margin = theme::Current().grid_margin;
  layout->setContentsMargins(margin, 8, margin, margin);
  layout->setSpacing(6);
  outside_heading_ = new QLabel(outside_section_);
  SetTextStyle(outside_heading_, text::kHeading);
  layout->addWidget(outside_heading_);

  outside_games_ = new GameFilterProxy(library_, this);
  outside_games_->SetSort(sort_key, sort_descending);
  outside_games_->SetOutsideOf(games_);
  outside_grid_ = new TileGrid(TileSize(), artwork_, outside_section_);
  outside_grid_->setModel(outside_games_);
  outside_grid_->setSelectionMode(QAbstractItemView::NoSelection);
  outside_grid_->on_ctrl_wheel = [this](int steps) { emit ZoomStepped(steps); };
  outside_grid_->on_hover = [this](const QModelIndex& index) {
    const GameSummary* game = outside_games_->GameAt(index);
    if (game == nullptr) {
      emit HoverEnded();
      return;
    }
    const QRect tile = outside_grid_->visualRect(index);
    emit HoverRequested(game->id,
                        QRect(outside_grid_->viewport()->mapToGlobal(tile.topLeft()), tile.size()));
  };
  outside_grid_->setContextMenuPolicy(Qt::CustomContextMenu);
  connect(outside_grid_, &QWidget::customContextMenuRequested, this, [this](const QPoint& pos) {
    if (const GameSummary* game = outside_games_->GameAt(outside_grid_->indexAt(pos)))
      emit GameMenuRequested(game->id, outside_grid_->viewport()->mapToGlobal(pos));
  });
  connect(outside_grid_, &QAbstractItemView::doubleClicked, this, [this](const QModelIndex& index) {
    if (const GameSummary* game = outside_games_->GameAt(index)) emit GameActivated(game->id);
  });
  layout->addWidget(outside_grid_);
  OnRowsChanged(outside_games_, this, [this] { UpdateOutside(); });
  // Shown only while the filters hide every match, so the main results changing counts too.
  OnRowsChanged(games_, this, [this] { UpdateOutside(); });
  return outside_section_;
}

void LibraryPage::UpdateOutside() {
  const int count = outside_games_->rowCount();
  outside_heading_->setText(QString("Outside your filters  %1").arg(count));
  // Only when the filters leave nothing: a search that finds something here needs no fallback.
  const bool shown =
      count > 0 && !not_installed_ && games_->rowCount() == 0 && owned_matches_.empty();
  if (shown != outside_section_->isVisible()) {
    outside_section_->setVisible(shown);
    FitGrid();
  }
  if (shown) outside_grid_->FitHeight();
}

QWidget* LibraryPage::BuildOwnedSection() {
  owned_section_ = new QWidget(this);
  owned_section_->setVisible(false);
  auto* layout = new QVBoxLayout(owned_section_);
  // The grid's own viewport margins, so the heading lines up with the tiles above.
  const int margin = theme::Current().grid_margin;
  layout->setContentsMargins(margin, 8, margin, margin);
  layout->setSpacing(6);
  owned_heading_ = new QLabel(owned_section_);
  SetTextStyle(owned_heading_, text::kHeading);
  layout->addWidget(owned_heading_);

  owned_model_ = new QStandardItemModel(this);
  owned_grid_ = new TileGrid(TileSize(), artwork_, owned_section_);
  owned_grid_->setModel(owned_model_);
  owned_grid_->setSelectionMode(QAbstractItemView::SingleSelection);  // the keyboard's tile
  owned_grid_->installEventFilter(this);                              // Enter installs it
  owned_grid_->on_action = [this](const QModelIndex& index) {
    InstallMatch(index,
                 owned_grid_->viewport()->mapToGlobal(owned_grid_->visualRect(index).topRight()));
  };
  owned_grid_->on_ctrl_wheel = [this](int steps) { emit ZoomStepped(steps); };
  owned_grid_->setContextMenuPolicy(Qt::CustomContextMenu);
  connect(owned_grid_, &QWidget::customContextMenuRequested, this, [this](const QPoint& pos) {
    const QModelIndex index = owned_grid_->indexAt(pos);
    if (!index.isValid()) return;
    emit HoverEnded();
    ShowTitleMenu(index, owned_grid_->viewport()->mapToGlobal(pos));
  });
  connect(owned_grid_, &QAbstractItemView::doubleClicked, this,
          [this](const QModelIndex& index) { InstallMatch(index, QCursor::pos()); });
  layout->addWidget(owned_grid_);

  // A store title's cover arriving after the search drew its placeholder.
  connect(artwork_, &ArtworkStore::CoverChanged, owned_grid_->viewport(),
          qOverload<>(&QWidget::update));
  return owned_section_;
}

void LibraryPage::SetOwnedTitles(OwnedTitles* titles) {
  owned_titles_ = titles;
  connect(titles, &OwnedTitles::Changed, this, [this] { owned_cache_.valid = false; });
  connect(titles, &OwnedTitles::Changed, this, &LibraryPage::UpdateOwnedMatches);
  // Kept current ahead of the first search, so typing never waits on a store.
  connect(search_, &QLineEdit::textEdited, titles, &OwnedTitles::RefreshIfStale);
}

void LibraryPage::SetNotInstalled(bool on) {
  if (on == not_installed_) return;
  not_installed_ = on;
  title_filters_->setVisible(on);
  pill_->setVisible(!on);
  // Answered from what mirad stored, and it re-checks each store behind that.
  if (on && owned_titles_ != nullptr) owned_titles_->Refresh();
  ApplyFilter();
  UpdateOutside();
}

void LibraryPage::UpdateOwnedMatches() {
  const QString query = search_->text().trimmed();
  // The parts a search leaves alone, kept until the titles or the hidden mode change.
  if (!owned_cache_.valid || owned_cache_.hidden != library_->ShowingHidden()) {
    owned_cache_ = {};
    owned_cache_.valid = true;
    owned_cache_.hidden = library_->ShowingHidden();
    static const std::vector<StoreTitle> kNone;
    const std::vector<StoreTitle>& all = owned_titles_ != nullptr ? owned_titles_->Titles() : kNone;
    std::ranges::copy_if(all, std::back_inserter(owned_cache_.titles),
                         [this](const StoreTitle& t) { return t.hidden == owned_cache_.hidden; });
    owned_cache_.grouped = GroupOwned(owned_cache_.titles, QString());
    // From every owned title, hidden or not, so a store picked in one mode survives the other.
    for (const OwnedMatch& match : GroupOwned(all, QString())) {
      for (const auto& [store, ref] : match.copies) {
        if (std::ranges::find(owned_cache_.stores, store) == owned_cache_.stores.end())
          owned_cache_.stores.push_back(store);
      }
    }
  }
  const std::vector<StoreTitle>& titles = owned_cache_.titles;
  if (not_installed_) {
    owned_matches_ = query.isEmpty() ? owned_cache_.grouped : GroupOwned(titles, query);
    {
      const QSignalBlocker block(title_filters_);
      title_filters_->SetStores(owned_cache_.stores);
    }
    std::erase_if(owned_matches_,
                  [this](const OwnedMatch& match) { return !title_filters_->Matches(match); });
    title_filters_->SortMatches(owned_matches_);
  } else {
    owned_matches_ = MatchOwned(titles, query);
  }
  const QVariant current = owned_grid_->currentIndex().data(GameTileDelegate::IdRole);
  owned_model_->clear();
  std::map<std::string, std::vector<StoreTitle>> art_to_fetch;
  for (const OwnedMatch& match : owned_matches_) {
    const auto& [source, ref] = match.copies.front();
    auto* item = new QStandardItem();
    item->setData(source + "-" + ref, GameTileDelegate::IdRole);
    item->setData(match.title, GameTileDelegate::NameRole);
    item->setData(QString("ready"), GameTileDelegate::StatusRole);
    item->setData(source, GameTileDelegate::SourceRole);
    item->setData(QStringList{source, ref}, GameTileDelegate::TitleCoverRole);
    QStringList stores;
    for (const auto& [store, store_ref] : match.copies) {
      stores << SourceName(store);
    }
    item->setData(QString::fromStdString(match.protondb_tier), GameTileDelegate::ProtonDbRole);
    item->setData(QString::fromStdString(match.host), GameTileDelegate::HostRole);
    if (match.review_percent >= 0)
      item->setData(match.review_percent, GameTileDelegate::ReviewRole);
    // The tile names its first store; every store that sells it is in the tooltip and Install's
    // menu.
    item->setToolTip(match.title + "\n" + stores.join(", "));
    owned_model_->appendRow(item);
    // The keyboard stays on its tile when the list is only read again.
    if (current.isValid() && item->data(GameTileDelegate::IdRole) == current)
      owned_grid_->setCurrentIndex(item->index());
    if (covers_asked_.insert(source + "-" + ref).second) {
      art_to_fetch[source.toStdString()].push_back({.ref = ref.toStdString(),
                                                    .title = match.title.toStdString(),
                                                    .installed = false,
                                                    .owned = true,
                                                    .source = source.toStdString()});
    }
  }
  // Covers come from each store, once per title, only for what a search showed.
  for (auto& [source, titles] : art_to_fetch)
    api::QueueTitleArtworkAsync(this, source, std::move(titles), {});
  RefreshOwnedStates();
  owned_heading_->setText(QString("Not installed  %1").arg(owned_matches_.size()));
  // The tab names it already.
  owned_heading_->setVisible(!not_installed_);
  owned_section_->setVisible(!owned_matches_.empty());
  tabs_->SetCount(kNotInstalled, static_cast<int>(owned_cache_.grouped.size()));
  UpdateEmptyState();
  UpdateOutside();
  FitGrid();
}

void LibraryPage::RefreshOwnedStates() {
  for (int row = 0; row < owned_model_->rowCount() && row < static_cast<int>(owned_matches_.size());
       ++row) {
    std::optional<DownloadTracker::TileProgress> installing;
    for (const auto& [source, ref] : owned_matches_[row].copies) {
      if (title_progress) installing = title_progress(source, ref);
      if (installing) break;
    }
    QStandardItem* item = owned_model_->item(row);
    GameTileDelegate::SetTileProgress(*item, installing, "Install");
  }
}

void LibraryPage::InstallMatch(const QModelIndex& index, const QPoint& global_pos) {
  if (!index.isValid() || index.row() >= static_cast<int>(owned_matches_.size())) return;
  if (!index.data(GameTileDelegate::ActionEnabledRole).toBool()) return;  // already installing
  const OwnedMatch& match = owned_matches_[index.row()];
  if (match.copies.size() == 1) {
    emit InstallTitleRequested(match.copies.front().first, match.copies.front().second);
    return;
  }
  // Owned on several stores: which copy to install is the player's call.
  auto* menu = new QMenu(this);
  for (const auto& [source, ref] : match.copies) {
    connect(menu->addAction("Install from " + SourceName(source)), &QAction::triggered, this,
            [this, source, ref] { emit InstallTitleRequested(source, ref); });
  }
  PopupInWindow(menu, global_pos);
}

void LibraryPage::ShowTitleMenu(const QModelIndex& index, const QPoint& global_pos) {
  if (!index.isValid() || index.row() >= static_cast<int>(owned_matches_.size())) return;
  const OwnedMatch match = owned_matches_[index.row()];
  auto* menu = new QMenu(this);
  bool installing = false;
  for (const auto& [source, ref] : match.copies)
    installing |= install_actions && install_actions(*menu, source, ref);
  if (installing) menu->addSeparator();
  if (index.data(GameTileDelegate::ActionEnabledRole).toBool()) {
    for (const auto& [source, ref] : match.copies) {
      const QString label =
          match.copies.size() == 1 ? QString("Install") : "Install from " + SourceName(source);
      connect(menu->addAction(label), &QAction::triggered, this,
              [this, source, ref] { emit InstallTitleRequested(source, ref); });
    }
    menu->addSeparator();
  }
  // The tile shows the first copy's cover.
  connect(menu->addAction("Change cover…"), &QAction::triggered, this, [this, match] {
    const auto& [source, ref] = match.copies.front();
    emit TitleCoverRequested(source, ref, match.title);
  });
  for (const auto& [source, page] : match.store_urls) {
    const QString label = match.store_urls.size() == 1 ? QString("Open store page")
                                                       : "Open store page on " + SourceName(source);
    connect(menu->addAction(label), &QAction::triggered, this,
            [page] { QDesktopServices::openUrl(QUrl(page)); });
  }
  const bool hide = !library_->ShowingHidden();
  connect(menu->addAction(hide ? "Hide" : "Unhide"), &QAction::triggered, this,
          [this, match, hide] {
            for (const auto& [source, ref] : match.copies) {
              api::SetTitlesHiddenAsync(
                  this, source.toStdString(), {ref.toStdString()}, hide,
                  [this, hide](StoreActionResult result) {
                    if (!result.ok)
                      notify::FailedRequest(
                          this, hide ? "Could not hide it" : "Could not unhide it", result.error);
                  });
            }
          });
  PopupInWindow(menu, global_pos);
}

void LibraryPage::FitGrid() {
  const bool page_scrolls =
      owned_section_->isVisible() || outside_section_->isVisible() || not_installed_;
  grid_->page_scrolls = page_scrolls;
  // The grid fills the page, or the results sit at the top with the space left below them.
  // With nothing to show, the line saying why sits where the first row of tiles would, and
  // anything under it (Outside your filters) follows.
  const bool hint = !empty_hint_->isHidden() && !not_installed_;
  content_layout_->setStretchFactor(grid_, page_scrolls || hint ? 0 : 1);
  content_layout_->setStretch(content_layout_->count() - 1, page_scrolls || hint ? 1 : 0);
  if (hint) {
    grid_->setVisible(false);
    scroll_->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOn);
    return;
  }
  // Whichever scrolls holds its undrawn 1 px bar always: a bar coming and going would narrow the
  // row by that pixel, and at an exact fit one column fewer can need the bar that took it.
  if (!page_scrolls) {
    grid_->setVisible(true);
    grid_->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOn);
    grid_->setMinimumHeight(0);
    grid_->setMaximumHeight(QWIDGETSIZE_MAX);
    scroll_->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    return;
  }
  scroll_->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOn);
  grid_->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
  grid_->setVisible(!not_installed_ && games_->rowCount() > 0);
  if (not_installed_) return;
  const int margin = theme::Current().grid_margin;
  const int per_row = grid_->Columns();  // inside the margins: they're the viewport's
  const int rows = (games_->rowCount() + per_row - 1) / per_row;
  grid_->setFixedHeight(rows * grid_->gridSize().height() + 2 * margin + 2 * grid_->frameWidth());
}

void LibraryPage::ApplyLayoutTokens() {
  // Viewport margins, not the container's contents margins: those would
  // inset the whole frame, pushing its scrollbar in by the same amount.
  // This pads only the tiles' own drawing area, leaving the scrollbar
  // docked at the panel's true right edge.
  const int margin = theme::Current().grid_margin;
  grid_->SetPadding(margin);
}

void LibraryPage::ApplyFilter() {
  if (holding_filter_) return;
  // Rows the proxy drops leave the selection; nothing else moves.
  games_->SetFilterKey(FilterKey());
  games_->SetSearch(search_->text());
  outside_games_->SetSearch(search_->text());
  games_->SetTags(pill_->PickedTags());
  grid_->scrollToTop();  // a new filter or search starts at the top
  scroll_->verticalScrollBar()->setValue(0);
  UpdateOwnedMatches();
  RefreshContinue();  // only shown under All, Games or Apps with no search
  UpdateCounts();     // they follow the picked tags, and the tags' counts the filter
}

void LibraryPage::ShowTag(const QString& tag) {
  search_->clear();
  pill_->SetPickedTags({tag});
}

void LibraryPage::ShowFilter(const QString& key) {
  search_->clear();
  if (key == kNotInstalled) return tabs_->SetCurrent(key);
  SetNotInstalled(false);
  SetFilterKey(key);
  tabs_->SetCurrent(key);  // none lit for a filter without a tab
}

std::vector<std::pair<QString, QString>> LibraryPage::JumpFilters() {
  std::vector<std::pair<QString, QString>> filters;
  for (const auto& [key, label] : kFilterTabs) filters.emplace_back(key, label);
  filters.emplace_back(kNotInstalled, "Not installed");
  for (const auto& [key, label] : FilterSortPill::Filters()) {
    if (std::ranges::none_of(filters, [&](const auto& tab) { return tab.first == key; }) &&
        key != "all")
      filters.emplace_back(key, label);
  }
  return filters;
}

void LibraryPage::ClearFilters() {
  {
    // Each reset below would filter the library again; once at the end does.
    const QScopedValueRollback hold(holding_filter_, true);
    search_->clear();
    title_filters_->Clear();
    // The pill's own reset changes nothing when its filter is already All, as on Not installed.
    tabs_->SetCurrent("all");
    SetNotInstalled(false);
    pill_->ClearFilters();
  }
  ApplyFilter();
}

void LibraryPage::LibraryChanged() {
  UpdateCounts();
  UpdateEmptyState();
  FitGrid();
  RefreshContinue();
}

void LibraryPage::UpdateCounts() {
  const QStringList picked = pill_->PickedTags();
  const QString search = search_->text().trimmed();  // the tabs count what a search leaves
  // Apps kept out of the library still turn up in a search.
  const AppsIn apps = apps_ == AppsIn::Search && !search.isEmpty() ? AppsIn::All : apps_;
  // Each game's search and library checks once, not once per filter key: a search folds names
  // and tags.
  const std::vector<GameSummary>& games = library_->Games();
  std::vector<char> searched(games.size());
  std::vector<char> counted(games.size());
  bool all_searched = true;
  for (std::size_t i = 0; i < games.size(); ++i) {
    const GameSummary& game = games[i];
    searched[i] =
        library_->InLibrary(game) &&
        (search.isEmpty() || GameFilterProxy::MatchesSearch(game, search, library_->KeysOf(game)));
    all_searched = all_searched && searched[i];
    counted[i] = searched[i] && library_->Shown(game) && GameFilterProxy::HasTags(game, picked);
  }
  for (const QString& key : pill_->FilterKeys()) {
    int count = 0;
    for (std::size_t i = 0; i < games.size(); ++i)
      if (counted[i] && GameFilterProxy::MatchesKey(games[i], key, apps)) ++count;
    pill_->SetCount(key, count);
    tabs_->SetCount(key, count);
  }
  // Counted over the games this page can show, like the keys above; copied only when some aren't.
  std::vector<GameSummary> in_library;
  if (!all_searched) {
    for (std::size_t i = 0; i < games.size(); ++i)
      if (searched[i]) in_library.push_back(games[i]);
  }
  QList<FilterSortPill::TagCount> tags;
  for (const LibraryTag& tag : TagsUnder(all_searched ? games : in_library, FilterKey(), apps_,
                                         library_->ShowingHidden())) {
    tags.append({tag.tag, tag.count});
  }
  pill_->SetTags(tags);
}

void LibraryPage::UpdateEmptyState() {
  if (not_installed_) {
    const bool listed = owned_titles_ != nullptr && owned_titles_->Listed();
    const bool filtered = !title_filters_->Filter().Empty() || !search_->text().trimmed().isEmpty();
    empty_hint_->setVisible(owned_matches_.empty() &&
                            !(listed && !filtered && library_->ShowingHidden()));
    empty_hint_->setText(!listed    ? (owned_titles_ != nullptr && owned_titles_->Failed()
                                           ? QString("Could not reach your stores")
                                           : QString("Asking your stores…"))
                         : filtered ? QString("No games match")
                                    : QString("Everything you own is installed"));
    return;
  }
  // An empty library, or hidden mode with nothing hidden, is just empty; a filter that matches
  // nothing says so.
  const bool none_to_show = std::ranges::none_of(library_->Games(), [this](const GameSummary& g) {
    return library_->Shown(g) && library_->InLibrary(g);
  });
  const bool shown = games_->rowCount() > 0;
  empty_hint_->setVisible(!shown && !none_to_show);
  if (!shown && !none_to_show) {
    const QString items = FilterKey() == "apps" ? "apps" : "games";
    const QString search = search_->text().trimmed();
    empty_hint_->setText(!owned_matches_.empty() ? QString("Nothing installed matches")
                         : !search.isEmpty()     ? NoMatchText(items, search)
                                                 : QString("No %1 match this filter").arg(items));
  }
}

void LibraryPage::RefreshContinue() {
  // Only over All, Games or Apps: under another filter or a search it's noise.
  std::vector<const GameSummary*> games;
  const QString key = FilterKey();
  if (continue_row_enabled_ && !not_installed_ &&
      (key == "all" || key == "games" || (key == "apps" && continue_apps_)) &&
      search_->text().trimmed().isEmpty()) {
    for (const GameSummary& game : library_->Games()) {
      if (!library_->Shown(game) || !library_->InLibrary(game) ||
          !GameFilterProxy::MatchesKey(game, key, apps_))
        continue;
      if (IsApp(game) && !continue_apps_) continue;
      if (game.running || !game.tools.empty() || game.last_played_at) games.push_back(&game);
    }
    const size_t keep = std::min(games.size(), static_cast<size_t>(continue_count_));
    // What's open first: the game itself, or tools it opened.
    const auto open = [](const GameSummary* game) {
      return game->running ? 2 : game->tools.empty() ? 0 : 1;
    };
    std::partial_sort(games.begin(), games.begin() + keep, games.end(),
                      [&open](const GameSummary* a, const GameSummary* b) {
                        if (open(a) != open(b)) return open(a) > open(b);
                        return a->last_played_at.value_or(0) > b->last_played_at.value_or(0);
                      });
    games.resize(keep);
  }
  continue_row_->SetGames(games);
}

void LibraryPage::ShowContextMenu(const QPoint& pos) {
  const QModelIndex index = grid_->indexAt(pos);
  if (!index.isValid()) return;
  emit HoverEnded();  // the card would sit beside the menu
  QItemSelectionModel* selection = grid_->selectionModel();
  // Right-clicking outside the current selection replaces it, same as most
  // file managers; right-clicking inside a multi-selection keeps it so the
  // batch menu applies to everything that was selected.
  if (!selection->isSelected(index)) selection->select(index, QItemSelectionModel::ClearAndSelect);
  // NoUpdate: the default ClearAndSelect would drop a drag or Ctrl+A selection
  // whenever the right-clicked tile isn't already the current one.
  selection->setCurrentIndex(index, QItemSelectionModel::NoUpdate);

  const QPoint global = grid_->viewport()->mapToGlobal(pos);
  if (const QModelIndexList selected = selection->selectedIndexes(); selected.size() > 1) {
    std::vector<std::string> ids;
    for (const QModelIndex& row : selected) {
      ids.push_back(row.data(GameTileDelegate::IdRole).toString().toStdString());
    }
    emit BatchMenuRequested(ids, global);
    return;
  }
  emit GameMenuRequested(index.data(GameTileDelegate::IdRole).toString().toStdString(), global);
}

void LibraryPage::Hover(const QModelIndex& index) {
  if (!index.isValid()) {
    emit HoverEnded();
    return;
  }
  // A preview for one game reads as wrong noise over a multi-selection.
  if (grid_->selectionModel()->selectedIndexes().size() > 1) return;
  const GameSummary* game = games_->GameAt(index);
  if (game == nullptr) return;
  const QRect tile = grid_->visualRect(index);
  emit HoverRequested(game->id, QRect(grid_->viewport()->mapToGlobal(tile.topLeft()), tile.size()));
}

}  // namespace mira_gui
