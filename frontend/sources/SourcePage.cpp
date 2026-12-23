#include "SourcePage.h"

#include <QComboBox>
#include <QDateTime>
#include <QDesktopServices>
#include <QEvent>
#include <QFileDialog>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QHash>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QMenu>
#include <QMouseEvent>
#include <QPushButton>
#include <QScrollArea>
#include <QStackedWidget>
#include <QStandardItemModel>
#include <QTimer>
#include <QToolButton>
#include <QUrl>
#include <QVBoxLayout>
#include <algorithm>
#include <memory>
#include <utility>

#include "../activity/DownloadTracker.h"
#include "../activity/InstallActions.h"
#include "../app/ErrorHelp.h"
#include "../app/Notify.h"
#include "../client/EventHub.h"
#include "../client/Events.h"
#include "../client/api/Artwork.h"
#include "../client/api/Emulators.h"
#include "../client/api/Games.h"
#include "../client/api/Library.h"
#include "../client/api/ModManagers.h"
#include "../client/api/Stores.h"
#include "../components/Button.h"
#include "../components/Chip.h"
#include "../components/Dot.h"
#include "../components/FlatCombo.h"
#include "../components/Format.h"
#include "../components/IconButton.h"
#include "../components/Labels.h"
#include "../components/MenuPlacement.h"
#include "../components/Metrics.h"
#include "../components/ModalOverlay.h"
#include "../components/PopupDialog.h"
#include "../components/ProgressRail.h"
#include "../components/Scrolling.h"
#include "../components/SearchField.h"
#include "../components/TabRow.h"
#include "../components/WindowCards.h"
#include "../dialogs/LogWindow.h"
#include "../library/AddGamesCard.h"
#include "../library/ArtworkStore.h"
#include "../library/CoverArt.h"
#include "../library/GameActions.h"
#include "../library/GameLibraryModel.h"
#include "../library/GamePresentation.h"
#include "../library/GameTileDelegate.h"
#include "../library/HoverCard.h"
#include "../library/RatingChips.h"
#include "../library/RemovedGames.h"
#include "../library/TileGrid.h"
#include "../library/ZoomSettle.h"
#include "../theme/Icons.h"
#include "../theme/Theme.h"
#include "ErrorCodes.h"
#include "ItchCollectionsCard.h"
#include "ModManagerPicker.h"
#include "SourceRemoval.h"
#include "SourceSettingsCard.h"
#include "SourceSetupCard.h"
#include "SourceText.h"
#include "SteamLibraryPick.h"

namespace mira_gui {

namespace {
// What a tile's placeholder was last drawn for.
constexpr int kDrawnRole = Qt::UserRole + 100;

QStringList ToQStringList(const std::vector<std::string>& values) {
  QStringList out;
  for (const std::string& value : values) out << QString::fromStdString(value);
  return out;
}
}  // namespace

SourcePage::SourcePage(const SourceInfo& source, GameLibraryModel* library, ArtworkStore* artwork,
                       DownloadTracker* downloads, RemovedGames* removed, int tile_width,
                       QWidget* parent)
    : QWidget(parent),
      source_(source),
      id_(source.id.toStdString()),
      library_(library),
      artwork_(artwork),
      downloads_(downloads),
      removed_games_(removed),
      tile_(tile_width, tile_width * 3 / 2) {
  games_ = new GameFilterProxy(library_, this);
  games_->SetSource(id_);
  outside_games_ = new GameFilterProxy(library_, this);
  outside_games_->SetSource(id_);
  outside_games_->SetOutsideOf(games_);
  owned_model_ = new QStandardItemModel(this);
  zoom_settle_ = new ZoomSettle(this, artwork_, GameTileDelegate::CoverWidth(tile_width), [this] {
    if (library_grid_ != nullptr) library_grid_->viewport()->update();
    if (outside_library_grid_ != nullptr) outside_library_grid_->viewport()->update();
    if (owned_grid_ != nullptr) RebuildOwnedTiles();
  });
  auto* outer = new QVBoxLayout(this);
  outer->setContentsMargins(0, 0, 0, 0);

  // The toolbar stays put while the page scrolls.
  auto* top = new QWidget(this);
  auto* top_layout = new QVBoxLayout(top);
  top_layout->setContentsMargins(kPageStart, kPageTop, kTopBarEnd, 0);  // Filter ends under Close
  top_layout->addWidget(BuildTopRow());
  outer->addWidget(top);

  auto* scroll = new QScrollArea(this);
  scroll->setWidgetResizable(true);
  scroll->setFrameShape(QFrame::NoFrame);
  SetUpScrolling(scroll, this);
  SeeThrough(scroll);  // the page's color, as under the top bar
  auto* content = new QWidget();
  content_layout_ = new QVBoxLayout(content);
  // The right side reaches as far as the top bar: the Filter field ends under the close button.
  content_layout_->setContentsMargins(kPageStart, kPageTop, kTopBarEnd - 1, 16);
  content_layout_->setSpacing(14);
  setup_card_ = new SourceSetupCard(source_, this);
  connect(setup_card_, &SourceSetupCard::StatusChanged, this, &SourcePage::RefreshStatus);
  connect(setup_card_, &SourceSetupCard::LauncherInstallStarted, this, [this] {
    launcher_installing_ = true;
    UpdateStatusLine();
  });
  connect(setup_card_, &SourceSetupCard::LauncherInstallFailed, this, [this] {
    launcher_installing_ = false;
    UpdateStatusLine();
  });
  content_layout_->addWidget(setup_card_);
  if (id_ != "humble") content_layout_->addWidget(BuildLibrarySection());
  if (id_ != "humble" && HasOwned()) {
    divider_ = MakeDivider(content, Qt::Horizontal);
    content_layout_->addWidget(divider_);
  }
  if (HasOwned()) content_layout_->addWidget(BuildOwnedSection());
  if (id_ == "local") {
    owned_section_->setVisible(false);
    divider_->setVisible(false);
  } else {
    content_layout_->addWidget(BuildOutsideSection());
  }
  content_layout_->addStretch(1);
  scroll->setWidget(content);
  // A click on the page's own background deselects, like one between tiles.
  content->installEventFilter(this);
  content_ = content;
  // A drag pressed beside a grid shows its box over the page from the start, within its section.
  // One section's selection at a time: what an action on the selection does differs between them.
  for (TileGrid* grid : {library_grid_, owned_grid_}) {
    if (grid == nullptr) continue;
    grid->SetBandHost(content_, grid == library_grid_ ? library_section_ : owned_section_);
    // The lowest section's box goes on to the bottom of the page, as its drags do.
    QWidget* section = grid == library_grid_ ? library_section_ : owned_section_;
    grid->band_area = [this, grid, section] {
      QRect area(section->mapTo(content_, QPoint()), section->size());
      if (grid == owned_grid_ || owned_section_ == nullptr || !owned_section_->isVisible())
        area.setBottom(content_->rect().bottom());
      return area;
    };
    TileGrid* other = grid == library_grid_ ? owned_grid_ : library_grid_;
    if (other == nullptr) continue;
    connect(grid->selectionModel(), &QItemSelectionModel::selectionChanged, other, [grid, other] {
      if (grid->selectionModel()->hasSelection()) other->clearSelection();
    });
  }
  if (IsModManager()) {
    stack_ = new QStackedWidget(this);
    stack_->addWidget(scroll);
    picker_ = new ModManagerPicker(artwork_, source_.name, stack_);
    stack_->addWidget(picker_);
    connect(picker_, &ModManagerPicker::Closed, this, &SourcePage::ClosePicker);
    connect(picker_, &ModManagerPicker::Picked, this, &SourcePage::AddToGames);
    connect(picker_, &ModManagerPicker::ZoomRequested, this, &SourcePage::ZoomRequested);
    outer->addWidget(stack_);
  } else {
    outer->addWidget(scroll);
  }

  connect(EventHub::Instance(), &EventHub::Received, this,
          [this](const std::string& type, const std::string& data, bool live) {
            if (live) HandleEvent(type, data);
          });
  // What ended while mirad was away (an install, a sign-in) is asked again.
  connect(EventHub::Instance(), &EventHub::ConnectionChanged, this, [this](bool connected) {
    if (connected) RefreshStatus();
  });
  const auto follow = [this](const QString& key) {
    // A link that finished before it was seen live ends its re-download's "Downloading…".
    if (id_ == "local" && key.startsWith("link:")) {
      const DownloadTracker::Entry* link = downloads_->Find(key);
      if (link != nullptr && link->state == DownloadTracker::State::Finished)
        owned_state_.remove(link->link_game);
    }
    if (owned_grid_ != nullptr && (key.isEmpty() || key.startsWith(source_.id + ":") ||
                                   (id_ == "local" && key.startsWith("link:"))))
      RebuildOwnedTiles();
  };
  connect(downloads_, &DownloadTracker::Changed, this, follow);
  connect(downloads_, &DownloadTracker::Progressed, this, follow);  // in place, same titles
  connect(library_, &GameLibraryModel::Changed, this, &SourcePage::LibraryUpdated);
  if (id_ == "local") {
    connect(removed_games_, &RemovedGames::Changed, this, [this] {
      ++owned_generation_;  // what a RefreshOwned was waiting on has come
      OwnedLoaded();
      ShowRemoved(removed_games_->Result());
      UpdateOwnedLoading();
    });
  }
  connect(library_, &GameLibraryModel::ShowingHiddenChanged, this, [this] {
    LibraryUpdated();
    if (picker_ != nullptr) picker_->SetShowingHidden(library_->ShowingHidden());
    if (!owned_loaded_ || owned_section_ == nullptr) return;
    if (id_ == "local") {
      ShowRemoved(removed_games_->Result());
    } else if (id_ == "humble") {
      ShowBundles(bundles_result_);
    } else {
      ShowOwned(owned_result_);
    }
  });
  LibraryUpdated();

  RefreshStatus();
  // mirad answers from the list it stored, so a store's doesn't wait for its status. Humble's
  // purchases are asked for live, once signed in.
  if (id_ == "steam" || id_ == "local" || (IsStore() && id_ != "humble")) RefreshOwned();
}

bool SourcePage::eventFilter(QObject* watched, QEvent* event) {
  // Enter on the current tile: plays a library game, does what a not-installed tile's button does.
  if ((watched == library_grid_ || watched == owned_grid_) && watched != nullptr &&
      event->type() == QEvent::KeyPress) {
    const auto* key = static_cast<QKeyEvent*>(event);
    const auto* grid = static_cast<TileGrid*>(watched);
    const QModelIndex current = grid->currentIndex();
    if ((key->key() == Qt::Key_Return || key->key() == Qt::Key_Enter) &&
        (key->modifiers() & ~Qt::KeypadModifier) == Qt::NoModifier && current.isValid()) {
      if (grid == library_grid_)
        emit PlayRequested(current.data(GameTileDelegate::IdRole).toString());
      else if (current.data(GameTileDelegate::ActionEnabledRole).toBool() && owned_grid_->on_action)
        owned_grid_->on_action(current);
      return true;
    }
  }
  if (watched == modal_card_ && modal_card_ != nullptr && event->type() == QEvent::LayoutRequest &&
      SettingsModalOpen()) {
    QMetaObject::invokeMethod(this, &SourcePage::FitSettingsModal, Qt::QueuedConnection);
  }
  if (watched == settings_overlay_ && event->type() == QEvent::Resize) FitSettingsModal();
  if (watched == content_ && event->type() == QEvent::MouseButtonPress) {
    for (TileGrid* grid : {library_grid_, owned_grid_}) {
      if (grid == nullptr) continue;
      grid->clearSelection();
      grid->setCurrentIndex(QModelIndex());
    }
    // Each grid is only as tall as its tiles, so a drag-select may start anywhere on the page: in
    // the grid nearest the press, as if from the grid's own empty space.
    const auto* press = static_cast<QMouseEvent*>(event);
    dragging_grid_ = nullptr;
    int nearest = 0;
    for (TileGrid* grid : {library_grid_, owned_grid_}) {
      if (grid == nullptr || !grid->isVisible()) continue;
      const QRect area(grid->mapTo(content_, QPoint()), grid->size());
      const int y = press->position().toPoint().y();
      const int distance = y < area.top() ? area.top() - y : std::max(0, y - area.bottom());
      if (dragging_grid_ == nullptr || distance < nearest) {
        dragging_grid_ = grid;
        nearest = distance;
      }
    }
    if (press->button() == Qt::LeftButton && dragging_grid_ != nullptr) {
      dragging_grid_->BeginDragAt(
          dragging_grid_->viewport()->mapFrom(content_, press->position().toPoint()),
          press->modifiers());
    } else {
      dragging_grid_ = nullptr;
    }
  }
  if (watched == content_ && dragging_grid_ != nullptr) {
    if (event->type() == QEvent::MouseMove) {
      const auto* move = static_cast<QMouseEvent*>(event);
      dragging_grid_->MoveDragTo(
          dragging_grid_->viewport()->mapFrom(content_, move->position().toPoint()));
    } else if (event->type() == QEvent::MouseButtonRelease) {
      dragging_grid_->FinishDrag();
      dragging_grid_ = nullptr;
    }
  }
  return QWidget::eventFilter(watched, event);
}

bool SourcePage::HasImport() const {
  return !CopyFor(id_).import_button.isEmpty();
}

// Every page has a second section: what the account owns, and on Local the games removed from it;
// ones that can't list what the account owns say so. A launcher without an import is one app
// (AutoCAD, Revit): there's nothing more to list.
bool SourcePage::HasOwned() const {
  return !IsEmulator() && !IsModManager() && !(IsLauncher() && !HasImport());
}

bool SourcePage::ListsOwned() const {
  return IsStore() || id_ == "steam" || id_ == "office";
}

bool SourcePage::IsOwnGame(const GameSummary& game) const {
  return InSource(game, id_);
}

// No title: the sidebar already says which source this is. One row holds the
// status and every action.
QWidget* SourcePage::BuildTopRow() {
  tabs_ = new TabRow(this);
  tabs_->SetTabsVisible(false);

  status_line_ = new StatusLine(tabs_);
  status_line_->Label()->setObjectName("page_status");
  status_line_->setToolTip(CopyFor(id_).blurb);
  // The source's logo, as in the sidebar, leads the status.
  auto* heading = new QWidget(tabs_);
  auto* heading_layout = new QHBoxLayout(heading);
  heading_layout->setContentsMargins(0, 0, 0, 0);
  heading_layout->setSpacing(8);
  if (const QPixmap logo = SourceLogo(source_, 20, devicePixelRatioF()); !logo.isNull()) {
    auto* mark = new QLabel(heading);
    mark->setPixmap(logo);
    heading_layout->addWidget(mark);
  }
  heading_layout->addWidget(status_line_);
  tabs_->SetTrailing(heading);

  // Launchers: open it. Stores: sign out.
  banner_primary_ = new QPushButton(tabs_);
  banner_primary_->setVisible(false);
  connect(banner_primary_, &QPushButton::clicked, this, [this] {
    banner_primary_->setEnabled(false);
    if (IsEmulator()) {
      api::OpenEmulatorAsync(this, id_, [this](StoreActionResult result) {
        banner_primary_->setEnabled(true);
        if (!result.ok)
          setup_card_->ShowError("Could not open " + source_.name + ".", result.error);
      });
      return;
    }
    if (id_ == "steam") {
      api::OpenSteamAsync(this, [this](StoreActionResult result) {
        banner_primary_->setEnabled(true);
        if (!result.ok) setup_card_->ShowError("Could not open Steam.", result.error);
      });
      return;
    }
    if (IsLauncher()) {
      api::OpenLauncherAsync(this, id_, [this](StoreActionResult result) {
        banner_primary_->setEnabled(true);
        if (!result.ok) {
          setup_card_->ShowError("Could not open " + source_.name + ".", result.error);
        }
      });
      return;
    }
    api::SignOutStoreAsync(this, id_, [this](StoreActionResult result) {
      banner_primary_->setEnabled(true);
      if (!result.ok) {
        setup_card_->ShowError("Could not sign out", result.error);
        return;
      }
      RefreshStatus();
    });
  });
  tabs_->SetTrailing(banner_primary_);

  // Steam can't report the status back, so neither button shows one as current.
  if (id_ == "steam") {
    const auto status_button = [this](const QString& label, icons::Glyph glyph, icons::Role color,
                                      const std::string& status) {
      auto* button = new QPushButton(label, tabs_);
      icons::Follow(button, glyph, color);
      connect(button, &QPushButton::clicked, this, [this, button, status] {
        button->setEnabled(false);
        api::SetSteamStatusAsync(this, status, [this, button](StoreActionResult result) {
          button->setEnabled(true);
          if (!result.ok)
            notify::FailedRequest(this, "Could not set your Steam status", result.error);
        });
      });
      tabs_->SetTrailing(button);
      button->setVisible(false);  // once Steam is set up (ApplySteam)
      steam_buttons_.push_back(button);
    };
    status_button("Go online", icons::Glyph::Dot, &theme::Tokens::running, "online");
    status_button("Go invisible", icons::Glyph::EyeSlash, &theme::Tokens::text, "invisible");
  }

  import_button_ = new QPushButton(CopyFor(id_).import_button, tabs_);
  icons::Follow(import_button_,
                IsEmulator() || IsModManager() ? icons::Glyph::Plus : icons::Glyph::Refresh);
  // Stores and launchers show it once set up (ApplyStoreStatus/ApplyLauncher).
  import_button_->setVisible(HasImport() && !IsStore() && !IsLauncher());
  import_button_->setEnabled(!IsModManager());  // until its status says it's installed
  connect(import_button_, &QPushButton::clicked, this, [this] {
    if (IsModManager()) return AddToGame();
    IsEmulator() ? PickGames() : Import();
  });
  tabs_->SetTrailing(import_button_);
  // The ones the source's status decides on keep their place until it's in.
  const bool opens = IsEmulator() || IsLauncher() || id_ == "steam";
  banner_primary_->setText(opens ? "Open " + source_.name : QString("Sign out"));
  if ((opens && id_ != "office") || (IsStore() && id_ != "humble" && id_ != "free"))
    HoldPlace(banner_primary_);
  if (HasImport()) HoldPlace(import_button_);
  for (QPushButton* button : steam_buttons_) HoldPlace(button);

  settings_button_ = new IconButton(icons::Glyph::Settings, source_.name + " settings", tabs_);
  connect(settings_button_, &QToolButton::clicked, this, &SourcePage::OpenSettingsModal);
  tabs_->SetTrailing(settings_button_);
  // Local has no settings of its own, and nothing to remove; a mod manager has no settings.
  settings_button_->setVisible(id_ != "local" && !IsModManager());

  more_button_ = new IconButton(icons::Glyph::More, "More", tabs_);
  more_button_->setPopupMode(QToolButton::InstantPopup);
  auto* more_menu = new QMenu(more_button_);
  connect(more_menu, &QMenu::aboutToShow, this, [this, more_menu] { FillMoreMenu(more_menu); });
  more_button_->setMenu(more_menu);
  tabs_->SetTrailing(more_button_);
  more_button_->setVisible(id_ != "local");

  filter_ = new SearchField("Filter…", tabs_);
  connect(filter_, &QLineEdit::textChanged, this, &SourcePage::ApplyFilter);
  // Enter goes to the first game shown, where Enter again plays or installs it.
  connect(filter_, &QLineEdit::returnPressed, this, [this] {
    for (TileGrid* grid : {library_grid_, owned_grid_}) {
      if (grid == nullptr || !grid->isVisible()) continue;
      for (int row = 0; row < grid->model()->rowCount(); ++row) {
        if (grid->isRowHidden(row)) continue;
        const QModelIndex first = grid->model()->index(row, 0);
        grid->setFocus(Qt::OtherFocusReason);
        grid->selectionModel()->setCurrentIndex(first, QItemSelectionModel::ClearAndSelect);
        grid->scrollTo(first);
        return;
      }
    }
  });
  tabs_->SetSearch(filter_);
  return tabs_;
}

// A dialog over the page: the games underneath stay where they are.
void SourcePage::OpenSettingsModal() {
  if (settings_card_ == nullptr) {
    settings_card_ = new SourceSettingsCard(source_, this);
    connect(settings_card_, &SourceSettingsCard::OpenSettingsRequested, this,
            &SourcePage::OpenSettingsRequested);
    settings_card_->setMaximumWidth(560);
    settings_card_->SetClose("Close", [this] { CloseSettingsModal(); });
  } else {
    settings_card_->Refresh();
  }
  ShowModal(settings_card_);
}

void SourcePage::OpenCollectionsModal() {
  if (collections_card_ == nullptr) {
    collections_card_ = new ItchCollectionsCard(this);
    collections_card_->setMaximumWidth(560);
    connect(collections_card_, &ItchCollectionsCard::Changed, this, [this] { RefreshOwned(); });
    collections_card_->SetClose("Close", [this] { CloseSettingsModal(); });
  }
  collections_card_->Refresh();
  ShowModal(collections_card_);
}

void SourcePage::ShowModal(mira_gui::Card* card) {
  if (settings_overlay_ == nullptr) {
    // Over the whole window, as every card is, and gone with the page.
    settings_overlay_ = new ModalOverlay(window());
    connect(this, &QObject::destroyed, settings_overlay_, &QObject::deleteLater);
    settings_overlay_->installEventFilter(this);  // its size fits the card
    settings_overlay_->setFocusPolicy(Qt::StrongFocus);
    settings_overlay_->on_backdrop_clicked = [this] { CloseSettingsModal(); };
    auto* scroll = new QScrollArea(settings_overlay_);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    SetUpScrolling(scroll, settings_overlay_);  // set up after the page's, so it's asked first
    // Only the viewport: the card keeps its own background.
    SeeThrough(scroll, SeeThroughPart::Viewport);
    // Centered both ways; FitSettingsModal sizes it, and a card taller than the window scrolls.
    settings_scroll_ = scroll;
    auto* column = new QVBoxLayout(settings_overlay_);
    column->setContentsMargins(32, 32, 32, 32);
    column->addStretch(1);
    column->addWidget(scroll, 0, Qt::AlignHCenter);
    column->addStretch(1);
  }
  if (settings_scroll_->widget() != card) {
    if (QWidget* shown = settings_scroll_->takeWidget()) {
      shown->hide();
      shown->setParent(this);
    }
    settings_scroll_->setWidget(card);
    card->show();
    // Its rows arrive from mirad after it opens: the dialog follows its height.
    card->installEventFilter(this);
  }
  modal_card_ = card;
  settings_overlay_->CoverWindow(window());
  FitSettingsModal();
  settings_overlay_->show();
  settings_overlay_->raise();
  settings_overlay_->setFocus();
}

bool SourcePage::SettingsModalOpen() const {
  return settings_overlay_ != nullptr && settings_overlay_->isVisible();
}

void SourcePage::CloseSettingsModal() {
  if (!SettingsModalOpen()) return;
  if (modal_card_ == settings_card_ && settings_card_->IsDirty()) {
    notify::LeaveUnsaved(
        this, "This source's settings changed but aren't saved",
        [this] {
          connect(
              settings_card_, &SourceSettingsCard::SaveFinished, this,
              [this](bool ok) {
                if (ok) settings_overlay_->hide();
              },
              Qt::SingleShotConnection);
          settings_card_->Save();
        },
        [this] {
          settings_card_->Discard();
          settings_overlay_->hide();
        });
    return;
  }
  settings_overlay_->hide();
}

// The card at its natural size, 560 wide at most, shrunk to fit a small window.
void SourcePage::FitSettingsModal() {
  if (settings_scroll_ == nullptr || modal_card_ == nullptr) return;
  constexpr int kMargin = 32;
  const int width = std::min(560, std::max(280, settings_overlay_->width() - 2 * kMargin));
  modal_card_->setFixedWidth(width);
  const int wanted = modal_card_->heightForWidth(width) > 0 ? modal_card_->heightForWidth(width)
                                                            : modal_card_->sizeHint().height();
  settings_scroll_->setFixedWidth(width);
  settings_scroll_->setFixedHeight(
      std::min(wanted, std::max(120, settings_overlay_->height() - 2 * kMargin)));
}

void SourcePage::hideEvent(QHideEvent* event) {
  QWidget::hideEvent(event);
  if (settings_overlay_ != nullptr) settings_overlay_->hide();  // it isn't the page's child
}

void SourcePage::FillMoreMenu(QMenu* menu) {
  menu->clear();
  if (IsStore() && tool_installed_) {
    const auto versioned = [](const QString& name, const std::string& version) {
      return version.empty() ? name : name + " (" + QString::fromStdString(version) + ")";
    };
    QString text = "Update " + versioned(CopyFor(id_).tool, tool_version_);
    if (!helper_name_.empty()) {
      const QString helper = QString::fromStdString(helper_name_);
      text += helper_installed_ ? " and " + versioned(helper, helper_version_)
                                : " and download " + helper;
    }
    QAction* update =
        menu->addAction(icons::For(icons::Glyph::Download), text, this, &SourcePage::UpdateTool);
    update->setEnabled(!tool_updating_);
    update->setToolTip("Download the latest release of " + ToolNames() + " again.");
  }
  if (IsLauncher() || IsStore()) {
    menu->addAction("View setup log", this, [this] {
      LogWindow::Open(this, "setup:" + source_.id, source_.name + " setup");
    });
  }
  if (IsEmulator()) {
    if (emulator_.installed && !emulator_.version.empty()) {
      menu->addAction(
          icons::For(icons::Glyph::Download),
          "Update " + source_.name + " (" + QString::fromStdString(emulator_.version) + ")", this,
          [this] {
            api::InstallEmulatorAsync(this, id_, [this](StoreActionResult result) {
              if (!result.ok)
                setup_card_->ShowError("Could not update " + source_.name + ".", result.error);
              RefreshStatus();
            });
          });
    }
    menu->addAction(icons::For(icons::Glyph::Home), "Open games folder", this,
                    [this] { actions::OpenFolder(this, emulator_.rom_dir); });
    menu->addAction(icons::For(icons::Glyph::Refresh), "Look for new games", this,
                    &SourcePage::Import);
  }
  if (IsModManager() && manager_.installed) {
    menu->addAction(
        icons::For(icons::Glyph::Download),
        "Update " + source_.name + " (" + QString::fromStdString(manager_.version) + ")", this,
        [this] {
          api::InstallModManagerAsync(this, id_, [this](StoreActionResult result) {
            if (!result.ok)
              setup_card_->ShowError("Could not update " + source_.name + ".", result.error);
            RefreshStatus();
          });
        });
  }
  if (IsLauncher() && launcher_installed_ && !launcher_game_id_.empty()) {
    const std::string game_id = launcher_game_id_;
    menu->addAction(icons::For(icons::Glyph::Home), "Open prefix folder", this,
                    [this] { actions::OpenFolder(this, launcher_prefix_); });
    menu->addAction(icons::For(icons::Glyph::Wrench), "Winetricks…", this,
                    [this, game_id] { actions::RunWinetricks(this, game_id, source_.name); });
    menu->addAction("Run a program in its prefix…", this, [this, game_id] {
      actions::RunInPrefix(this, game_id, launcher_prefix_ + "/drive_c", source_.name);
    });
    menu->addAction("View launcher log", this,
                    [this, game_id] { actions::ViewLog(this, game_id, source_.name); });
  }

  // What removing does differs per kind; RemoveSource spells it out before anything happens.
  const bool removable = library_count_ > 0 || (IsStore()      ? tool_installed_ || authenticated_
                                                : IsLauncher() ? launcher_installed_
                                                               : true);
  if (removable) {
    if (!menu->isEmpty()) menu->addSeparator();
    const QString label = (IsLauncher() ? "Uninstall " : "Remove ") + source_.name + "…";
    menu->addAction(icons::For(icons::Glyph::Trash, theme::Current().error), label, this,
                    [this] { RemoveSource(this, source_, [this] { emit Removed(); }); });
  }
  if (menu->isEmpty()) menu->addAction("Nothing to manage until it's set up")->setEnabled(false);
}

QString SourcePage::ToolNames() const {
  const QString tool = CopyFor(id_).tool;
  return helper_name_.empty() ? tool : tool + " and " + QString::fromStdString(helper_name_);
}

void SourcePage::UpdateTool() {
  tool_updating_ = true;
  UpdateStatusLine();
  api::SetupStoreToolAsync(this, id_, [this](StoreActionResult result) {
    tool_updating_ = false;  // the reply comes when the job has ended
    if (result.ok) return RefreshStatus();
    UpdateStatusLine();
    setup_card_->ShowError("Could not update " + ToolNames() + ".", result.error);
  });
}

// An emulator's empty library: where its games go in.
QWidget* SourcePage::BuildDropZone(QWidget* parent) {
  drop_zone_ = new QFrame(parent);
  drop_zone_->setObjectName("drop_zone");
  drop_zone_->setVisible(false);
  drop_zone_->setMinimumHeight(300);
  auto* layout = new QVBoxLayout(drop_zone_);
  layout->setContentsMargins(24, 28, 24, 28);
  layout->addStretch(1);
  layout->setSpacing(8);
  auto* logo = new QLabel(drop_zone_);
  logo->setPixmap(SourceLogo(source_, 48, devicePixelRatioF()));
  layout->addWidget(logo, 0, Qt::AlignHCenter);
  auto* title = new QLabel("Drop " + PlaysText(source_) + " games here", drop_zone_);
  SetTextStyle(title, text::kHeading);
  title->setAlignment(Qt::AlignCenter);
  title->setWordWrap(true);
  layout->addWidget(title);
  auto* line = MakeLabel(
      drop_zone_, "Or add them from a folder. Games you put in its games folder show up too.",
      text::kDetail);
  line->setAlignment(Qt::AlignCenter);
  layout->addWidget(line);
  auto* buttons = new QHBoxLayout();
  buttons->setSpacing(8);
  buttons->addStretch(1);
  auto* add = new Button("Add games…", ButtonKind::Primary, drop_zone_);
  add->setDefault(true);
  connect(add, &QPushButton::clicked, this, &SourcePage::PickGames);
  auto* folder = new QPushButton("Open games folder", drop_zone_);
  connect(folder, &QPushButton::clicked, this,
          [this] { actions::OpenFolder(this, emulator_.rom_dir); });
  buttons->addWidget(add);
  buttons->addWidget(folder);
  buttons->addStretch(1);
  layout->addSpacing(4);
  layout->addLayout(buttons);
  layout->addStretch(1);
  return drop_zone_;
}

QWidget* SourcePage::BuildLibrarySection() {
  auto* section = new QWidget(this);
  library_section_ = section;
  auto* layout = new QVBoxLayout(section);
  layout->setContentsMargins(0, 0, 0, 0);
  layout->setSpacing(8);

  auto* header = new QHBoxLayout();
  library_heading_ = new QLabel("In your library", section);
  SetTextStyle(library_heading_, text::kHeading);
  header->addWidget(library_heading_);
  header->addStretch(1);
  import_result_ = MakeLabel(section, QString(), text::kDetail);
  import_result_->setWordWrap(false);
  import_result_->setVisible(false);
  header->addWidget(import_result_);
  layout->addLayout(header);

  library_empty_ = MakeLabel(section, QString(), text::kDetail);
  layout->addWidget(library_empty_);
  no_match_ = MakeLabel(section, QString(), text::kDetail);
  no_match_->hide();
  layout->addWidget(no_match_);
  if (IsEmulator()) layout->addWidget(BuildDropZone(section));

  library_grid_ = new TileGrid(tile_, artwork_, section);
  static_cast<GameTileDelegate*>(library_grid_->itemDelegate())->SetShowSource(false);
  library_grid_->setModel(games_);
  library_grid_->installEventFilter(this);  // Enter plays
  library_grid_->setContextMenuPolicy(Qt::CustomContextMenu);
  connect(library_grid_, &QWidget::customContextMenuRequested, this,
          [this](const QPoint& pos) { ShowLibraryMenu(library_grid_, pos); });
  connect(library_grid_, &QAbstractItemView::doubleClicked, this, [this](const QModelIndex& index) {
    emit PlayRequested(index.data(GameTileDelegate::IdRole).toString());
  });
  library_grid_->on_hover = [this](const QModelIndex& index) {
    ShowHoverCard(library_grid_, index);
  };
  library_grid_->on_ctrl_wheel = [this](int steps) { emit ZoomRequested(steps); };
  layout->addWidget(library_grid_);
  return section;
}

QWidget* SourcePage::BuildOutsideSection() {
  outside_section_ = new QWidget(this);
  outside_section_->setVisible(false);
  auto* layout = new QVBoxLayout(outside_section_);
  layout->setContentsMargins(0, 0, 0, 0);
  layout->setSpacing(8);
  auto* header = new QHBoxLayout();
  header->setSpacing(8);
  auto* heading = new QLabel("Outside your filters", outside_section_);
  SetTextStyle(heading, text::kHeading);
  header->addWidget(heading, 0, Qt::AlignBaseline);
  outside_count_ = MakeLabel(outside_section_, QString(), text::kDetail, /*wrap=*/false);
  header->addWidget(outside_count_, 0, Qt::AlignBaseline);
  header->addStretch(1);
  layout->addLayout(header);

  outside_library_grid_ = new TileGrid(tile_, artwork_, outside_section_);
  static_cast<GameTileDelegate*>(outside_library_grid_->itemDelegate())->SetShowSource(false);
  outside_library_grid_->setModel(outside_games_);
  outside_library_grid_->setContextMenuPolicy(Qt::CustomContextMenu);
  connect(outside_library_grid_, &QWidget::customContextMenuRequested, this,
          [this](const QPoint& pos) { ShowLibraryMenu(outside_library_grid_, pos); });
  connect(outside_library_grid_, &QAbstractItemView::doubleClicked, this,
          [this](const QModelIndex& index) {
            emit PlayRequested(index.data(GameTileDelegate::IdRole).toString());
          });
  outside_library_grid_->on_hover = [this](const QModelIndex& index) {
    ShowHoverCard(outside_library_grid_, index);
  };
  outside_library_grid_->on_ctrl_wheel = [this](int steps) { emit ZoomRequested(steps); };
  layout->addWidget(outside_library_grid_);
  OnRowsChanged(outside_games_, this, [this] { UpdateOutside(); });
  // Shown only while the filters hide every match, so the main results changing counts too.
  OnRowsChanged(games_, this, [this] { UpdateOutside(); });

  if (owned_grid_ != nullptr) {
    outside_owned_grid_ = new TileGrid(tile_, artwork_, outside_section_);
    static_cast<GameTileDelegate*>(outside_owned_grid_->itemDelegate())->SetShowSource(false);
    outside_owned_grid_->setModel(owned_model_);
    outside_owned_grid_->on_hover = [this](const QModelIndex& index) {
      ShowHoverCard(outside_owned_grid_, index);
    };
    outside_owned_grid_->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(outside_owned_grid_, &QWidget::customContextMenuRequested, this,
            [this](const QPoint& pos) { ShowOwnedMenu(outside_owned_grid_, pos); });
    outside_owned_grid_->on_action = owned_grid_->on_action;
    connect(
        outside_owned_grid_, &QAbstractItemView::doubleClicked, this,
        [this](const QModelIndex& index) {
          if (index.data(GameTileDelegate::ActionEnabledRole).toBool() && owned_grid_->on_action)
            owned_grid_->on_action(index);
        });
    outside_owned_grid_->on_ctrl_wheel = [this](int steps) { emit ZoomRequested(steps); };
    layout->addWidget(outside_owned_grid_);
  }
  return outside_section_;
}

void SourcePage::UpdateOutside() {
  // A filter that hides every game in the library says so, where the tiles would be.
  if (no_match_ != nullptr) {
    const QString search = filter_->text().trimmed();
    no_match_->setVisible(library_count_ > 0 && games_->rowCount() == 0 && !search.isEmpty());
    no_match_->setText(NoMatchText(CopyFor(id_).item + "s", search));
  }
  if (outside_section_ == nullptr) return;
  const int games = outside_games_->rowCount();
  outside_library_grid_->setVisible(games > 0);
  outside_library_grid_->FitHeight();
  int titles = 0;
  if (outside_owned_grid_ != nullptr) {
    titles = outside_owned_grid_->VisibleCount();
    outside_owned_grid_->setVisible(titles > 0);
    outside_owned_grid_->FitHeight();
  }
  outside_count_->setText(QString::number(games + titles));
  // Only when the filters leave nothing: a search that finds something here needs no fallback.
  const int matches =
      games_->rowCount() + (owned_grid_ != nullptr && owned_section_->isVisibleTo(this)
                                ? owned_grid_->VisibleCount()
                                : 0);
  outside_section_->setVisible(games + titles > 0 && matches == 0);
}

void SourcePage::FocusFilter() {
  tabs_->OpenSearch();  // a narrow window shows only its button
  filter_->setFocus(Qt::ShortcutFocusReason);
  filter_->selectAll();
}

bool SourcePage::ClearFilter() {
  if (filter_->text().isEmpty()) return false;
  filter_->clear();
  return true;
}

QWidget* SourcePage::BuildOwnedSection() {
  owned_section_ = new QWidget(this);
  owned_available_ = id_ == "steam" || id_ == "local" || !ListsOwned();
  auto* layout = new QVBoxLayout(owned_section_);
  layout->setContentsMargins(0, 0, 0, 0);
  layout->setSpacing(8);

  auto* header = new QHBoxLayout();
  header->setSpacing(8);
  owned_heading_ = new QLabel(id_ == "humble"  ? QString("Your purchases")
                              : id_ == "local" ? QString("Removed")
                              : IsLauncher()   ? "More " + CopyFor(id_).item + "s"
                                               : QString("Not installed"),
                              owned_section_);
  SetTextStyle(owned_heading_, text::kHeading);
  header->addWidget(owned_heading_, 0, Qt::AlignBaseline);
  owned_count_ = MakeLabel(owned_section_, QString(), text::kDetail, /*wrap=*/false);
  header->addWidget(owned_count_, 0, Qt::AlignBaseline);
  header->addStretch(1);
  clear_filters_ = new Button("Clear filters", ButtonKind::Link, owned_section_);
  KeepSpaceWhenHidden(clear_filters_);
  clear_filters_->setVisible(false);
  header->addWidget(clear_filters_);
  owned_refresh_ = new QPushButton("Refresh", owned_section_);
  owned_refresh_->setToolTip("Ask " + source_.name + " again now");
  icons::Follow(owned_refresh_, icons::Glyph::Refresh);
  connect(owned_refresh_, &QPushButton::clicked, this, [this] { RefreshOwned(/*fresh=*/true); });
  if (id_ == "itch") {
    auto* collections = new QPushButton("Manage collections…", owned_section_);
    collections->setToolTip(
        "Show games from itch.io collections here. Add your own or any collection by link.");
    connect(collections, &QPushButton::clicked, this, &SourcePage::OpenCollectionsModal);
    header->addWidget(collections);
  }
  header->addWidget(owned_refresh_);
  layout->addLayout(header);

  // Always there, so nothing below moves when it starts or stops.
  owned_rail_ = new ProgressRail(owned_section_);
  owned_rail_->setFixedHeight(3);
  KeepSpaceWhenHidden(owned_rail_);
  owned_rail_->SetProgress(0);
  owned_rail_->setVisible(false);
  layout->addWidget(owned_rail_);

  if (id_ == "steam" || (IsStore() && id_ != "humble")) {
    chips_ = new RatingChips(owned_section_);
    chips_->setVisible(false);
    connect(chips_, &RatingChips::Changed, this, &SourcePage::ApplyFilter);
    connect(chips_, &RatingChips::CategoriesChanged, this, [this] { ShowOwned(owned_result_); });
    connect(clear_filters_, &QPushButton::clicked, chips_, &RatingChips::Clear);
    layout->addWidget(chips_);
  }

  owned_skeleton_ = new QWidget(owned_section_);
  auto* skeleton = new QHBoxLayout(owned_skeleton_);
  skeleton->setContentsMargins(0, 0, 0, 0);
  skeleton->setSpacing(theme::Current().tile_spacing);
  for (int i = 0; i < 3; ++i) {
    auto* tile = new QWidget(owned_skeleton_);
    tile->setObjectName("tile_skeleton");
    tile->setAttribute(Qt::WA_StyledBackground);
    tile->setFixedSize(tile_);
    skeleton->addWidget(tile);
  }
  skeleton->addStretch(1);
  owned_skeleton_->setVisible(false);
  layout->addWidget(owned_skeleton_);

  owned_note_ = MakeLabel(owned_section_, QString(), text::kDetail);
  owned_note_->setVisible(false);
  layout->addWidget(owned_note_);
  if (id_ == "steam") {
    steam_settings_ = new QPushButton("Open Steam settings", owned_section_);
    steam_settings_->setVisible(false);
    connect(steam_settings_, &QPushButton::clicked, this,
            [this] { emit OpenSettingsRequested(steam_setting_); });
    layout->addWidget(steam_settings_, 0, Qt::AlignLeft);
  }
  if (id_ != "humble" && id_ != "local") {
    art_key_ = new QPushButton("Add a SteamGridDB key for covers", owned_section_);
    icons::Follow(art_key_, icons::Glyph::Image);
    art_key_->setVisible(false);
    connect(art_key_, &QPushButton::clicked, this,
            [this] { emit OpenSettingsRequested(art_key_setting_); });
    layout->addWidget(art_key_, 0, Qt::AlignLeft);
  }

  if (id_ == "local") {
    owned_refresh_->setVisible(false);  // follows the library's events
  } else if (!ListsOwned()) {
    owned_refresh_->setVisible(false);
    if (art_key_ != nullptr) art_key_->setVisible(false);
    // A launcher's note follows whether it's installed (UpdateStatusLine).
    if (!IsLauncher()) {
      ShowLine(owned_note_,
               source_.name +
                   " doesn't list games you own. What it installs shows up in your library above.",
               text::kDetail);
    }
  }

  owned_grid_ = new TileGrid(tile_, artwork_, owned_section_);
  // The page already says which source these are from.
  static_cast<GameTileDelegate*>(owned_grid_->itemDelegate())->SetShowSource(false);
  owned_grid_->setModel(owned_model_);
  owned_grid_->installEventFilter(this);  // Enter installs
  owned_grid_->on_hover = [this](const QModelIndex& index) { ShowHoverCard(owned_grid_, index); };
  owned_grid_->setContextMenuPolicy(Qt::CustomContextMenu);
  connect(owned_grid_, &QWidget::customContextMenuRequested, this, [this](const QPoint& pos) {
    if (id_ == "local") {
      ShowRemovedMenu(pos);
    } else {
      ShowOwnedMenu(owned_grid_, pos);
    }
  });
  owned_grid_->on_ctrl_wheel = [this](int steps) { emit ZoomRequested(steps); };
  owned_grid_->on_action = [this](const QModelIndex& index) {
    const QString ref = index.data(GameTileDelegate::IdRole).toString();
    if (id_ == "local") {
      const auto removed = removed_.constFind(ref);
      if (removed == removed_.constEnd()) return;
      if (!removed->install_path.empty())
        return actions::AddBackRemovedGame(this, *removed, [this] { removed_games_->Refresh(); });
      if (CanDownloadAgain(*removed)) return DownloadAgain(*removed);
      // Its files are gone: picked again, wherever they are now.
      return cards::Show(this, new AddGamesCard());
    }
    if (id_ != "humble") {
      StartInstall(ref, /*update=*/false);
      return;
    }
    if (humble_paths_.contains(ref)) {
      auto* card = new AddGamesCard();
      cards::Show(this, card);
      card->OpenPath(humble_paths_.value(ref), index.data(GameTileDelegate::NameRole).toString());
      return;
    }
    owned_state_.insert(ref, "Downloading…");
    RebuildOwnedTiles();
    api::DownloadHumbleBundleAsync(this, ref.toStdString(), [this, ref](HumbleDownloadResult r) {
      if (r.ok) {
        owned_state_.remove(ref);
        humble_paths_.insert(ref, QString::fromStdString(r.path));
      } else if (r.error.code == mira::codes::kNothingToDownload) {
        owned_state_.insert(ref, "Nothing to download");  // e.g. only a Steam key
      } else {
        owned_state_.remove(ref);
        ShowError(owned_note_, "The download failed", r.error);
      }
      RebuildOwnedTiles();
    });
  };
  // Double-click does what the tile's button does, while it's clickable.
  connect(owned_grid_, &QAbstractItemView::doubleClicked, this, [this](const QModelIndex& index) {
    if (index.data(GameTileDelegate::ActionEnabledRole).toBool() && owned_grid_->on_action)
      owned_grid_->on_action(index);
  });
  layout->addWidget(owned_grid_);
  // Takes any height the section is given while the grid resizes, which otherwise spread the chips'
  // rows apart.
  layout->addStretch(1);
  return owned_section_;
}

void SourcePage::LibraryUpdated() {
  // A game installed or removed outside a download Mira follows (Steam's own dialog, an import):
  // the not-installed list asks again, so it stops or starts listing it.
  std::set<std::string> own;
  for (const GameSummary& game : library_->Games())
    if (IsOwnGame(game)) own.insert(game.id);
  if (own != own_ids_ && owned_section_ != nullptr && !owned_result_.titles.empty()) RefreshOwned();
  own_ids_ = std::move(own);
  library_count_ =
      static_cast<int>(std::ranges::count_if(library_->Games(), [this](const GameSummary& game) {
        return IsOwnGame(game) && library_->Shown(game);
      }));
  if (library_heading_ != nullptr)
    library_heading_->setText(
        CountedHeading(IsModManager() ? "Games with " + source_.name : QString("In your library"),
                       library_count_));
  UpdateStatusLine();
  if (library_grid_ != nullptr) library_grid_->FitHeight();
}

TileRow SourcePage::Row() const {
  if (PickerOpen()) return picker_->Row();
  if (library_grid_ != nullptr && library_grid_->isVisible()) return library_grid_->Row();
  if (owned_grid_ != nullptr && owned_grid_->isVisible()) return owned_grid_->Row();
  return {};
}

void SourcePage::SetTileWidth(int width) {
  const QSize tile(width, width * 3 / 2);
  if (tile == tile_) return;
  tile_ = tile;
  if (picker_ != nullptr) picker_->SetTileWidth(width);
  zoom_settle_->Step(GameTileDelegate::CoverWidth(width));
  // The library grid's delegate draws its covers at its own size.
  if (library_grid_ != nullptr) library_grid_->SetTileSize(tile_);
  // Bundles' placeholder covers are made again at the new size once the zoom settles.
  if (owned_grid_ != nullptr) owned_grid_->SetTileSize(tile_);
  for (TileGrid* grid : {outside_library_grid_, outside_owned_grid_})
    if (grid != nullptr) grid->SetTileSize(tile_);
  if (owned_skeleton_ != nullptr) {
    for (QWidget* placeholder : owned_skeleton_->findChildren<QWidget*>("tile_skeleton"))
      placeholder->setFixedSize(tile_);
  }
  // So the chips and the owned titles move with the library's covers in the same frame.
  SettleLayout(content_);
}

void SourcePage::ZoomTowards(int width) {
  const QSize tile(width, width * 3 / 2);
  zoom_settle_->Prefetched(GameTileDelegate::CoverWidth(width));
  for (TileGrid* grid : {library_grid_, owned_grid_, outside_library_grid_, outside_owned_grid_}) {
    if (grid == nullptr) continue;
    GameTileDelegate::PrefetchShown(grid, artwork_, tile);
    grid->ZoomTowards(tile);
  }
}

void SourcePage::UpdateCover(const QString& id) {
  // The library grid's own tiles repaint from the shared model. Local's removed games are keyed by
  // their own ids, a not-installed title's cover by "<source>-<ref>".
  if (owned_grid_ == nullptr || id_ == "humble") return;
  if (id_ == "local") {
    if (removed_.contains(id)) owned_grid_->viewport()->update();
    return;
  }
  const QString prefix = source_.id + "-";
  if (!id.startsWith(prefix)) return;
  const QString ref = id.mid(prefix.size());
  owned_grid_->viewport()->update();
  // Its details came with its first cover, so its tier, reviews and tags may be new. Asked once:
  // most titles have none of them, and a zoom redraws every cover.
  if (tiers_.contains(ref) && tags_.contains(ref) && reviews_.contains(ref)) return;
  if (details_asked_.contains(ref)) return;
  details_asked_.insert(ref);
  api::GetTitleMetadataAsync(this, id_, ref.toStdString(), [this, ref](GameMetadataResult result) {
    if (!result.ok) {
      details_asked_.remove(ref);
      return;
    }
    const GameMetadata& metadata = result.metadata;
    bool news = false;
    if (!metadata.steam_tags.empty() && !tags_.contains(ref)) {
      tags_.insert(ref, ToQStringList(metadata.steam_tags));
      news = true;
    }
    if (!metadata.protondb_tier.empty() && !tiers_.contains(ref)) {
      tiers_.insert(ref, QString::fromStdString(metadata.protondb_tier));
      news = true;
    }
    if (!metadata.review_summary.empty() && !reviews_.contains(ref)) {
      reviews_.insert(ref, QString::fromStdString(metadata.review_summary));
      news = true;
    }
    if (metadata.review_percent >= 0 && !review_percents_.contains(ref)) {
      review_percents_.insert(ref, metadata.review_percent);
      news = true;
    }
    if (news) RebuildOwnedTiles();
  });
}

void SourcePage::PollSteamLater() {
  if (std::exchange(steam_poll_, true)) return;  // one at a time, however many replies come in
  QTimer::singleShot(5000, this, [this] {
    steam_poll_ = false;
    if (isVisible()) RefreshStatus();  // showEvent looks again when it's shown
  });
}

void SourcePage::showEvent(QShowEvent* event) {
  QWidget::showEvent(event);
  if (id_ == "steam" && steam_ && !(steam_->installed && !steam_->accounts.empty()))
    RefreshStatus();
}

void SourcePage::RefreshStatus() {
  const auto request = status_request_.Next();  // an older reply may predate a sign-out or install
  if (id_ == "free") {
    // Nothing to set up or sign in to.
    StoreStatusResult ready;
    ready.ok = true;
    ready.tool_installed = true;
    ready.authenticated = true;
    ApplyStoreStatus(ready);
  } else if (IsStore()) {
    api::GetStoreStatusAsync(this, id_, [this, request](StoreStatusResult s) {
      if (request.Current()) ApplyStoreStatus(s);
    });
  } else if (IsLauncher()) {
    api::GetLaunchersAsync(this, [this, request](LaunchersResult result) {
      if (!request.Current()) return;
      if (!result.ok) {
        setup_card_->ShowError("Could not ask mirad about " + source_.name + ".", result.error);
        return;
      }
      for (const LauncherInfo& launcher : result.launchers) {
        if (launcher.id == id_) ApplyLauncher(launcher);
      }
    });
  } else if (IsEmulator()) {
    api::GetEmulatorsAsync(this, [this, request](EmulatorsResult result) {
      if (!request.Current()) return;
      if (!result.ok) {
        setup_card_->ShowError("Could not ask mirad about " + source_.name + ".", result.error);
        return;
      }
      for (const EmulatorInfo& emulator : result.emulators) {
        if (emulator.id == id_) ApplyEmulator(emulator);
      }
    });
  } else if (id_ == "steam") {
    api::GetSteamAccountsAsync(this, [this, request](SteamAccountsResult result) {
      if (!request.Current()) return;
      if (!result.ok) {
        setup_card_->ShowError("Could not ask mirad about Steam.", result.error);
        steam_unasked_ = true;
        return PollSteamLater();  // mirad restarting, say: asked again
      }
      if (std::exchange(steam_unasked_, false)) setup_card_->ClearError();
      ApplySteam(result);
    });
  } else if (IsModManager()) {
    api::GetModManagersAsync(this, [this, request](ModManagersResult result) {
      if (!request.Current()) return;
      manager_unknown_ = !result.ok;
      if (!result.ok) {
        UpdateStatusLine();
        return setup_card_->ShowError("Could not ask mirad about " + source_.name + ".",
                                      result.error);
      }
      for (const ModManagerInfo& manager : result.managers) {
        if (manager.id == id_) manager_ = manager;
      }
      import_button_->setEnabled(manager_.installed);
      UpdateStatusLine();
    });
  } else {
    UpdateStatusLine();
  }
}

// Picks the Windows games to add the mod manager to, in the page's place; the ones it's on
// already are the page's own tiles.
void SourcePage::AddToGame() {
  std::vector<const GameSummary*> games;
  for (const GameSummary& game : library_->Games()) {
    if (game.platform == "windows" && !IsOwnGame(game)) games.push_back(&game);
  }
  if (games.empty()) {
    notify::Info(this, "No Windows games to add it to",
                 library_count_ > 0
                     ? source_.name + " is on every Windows game in your library."
                     : source_.name + " runs in a Windows game's prefix. Add one first.");
    return;
  }
  picker_->SetTileWidth(tile_.width());
  picker_->SetShowingHidden(library_->ShowingHidden());
  picker_->Open(games);
  stack_->setCurrentWidget(picker_);
  emit PickerToggled();
}

bool SourcePage::PickerOpen() const {
  return picker_ != nullptr && stack_->currentWidget() == picker_;
}

void SourcePage::ClosePicker() {
  if (!PickerOpen()) return;
  stack_->setCurrentIndex(0);
  picker_->Clear();
  emit PickerToggled();
}

// Each readies the game's prefix first, which can take minutes.
void SourcePage::AddToGames(const std::vector<std::string>& ids) {
  if (ids.empty()) return;
  const auto name_of = [this](const std::string& id) {
    const GameSummary* game = library_->Find(id);
    return game != nullptr ? QString::fromStdString(game->name) : QString::fromStdString(id);
  };
  const QString what = ids.size() == 1 ? name_of(ids.front()) + "'s prefix"
                                       : QString("%1 games' prefixes").arg(ids.size());
  adding_ += static_cast<int>(ids.size());
  import_button_->setEnabled(false);
  ShowLine(import_result_, "Getting " + what + " ready for " + source_.name + "…", text::kDetail);
  auto failed = std::make_shared<std::vector<std::pair<QString, ApiError>>>();
  auto left = std::make_shared<int>(static_cast<int>(ids.size()));
  const int count = static_cast<int>(ids.size());
  for (const std::string& id : ids) {
    const QString name = name_of(id);
    api::AddModManagerToGameAsync(
        this, id_, id, [this, name, failed, left, count](StoreActionResult result) {
          --adding_;
          if (!result.ok) failed->emplace_back(name, result.error);
          if (--*left > 0) return;
          import_button_->setEnabled(manager_.installed && adding_ == 0);
          if (!failed->empty()) {
            const auto& [first, error] = failed->front();
            const size_t more = failed->size() - 1;
            const QString others =
                more == 0 ? QString()
                          : " and " + Counted(static_cast<qsizetype>(more), "other game");
            return ShowError(import_result_, "Could not add it to " + first + others + ".", error);
          }
          ShowLine(import_result_,
                   count == 1
                       ? "Added. Open it from the game's page."
                       : QString("Added to %1 games. Open it from a game's page.").arg(count),
                   text::kDetail);
        });
  }
}

void SourcePage::HoldPlace(QWidget* button) {
  QSizePolicy policy = button->sizePolicy();
  policy.setRetainSizeWhenHidden(true);
  button->setSizePolicy(policy);
  held_places_.push_back(button);
}

void SourcePage::DropPlaces() {
  for (QWidget* button : std::exchange(held_places_, {})) {
    QSizePolicy policy = button->sizePolicy();
    policy.setRetainSizeWhenHidden(false);
    button->setSizePolicy(policy);
  }
}

void SourcePage::ApplyEmulator(const EmulatorInfo& emulator) {
  DropPlaces();
  emulator_ = emulator;
  setup_card_->ShowEmulator(emulator);
  banner_primary_->setVisible(emulator.installed);
  UpdateStatusLine();
}

void SourcePage::PickGames() {
  std::vector<std::string> paths;
  if (emulator_.folder_games) {
    const QString dir = QFileDialog::getExistingDirectory(this, "Add a " + source_.name + " game");
    if (!dir.isEmpty()) paths.push_back(dir.toStdString());
  } else {
    QStringList patterns;
    for (const std::string& ext : emulator_.extensions) {
      patterns << "*" + QString::fromStdString(ext) << "*" + QString::fromStdString(ext).toUpper();
    }
    const QStringList files = QFileDialog::getOpenFileNames(
        this, "Add " + source_.name + " games", QString(),
        QString("%1 games (%2);;All files (*)").arg(PlaysText(source_), patterns.join(' ')));
    for (const QString& file : files) paths.push_back(file.toStdString());
  }
  if (!paths.empty()) AddGames(paths);
}

void SourcePage::AddGames(const std::vector<std::string>& paths) {
  import_button_->setEnabled(false);
  import_result_->setVisible(false);
  api::AddEmulatorFilesAsync(this, id_, paths, [this](StoreImportResult result) {
    import_button_->setEnabled(true);
    if (!result.ok) return ShowError(import_result_, "Could not add those games", result.error);
    ShowLine(import_result_, ImportOutcome(result.added, result.updated, "game"), text::kDetail);
    if (result.added > 0 || result.updated > 0) emit LibraryChanged();
    for (const StartChoice& choice : result.choose) AskStartFile(choice);
  });
}

void SourcePage::AskStartFile(const StartChoice& choice) {
  auto* dialog = new PopupDialog(this, Tone::Info,
                                 "Which file starts " + QString::fromStdString(choice.name) + "?");
  dialog->SetMessage(
      "Its folder has more than one program. You can change it later in the game's settings.");
  auto* files = new FlatCombo(dialog);
  for (const std::string& file : choice.files) files->addItem(QString::fromStdString(file));
  dialog->AddWidget(files);
  dialog->AddButton("Use this file", true, true);
  // Mira already starts it with the first.
  dialog->Ask([this, id = choice.id, files](int answer) {
    if (answer != QDialog::Accepted || files->currentIndex() <= 0) return;
    GamePatch patch;
    patch.exe_path = files->currentText().toStdString();
    api::PatchGameAsync(this, id, patch, [this](PatchGameResult result) {
      if (!result.ok)
        notify::FailedRequest(this, "Could not change which file starts it", result.error);
    });
  });
}

void SourcePage::ApplyStoreStatus(const StoreStatusResult& status) {
  if (!status.ok) {
    setup_card_->ShowError("Could not ask mirad about " + source_.name + ".", status.error);
    return;
  }
  DropPlaces();
  const bool was_authenticated = authenticated_;
  tool_installed_ = status.tool_installed;
  tool_version_ = status.tool_version;
  helper_name_ = status.helper_name;
  helper_installed_ = status.helper_installed;
  helper_version_ = status.helper_version;
  authenticated_ = status.authenticated;
  account_ = status.account;
  setup_card_->ShowStore(tool_installed_, authenticated_);

  banner_primary_->setVisible(authenticated_ && id_ != "humble" && id_ != "free");
  if (import_button_ != nullptr) import_button_->setVisible(tool_installed_ && HasImport());
  owned_available_ = tool_installed_ && authenticated_;
  if (owned_section_ != nullptr && !owned_available_) {
    owned_refresh_->setEnabled(false);
    // Whatever was listed before signing out isn't this account's to install.
    owned_.clear();
    RebuildOwnedTiles();
    ShowLine(owned_note_, "Sign in to " + source_.name + " to see the games you own.",
             text::kDetail);
  } else if (owned_section_ != nullptr) {
    owned_refresh_->setEnabled(!owned_loading_);
  }
  // Listed at once for a store already signed in; Humble and a new sign-in wait for the status.
  const bool listed_at_open = id_ != "humble" && !status_known_;
  if (owned_section_ != nullptr && authenticated_ && (!was_authenticated && !listed_at_open))
    RefreshOwned();
  const bool held = !status_known_ && owned_loaded_ && !owned_result_.ok;
  status_known_ = true;
  if (held && owned_available_) ShowOwned(owned_result_);
  UpdateStatusLine();
}

void SourcePage::ApplyLauncher(const LauncherInfo& launcher) {
  DropPlaces();
  const bool was_installed = launcher_installed_;
  launcher_installed_ = launcher.installed;
  launcher_installing_ = launcher.install_state == "running";
  launcher_game_id_ = launcher.game_id;
  launcher_prefix_ = launcher.prefix;
  // Its runner row only works once there's a prefix.
  if (launcher_installed_ != was_installed && settings_card_ != nullptr) settings_card_->Refresh();
  setup_card_->ShowLauncher(launcher, launcher_installing_);
  // Microsoft 365 has no app of its own to open, only Word, Excel and the rest.
  banner_primary_->setVisible(launcher_installed_ && id_ != "office");
  import_button_->setVisible(launcher_installed_);
  // Microsoft 365's apps are listed once it is set up.
  if (id_ == "office" && launcher_installed_ && !was_installed) RefreshOwned();
  UpdateStatusLine();
}

void SourcePage::ApplySteam(const SteamAccountsResult& steam) {
  DropPlaces();
  const bool was_ready = steam_ && steam_->installed && !steam_->accounts.empty();
  steam_ = steam;
  const bool ready = steam.installed && !steam.accounts.empty();
  setup_card_->ShowSteam(steam);
  // Until it's set up, the setup card is all there is to do.
  banner_primary_->setVisible(ready);
  import_button_->setVisible(ready);
  for (QPushButton* button : steam_buttons_) button->setVisible(ready);
  if (owned_section_ != nullptr) owned_section_->setVisible(ready);
  if (divider_ != nullptr) divider_->setVisible(ready);
  // Installing or signing in happens outside Mira: looked at again until it has.
  if (!ready) {
    PollSteamLater();
  } else if (!was_ready && owned_section_ != nullptr) {
    RefreshOwned();
  }
  UpdateStatusLine();
}

void SourcePage::UpdateStatusLine() {
  std::optional<Tone> tone;
  QStringList parts;
  const auto state = [&](Tone of, const QString& text) {
    tone = of;
    parts << text;
  };
  if (IsStore() && id_ != "free") {  // free has no account or tool
    if (tool_updating_) {
      state(Tone::Info, "Updating " + ToolNames() + "…");
    } else if (!status_known_) {
      state(Tone::Info, "Checking…");
    } else if (!tool_installed_) {
      state(Tone::Warning, "Not set up");
    } else if (!authenticated_) {
      state(Tone::Warning, "Not signed in");
    } else {
      state(Tone::Success, account_.empty() ? QString("Signed in")
                                            : "Signed in as " + QString::fromStdString(account_));
    }
  } else if (id_ == "steam" && steam_) {
    const auto account =
        std::ranges::find(steam_->accounts, steam_->selected, &SteamAccount::steamid64);
    if (!steam_->installed) {
      state(Tone::Warning, "Not installed");
    } else if (account == steam_->accounts.end()) {
      state(Tone::Warning, "Not signed in");
    } else {
      state(Tone::Success, "Signed in as " + QString::fromStdString(account->persona_name.empty()
                                                                        ? account->account_name
                                                                        : account->persona_name));
    }
  } else if (IsLauncher()) {
    if (launcher_installing_) {
      state(Tone::Info, "Installing…");
    } else {
      state(launcher_installed_ ? Tone::Success : Tone::Warning,
            launcher_installed_ ? "Installed" : "Not installed");
    }
  } else if (IsEmulator()) {
    state(emulator_.installed ? Tone::Success : Tone::Warning,
          emulator_.installed ? "Installed" : "Not installed");
  } else if (IsModManager()) {
    if (manager_unknown_) {
      state(Tone::Warning, "Could not check");
    } else {
      state(manager_.installed ? Tone::Success : Tone::Info,
            manager_.installed ? "Installed" : "Installing…");
    }
  }
  if (IsModManager()) {
    parts << "On " + Counted(library_count_, "game");
  } else if (id_ != "humble") {
    const QString item = CopyFor(id_).item;
    // "No games" when empty, as the sidebar says it.
    parts << (library_count_ == 0 ? "No " + item + "s" : Counted(library_count_, item)) +
                 " in your library";
  }
  if (tone) {
    status_line_->Set(*tone, parts.join("  ·  "));
  } else {
    status_line_->SetPlain(parts.join("  ·  "));
  }

  if (IsLauncher() && owned_note_ != nullptr) {
    const QString items = CopyFor(id_).item + "s";
    ShowLine(owned_note_,
             launcher_installed_
                 ? "Install more " + items + " in " + source_.name + ", then press \"" +
                       CopyFor(id_).import_button + "\" to add them here."
                 : "Install " + source_.name + " first, then install " + items + " in it.",
             text::kDetail);
  }
  if (library_empty_ == nullptr) return;
  library_empty_->setVisible(library_count_ == 0);
  library_grid_->setVisible(library_count_ > 0);
  if (id_ == "free") {  // no account to sign in to
    library_empty_->setText("Games you install from the list below show up here.");
  } else if (IsStore() && !authenticated_) {
    library_empty_->setText("Games from " + source_.name + " show up here once you're signed in.");
  } else if (IsLauncher() && !launcher_installed_) {
    const QString item = CopyFor(id_).item;
    library_empty_->setText(item[0].toUpper() + item.mid(1) + "s you install through " +
                            source_.name + " show up here.");
  } else if (IsEmulator()) {
    library_empty_->setVisible(false);
    drop_zone_->setVisible(library_count_ == 0);
  } else if (IsModManager()) {
    library_empty_->setText(
        "Add " + source_.name +
        " to a Windows game, then open it from that game's page. It runs in "
        "the game's own prefix, where it finds the game the way the game finds itself.");
  } else if (id_ == "local") {
    library_empty_->setText(
        "Games you add yourself, or that a scan finds in your library folders, show up here.");
  } else if (id_ == "steam") {
    library_empty_->setText("Games you install in Steam show up here by themselves.");
  } else if (HasImport()) {
    library_empty_->setText("Nothing from " + source_.name + " in your library yet. \"" +
                            CopyFor(id_).import_button + "\" brings in what's already installed.");
  }
}

void SourcePage::Import() {
  import_button_->setEnabled(false);
  import_result_->setVisible(false);
  // The whole ApiError, so the line keeps mirad's hint.
  const auto done = [this](bool ok, const ApiError& error, int added, int updated) {
    import_button_->setEnabled(true);
    if (ok) {
      ShowLine(import_result_, ImportOutcome(added, updated, CopyFor(id_).item), text::kDetail);
    } else {
      ShowError(import_result_, "Could not import", error);
    }
    if (ok && (added > 0 || updated > 0)) emit LibraryChanged();
  };
  if (id_ == "local") {
    api::ScanLibraryAsync(this, [done](ScanResult r) { done(r.ok, r.error, r.added, 0); });
  } else if (id_ == "steam") {
    api::ScanSteamAsync(this,
                        [done](SteamScanResult r) { done(r.ok, r.error, r.added, r.updated); });
  } else if (id_ == "lutris") {
    api::ImportLutrisAsync(
        this, [done](LutrisImportResult r) { done(r.ok, r.error, r.added, r.updated); });
  } else if (id_ == "heroic") {
    api::ImportHeroicAsync(
        this, [done](HeroicImportResult r) { done(r.ok, r.error, r.added, r.updated); });
  } else if (IsEmulator()) {
    api::ImportEmulatorAsync(
        this, id_, [done](StoreImportResult r) { done(r.ok, r.error, r.added, r.updated); });
  } else if (IsLauncher()) {
    api::ImportLauncherAsync(
        this, id_, [done](StoreImportResult r) { done(r.ok, r.error, r.added, r.updated); });
  } else {
    api::ImportStoreAsync(this, id_,
                          [done](StoreImportResult r) { done(r.ok, r.error, r.added, r.updated); });
  }
}

void SourcePage::OwnedLoaded() {
  owned_loading_ = false;
  owned_waiting_ = false;
  owned_loaded_ = true;
  if (owned_refresh_ != nullptr) owned_refresh_->setEnabled(owned_available_);
}

void SourcePage::RefreshOwned(bool fresh) {
  owned_refresh_->setEnabled(false);
  owned_loading_ = true;
  const int generation = ++owned_generation_;
  // A stored list answers within a frame or two; only a store actually being asked is worth
  // showing.
  QTimer::singleShot(150, this, [this, generation] {
    if (generation != owned_generation_ || !owned_loading_) return;
    owned_waiting_ = true;
    UpdateOwnedLoading();
  });
  const auto done = [this, generation] {
    if (generation != owned_generation_) return false;
    OwnedLoaded();
    return true;
  };
  if (id_ == "local") {
    // The shared list follows mirad's events, so it's shown as it is unless asked for afresh.
    if (removed_games_->Listed() && !fresh) {
      done();
      ShowRemoved(removed_games_->Result());
      UpdateOwnedLoading();
    } else {
      removed_games_->Refresh();
    }
  } else if (id_ == "humble") {
    api::GetHumbleLibraryAsync(this, [this, done](HumbleLibraryResult r) {
      if (!done()) return;
      ShowBundles(r);
      UpdateOwnedLoading();
    });
  } else {
    api::GetStoreLibraryAsync(this, id_, fresh, [this, done](StoreLibraryResult r) {
      if (!done()) return;
      details_asked_.clear();  // a new list: what a title lacked may be there now
      ShowOwned(r);
      UpdateOwnedLoading();
    });
  }
}

void SourcePage::UpdateOwnedLoading() {
  if (owned_rail_ == nullptr) return;
  // The first time a store is asked there's nothing to show yet; after that the list stays put.
  const bool first = owned_waiting_ && owned_.empty() && !owned_loaded_;
  const bool quiet = !first && (owned_waiting_ || checking_);
  owned_skeleton_->setVisible(first);
  owned_rail_->SetFaint(!first);
  owned_rail_->SetProgress(first || quiet ? -1 : 0);
  owned_rail_->setVisible(first || quiet);
  UpdateOwnedCount();
}

void SourcePage::UpdateOwnedCount() {
  if (owned_count_ == nullptr) return;
  if (owned_waiting_ && owned_.empty() && !owned_loaded_) {
    owned_count_->setText("Asking " + source_.name + "…");
    clear_filters_->setVisible(false);
    return;
  }
  const int total = static_cast<int>(owned_.size() - off_category_.size());
  const int shown = owned_grid_ != nullptr ? owned_grid_->VisibleCount() : total;
  owned_count_->setText(total == 0       ? QString()
                        : shown == total ? QString::number(total)
                                         : QString("%1 of %2").arg(shown).arg(total));
  clear_filters_->setVisible(chips_ != nullptr && !chips_->Empty());
}

void SourcePage::OfferSteamFix(const ApiError& error) {
  if (steam_settings_ == nullptr || error.fix.kind != "setting") return;
  steam_setting_ = QString::fromStdString(error.fix.target);
  steam_settings_->setVisible(true);
}

void SourcePage::ShowOwned(const StoreLibraryResult& result) {
  // Signed out since it was asked: the sign-in line stays.
  if (status_known_ && !owned_available_) return;
  if (&result != &owned_result_) {
    owned_result_ = result;
    covers_asked_.clear();
  }
  check_failed_ = false;
  // Signed out fails the list too: the status, still on its way, says that better.
  if (!result.ok && IsStore() && !status_known_) return;
  owned_.clear();
  not_owned_.clear();
  tiers_.clear();
  store_urls_.clear();
  hosts_.clear();
  tags_.clear();
  reviews_.clear();
  review_percents_.clear();
  if (steam_settings_ != nullptr) steam_settings_->setVisible(false);
  if (!result.ok) {
    ShowError(owned_note_, "Could not list your games", result.error);
    OfferSteamFix(result.error);
    RebuildOwnedTiles();
    return;
  }
  std::vector<StoreTitle> uninstalled;
  // The categories picked narrow the games in the library too; none picked is all.
  std::vector<std::pair<QString, int>> categories;
  for (const StoreTitle& title : result.titles) {
    if (title.category.empty()) continue;
    const QString name = QString::fromStdString(title.category);
    auto at = std::ranges::find(categories, name, &std::pair<QString, int>::first);
    if (at == categories.end()) at = categories.emplace(categories.end(), name, 0);
    // Counts what the list shows, so a chip never promises more than it holds.
    if (!title.installed && title.hidden == library_->ShowingHidden()) ++at->second;
  }
  if (chips_ != nullptr) chips_->SetCategories(categories);
  const std::set<QString> none;
  const std::set<QString>& picked = chips_ != nullptr ? chips_->Categories() : none;
  const auto in_picked = [&picked](const StoreTitle& title) {
    return picked.empty() || picked.contains(QString::fromStdString(title.category));
  };
  if (!categories.empty()) {
    std::optional<std::set<std::string>> only;
    if (!picked.empty()) {
      only.emplace();
      for (const StoreTitle& title : result.titles)
        if (in_picked(title)) only->insert(id_ + "-" + title.ref);
    }
    games_->SetOnly(std::move(only));
  }
  off_category_.clear();
  for (const StoreTitle& title : result.titles) {
    downloads_->NoteTitle(source_.id, QString::fromStdString(title.ref),
                          QString::fromStdString(title.title));
    if (!title.installed && title.hidden == library_->ShowingHidden()) {
      // Kept but filtered out, so a search still finds it outside the category.
      if (!in_picked(title)) off_category_.insert(QString::fromStdString(title.ref));
      owned_.emplace_back(QString::fromStdString(title.ref), QString::fromStdString(title.title));
      if (!title.owned) not_owned_.insert(QString::fromStdString(title.ref));
      if (!title.store_url.empty()) {
        store_urls_.insert(QString::fromStdString(title.ref),
                           QString::fromStdString(title.store_url));
      }
      if (!title.host.empty())
        hosts_.insert(QString::fromStdString(title.ref), QString::fromStdString(title.host));
      if (!title.protondb_tier.empty()) {
        tiers_.insert(QString::fromStdString(title.ref),
                      QString::fromStdString(title.protondb_tier));
      }
      if (!title.steam_tags.empty())
        tags_.insert(QString::fromStdString(title.ref), ToQStringList(title.steam_tags));
      if (!title.review_summary.empty()) {
        reviews_.insert(QString::fromStdString(title.ref),
                        QString::fromStdString(title.review_summary));
      }
      if (title.review_percent >= 0)
        review_percents_.insert(QString::fromStdString(title.ref), title.review_percent);
      // Once per list: picking a category shows the same titles again.
      if (covers_asked_.insert(title.ref).second) uninstalled.push_back(title);
    }
  }
  // Covers already fetched are skipped; the rest arrive as events.
  if (!uninstalled.empty()) {
    api::QueueTitleArtworkAsync(this, id_, std::move(uninstalled), [](StoreActionResult) {});
  }
  if (result.titles.empty() && id_ == "steam") {
    // With a key the list is Steam's own answer for the account, so there's nothing to set.
    const bool key = steam_ && steam_->key;
    ShowLine(owned_note_,
             key ? QString("This Steam account doesn't own any games yet.")
                 : "Steam on this computer hasn't listed any games yet. Open Steam and sign in, "
                   "or set a Steam Web API key and your SteamID64 in Settings.",
             text::kDetail);
    if (steam_settings_ != nullptr && !key) {
      steam_setting_ = "steam.web_api_key";
      steam_settings_->setVisible(true);
    }
  } else if (owned_.size() == off_category_.size()) {
    ShowLine(owned_note_,
             library_->ShowingHidden() ? "Nothing hidden here" : "Everything you own is installed",
             text::kDetail);
  } else {
    ShowLine(owned_note_, QString(), text::kDetail);
  }
  RebuildOwnedTiles();
}

namespace {
QString RemovedAgo(std::int64_t removed_at) {
  return "Removed " + FormatPlayedAgo(removed_at).toLower();
}
}  // namespace

void SourcePage::ShowRemoved(const RemovedGamesResult& result) {
  owned_.clear();
  removed_.clear();
  tags_.clear();
  if (!result.ok) {
    ShowError(owned_note_, "Could not list removed games", result.error);
    RebuildOwnedTiles();
    return;
  }
  for (const RemovedGame& game : result.games) {
    if (!ShownOnLocal(game, library_->ShowingHidden())) continue;
    const QString id = QString::fromStdString(game.id);
    owned_.emplace_back(id, QString::fromStdString(game.name));
    removed_.insert(id, game);
    tags_.insert(id, ToQStringList(game.tags));
  }
  ShowLine(owned_note_, QString(), text::kDetail);
  // Nothing removed: no section, as there's nothing to say.
  owned_section_->setVisible(!owned_.empty());
  if (divider_ != nullptr) divider_->setVisible(!owned_.empty());
  RebuildOwnedTiles();
}

void SourcePage::ShowBundles(const HumbleLibraryResult& result) {
  if (&result != &bundles_result_) bundles_result_ = result;
  owned_.clear();
  if (!result.ok) {
    ShowError(owned_note_, "Could not list your purchases", result.error);
    RebuildOwnedTiles();
    return;
  }
  // A bundle can't be hidden.
  if (library_->ShowingHidden()) {
    ShowLine(owned_note_, "Nothing hidden here", text::kDetail);
    RebuildOwnedTiles();
    return;
  }
  for (const HumbleBundle& bundle : result.bundles) {
    owned_.emplace_back(QString::fromStdString(bundle.key), QString::fromStdString(bundle.name));
    downloads_->NoteTitle("humble", QString::fromStdString(bundle.key),
                          QString::fromStdString(bundle.name));
  }
  ShowLine(owned_note_,
           owned_.empty() ? QString("No purchases on this account")
                          : QString("Downloads land in your games folder, where Mira picks up "
                                    "anything it recognizes."),
           text::kDetail);
  RebuildOwnedTiles();
}

void SourcePage::RebuildOwnedTiles() {
  // The same titles in the same order (every progress tick): roles updated
  // in place, so the hover card and selection stay put.
  bool same = owned_model_->rowCount() == static_cast<int>(owned_.size());
  for (int row = 0; same && row < owned_model_->rowCount(); ++row) {
    same = owned_model_->item(row)->data(GameTileDelegate::IdRole).toString() == owned_[row].first;
  }
  if (!same) {
    ShowHoverCard(nullptr, QModelIndex());
    owned_model_->clear();
    for (const auto& [ref, title] : owned_) {
      auto* item = new QStandardItem();
      item->setData(ref, GameTileDelegate::IdRole);
      item->setData(title, GameTileDelegate::NameRole);
      item->setData(QString("ready"), GameTileDelegate::StatusRole);
      owned_model_->appendRow(item);
    }
  }
  const QString idle = id_ == "humble" ? "Download" : "Install";
  for (int row = 0; row < owned_model_->rowCount(); ++row) {
    QStandardItem* item = owned_model_->item(row);
    const auto& [ref, title] = owned_[row];
    if (id_ == "local") {
      const RemovedGame& game = removed_[ref];
      item->setData(QString("local"), GameTileDelegate::SourceRole);
      item->setData(true, GameTileDelegate::DimmedRole);
      const bool download = CanDownloadAgain(game);
      bool failed = false;
      const std::optional<DownloadTracker::TileProgress> downloading =
          RedownloadProgress(ref, &failed);
      GameTileDelegate::SetTileProgress(*item, downloading,
                                        download ? QString("Download again") : QString("Add back"));
      item->setData(static_cast<int>(download ? icons::Glyph::Download : icons::Glyph::Plus),
                    GameTileDelegate::ActionGlyphRole);
      if (!downloading)
        item->setData(failed ? QString("Download failed") : RemovedAgo(game.removed_at),
                      GameTileDelegate::StatusTextRole);
      continue;
    }
    // Bundles aren't games, so there's no cover to look up.
    if (id_ == "humble") {
      // Drawn again only for a new size or theme, not on every download's progress.
      const theme::Tokens& tokens = theme::Current();
      const QString drawn = QString("%1/%2/%3/%4/%5")
                                .arg(title)
                                .arg(tile_.width())
                                .arg(devicePixelRatioF())
                                .arg(tokens.placeholder_saturation)
                                .arg(tokens.placeholder_value);
      if (item->data(kDrawnRole).toString() != drawn) {
        item->setData(drawn, kDrawnRole);
        item->setData(PlaceholderCover(title, source_.id + "-" + ref, tile_, devicePixelRatioF()),
                      Qt::DecorationRole);
      }
    } else {
      item->setData(QStringList{source_.id, ref}, GameTileDelegate::TitleCoverRole);
    }
    item->setData(true, GameTileDelegate::DimmedRole);
    item->setData(tiers_.value(ref), GameTileDelegate::ProtonDbRole);
    item->setData(hosts_.value(ref), GameTileDelegate::HostRole);
    item->setData(
        review_percents_.contains(ref) ? QVariant(review_percents_.value(ref)) : QVariant(),
        GameTileDelegate::ReviewRole);
    // Cleared once the install stops: the item is reused.
    const QString state = owned_state_.value(ref);
    std::optional<DownloadTracker::TileProgress> installing;
    const DownloadTracker::Entry* running = downloads_->Find(source_.id + ":" + ref);
    if (running != nullptr && running->state == DownloadTracker::State::Running) {
      installing = DownloadTracker::TileProgressFor(*running);
    } else if (state.endsWith("…")) {  // asked for, before mirad's first event
      installing = DownloadTracker::TileProgress{.fraction = -1, .status = state, .detail = {}};
    }
    if (not_owned_.contains(ref)) {
      GameTileDelegate::SetTileProgress(*item, std::nullopt, "Not owned");
      item->setData(false, GameTileDelegate::ActionEnabledRole);
      item->setToolTip(title +
                       "\nA paid game from a collection. Buy it on itch.io to install it here.");
      continue;
    }
    const QString action = humble_paths_.contains(ref) ? QString("Add to library…") : idle;
    GameTileDelegate::SetTileProgress(*item, installing,
                                      installing || state.isEmpty() ? action : state);
    // An outcome ("Sent to Steam") shows on the pill until the list refreshes.
    if (!installing && !state.isEmpty()) item->setData(false, GameTileDelegate::ActionEnabledRole);
  }
  if (chips_ != nullptr) {
    std::vector<RatingChips::Title> rated;
    rated.reserve(owned_.size());
    for (const auto& [ref, title] : owned_) {
      if (off_category_.contains(ref)) continue;
      rated.push_back({tiers_.value(ref).toStdString(), reviews_.value(ref).toStdString()});
    }
    chips_->SetTitles(rated);
    chips_->setVisible(!owned_.empty() || !chips_->Categories().empty());
  }
  ApplyFilter();
}

void SourcePage::StartInstall(const QString& ref, bool update) {
  if (id_ == "steam" && !update) {
    PickSteamLibrary(this, ref.toStdString(),
                     [this, ref](std::string library) { Install(ref, false, library); });
    return;
  }
  Install(ref, update, {});
}

void SourcePage::Install(const QString& ref, bool update, const std::string& library) {
  owned_state_.insert(ref, update ? "Updating…" : "Installing…");
  if (owned_grid_ != nullptr) RebuildOwnedTiles();
  api::InstallStoreTitleAsync(
      this, id_, ref.toStdString(), update,
      [this, ref, update](StoreActionResult r) {
        if (r.ok) return;  // events report the rest
        owned_state_.remove(ref);
        if (owned_grid_ != nullptr) RebuildOwnedTiles();
        // An update starts from "In your library", an install from below.
        ShowError(update || owned_note_ == nullptr ? import_result_ : owned_note_,
                  "Could not start it", r.error);
      },
      library);
}

void SourcePage::ApplyFilter() {
  const QString needle = filter_->text().trimmed();
  outside_games_->SetSearch(needle);
  if (library_grid_ != nullptr) {
    games_->SetSearch(needle);
    library_grid_->FitHeight();
  }
  if (owned_grid_ != nullptr) {
    for (int row = 0; row < owned_model_->rowCount(); ++row) {
      const QStandardItem* item = owned_model_->item(row);
      const QString ref = item->data(GameTileDelegate::IdRole).toString();
      // A title's Steam tags match whole, so "rpg" finds RPGs without matching every word
      // containing it.
      const bool found =
          needle.isEmpty() ||
          item->data(GameTileDelegate::NameRole).toString().contains(needle, Qt::CaseInsensitive) ||
          tags_.value(ref).contains(needle, Qt::CaseInsensitive);
      const bool rated =
          chips_ == nullptr || chips_->Filter().Matches(id_, tiers_.value(ref).toStdString(),
                                                        reviews_.value(ref).toStdString());
      const bool in_category = !off_category_.contains(ref);
      owned_grid_->setRowHidden(row, !found || !rated || !in_category);
      if (outside_owned_grid_ != nullptr)
        outside_owned_grid_->setRowHidden(row,
                                          needle.isEmpty() || !found || (rated && in_category));
    }
    owned_grid_->FitHeight();
  }
  UpdateOwnedCount();
  UpdateOutside();
}

void SourcePage::ShowHoverCard(TileGrid* grid, const QModelIndex& index) {
  hovered_ = index;
  if (!index.isValid()) {
    if (hover_card_ != nullptr) hover_card_->hide();
    return;
  }
  if (hover_card_ == nullptr) hover_card_ = new HoverCard(this);
  if (grid == library_grid_ || grid == outside_library_grid_) {
    const GameSummary* game = (grid == library_grid_ ? games_ : outside_games_)->GameAt(index);
    if (game == nullptr) return;
    hover_card_->ShowGame(*game, game->running);
  } else if (id_ == "local") {
    const QString id = index.data(GameTileDelegate::IdRole).toString();
    const RemovedGame& game = removed_[id];
    const QString played = game.play_seconds > 0
                               ? FormatPlaytime(game.play_seconds) + " played, last " +
                                     FormatPlayedAgo(game.last_played_at).toLower()
                               : QString("Never played");
    bool failed = false;
    const bool downloading = RedownloadProgress(id, &failed).has_value();
    const QString files = failed        ? QString("Its download failed")
                          : downloading ? QString("Downloading again")
                          : !game.install_path.empty()
                              ? QString("Its files are still where they were")
                          : CanDownloadAgain(game) ? QString("Can be downloaded again")
                                                   : QString("Its files are gone");
    hover_card_->ShowTitle(QString::fromStdString(id_), id, QString::fromStdString(game.name),
                           RemovedAgo(game.removed_at), played, files, {});
  } else {
    // A running install's status line, else the pill's outcome; an idle one just says Install.
    const QString ref = index.data(GameTileDelegate::IdRole).toString();
    QString status = index.data(GameTileDelegate::StatusTextRole).toString();
    if (status.isEmpty()) status = index.data(GameTileDelegate::ActionRole).toString();
    QString size;
    if (humble_paths_.contains(ref)) {
      // A path has no spaces to wrap at; it may break after each folder instead.
      status =
          "Downloaded to " + humble_paths_.value(ref).replace('/', QString("/") + QChar(0x200B));
    } else {
      // An install under way keeps its status line and still shows how big it is.
      if (index.data(GameTileDelegate::ActionEnabledRole).toBool())
        status = id_ == "humble" ? "Not downloaded" : "Not installed";
      size = TitleSize(grid, index);
    }
    hover_card_->ShowTitle(QString::fromStdString(id_), ref,
                           index.data(GameTileDelegate::NameRole).toString(), status, size,
                           source_.name, TagOrder(library_->Games()));
  }
  const QRect tile = grid->visualRect(index);
  hover_card_->PopUpBeside(QRect(grid->viewport()->mapToGlobal(tile.topLeft()), tile.size()));
}

QString SourcePage::TitleSize(TileGrid* grid, const QModelIndex& index) {
  const QString ref = index.data(GameTileDelegate::IdRole).toString();
  if (const auto known = title_sizes_.constFind(ref); known != title_sizes_.constEnd()) {
    const auto [download, install] = *known;
    if (install <= 0) return download > 0 ? SizeText(download) + " download" : QString();
    return download > 0 && download != install
               ? QString("%1 on disk · %2 download").arg(SizeText(install), SizeText(download))
               : SizeText(install) + " on disk";
  }
  // Asked once per title; the card fills in when the store answers, if it's still showing it.
  title_sizes_.insert(ref, {-1, -1});
  api::GetInstallSizeAsync(
      this, id_, ref.toStdString(),
      [this, grid, ref, at = QPersistentModelIndex(index)](InstallSizeResult r) {
        // A store that couldn't be reached is asked again on the next hover; one that answered
        // without a size, or can't say one, isn't.
        if (!r.ok) {
          if (r.error.code != mira::codes::kSizeUnknown &&
              r.error.code != mira::codes::kSizeUnsupported)
            title_sizes_.remove(ref);
          return;
        }
        title_sizes_.insert(ref, {r.download_bytes, r.install_bytes});
        if (hover_card_ != nullptr && hover_card_->isVisible() && at.isValid() && hovered_ == at)
          ShowHoverCard(grid, at);
      });
  return {};
}

void SourcePage::ShowTileNote(const QString& id, const QString& text) {
  if (library_grid_ != nullptr) GameTileDelegate::ShowNote(library_grid_, id, text);
}

void SourcePage::SetDragSelectEnabled(bool enabled) {
  for (TileGrid* grid : {library_grid_, owned_grid_, outside_library_grid_, outside_owned_grid_}) {
    if (grid != nullptr) grid->SetDragSelectEnabled(enabled);
  }
}

// Right-clicking outside the selection replaces it, as in the library grid.
QModelIndexList SelectForMenu(TileGrid* grid, const QModelIndex& index) {
  if (!grid->selectionModel()->isSelected(index)) {
    grid->selectionModel()->select(index, QItemSelectionModel::ClearAndSelect);
  }
  return grid->selectionModel()->selectedIndexes();
}

void SourcePage::ShowLibraryMenu(TileGrid* grid, const QPoint& pos) {
  const QModelIndex index = grid->indexAt(pos);
  if (!index.isValid()) return;
  if (const QModelIndexList selected = SelectForMenu(grid, index); selected.size() > 1) {
    QStringList ids;
    for (const QModelIndex& it : selected) ids << it.data(GameTileDelegate::IdRole).toString();
    emit BatchMenuRequested(ids, grid->viewport()->mapToGlobal(pos));
    return;
  }
  const QString id = index.data(GameTileDelegate::IdRole).toString();
  emit GameMenuRequested(id, grid->viewport()->mapToGlobal(pos));
}

void SourcePage::ShowOwnedMenu(TileGrid* grid, const QPoint& pos) {
  const QModelIndex index = grid->indexAt(pos);
  if (!index.isValid()) return;
  QStringList refs;
  std::vector<std::string> selected;
  for (const QModelIndex& it : SelectForMenu(grid, index)) {
    const QString ref = it.data(GameTileDelegate::IdRole).toString();
    selected.push_back(ref.toStdString());
    if (it.data(GameTileDelegate::ActionEnabledRole).toBool()) refs << ref;
  }
  // One downloaded bundle adds to the library; several only download the rest.
  const bool add = refs.size() == 1 && humble_paths_.contains(refs.front());
  if (!add) refs.removeIf([this](const QString& ref) { return humble_paths_.contains(ref); });
  auto* menu = new QMenu(this);
  if (selected.size() == 1 && downloads_ != nullptr &&
      AddInstallActions(
          *menu, this, *downloads_,
          downloads_->LiveInstall(source_.id, QString::fromStdString(selected.front()), {})))
    menu->addSeparator();
  const QString verb = add ? "Add to library…" : id_ == "humble" ? "Download" : "Install";
  const auto counted = [](const QString& label, size_t count) {
    return count > 1 ? QString("%1 (%2)").arg(label).arg(count) : label;
  };
  QAction* start = menu->addAction(counted(verb, refs.size()));
  start->setEnabled(!refs.isEmpty());
  // Every title in the list shares the mode, so they all hide or all unhide.
  const bool hide = !library_->ShowingHidden();
  QAction* hide_action = nullptr;
  QAction* cover_action = nullptr;
  if (id_ != "humble") {
    menu->addSeparator();
    if (selected.size() == 1) cover_action = menu->addAction("Change cover…");
    if (const QString page = selected.size() == 1
                                 ? store_urls_.value(QString::fromStdString(selected.front()))
                                 : QString();
        !page.isEmpty()) {
      connect(menu->addAction("Open store page"), &QAction::triggered, this,
              [page] { QDesktopServices::openUrl(QUrl(page)); });
    }
    hide_action = menu->addAction(counted(hide ? "Hide" : "Unhide", selected.size()));
  }
  // The tiles may be rebuilt while the menu is open: the answer reads only what's copied here.
  const QString name = index.data(GameTileDelegate::NameRole).toString();
  connect(menu, &QMenu::triggered, this, [=, this](QAction* chosen) mutable {
    if (chosen == cover_action) {
      emit TitleCoverRequested(QString::fromStdString(id_),
                               QString::fromStdString(selected.front()), name);
      return;
    }
    if (chosen == hide_action) {
      api::SetTitlesHiddenAsync(this, id_, std::move(selected), hide, [this](StoreActionResult r) {
        if (!r.ok) ShowError(owned_note_, "Could not change what's hidden", r.error);
      });
      return;
    }
    if (chosen != start || !owned_grid_->on_action) return;
    // Looked up again per title: each action can rebuild the tiles.
    for (const QString& ref : refs) {
      for (int row = 0; row < owned_model_->rowCount(); ++row) {
        const QModelIndex match = owned_model_->index(row, 0);
        if (match.data(GameTileDelegate::IdRole).toString() != ref) continue;
        owned_grid_->on_action(match);
        break;
      }
    }
  });
  PopupInWindow(menu, grid->viewport()->mapToGlobal(pos));
}

void SourcePage::ShowRemovedMenu(const QPoint& pos) {
  const QModelIndex index = owned_grid_->indexAt(pos);
  if (!index.isValid()) return;
  std::vector<RemovedGame> picked;
  for (const QModelIndex& it : SelectForMenu(owned_grid_, index)) {
    const auto game = removed_.constFind(it.data(GameTileDelegate::IdRole).toString());
    if (game != removed_.constEnd()) picked.push_back(*game);
  }
  if (picked.empty()) return;
  const auto with_files = std::ranges::count_if(
      picked, [](const RemovedGame& game) { return !game.install_path.empty(); });
  const auto downloadable = std::ranges::count_if(picked, CanDownloadAgain);
  auto* menu = new QMenu(this);
  QAction* add = menu->addAction(with_files > 1 ? QString("Add back (%1)").arg(with_files)
                                                : QString("Add back"));
  add->setEnabled(with_files > 0 || (picked.size() == 1 && downloadable == 0));
  QAction* download =
      downloadable == 0
          ? nullptr
          : menu->addAction(downloadable > 1 ? QString("Download again (%1)").arg(downloadable)
                                             : QString("Download again"));
  menu->addSeparator();
  QAction* forget = menu->addAction(picked.size() > 1 ? QString("Forget %1…").arg(picked.size())
                                                      : QString("Forget…"));
  connect(menu, &QMenu::triggered, this, [=, this](QAction* chosen) {
    if (chosen == forget) {
      actions::ForgetRemovedGames(this, picked, [this] { removed_games_->Refresh(); });
      return;
    }
    if (chosen == download) {
      for (const RemovedGame& game : picked) {
        if (CanDownloadAgain(game)) DownloadAgain(game);
      }
      return;
    }
    if (chosen != add) return;
    if (with_files == 0) return cards::Show(this, new AddGamesCard());
    for (const RemovedGame& game : picked) {
      if (!game.install_path.empty())
        actions::AddBackRemovedGame(this, game, [this] { removed_games_->Refresh(); });
    }
  });
  PopupInWindow(menu, owned_grid_->viewport()->mapToGlobal(pos));
}

std::optional<DownloadTracker::TileProgress> SourcePage::RedownloadProgress(const QString& id,
                                                                            bool* failed) {
  // Its download once mirad reports it, "Downloading…" from the click until then.
  const DownloadTracker::Entry* link = downloads_->LinkForGame(id);
  if (link != nullptr) owned_state_.remove(id);
  *failed = link != nullptr && link->state == DownloadTracker::State::Failed;
  if (link != nullptr && !*failed) return DownloadTracker::TileProgressFor(*link);
  if (owned_state_.contains(id))
    return DownloadTracker::TileProgress{
        .fraction = -1, .status = owned_state_.value(id), .detail = {}};
  return std::nullopt;
}

void SourcePage::DownloadAgain(const RemovedGame& game) {
  const QString id = QString::fromStdString(game.id);
  owned_state_.insert(id, "Downloading…");
  if (owned_grid_ != nullptr) RebuildOwnedTiles();
  actions::DownloadRemovedGame(this, game, [this, id](bool queued) {
    if (queued) return;  // its download's events take over
    owned_state_.remove(id);
    if (owned_grid_ != nullptr) RebuildOwnedTiles();
  });
}

void SourcePage::HandleEvent(const std::string& type, const std::string& data) {
  // An emulator installed or firmware added elsewhere (its install job, a second window).
  if ((IsEmulator() || IsModManager() || IsStore() || IsLauncher() || id_ == "steam") &&
      type == "sources.changed")
    return RefreshStatus();
  // A failed mod manager install publishes no sources.changed: its "Installing…" ends here.
  if (IsModManager() && type == "job.failed") return RefreshStatus();
  if (StoreEvent art; events::ParseTitleArtworkEvent(type, data, &art)) {
    // "ready" is LibraryWindow's: it has to land while this page is closed too.
    if (art.source == id_ && art.state == "failed" &&
        art.error.code == mira::codes::kNoSteamgriddbKey && art.error.fix.kind == "setting" &&
        art_key_ != nullptr) {
      art_key_setting_ = QString::fromStdString(art.error.fix.target);
      art_key_->setToolTip(error_help::HintFor(art.error));
      art_key_->setVisible(true);
    }
    return;
  }

  if (type == "config.changed") {
    // A key, account or folder this page offers a fix for may have just been set in Settings.
    const auto concerns = [this](const std::string& key) {
      return key.starts_with(id_ + ".") || key.starts_with("launchers." + id_ + ".") ||
             key.starts_with("steamgriddb.") || key.starts_with("metadata.");
    };
    if (std::ranges::none_of(events::ParseChangedKeys(data), concerns)) return;
    if (art_key_ != nullptr) art_key_->setVisible(false);
    RefreshStatus();
    if (owned_section_ != nullptr) RefreshOwned();
    return;
  }
  if (std::string source; events::ParseHiddenChanged(type, data, &source)) {
    if (source == id_ && owned_section_ != nullptr) RefreshOwned();
    return;
  }
  if (events::HiddenStateEvent state; events::ParseHiddenState(type, data, &state)) {
    if (owned_section_ != nullptr) RefreshOwned();
    return;
  }

  if (CatalogCheckEvent check; events::ParseCatalogCheck(type, data, &check)) {
    if (check.source != id_ || owned_section_ == nullptr) return;
    checking_ = check.checking;
    UpdateOwnedLoading();
    if (check.changed) {
      RefreshOwned();  // a list asked for before it changed is dropped
    } else if (!check.checking && owned_available_ && owned_result_.ok) {
      // A key revoked since, say: the list shown may be out of date.
      if (!check.error.code.empty()) {
        ShowError(owned_note_, "Could not check for new games", check.error);
        OfferSteamFix(check.error);
        check_failed_ = true;
      } else if (std::exchange(check_failed_, false)) {
        ShowOwned(owned_result_);  // back to the list's own note
      }
    }
    return;
  }

  StoreEvent event;
  if (!events::ParseStoreEvent(type, data, &event) || event.source != id_) return;

  if (event.kind == "setup") {
    if (event.state == "finished") {
      launcher_installing_ = false;
      tool_updating_ = false;
      RefreshStatus();
    } else if (event.state == "failed") {
      launcher_installing_ = false;
      tool_updating_ = false;
      if (event.error.code == mira::codes::kCancelled) {
        RefreshStatus();
      } else {
        setup_card_->ShowSetupFailed(event.error, IsStore() && tool_installed_);
      }
      UpdateStatusLine();
    }
    return;
  }

  const QString ref = QString::fromStdString(event.ref);
  // Steam's download, followed when Mira installs without Steam's dialog.
  if (event.state == "progress") {
    if (id_ == "steam") steam_followed_.insert(ref);
    return;
  }
  if (event.state == "handed") {  // left to Steam to finish
    steam_followed_.remove(ref);
    return;
  }
  if (event.state == "failed") {
    steam_followed_.remove(ref);
    owned_state_.remove(ref);
    if (event.error.code != mira::codes::kCancelled) {
      ShowError(owned_note_ != nullptr ? owned_note_ : import_result_, "It failed", event.error);
    }
  } else if (event.state == "finished") {
    // Steam's dialog took it over: it's in the library once Steam has installed it.
    if (id_ == "steam" && !steam_followed_.remove(ref)) {
      owned_state_.insert(ref, "Sent to Steam");
    } else {
      // Now a tracked game: it moves to "In your library" on the next relist.
      owned_state_.remove(ref);
      std::erase_if(owned_, [&ref](const auto& entry) { return entry.first == ref; });
      // The kept list too, which a chip or the hidden toggle shows again.
      for (StoreTitle& title : owned_result_.titles)
        if (QString::fromStdString(title.ref) == ref) title.installed = true;
    }
  } else {
    return;
  }
  if (owned_grid_ != nullptr) RebuildOwnedTiles();
}

}  // namespace mira_gui
