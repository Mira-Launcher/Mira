#include "LibraryWindow.h"

#include <malloc.h>

#include <QAction>
#include <QApplication>
#include <QCloseEvent>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDragEnterEvent>
#include <QDragLeaveEvent>
#include <QDragMoveEvent>
#include <QDropEvent>
#include <QFileInfo>
#include <QFont>
#include <QGridLayout>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QKeySequence>
#include <QLabel>
#include <QLocale>
#include <QMenu>
#include <QMimeData>
#include <QMouseEvent>
#include <QScreen>
#include <QSignalBlocker>
#include <QSlider>
#include <QSplitter>
#include <QStackedLayout>
#include <QStackedWidget>
#include <QStyle>
#include <QTimer>
#include <QToolButton>
#include <QUrl>
#include <QVBoxLayout>
#include <algorithm>

#include "../activity/DownloadTracker.h"
#include "../activity/DownloadsPanel.h"
#include "../activity/InstallActions.h"
#include "../app/Appearance.h"
#include "../app/DaemonSupervisor.h"
#include "../app/DesktopController.h"
#include "../app/Display.h"
#include "../app/KeyBindings.h"
#include "../app/Notify.h"
#include "../app/PageShortcuts.h"
#include "../app/Tray.h"
#include "../bigscreen/BigScreenWindow.h"
#include "../bigscreen/Session.h"
#include "../client/EventHub.h"
#include "../client/Events.h"
#include "../client/api/Artwork.h"
#include "../client/api/Config.h"
#include "../client/api/Games.h"
#include "../client/api/Hidden.h"
#include "../client/api/Library.h"
#include "../client/api/Stores.h"
#include "../components/Format.h"
#include "../components/FramelessRoot.h"
#include "../components/IconButton.h"
#include "../components/Metrics.h"
#include "../components/ModalOverlay.h"
#include "../components/Motion.h"
#include "../components/PopupDialog.h"
#include "../components/SubWindow.h"
#include "../components/Text.h"
#include "../components/TileView.h"
#include "../components/ZoomMotion.h"
#include "../dialogs/LogWindow.h"
#include "../downloads/DownloadsPage.h"
#include "../downloads/LinkDownloads.h"
#include "../downloads/PasswordPopup.h"
#include "../game/AchievementsPage.h"
#include "../game/GameCard.h"
#include "../game/GameSetupCard.h"
#include "../game/InstallerCards.h"
#include "../game/RemoveGamesCard.h"
#include "../game/SavesConflictCard.h"
#include "../game/UnclearDropCard.h"
#include "../game/UnclearMoveCard.h"
#include "../library/AddGamesCard.h"
#include "../library/ArtworkStore.h"
#include "../library/GameActions.h"
#include "../library/GameLibraryModel.h"
#include "../library/GameMenus.h"
#include "../library/HiddenLock.h"
#include "../library/HoverCard.h"
#include "../library/LibraryActions.h"
#include "../library/LibraryPage.h"
#include "../library/OwnedTitles.h"
#include "../library/RemovedGames.h"
#include "../runners/RunnerUpdater.h"
#include "../runners/RunnersPage.h"
#include "../settings/SettingsPanel.h"
#include "../setup/SetupWindow.h"
#include "../setup/SetupWork.h"
#include "../sidebar/Sidebar.h"
#include "../sidebar/SidebarStyleCard.h"
#include "../sources/SourcePage.h"
#include "../sources/SourceSettingsCard.h"
#include "../sources/Sources.h"
#include "../sources/SourcesPage.h"
#include "../sources/SteamLibraryPick.h"
#include "../system/PackageInstall.h"
#include "../tags/TagsPage.h"
#include "../theme/Icons.h"
#include "../theme/Theme.h"
#include "../updates/MiraUpdater.h"
#include "../updates/UpdateChecker.h"
#include "../updates/UpdateRows.h"
#include "../updates/UpdatesPanel.h"
#include "AboutCard.h"
#include "ErrorCodes.h"
#include "TopBar.h"

namespace {

// Runs `clicked` on a left click of the widget it watches.
class ClickFilter : public QObject {
 public:
  ClickFilter(QObject* parent, std::function<void()> clicked)
      : QObject(parent), clicked_(std::move(clicked)) {}

 protected:
  bool eventFilter(QObject* watched, QEvent* event) override {
    if (event->type() == QEvent::MouseButtonRelease &&
        static_cast<QMouseEvent*>(event)->button() == Qt::LeftButton) {
      clicked_();
      return true;
    }
    return QObject::eventFilter(watched, event);
  }

 private:
  std::function<void()> clicked_;
};

// Only local files can be added: a dropped web link or text is refused.
bool CanAddDrop(const QMimeData* data) {
  if (!data->hasUrls()) return false;
  for (const QUrl& url : data->urls()) {
    if (!url.isLocalFile()) return false;
  }
  return true;
}

}  // namespace

LibraryWindow::LibraryWindow(const mira_gui::FrontendPrefs& prefs, QWidget* parent)
    : QMainWindow(parent) {
  setWindowTitle("Mira");
  // Custom top bar takes over move/resize/minimize/maximize/close, so no OS
  // decoration left.
  setWindowFlags(Qt::Window | Qt::FramelessWindowHint);
  // Sized and centered before the first show: resizing once shown grows the
  // window from its top-left corner, off center.
  QSize size(1180, 720);
  if (prefs.window_width && prefs.window_height)
    size = QSize(*prefs.window_width, *prefs.window_height);
  if (const QScreen* screen = QGuiApplication::primaryScreen()) {
    const QRect available = screen->availableGeometry();
    size = size.boundedTo(available.size());
    setGeometry(QStyle::alignedRect(Qt::LeftToRight, Qt::AlignCenter, size, available));
  } else {
    resize(size);
  }
  if (prefs.window_maximized.value_or(false)) setWindowState(windowState() | Qt::WindowMaximized);

  // Before the widgets that show them are built, so they start right.
  const int max_width = MaxTileWidth(prefs.zoom_by_rows.value_or(false));
  const int tile_width = prefs.tile_width ? std::clamp(*prefs.tile_width, kMinTileWidth, max_width)
                                          : kDefaultTileWidth;
  for (const auto& [id, width] : prefs.source_tile_widths.value_or(std::map<std::string, int>{})) {
    source_tile_widths_[id] = std::clamp(width, kMinTileWidth, kMaxTileWidth);
  }
  for (const auto& [key, width] : prefs.page_tile_widths.value_or(std::map<std::string, int>{})) {
    page_tile_widths_[key] =
        std::clamp(width, kMinTileWidth, key == "hidden" ? max_width : kMaxTileWidth);
  }
  library_tile_width_ = tile_width;

  // The one copy of the library every view reads; see GameLibraryModel.
  library_ = new mira_gui::GameLibraryModel(this);
  library_->install_progress =
      [this](const std::string& id) -> std::optional<mira_gui::DownloadTracker::TileProgress> {
    const mira_gui::DownloadTracker::Entry* entry =
        downloads_->Find(mira_gui::DownloadTracker::KeyFor(mira_gui::DownloadTracker::Kind::Game,
                                                           QString(), QString::fromStdString(id)));
    if (entry == nullptr || entry->state != mira_gui::DownloadTracker::State::Running)
      return std::nullopt;
    return mira_gui::DownloadTracker::TileProgressFor(*entry);
  };
  connect(library_, &mira_gui::GameLibraryModel::Changed, this, &LibraryWindow::LibraryChanged);
  connect(library_, &mira_gui::GameLibraryModel::ShowingHiddenChanged, this,
          &LibraryWindow::ShowingHiddenChanged);
  menus_ = new mira_gui::GameMenus(
      this,
      {.find = [this](const std::string& id) { return FindGame(id); },
       .library = [this]() -> const std::vector<mira_gui::GameSummary>& {
         return library_->Games();
       },
       .install_text = [this](const std::string& id) { return InstallText(id); },
       .install_actions =
           [this](QMenu& menu, const std::string& id) {
             const mira_gui::GameSummary* game = FindGame(id);
             const QString source = game ? QString::fromStdString(game->source) : QString();
             return mira_gui::AddInstallActions(
                 menu, this, *downloads_,
                 downloads_->LiveInstall(source, {}, QString::fromStdString(id)));
           },
       .toggle_running = [this](const std::string& id) { ToggleRunning(id); },
       .launch = [this](const std::string& id,
                        const std::string& option) { LaunchGame(id, option); },
       .open_settings = [this](const std::string& id) { OpenGameDialog(id); },
       .offer_setup = [this](const std::string& id) { OpenGameSetup(id); },
       .remove = [this](const std::vector<std::string>& ids) { AskRemove(ids); },
       .upsert = [this](const std::vector<mira_gui::GameSummary>& games) { UpsertGames(games); }});

  // Before the panel and the grid, because both ask it for covers.
  artwork_ = new mira_gui::ArtworkStore(this);
  connect(artwork_, &mira_gui::ArtworkStore::CoverChanged, this, &LibraryWindow::UpdateTileCover);
  // An animated cover's next frame: only its own tiles are drawn again.
  connect(artwork_, &mira_gui::ArtworkStore::CoverFrame, this,
          [this](const QString& id) { library_->Touch(id.toStdString()); });

  InstallErrorNavigator();

  // Before the top bar, which shows its count.
  downloads_ = new mira_gui::DownloadTracker(this);
  owned_titles_ = new mira_gui::OwnedTitles(this);
  // A game added or removed outside a download Mira follows (a store's own installer, an import)
  // moves its title in or out of Not installed.
  connect(library_, &mira_gui::GameLibraryModel::Changed, this, [this] {
    std::set<std::string> ids;
    for (const mira_gui::GameSummary& game : library_->Games()) ids.insert(game.id);
    if (ids == library_ids_) return;
    const bool first = library_ids_.empty();
    library_ids_ = std::move(ids);
    if (!first) owned_titles_->SyncInstalled(library_->Games());
  });
  removed_games_ = new mira_gui::RemovedGames(this);
  downloads_->game_name = [this](const std::string& id) {
    const mira_gui::GameSummary* game = FindGame(id);
    return game != nullptr ? QString::fromStdString(game->name) : QString();
  };
  downloads_->source_name = [](const QString& id) { return mira_gui::SourceName(id); };
  connect(downloads_, &mira_gui::DownloadTracker::Changed, this, &LibraryWindow::DownloadChanged);
  connect(downloads_, &mira_gui::DownloadTracker::Progressed, this,
          &LibraryWindow::DownloadChanged);
  // A notification the desktop didn't take waits in Activity rather than interrupting.
  mira_gui::notify::SetFallback([tracker = downloads_](mira_gui::notify::Level level,
                                                       const QString& what, const QString& detail,
                                                       const mira_gui::ApiError& cause) {
    tracker->AddNotice(what, detail, level == mira_gui::notify::Level::Error, cause);
  });
  connect(downloads_, &QObject::destroyed, [] { mira_gui::notify::SetFallback({}); });
  downloads_panel_ = new mira_gui::DownloadsPanel(downloads_, artwork_, this);
  connect(downloads_panel_, &mira_gui::DownloadsPanel::LogRequested, this,
          [this](const QString& channel, const QString& title) {
            downloads_panel_->hide();
            mira_gui::LogWindow::Open(this, channel, title);
          });
  connect(downloads_panel_, &mira_gui::DownloadsPanel::ShowGameRequested, this,
          [this](const QString& id) { ShowGame(id.toStdString()); });
  update_checker_ = new mira_gui::UpdateChecker(this);
  runner_updater_ = new mira_gui::RunnerUpdater(downloads_, this);
  mira_updater_ = new mira_gui::MiraUpdater(library_, downloads_, this);
  updates_panel_ =
      new mira_gui::UpdatesPanel(update_checker_, mira_updater_, runner_updater_, downloads_, this);
  connect(update_checker_, &mira_gui::UpdateChecker::Changed, this, &LibraryWindow::SyncUpdates);
  connect(mira_updater_, &mira_gui::MiraUpdater::Changed, this, &LibraryWindow::SyncUpdates);
  connect(mira_updater_, &mira_gui::MiraUpdater::Progress, this, &LibraryWindow::SyncUpdates);

  link_downloads_ = new mira_gui::LinkDownloads(this);
  password_popup_ = new mira_gui::PasswordPopup(link_downloads_, this);
  connect(link_downloads_, &mira_gui::LinkDownloads::Changed, this, [this](const QString& id) {
    for (const mira_gui::DownloadInfo& download : link_downloads_->Downloads()) {
      if (id.isEmpty() || QString::fromStdString(download.id) == id) downloads_->SetLink(download);
    }
  });
  connect(link_downloads_, &mira_gui::LinkDownloads::Removed, downloads_,
          &mira_gui::DownloadTracker::RemoveLink);
  connect(link_downloads_, &mira_gui::LinkDownloads::NoticeChanged, this,
          &LibraryWindow::SyncUpdates);
  connect(downloads_panel_, &mira_gui::DownloadsPanel::ArchiveSetupRequested, this,
          &LibraryWindow::OpenArchive);
  connect(downloads_panel_, &mira_gui::DownloadsPanel::LinkAction, this,
          [this](const QString& id, const QString& action) {
            link_downloads_->Act(id.toStdString(), action.toStdString());
          });
  connect(downloads_panel_, &mira_gui::DownloadsPanel::LinkPasswordRequested, this,
          [this](const QString& id) {
            link_downloads_->Unskip(id.toStdString());
            password_popup_->ShowBelow(top_bar_->activity_button(), id.toStdString());
          });
  connect(downloads_panel_, &mira_gui::DownloadsPanel::ManageRequested, this,
          &LibraryWindow::OpenDownloadsPage);
  connect(downloads_panel_, &mira_gui::DownloadsPanel::FinishedCleared, link_downloads_,
          &mira_gui::LinkDownloads::ClearFinished);

  // The stylesheet re-polishes every widget by itself; what it cannot reach
  // is what we paint: the placeholder covers drawn in the theme's own colors.
  // Connected before the views are built, so it runs before they repaint.
  connect(mira_gui::theme::Notifier::Instance(), &mira_gui::theme::Notifier::Changed, this,
          [this] { artwork_->ThemeChanged(); });

  splitter_ = new QSplitter(Qt::Horizontal, this);
  splitter_->setObjectName("library_splitter");
  sidebar_ = BuildSidebar(prefs);
  splitter_->addWidget(sidebar_);
  // A source page or Runners takes the grid's place here, leaving the sidebar up.
  main_stack_ = new QStackedWidget(this);
  grid_page_ = BuildLibraryPage(prefs, tile_width);
  main_stack_->addWidget(grid_page_);
  // The grid's covers aren't kept behind a source page or Runners; they're fetched again on the way
  // back.
  connect(main_stack_, &QStackedWidget::currentChanged, this, [this] {
    if (main_stack_->currentWidget() == grid_page_) return;
    // After the new page has drawn, so only what it doesn't show goes.
    QTimer::singleShot(1500, this,
                       [this, mark = artwork_->Clock()] { artwork_->ForgetDrawnBefore(mark); });
  });
  splitter_->addWidget(main_stack_);
  splitter_->setStretchFactor(0, 0);
  splitter_->setStretchFactor(1, 1);
  const int sidebar = prefs.sidebar_width.value_or(232);
  splitter_->setSizes({sidebar, std::max(400, width() - sidebar)});
  splitter_->setChildrenCollapsible(false);
  connect(splitter_, &QSplitter::splitterMoved, this, &LibraryWindow::ScheduleSavePrefs);

  // Settings is built lazily by OpenSettings() and covers this slot. A
  // game's edit card is a separate overlay, not a page here.
  content_stack_ = new QStackedWidget(this);
  content_stack_->addWidget(splitter_);

  auto* central = new mira_gui::FramelessRoot(this);
  // StackAll: the game-edit overlay is a chrome sibling, not a
  // content_stack_ page, so the grid/sidebar stay visible (dimmed)
  // underneath. current_widget only picks which one is raised.
  root_stack_ = new QStackedLayout(central);
  root_stack_->setStackingMode(QStackedLayout::StackAll);
  root_stack_->setContentsMargins(0, 0, 0, 0);

  auto* chrome = new QWidget(central);
  chrome->setObjectName("window_chrome");
  chrome->setAttribute(Qt::WA_StyledBackground);
  // The sidebar's color, from the window's top edge down, under the brand and the sidebar.
  sidebar_column_ = new QWidget(chrome);
  sidebar_column_->setObjectName("sidebar_column");
  sidebar_column_->setAttribute(Qt::WA_StyledBackground);
  sidebar_column_->setAttribute(Qt::WA_TransparentForMouseEvents);
  sidebar_column_->lower();
  // Hidden mode's tint behind the top bar, from the sidebar column to the window's edges.
  top_bar_tint_ = new QWidget(chrome);
  top_bar_tint_->setObjectName("top_bar_tint");
  top_bar_tint_->setAttribute(Qt::WA_StyledBackground);
  top_bar_tint_->setAttribute(Qt::WA_TransparentForMouseEvents);
  sidebar_->installEventFilter(this);  // its size and place set the column's
  auto* layout = new QVBoxLayout(chrome);
  layout->setContentsMargins(mira_gui::kResizeMargin, mira_gui::kResizeMargin,
                             mira_gui::kResizeMargin, mira_gui::kResizeMargin);
  layout->setSpacing(0);
  top_bar_ = new mira_gui::TopBar(kMinTileWidth, max_width, tile_width, chrome);
  zoom_ = top_bar_->zoom();
  connect(zoom_, &QSlider::valueChanged, this, &LibraryWindow::Zoom);
  // Let go, a drag settles on the fit nearest the handle.
  connect(zoom_, &QSlider::sliderReleased, this, [this] {
    const mira_gui::TileRow row = ShownTileRow();
    if (row.room <= 0) return;
    const int fitted = mira_gui::FitTileWidth(zoom_->value(), zoom_->value(), row, kMinTileWidth,
                                              MaxTileWidth(row.rows));
    {
      const QSignalBlocker block(zoom_);
      zoom_->setValue(fitted);
    }
    EaseTileWidth(fitted, mira_gui::ZoomMotion::kStepMs);
  });
  connect(top_bar_, &mira_gui::TopBar::ActivityClicked, this,
          [this] { downloads_panel_->ShowBelow(top_bar_->activity_button()); });
  connect(top_bar_, &mira_gui::TopBar::UpdatesClicked, this,
          [this] { updates_panel_->ShowBelow(top_bar_->updates_button()); });
  connect(top_bar_, &mira_gui::TopBar::NoticeClicked, this, [this] {
    switch (notice_) {
      case Notice::None:
        break;
      case Notice::MiraBusy:  // the button only shows how far along it is
        updates_panel_->ShowBelow(top_bar_->updates_button());
        break;
      case Notice::Password:
        password_popup_->ShowBelow(top_bar_->notice_button());
        break;
      case Notice::Failed:
        OpenDownloadsPage();
        break;
      case Notice::Update:
        updates_panel_->StartMira(top_bar_->updates_button());
        break;
    }
  });
  if (QCoreApplication::arguments().contains("--continue-update")) {
    // Restarted partway through a Mira update that steps across releases: the next step.
    update_checker_->Check(/*refresh=*/true, [this] {
      if (mira_gui::MiraEntry(update_checker_->Updates()))
        updates_panel_->StartMira(top_bar_->updates_button());
    });
  } else {
    update_checker_->Check();
  }
  connect(top_bar_, &mira_gui::TopBar::RefreshClicked, this, &LibraryWindow::RefreshLibrary);
  connect(top_bar_, &mira_gui::TopBar::ShortcutsClicked, this,
          [this] { common_.reference->trigger(); });
  connect(top_bar_, &mira_gui::TopBar::AboutClicked, this, &LibraryWindow::OpenAbout);
  connect(top_bar_, &mira_gui::TopBar::BigScreenClicked, this, &LibraryWindow::OpenBigScreen);
  controller_ = new mira_gui::DesktopController(this);
  connect(controller_, &mira_gui::DesktopController::OpenBigScreen, this,
          &LibraryWindow::OpenBigScreen);
  // Without an explicit cursor here, a resize cursor FramelessRoot set at its
  // edge margin would keep showing over the whole window after the drag ends.
  top_bar_->setCursor(Qt::ArrowCursor);
  top_bar_->installEventFilter(this);  // its height sets the tint's
  layout->addWidget(top_bar_);
  content_stack_->setCursor(Qt::ArrowCursor);
  layout->addWidget(content_stack_, /*stretch=*/1);
  root_stack_->addWidget(chrome);

  game_edit_overlay_ = BuildGameEditOverlay();
  root_stack_->addWidget(game_edit_overlay_);
  root_stack_->setCurrentWidget(chrome);

  setCentralWidget(central);

  setAcceptDrops(true);
  drop_overlay_ = new QLabel("Drop to add to Mira", this);
  drop_overlay_->setAlignment(Qt::AlignCenter);
  drop_overlay_->setAttribute(Qt::WA_TransparentForMouseEvents);
  drop_overlay_->setObjectName("drop_overlay");
  const auto size_drop_text = [this] {
    QFont font = QApplication::font();
    font.setBold(true);
    font.setPointSizeF(mira_gui::theme::TextPoints() * 2);
    drop_overlay_->setFont(font);
  };
  size_drop_text();
  connect(mira_gui::theme::Notifier::Instance(), &mira_gui::theme::Notifier::Changed, drop_overlay_,
          size_drop_text);
  drop_overlay_->hide();

  BuildShortcuts();
  UpdateLibraryNavActive();

  // Hidden mode isn't kept: opening on hidden games reads as the library being gone.
  if (prefs.library_filter) {
    grid_page_->SetFilterKey(QString::fromStdString(*prefs.library_filter));
  }
  ApplySettingsPrefs(prefs);

  mira_gui::EventHub* hub = mira_gui::EventHub::Instance();
  connect(hub, &mira_gui::EventHub::Received, this,
          [this](const std::string& type, const std::string& data, bool live) {
            HandleGameEvent(type, data, live);
          });
  connect(hub, &mira_gui::EventHub::ConnectionChanged, this, &LibraryWindow::ConnectionChanged);
  if (auto* supervisor = mira_gui::DaemonSupervisor::Instance()) {
    connect(supervisor, &mira_gui::DaemonSupervisor::Restarted, this, [this] {
      RefreshGames();
      mira_gui::notify::Notice(this, "Mira's background service stopped and was started again",
                               mira_gui::notify::Level::Warning);
    });
    connect(supervisor, &mira_gui::DaemonSupervisor::Lost, this, [this](const QString& error) {
      mira_gui::notify::FailedWithHint(this, "Mira's background service isn't running", error,
                                       "Its logs are in ~/.config/mira/logs");
    });
  }
  hub->Start();

  qApp->installEventFilter(new mira_gui::FocusDropper(this));

  sidebar_->RefreshSources();
  RefreshGames();  // mirad's watcher keeps the library current, so opening scans nothing
}

void LibraryWindow::BuildShortcuts() {
  common_ = mira_gui::shortcuts::Install(
      this,
      {
          {"Ctrl+F", "Focus the search box", "focus_search", "Library"},
          {"Esc", "Clear the search, then the selection", "clear_or_deselect", "Library"},
          {"Ctrl+H", "Show only hidden games, or leave hidden mode", "toggle_hidden", "Library"},
          {"Enter", "Play the selected game, or stop it while it runs", "play_stop", "Library"},
          {"Alt+Enter", "Game settings", "details_settings", "Library"},
          {"Delete", "Remove the selected games", "delete_game", "Library"},
          {"Ctrl++", "Bigger tiles", "zoom_in", "View"},
          {"Ctrl+-", "Smaller tiles", "zoom_out", "View"},
          {"Ctrl+0", "Reset tile size", "reset_zoom", "View"},
          {"F5, Ctrl+R", "Refresh the library", "refresh", "View"},
          {"Ctrl+,", "Settings", "settings", "Everywhere"},
      },
      [this] { return PageChoices(); });

  // Each of these registers with ui/KeyBindings so Settings' Shortcuts
  // category can list and edit it; Ctrl+1…9's per-filter loop below is the
  // one deliberate exception (see its own comment). An `owner` other than the
  // window scopes the shortcut to it and its children.
  auto add_action = [this](QWidget* owner, const QString& id, const QString& label,
                           QKeySequence default_keys, QList<QKeySequence> extra_aliases,
                           auto slot) {
    auto* action = new QAction(owner);
    const QKeySequence primary =
        mira_gui::keybindings::Register(action, id, label, default_keys, extra_aliases);
    QList<QKeySequence> keys{primary};
    keys.append(extra_aliases);
    action->setShortcuts(keys);
    if (owner != this) action->setShortcutContext(Qt::WidgetWithChildrenShortcut);
    connect(action, &QAction::triggered, this, slot);
    owner->addAction(action);
    return action;
  };

  add_action(this, "focus_search", "Focus the search box", QKeySequence(QKeySequence::Find), {},
             [this] {
               if (SourcePageShown()) {
                 source_page_->FocusFilter();
               } else {
                 grid_page_->FocusSearch();
               }
             });

  // One key, three jobs, in the order a user expects to undo them: leave
  // settings first, then clear the search, then clear the selection.
  add_action(this, "clear_or_deselect", "Clear the search, then the selection",
             QKeySequence(Qt::Key_Escape), {}, [this] {
               // A sheet over everything (connecting a saves remote) closes alone.
               const QList<QWidget*> children = findChildren<QWidget*>();
               for (auto it = children.rbegin(); it != children.rend(); ++it) {
                 auto* overlay = dynamic_cast<mira_gui::ModalOverlay*>(*it);
                 if (overlay != nullptr && overlay->isVisible() && overlay->on_escape) {
                   overlay->on_escape();
                   return;
                 }
               }
               if (sources_page_ != nullptr && sources_page_->SetupOpen()) {
                 sources_page_->CloseSetup();
                 return;
               }
               if (SidebarCardOpen()) {
                 CloseSidebarCard();
                 return;
               }
               if (source_page_ != nullptr && source_page_->SettingsModalOpen()) {
                 source_page_->CloseSettingsModal();
                 return;
               }
               if (settings_loading_) {
                 CloseSettings();
                 return;
               }
               if (SettingsOpen()) {
                 RequestCloseSettings();
                 return;
               }
               if (GameEditOpen()) {
                 game_card_->Back();
                 return;
               }
               if (TagPickerShown()) {
                 tags_page_->ClosePicker();
                 return;
               }
               if (SourcePageShown() && source_page_->PickerOpen()) {
                 source_page_->ClosePicker();
                 return;
               }
               if (SourcePageShown() && source_page_->ClearFilter()) return;
               grid_page_->ClearSearchOrSelection();
             });

  add_action(this, "zoom_in", "Bigger tiles", QKeySequence(QKeySequence::ZoomIn),
             {QKeySequence(Qt::CTRL | Qt::Key_Equal)}, [this] { StepZoom(1); });
  add_action(this, "zoom_out", "Smaller tiles", QKeySequence(QKeySequence::ZoomOut), {},
             [this] { StepZoom(-1); });
  add_action(this, "reset_zoom", "Reset tile size", QKeySequence(Qt::CTRL | Qt::Key_0), {}, [this] {
    zoom_->setValue(SourcePageShown() && !tile_size_synced_ ? kDefaultSourceTileWidth
                                                            : kDefaultTileWidth);
  });

  // Ctrl+1 to Ctrl+9 open a page each, picked in the keyboard shortcuts window
  // (app/PageShortcuts.h); the keys themselves stay.
  for (int digit = 0; digit < mira_gui::page_shortcuts::kCount; ++digit) {
    auto* action = new QAction(this);
    action->setShortcut(mira_gui::page_shortcuts::Keys(digit));
    connect(action, &QAction::triggered, this, [this, digit] { JumpToPage(digit); });
    addAction(action);
  }

  // Hidden mode, on every page: each lists only hidden games until it's pressed again.
  hidden_action_ =
      add_action(this, "toggle_hidden", "Show only hidden games, or leave hidden mode",
                 QKeySequence(Qt::CTRL | Qt::Key_H), {}, [this] { ToggleHiddenMode(); });
  // Held down, it would flip the whole window's style at the key repeat rate.
  hidden_action_->setAutoRepeat(false);
  qApp->installEventFilter(this);  // input anywhere keeps unlocked hidden games unlocked
  grid_page_->SetHiddenShortcut(HiddenShortcut());

  // Neither is a menu entry anymore (both are sidebar rows now), kept here
  // so their shortcuts and Settings-screen Shortcuts-category listing
  // survive the menu trim.
  add_action(this, "settings", "Settings", QKeySequence(Qt::CTRL | Qt::Key_Comma), {},
             [this] { OpenSettings(); });
  // No default keys; Settings can give them some.
  add_action(this, "open_tags", "Tags", QKeySequence(), {}, [this] { OpenTags(); });
  add_action(this, "open_runners", "Runners", QKeySequence(), {}, [this] { OpenRunners(); });
  add_action(this, "open_downloads", "Downloads", QKeySequence(), {},
             [this] { OpenDownloadsPage(); });
  // F5 is the platform's own Refresh; Ctrl+R is the one every browser
  // taught, and a second binding costs nothing.
  add_action(this, "refresh", "Refresh the library", QKeySequence(QKeySequence::Refresh),
             {QKeySequence(Qt::CTRL | Qt::Key_R)}, [this] { RefreshLibrary(); });

  // Qt::Key_Enter is the keypad one, a separate key from Qt::Key_Return,
  // and binding only Return would leave it dead.
  // Scoped to the grid, not the window: Delete and Enter still have to mean
  // what they mean inside the search box, and a keystroke aimed at a text
  // field mustn't reach the library instead.
  QWidget* grid_scope = grid_page_->ShortcutScope();
  add_action(grid_scope, "play_stop", "Play the selected game, or stop it while it runs",
             QKeySequence(Qt::Key_Return), {QKeySequence(Qt::Key_Enter)}, [this] {
               const mira_gui::GameSummary* game = FindGame(grid_page_->SelectedId());
               if (game == nullptr || !mira_gui::CanPlayOrStop(*game)) return;
               ToggleRunning(std::string(game->id));
             });

  add_action(grid_scope, "details_settings", "Game settings",
             QKeySequence(Qt::ALT | Qt::Key_Return), {QKeySequence(Qt::ALT | Qt::Key_Enter)},
             [this] {
               const std::string id = grid_page_->SelectedId();
               if (!id.empty()) OpenGameDialog(id);
             });

  add_action(grid_scope, "delete_game", "Remove the selected games", QKeySequence(Qt::Key_Delete),
             {}, [this] {
               std::vector<std::string> ids;
               for (const auto& [id, name] : grid_page_->SelectedGames()) ids.push_back(id);
               if (!ids.empty()) AskRemove(ids);
             });
}

void LibraryWindow::ApplySettingsPrefs(const mira_gui::FrontendPrefs& prefs) {
  controller_->ApplyPrefs(prefs);
  sidebar_->ApplyPrefs(prefs);
  tile_size_synced_ = prefs.tile_size_synced.value_or(false);
  drag_select_ = prefs.drag_select.value_or(true);
  double_click_play_ = prefs.double_click_play.value_or(true);
  close_to_tray_ = prefs.close_to_tray.value_or(true);
  mira_gui::system::SetCopyCommands(prefs.copy_commands.value_or(false));
  mira_gui::SetReduceAnimations(prefs.reduce_animations.value_or(false));
  if (source_page_ != nullptr) source_page_->SetDragSelectEnabled(drag_select_);
  UpdateLibraryNavActive();  // the slider follows tile_size_synced_
  const bool rows = prefs.zoom_by_rows.value_or(false);
  grid_page_->ApplyPrefs(prefs);
  // The other way of zooming snaps the tiles to its nearest fit now.
  if (std::exchange(zoom_by_rows_, rows) != rows && GridShown()) {
    SyncZoom();
    Zoom(std::min(ShownTileWidth(), MaxTileWidth(rows)));
  }
}

void LibraryWindow::ApplyChangedPrefs(const std::string& payload) {
  // An echo of the window's own layout save, or of Settings' save, changes nothing here.
  std::optional<mira_gui::api::ChangedPrefs> changed = mira_gui::api::ParseChangedPrefs(payload);
  if (!changed || changed->fingerprint == applied_prefs_) return;
  applied_prefs_ = std::move(changed->fingerprint);
  mira_gui::ApplyAppearance(changed->prefs);
  ApplySettingsPrefs(changed->prefs);
}

void LibraryWindow::ScheduleSavePrefs() {
  // Before it's shown, "changes" are just the saved layout being applied.
  if (!isVisible()) return;
  if (save_prefs_timer_ == nullptr) {
    save_prefs_timer_ = new QTimer(this);
    save_prefs_timer_->setSingleShot(true);
    // Long enough that dragging the zoom slider or the window edge saves once.
    save_prefs_timer_->setInterval(1000);
    connect(save_prefs_timer_, &QTimer::timeout, this, [this] {
      mira_gui::api::SaveFrontendPrefsAsync(this, LayoutPrefs(),
                                            [](mira_gui::PatchConfigResult) {});
    });
  }
  save_prefs_timer_->start();
}

void LibraryWindow::FlushPrefs(bool quitting) {
  if (save_prefs_timer_ == nullptr || !save_prefs_timer_->isActive()) return;
  save_prefs_timer_->stop();
  if (!quitting) {
    mira_gui::api::SaveFrontendPrefsAsync(this, LayoutPrefs(), [](mira_gui::PatchConfigResult) {});
    return;
  }
  // Blocking: an async save's thread might not reach the socket before the
  // process exits. Failure isn't reported: the cost is a layout, not data.
  mira_gui::api::SaveFrontendPrefsBlocking(LayoutPrefs());
}

mira_gui::FrontendPrefs LibraryWindow::LayoutPrefs() const {
  mira_gui::FrontendPrefs prefs;
  // The unmaximized size, or a restart would open a normal window as big as the screen.
  const QSize normal = isMaximized() || isFullScreen() ? normalGeometry().size() : size();
  if (normal.isValid()) {
    prefs.window_width = normal.width();
    prefs.window_height = normal.height();
  }
  prefs.window_maximized = isMaximized();
  prefs.tile_width = library_tile_width_;
  prefs.source_tile_widths = source_tile_widths_;
  prefs.page_tile_widths = page_tile_widths_;
  prefs.library_filter = grid_page_->FilterKey().toStdString();
  prefs.sort_by = grid_page_->SortKey();
  prefs.sort_descending = grid_page_->SortDescending();
  prefs.not_installed_sort = grid_page_->TitleSortKey();
  prefs.achievements_order = mira_gui::AchievementsPage::RememberedOrder();
  const QList<int> sizes = splitter_->sizes();
  if (sizes.size() == 2) prefs.sidebar_width = sizes[0];
  return prefs;
}

void LibraryWindow::resizeEvent(QResizeEvent* event) {
  QMainWindow::resizeEvent(event);
  SizeGameEditCard(game_card_);
  SizeSourcesCard();
  if (drop_overlay_) drop_overlay_->setGeometry(rect());
  ScheduleSavePrefs();
}

void LibraryWindow::dragEnterEvent(QDragEnterEvent* event) {
  if (!CanAddDrop(event->mimeData())) {
    event->ignore();
    return;
  }
  event->acceptProposedAction();
  // On an emulator's page the files are its games.
  drop_overlay_->setText(SourcePageShown() && source_page_->TakesDroppedFiles()
                             ? "Drop to add to " + source_page_->Source().name
                             : QString("Drop to add to Mira"));
  drop_overlay_->setGeometry(rect());
  drop_overlay_->show();
  drop_overlay_->raise();
}

void LibraryWindow::dragMoveEvent(QDragMoveEvent* event) {
  if (!CanAddDrop(event->mimeData())) {
    event->ignore();
    return;
  }
  event->acceptProposedAction();
  drop_overlay_->show();
  drop_overlay_->raise();
}

void LibraryWindow::dragLeaveEvent(QDragLeaveEvent* event) {
  QMainWindow::dragLeaveEvent(event);
  drop_overlay_->hide();
}

void LibraryWindow::dropEvent(QDropEvent* event) {
  drop_overlay_->hide();
  event->acceptProposedAction();
  if (SourcePageShown() && source_page_->TakesDroppedFiles()) {
    std::vector<std::string> paths;
    for (const QUrl& url : event->mimeData()->urls())
      paths.push_back(url.toLocalFile().toStdString());
    source_page_->AddDroppedFiles(paths);
    return;
  }
  // One thing opens its page in Add games; several are each moved in by Mira's guess.
  const QList<QUrl> urls = event->mimeData()->urls();
  if (urls.size() == 1) return OpenAddGames(urls.front().toLocalFile());
  for (const QUrl& url : urls) ImportDropped(url.toLocalFile());
}

void LibraryWindow::ImportDropped(const QString& path) {
  const QString filename = QFileInfo(path).fileName();
  mira_gui::api::ClassifyImportAsync(
      this, path.toStdString(), [this, path, filename](mira_gui::ImportGuessResult result) {
        if (!result.ok) {
          mira_gui::notify::FailedRequest(this, "Could not add " + filename + ".", result.error);
          return;
        }
        // An installer, or something Mira can't tell is a game or an app, needs the card's page.
        if (result.installer || (result.kind != "game" && result.kind != "app")) {
          OpenAddGames(path);
          return;
        }
        const QString name = result.name.empty() ? filename : QString::fromStdString(result.name);
        mira_gui::api::ImportPathAsync(
            this, path.toStdString(), result.kind, [this, name](mira_gui::ImportPathResult moved) {
              if (!moved.ok)
                mira_gui::notify::FailedRequest(this, "Could not add " + name + ".", moved.error);
            });
      });
}

void LibraryWindow::OpenAddGames(const QString& path) {
  auto* card = new mira_gui::AddGamesCard();
  connect(card, &mira_gui::AddGamesCard::DownloadStarted, this, &LibraryWindow::OpenDownloadsPage,
          Qt::QueuedConnection);
  connect(
      card, &mira_gui::AddGamesCard::SetupRequested, this,
      [this](const QString& id) { OpenGameSetup(id.toStdString()); }, Qt::QueuedConnection);
  connect(card, &mira_gui::AddGamesCard::AddingWithoutSetup, this,
          [this](const QString& path) { skip_setup_path_ = path.toStdString(); });
  mira_gui::cards::Show(this, card);
  if (!path.isEmpty()) card->OpenPath(path);
}

void LibraryWindow::showEvent(QShowEvent* event) {
  artwork_->Restore();
  QMainWindow::showEvent(event);
  ShowNextCard();
}

void LibraryWindow::ClosePagesForTray() {
  CloseSourcesPage();
  if (settings_loading_ || (SettingsOpen() && !settings_panel_->IsDirty())) CloseSettings();
  if (GameEditOpen() && !game_card_->IsDirty()) CloseGameEdit();
  mira_gui::SourceSettingsCard* card = source_page_ != nullptr ? source_page_->Card() : nullptr;
  if (source_page_ != nullptr && (card == nullptr || !card->IsDirty())) CloseSource();
  CloseRunners();
  CloseDownloadsPage();
  CloseTags();
  HideHoverCard();
}

void LibraryWindow::changeEvent(QEvent* event) {
  if (event->type() == QEvent::WindowStateChange) ScheduleSavePrefs();
  QMainWindow::changeEvent(event);
}

void LibraryWindow::QuitOrClose() {
  if (mira_gui::tray::IsManaged(this)) {
    mira_gui::tray::RequestQuit();
  } else {
    close();
  }
}

void LibraryWindow::closeEvent(QCloseEvent* event) {
  // Only for the window Attach() made the tray's; a secondary window
  // closes for real either way, since nothing would bring it back.
  if (mira_gui::tray::IsManaged(this) && !mira_gui::tray::Quitting() && !close_to_tray_) {
    // Quits as the tray's Quit does, which closes this window again to ask what quitting asks.
    event->ignore();
    QTimer::singleShot(0, this, [] { mira_gui::tray::RequestQuit(); });
    return;
  }
  if (mira_gui::tray::IsManaged(this) && !mira_gui::tray::Quitting()) {
    FlushPrefs(/*quitting=*/false);  // the process stays, so the save needn't freeze the window
    event->ignore();
    hide();
    // Nothing is drawn from the tray: its pages and art go until the window is back.
    ClosePagesForTray();
    artwork_->Release();
    return;
  }

  // The questions quitting asks are answered first, then Quit runs again and closes for real.
  if (!quit_answered_ && QuitAsks()) {
    event->ignore();
    AskBeforeQuit();
    return;
  }
  quit_answered_ = false;

  FlushPrefs();
  mira_gui::api::ClearArtThumbsBlocking();
  if (hidden_password_ && !hidden_locked_) mira_gui::api::LockHiddenNow();
  QMainWindow::closeEvent(event);
}

bool LibraryWindow::QuitAsks() const {
  const mira_gui::SourceSettingsCard* card =
      source_page_ != nullptr ? source_page_->Card() : nullptr;
  return (downloads_ != nullptr && downloads_->RunningCount() > 0) ||
         (card != nullptr && card->IsDirty()) ||
         (settings_panel_ != nullptr && settings_panel_->IsDirty()) ||
         (game_card_ != nullptr && GameEditOpen() && game_card_->IsDirty());
}

void LibraryWindow::AskBeforeQuit() {
  // Quitting from the tray or big screen finds this window hidden: what it asks about is here.
  const auto shown = [this]() -> QWidget* {
    if (big_screen_ != nullptr && big_screen_->isVisible()) return big_screen_;
    if (!isVisible()) {
      show();
      raise();
      activateWindow();
    }
    return this;
  };
  // Posted: a close can't start from inside the one still running.
  const auto quit = [this] {
    quit_answered_ = true;
    QTimer::singleShot(0, this, &LibraryWindow::QuitOrClose);
  };
  // Unsaved Settings or game edits: saved first, or left. Last, since saving takes a moment.
  const auto edits = [this, shown, quit] {
    const bool settings_dirty = settings_panel_ != nullptr && settings_panel_->IsDirty();
    const bool game_dirty = game_card_ != nullptr && GameEditOpen() && game_card_->IsDirty();
    if (!settings_dirty && !game_dirty) return quit();
    shown();
    if (settings_dirty) return RequestCloseSettings(quit);
    RequestCloseGameEdit(quit);
  };
  // A source page's unsaved settings.
  const auto source = [this, shown, edits] {
    mira_gui::SourceSettingsCard* card = source_page_ != nullptr ? source_page_->Card() : nullptr;
    if (card == nullptr || !card->IsDirty()) return edits();
    shown();
    ConfirmLeaveSource(edits);
  };
  // mirad stops with the GUI that started it, cancelling what it's doing.
  const int running = downloads_ != nullptr ? downloads_->RunningCount() : 0;
  if (running == 0) return source();
  mira_gui::notify::Confirm(
      shown(), "Quit Mira?",
      running == 1 ? "An install or download is still running. Quitting cancels it."
                   : QString("%1 installs or downloads are still running. Quitting cancels them.")
                         .arg(running),
      "Quit", source, /*destructive=*/true);
}

void LibraryWindow::OpenRunners() {
  if (!LeaveOverlays([this] { OpenRunners(); })) return;
  if (runners_page_ != nullptr) {
    UpdateLibraryNavActive();
    return;
  }
  if (source_page_ != nullptr && !CloseSource([this] { OpenRunners(); })) return;
  CloseTags();
  CloseSourcesPage();
  CloseDownloadsPage();
  runners_page_ = new mira_gui::RunnersPage(downloads_, runner_updater_, this);
  runners_page_->SetGames(ShownGames());
  main_stack_->addWidget(runners_page_);
  main_stack_->setCurrentWidget(runners_page_);
  SetSourceControlsEnabled(false);
  UpdateLibraryNavActive();
}

void LibraryWindow::CloseRunners() {
  if (runners_page_ == nullptr) return;
  main_stack_->setCurrentWidget(grid_page_);
  main_stack_->removeWidget(runners_page_);
  runners_page_->deleteLater();
  runners_page_ = nullptr;
  SetSourceControlsEnabled(true);
  UpdateLibraryNavActive();
}

bool LibraryWindow::TagsShown() const {
  return tags_page_ != nullptr && main_stack_->currentWidget() == tags_page_;
}

void LibraryWindow::BuildTagsPage() {
  tags_page_ = new mira_gui::TagsPage(artwork_, this);
  tags_page_->SetGames(library_->Games());
  tags_page_->SetShowingHidden(library_->ShowingHidden());
  tags_page_->SetTileWidth(PageTileWidth("tags"));
  connect(tags_page_, &mira_gui::TagsPage::GamesChanged, this, &LibraryWindow::UpsertGames);
  // Ctrl+wheel over the picker's covers.
  connect(tags_page_, &mira_gui::TagsPage::ZoomRequested, this,
          [this](int steps) { StepZoom(steps); });
  connect(tags_page_, &mira_gui::TagsPage::PickerToggled, this, [this] {
    // Its covers follow a zoom only while shown; it catches up as it opens.
    if (TagPickerShown()) tags_page_->SetTileWidth(PageTileWidth("tags"));
    UpdateLibraryNavActive();
  });
  main_stack_->addWidget(tags_page_);
}

void LibraryWindow::OpenTags() {
  if (!LeaveOverlays([this] { OpenTags(); })) return;
  if (TagsShown() || tags_page_ != nullptr) {  // shown, or loading to show
    UpdateLibraryNavActive();
    return;
  }
  if (!ConfirmLeaveSource([this] { OpenTags(); })) return;
  BuildTagsPage();
  // Shown once loaded, where the page it replaces closes: before that its cards are empty.
  connect(
      tags_page_, &mira_gui::TagsPage::Ready, this,
      [this] {
        if (source_page_ != nullptr && !CloseSource([this] { OpenTags(); })) return CloseTags();
        CloseRunners();
        CloseDownloadsPage();
        CloseSourcesPage();
        main_stack_->setCurrentWidget(tags_page_);
        if (TagPickerShown()) tags_page_->SetTileWidth(PageTileWidth("tags"));
        SetSourceControlsEnabled(false);
        UpdateLibraryNavActive();
      },
      Qt::SingleShotConnection);
  connect(tags_page_, &mira_gui::TagsPage::LoadFailed, this, &LibraryWindow::CloseTags);
}

void LibraryWindow::CloseTags() {
  if (tags_page_ == nullptr) return;
  const bool shown = TagsShown();
  if (shown) {
    tags_page_->Leave();
    main_stack_->setCurrentWidget(grid_page_);
  }
  main_stack_->removeWidget(tags_page_);
  tags_page_->deleteLater();
  tags_page_ = nullptr;
  if (shown) SetSourceControlsEnabled(true);
  UpdateLibraryNavActive();
}

mira_gui::SetupWindow* LibraryWindow::OpenSetup(const mira_gui::FrontendPrefs& prefs) {
  auto* work = new mira_gui::SetupWork(downloads_, this);
  connect(work, &mira_gui::SetupWork::SourcesChanged, sidebar_, &mira_gui::Sidebar::RefreshSources);
  auto* setup = new mira_gui::SetupWindow(services(), work, prefs, this);
  setup->show();
  return setup;
}

void LibraryWindow::OpenAbout() {
  mira_gui::cards::Show(this, new mira_gui::AboutCard());
}

mira_gui::Sidebar* LibraryWindow::BuildSidebar(const mira_gui::FrontendPrefs& prefs) {
  using mira_gui::Sidebar;
  auto* sidebar = new Sidebar(library_, artwork_, update_checker_, prefs, this);
  sidebar->SetOwnedTitles(owned_titles_);
  sidebar->SetRemovedGames(removed_games_);
  connect(sidebar, &Sidebar::LibraryClicked, this, &LibraryWindow::ShowLibrary);
  connect(sidebar, &Sidebar::RunnersClicked, this, &LibraryWindow::OpenRunners);
  // A second click goes back to the library.
  connect(sidebar, &Sidebar::DownloadsClicked, this,
          [this] { downloads_page_ != nullptr ? ShowLibrary() : OpenDownloadsPage(); });
  connect(sidebar, &Sidebar::SettingsRequested, this, &LibraryWindow::OpenSettings);
  connect(sidebar, &Sidebar::SourceClicked, this, &LibraryWindow::OpenSource);
  connect(sidebar, &Sidebar::ManageSourcesRequested, this, [this] { OpenSourcesPage(false); });
  connect(sidebar, &Sidebar::SourceRemoved, this, [this](const QString& id) {
    if (source_page_ == nullptr || source_page_->Source().id != id) return;
    if (mira_gui::SourceSettingsCard* card = source_page_->Card()) card->Discard();
    CloseSource();
  });
  connect(sidebar, &Sidebar::StyleRequested, this, &LibraryWindow::OpenSidebarStyle);
  connect(sidebar, &Sidebar::TagsClicked, this,
          [this] { TagsShown() ? ShowLibrary() : OpenTags(); });
  connect(sidebar, &Sidebar::PlayRequested, this, &LibraryWindow::RowClicked);
  connect(sidebar, &Sidebar::GameMenuRequested, this,
          [this](const std::string& id, const QPoint& pos) {
            // A row that's part of a larger selection acts for all of it, as a tile does.
            const auto selected = grid_page_->SelectedGames();
            if (selected.size() > 1 &&
                std::ranges::contains(selected, id, &std::pair<std::string, QString>::first)) {
              std::vector<std::string> ids;
              for (const auto& [game_id, name] : selected) ids.push_back(game_id);
              menus_->ShowBatchMenu(ids, pos);
              return;
            }
            menus_->ShowGameMenu(id, pos);
          });
  connect(sidebar, &Sidebar::HoverRequested, this,
          [this](const std::string& id, const QRect& anchor, const QString& hint) {
            if (const mira_gui::GameSummary* game = FindGame(id))
              ShowHoverCardFor(*game, anchor, hint);
          });
  connect(sidebar, &Sidebar::HoverEnded, this, &LibraryWindow::HideHoverCard);
  connect(sidebar, &Sidebar::SourcesChanged, this, [this] {
    if (sources_page_ == nullptr) return;
    sources_page_->SetEntries(sidebar_->SourceEntries());
    sources_page_->SetHiddenSidebar(library_->ShowingHidden(), sidebar_->HiddenSidebarMirrors());
  });
  return sidebar;
}

mira_gui::LibraryPage* LibraryWindow::BuildLibraryPage(const mira_gui::FrontendPrefs& prefs,
                                                       int tile_width) {
  auto* page = new mira_gui::LibraryPage(library_, artwork_, prefs.sort_by.value_or("name"),
                                         prefs.sort_descending.value_or(false), tile_width, this);
  page->SetTitleSortKey(prefs.not_installed_sort.value_or("store"));
  if (prefs.achievements_order)
    mira_gui::AchievementsPage::SetRememberedOrder(*prefs.achievements_order);
  connect(page, &mira_gui::LibraryPage::FilterChanged, this, &LibraryWindow::ScheduleSavePrefs);
  connect(page, &mira_gui::LibraryPage::SortChanged, this, &LibraryWindow::ScheduleSavePrefs);
  connect(page, &mira_gui::LibraryPage::GameActivated, this, [this](const std::string& id) {
    const mira_gui::GameSummary* game = FindGame(id);
    if (game == nullptr) return;
    if (!double_click_play_ && game->status != "not_set_up") {
      ExplainDoubleClickOff(id);
      return;
    }
    if (mira_gui::CanPlayOrStop(*game)) ToggleRunning(id);
  });
  connect(page, &mira_gui::LibraryPage::PlayRequested, this, &LibraryWindow::RowClicked);
  page->SetOwnedTitles(owned_titles_);
  page->title_progress =
      [this](const QString& source,
             const QString& ref) -> std::optional<mira_gui::DownloadTracker::TileProgress> {
    const mira_gui::DownloadTracker::Entry* entry = downloads_->Find(
        mira_gui::DownloadTracker::KeyFor(mira_gui::DownloadTracker::Kind::Title, source, ref));
    if (entry == nullptr || entry->state != mira_gui::DownloadTracker::State::Running)
      return std::nullopt;
    return mira_gui::DownloadTracker::TileProgressFor(*entry);
  };
  page->install_actions = [this](QMenu& menu, const QString& source, const QString& ref) {
    return mira_gui::AddInstallActions(menu, this, *downloads_,
                                       downloads_->LiveInstall(source, ref, {}));
  };
  connect(page, &mira_gui::LibraryPage::TitleCoverRequested, this, &LibraryWindow::OpenTitleCover);
  connect(page, &mira_gui::LibraryPage::InstallTitleRequested, this,
          [this](const QString& source, const QString& ref) {
            const auto install = [this, source, ref](const std::string& library) {
              mira_gui::api::InstallStoreTitleAsync(
                  this, source.toStdString(), ref.toStdString(), /*update=*/false,
                  [this](mira_gui::StoreActionResult result) {
                    // Progress and the outcome arrive as events.
                    if (!result.ok)
                      mira_gui::notify::FailedRequest(this, "Could not start the install",
                                                      result.error);
                  },
                  library);
            };
            if (source == "steam")
              mira_gui::PickSteamLibrary(this, ref.toStdString(), install);
            else
              install({});
          });
  connect(page, &mira_gui::LibraryPage::GameMenuRequested, this,
          [this](const std::string& id, const QPoint& pos) { menus_->ShowGameMenu(id, pos); });
  connect(page, &mira_gui::LibraryPage::BatchMenuRequested, this,
          [this](const std::vector<std::string>& ids, const QPoint& pos) {
            menus_->ShowBatchMenu(ids, pos);
          });
  connect(page, &mira_gui::LibraryPage::HoverRequested, this,
          [this](const std::string& id, const QRect& anchor) {
            // Nothing to preview once the grid isn't on screen.
            const mira_gui::GameSummary* game = FindGame(id);
            if (GridShown() && game != nullptr) ShowHoverCardFor(*game, anchor);
          });
  connect(page, &mira_gui::LibraryPage::HoverEnded, this, &LibraryWindow::HideHoverCard);
  connect(page, &mira_gui::LibraryPage::ZoomStepped, this, [this](int steps) { StepZoom(steps); });
  connect(page, &mira_gui::LibraryPage::RowRoomChanged, this, &LibraryWindow::SyncZoomSoon);
  return page;
}

void LibraryWindow::Zoom(int width) {
  ScheduleSavePrefs();
  // Tiles grow or shrink to fill their row exactly; a resize later leaves the spare on the right.
  const mira_gui::TileRow row = ShownTileRow();
  mira_gui::ZoomMotion& motion = mira_gui::ZoomMotion::Instance();
  if (row.room <= 0) {
    motion.Stop();
    ApplyTileWidth(width);
    return;
  }
  // A drag follows the handle at any size, eased just enough to smooth the pointer's jumps.
  if (zoom_->isSliderDown()) {
    EaseTileWidth(width, mira_gui::ZoomMotion::kDragMs);
    return;
  }
  const int from = motion.Running() ? qRound(motion.Target()) : ShownTileWidth();
  const int fitted =
      mira_gui::FitTileWidth(width, from, row, kMinTileWidth, MaxTileWidth(row.rows));
  {
    const QSignalBlocker block(zoom_);
    zoom_->setValue(fitted);
  }
  if (fitted != from) EaseTileWidth(fitted, mira_gui::ZoomMotion::kStepMs);
}

void LibraryWindow::EaseTileWidth(int width, int ms) {
  mira_gui::ZoomMotion& motion = mira_gui::ZoomMotion::Instance();
  if (width == (motion.Running() ? qRound(motion.Target()) : ShownTileWidth())) return;
  if (SourcePageShown()) {
    source_page_->ZoomTowards(width);
  } else if (GridShown()) {
    grid_page_->ZoomTowards(width);
  }
  if (!zoom_connected_) {
    zoom_connected_ = true;
    connect(&motion, &mira_gui::ZoomMotion::Frame, this,
            [this, &motion] { ApplyTileWidth(qRound(motion.Width())); });
  }
  // Reduced animations still ease the size; only the tiles sliding between rows is left out.
  motion.Start(this, ShownTileWidth(), width, ms);
}

void LibraryWindow::StepZoom(int steps) {
  // Straight to Zoom, not through the slider: at its end the value doesn't change, and tiles a
  // resize left off the row's fits still snap to one.
  Zoom(std::clamp(zoom_->value() + steps * zoom_->pageStep(), zoom_->minimum(), zoom_->maximum()));
}

// Unlike a width zoom's spare on the right, rows that filled a taller grid leave part of a row.
void LibraryWindow::RefitRows() {
  if (zoom_ == nullptr || !zoom_by_rows_ || !GridShown() || zoom_->isSliderDown()) return;
  if (mira_gui::ZoomMotion::Instance().Running()) return;
  const mira_gui::TileRow row = ShownTileRow();
  if (row.room <= 0) return;
  const int width = ShownTileWidth();
  const int fitted = mira_gui::FitTileWidth(width, width, row, kMinTileWidth, MaxTileWidth(true));
  if (fitted != width) {
    ApplyTileWidth(fitted);
    ScheduleSavePrefs();
  } else {
    grid_page_->SetTileWidth(width);  // its height follows the room
  }
}

void LibraryWindow::ApplyTileWidth(int width) {
  if (tile_size_synced_) {
    library_tile_width_ = width;
    grid_page_->SetTileWidth(width);
    if (TagPickerShown()) tags_page_->SetTileWidth(width);
    if (SourcePageShown()) source_page_->SetTileWidth(width);
    return;
  }
  if (SourcePageShown()) {
    source_tile_widths_[source_page_->property("source_id").toString().toStdString()] = width;
    source_page_->SetTileWidth(width);
  } else if (TagPickerShown()) {
    page_tile_widths_["tags"] = width;
    tags_page_->SetTileWidth(width);
  } else {
    (library_->ShowingHidden() ? page_tile_widths_["hidden"] : library_tile_width_) = width;
    grid_page_->SetTileWidth(width);
  }
}

int LibraryWindow::ShownTileWidth() const {
  if (SourcePageShown()) return SourceTileWidth(source_page_->property("source_id").toString());
  if (TagPickerShown()) return PageTileWidth("tags");
  return grid_page_->TileWidth();
}

int LibraryWindow::PageTileWidth(const std::string& key) const {
  if (tile_size_synced_) return library_tile_width_;
  const auto it = page_tile_widths_.find(key);
  return it == page_tile_widths_.end() ? library_tile_width_ : it->second;
}

mira_gui::TileRow LibraryWindow::ShownTileRow() const {
  if (GridShown()) return grid_page_->Row();
  if (SourcePageShown()) return source_page_->Row();
  if (TagPickerShown()) return tags_page_->Row();
  return {};
}

int LibraryWindow::SourceTileWidth(const QString& id) const {
  if (tile_size_synced_) return library_tile_width_;
  const auto it = source_tile_widths_.find(id.toStdString());
  return it == source_tile_widths_.end() ? kDefaultSourceTileWidth : it->second;
}

bool LibraryWindow::SourcePageShown() const {
  return source_page_ != nullptr && content_stack_->currentWidget() == splitter_ &&
         main_stack_->currentWidget() == source_page_;
}

void LibraryWindow::SyncZoom() {
  if (zoom_ == nullptr) return;
  const bool source = SourcePageShown();
  const QSignalBlocker block(zoom_);  // showing a page's size isn't changing it
  // From the smallest to the largest width that fills the row, so the slider's ends are the zoom's
  // and a drag never shows a size it won't keep.
  const mira_gui::TileRow row = ShownTileRow();
  const int max = MaxTileWidth(row.rows);
  zoom_->setRange(mira_gui::FitTileWidth(kMinTileWidth, kMinTileWidth, row, kMinTileWidth, max),
                  mira_gui::FitTileWidth(max, max, row, kMinTileWidth, max));
  zoom_->setValue(ShownTileWidth());
  zoom_->setEnabled(!GameEditOpen() && (source || GridShown() || TagPickerShown()));
}

void LibraryWindow::SyncZoomSoon() {
  if (!std::exchange(zoom_sync_queued_, true)) {
    QTimer::singleShot(0, this, [this] {
      zoom_sync_queued_ = false;
      RefitRows();
      SyncZoom();
    });
  }
}

bool LibraryWindow::TagPickerShown() const {
  return tags_page_ != nullptr && content_stack_->currentWidget() == splitter_ &&
         main_stack_->currentWidget() == tags_page_ && tags_page_->PickerOpen();
}

void LibraryWindow::UpdateTileCover(const QString& id) {
  if (source_page_ != nullptr) source_page_->UpdateCover(id);
  grid_page_->UpdateCover(id.toStdString());
  // Whether or not the game has a tile.
  if (game_card_ != nullptr) game_card_->UpdateCover(id.toStdString());
  // Every view of that game repaints its row.
  library_->Touch(id.toStdString());
}

void LibraryWindow::InstallErrorNavigator() {
  const auto find_source = [](const std::string& id) {
    return mira_gui::FindSourceInfo(QString::fromStdString(id));
  };
  QPointer<LibraryWindow> self(this);
  mira_gui::error_help::Navigator nav;
  nav.open_setting = [self](const QString& key) {
    if (self) self->OpenSettings(key);
  };
  nav.open_runners = [self] {
    if (self) self->OpenRunners();
  };
  nav.open_source = [self, find_source](const std::string& id) {
    if (const mira_gui::SourceInfo* source = find_source(id); self && source != nullptr)
      self->OpenSource(*source);
  };
  nav.open_game_settings = [self](const std::string& id) {
    if (self) self->OpenGameDialog(id);
  };
  nav.open_game_saves = [self](const std::string& id) {
    if (!self) return;
    self->OpenGameDialog(id);
    if (self->game_card_ != nullptr && self->game_card_->id() == id) self->game_card_->OpenSaves();
  };
  nav.view_log = [self](const std::string& id) {
    if (!self) return;
    const mira_gui::GameSummary* game = self->FindGame(id);
    mira_gui::actions::ViewLog(self, id,
                               game != nullptr ? QString::fromStdString(game->name) : QString());
  };
  nav.winetricks = [self](const std::string& id, const QString& verb) {
    if (!self) return;
    const mira_gui::GameSummary* game = self->FindGame(id);
    mira_gui::actions::RunWinetricks(
        self, id, game != nullptr ? QString::fromStdString(game->name) : QString(), verb);
  };
  nav.install = [self](const std::string& id) {
    if (self) self->OpenGameSetup(id);
  };
  nav.install_packages = [self](const std::string& feature) {
    if (self) mira_gui::system::EnsurePackages(self, feature, "Mira", [](bool) {});
  };
  nav.download_through_service = [self](const std::string& id) {
    if (self) self->link_downloads_->Act(id, "service");
  };
  nav.start_daemon = [] {
    if (auto* supervisor = mira_gui::DaemonSupervisor::Instance()) supervisor->EnsureRunning();
  };
  nav.source_name = [find_source](const std::string& id) {
    const mira_gui::SourceInfo* source = find_source(id);
    return source != nullptr ? source->name : QString();
  };
  mira_gui::error_help::SetNavigator(std::move(nav));
}

void LibraryWindow::ShowSteamGridDbNotice(const mira_gui::ApiError& error) {
  // Only while a refresh asked for art: a background fetch after a scan hitting this would
  // otherwise nag on every launch. Once per session, however many games report it. mirad's hint
  // and fix say what to do.
  if (!artwork_fetch_requested_ || steamgriddb_notice_shown_) return;
  steamgriddb_notice_shown_ = true;
  mira_gui::notify::FailedRequest(this, "No cover art without a SteamGridDB API key", error);
}

void LibraryWindow::FetchMissingArtwork() {
  // Asked for, so a missing SteamGridDB key is worth saying (ShowSteamGridDbNotice).
  artwork_fetch_requested_ = true;
  mira_gui::actions::FetchMissingArtwork(this, [this] { artwork_fetch_requested_ = false; });
}

void LibraryWindow::RefreshLibrary() {
  // Spins until the scan, the list and the update check are back, and for a turn at least, so a
  // refresh that finds nothing still shows it ran.
  if (refreshing_ > 0) return;
  refreshing_ = 4;
  const int round = ++refresh_round_;
  top_bar_->SetRefreshing(true);
  const QPointer<LibraryWindow> self(this);
  const auto part_done = [self, round] {
    if (self && self->refresh_round_ == round && --self->refreshing_ == 0)
      self->top_bar_->SetRefreshing(false);
  };
  // A list that fails (mirad gone) ends the refresh: its parts would wait on the next one.
  const auto give_up = [self, round] {
    if (!self || self->refresh_round_ != round) return;
    ++self->refresh_round_;
    self->refreshing_ = 0;
    self->top_bar_->SetRefreshing(false);
  };
  QTimer::singleShot(800, this, part_done);
  mira_gui::api::ScanLibraryAsync(this, [this, part_done, give_up](mira_gui::ScanResult) {
    RefreshGames(part_done, give_up);  // with what the scan found
  });
  RefreshGames(part_done, give_up);
  // Answers from the last ten minutes: GitHub allows 60 unsigned requests an hour, and a forced
  // check asks it once per tool. The Updates panel's Check asks again.
  update_checker_->Check(/*refresh=*/false, part_done);
  owned_titles_->Refresh(/*fresh=*/true);  // the stores asked now, not their lists from earlier
  // mirad fetches art on its own only for a game it just found, so one that failed stays bare
  // until asked again.
  FetchMissingArtwork();
}

void LibraryWindow::RefreshGames(std::function<void()> done, std::function<void()> failed) {
  // Hidden games included (unless they're locked), so Ctrl+H is a client-side filter switch, not a
  // round trip.
  const auto request = games_request_.Next();
  // The list may predate game events that land while it's out: they go again on top of it, so it
  // never has to be asked twice.
  replay_.emplace();
  // Kept until a refresh lands, so a newer one superseding this still runs it.
  if (done) refresh_done_.push_back(std::move(done));
  if (failed) refresh_failed_.push_back(std::move(failed));
  mira_gui::api::ListAllGamesAsync(this, [this, request](mira_gui::GamesResult result) {
    if (!request.Current()) return;  // a newer refresh is on its way
    sidebar_->SetMiradReachable(result.ok);
    const auto failing = std::exchange(refresh_failed_, {});
    if (!result.ok) {
      replay_.reset();
      mira_gui::notify::FailedRequest(this, "Could not list games", result.error);
      for (const auto& failed : failing) failed();
      return;  // what's shown stays, and the callbacks wait for the next refresh
    }
    const auto waiting = std::exchange(refresh_done_, {});
    // Before the tiles paint, so a game without art is never asked for it.
    for (const mira_gui::GameSummary& game : result.games) artwork_->NoteArt(game.id, game.art);
    library_->Replace(result.games);
    if (auto replay = std::exchange(replay_, std::nullopt))
      for (const auto& apply : *replay) apply();
    for (const auto& done : waiting) done();
  });
}

void LibraryWindow::ConnectionChanged(bool connected) {
  if (!connected) {
    stream_dropped_ = true;
    sidebar_->SetMiradReachable(false);
    return;
  }
  sidebar_->SetMiradReachable(true);
  mira_gui::api::GetHiddenStateAsync(this, [this](mira_gui::api::HiddenState state) {
    if (state.ok) ApplyHiddenState(state.password, state.locked);
  });
  // Folders a scan couldn't place wait in mirad until someone says which game each is.
  // Settled while these are asked: the replies leave them out.
  settled_.clear();
  mira_gui::api::ListUnclearMovesAsync(this, [this](mira_gui::UnclearMovesResult result) {
    for (const mira_gui::UnclearMove& move : result.moves)
      if (!settled_.contains("unclear:" + move.folder)) AskUnclearMove(move);
  });
  mira_gui::api::ListUnclearDropsAsync(this, [this](mira_gui::UnclearDropsResult result) {
    for (const mira_gui::UnclearDrop& drop : result.drops)
      if (!settled_.contains("drop:" + drop.path)) AskUnclearDrop(drop);
  });
  mira_gui::api::ListArchivesAsync(this, [this](mira_gui::FoundArchivesResult result) {
    if (!result.ok) return;
    std::erase_if(result.archives, [this](const mira_gui::FoundArchive& archive) {
      return settled_.contains("archive:" + archive.path);
    });
    downloads_->SetArchives(result.archives);
    for (const mira_gui::FoundArchive& archive : result.archives) OfferArchive(archive);
  });
  // At once: mirad answers from its stored lists and re-checks the stores behind them, so the
  // sidebar's and the Not installed tab's counts show with the library.
  owned_titles_->RefreshIfStale();
  link_downloads_->Load();
  // mirad restarted or came back: what changed meanwhile may be past its replay.
  if (std::exchange(stream_dropped_, false)) {
    library_->ClearSavesDoing();
    // Also what a gap asks for: settings and runner lists changed meanwhile aren't replayed.
    emit mira_gui::EventHub::Instance() -> Received("stream.gap", "{}", true);
    emit mira_gui::EventHub::Instance() -> RunnersChanged();
  }
}

void LibraryWindow::LibraryChanged() {
  // Its game was removed elsewhere (a source, the CLI): saving would only fail.
  if (game_card_ != nullptr && !game_card_->IsTitle() &&
      library_->Find(game_card_->id()) == nullptr)
    CloseGameEdit();
  if (runners_page_ != nullptr) runners_page_->SetGames(ShownGames());
  if (tags_page_ != nullptr) tags_page_->SetGames(library_->Games());
}

std::vector<mira_gui::GameSummary> LibraryWindow::ShownGames() const {
  std::vector<mira_gui::GameSummary> games;
  std::ranges::copy_if(library_->Games(), std::back_inserter(games),
                       [this](const mira_gui::GameSummary& game) { return library_->Shown(game); });
  return games;
}

QString LibraryWindow::HiddenShortcut() const {
  return hidden_action_->shortcut().toString(QKeySequence::NativeText);
}

void LibraryWindow::ShowingHiddenChanged(bool showing) {
  // Before the restyle, so it doesn't polish the Tags page's rows the new mode drops.
  if (tags_page_ != nullptr) tags_page_->SetShowingHidden(showing);
  mira_gui::theme::SetHiddenMode(showing);
  top_bar_->SetHiddenShortcut(showing ? HiddenShortcut() : QString());
  grid_page_->SetHiddenShortcut(HiddenShortcut());
  // Hidden mode's grid keeps a size of its own.
  if (!tile_size_synced_) {
    grid_page_->SetTileWidth(showing ? PageTileWidth("hidden") : library_tile_width_);
    SyncZoomSoon();
  }
  LibraryChanged();
  if (!showing && hidden_password_ && !hidden_locked_) mira_gui::api::LeftHiddenModeAsync(this);
}

void LibraryWindow::ToggleHiddenMode() {
  // Settings lists no games, and restyling all of its widgets is slow.
  if (settings_loading_ || SettingsOpen()) return;
  if (library_->ShowingHidden() || !hidden_locked_) {
    library_->SetShowingHidden(!library_->ShowingHidden());
    return;
  }
  if (!LeaveOverlays([this] { ToggleHiddenMode(); })) return;
  auto* card = new mira_gui::HiddenUnlockCard;
  connect(card, &mira_gui::HiddenUnlockCard::CloseRequested, this,
          &LibraryWindow::CloseSidebarCard);
  connect(card, &mira_gui::HiddenUnlockCard::Unlocked, this, [this] {
    CloseSidebarCard();
    hidden_locked_ = false;
    // Into hidden mode once its games are listed, so it never opens empty.
    RefreshGames([this] { library_->SetShowingHidden(true); });
  });
  ShowSidebarCard(card);
}

void LibraryWindow::ApplyHiddenState(bool password, bool locked) {
  const bool lists_changed = locked != hidden_locked_;
  hidden_password_ = password;
  hidden_locked_ = locked;
  if (locked) library_->SetShowingHidden(false);
  if (!lists_changed) return;
  RefreshGames();
  sidebar_->RefreshSources();  // their counts
}

bool LibraryWindow::eventFilter(QObject* watched, QEvent* event) {
  const QEvent::Type type = event->type();
  if ((watched == sidebar_ || watched == top_bar_) &&
      (type == QEvent::Resize || type == QEvent::Move)) {
    QWidget* chrome = sidebar_column_->parentWidget();
    const int right = sidebar_->mapTo(chrome, QPoint(sidebar_->width(), 0)).x();
    sidebar_column_->setGeometry(0, 0, right, chrome->height());
    const int bottom = top_bar_->geometry().bottom() + 1;
    top_bar_tint_->setGeometry(right, 0, chrome->width() - right, bottom);
    top_bar_->SetTintStart(top_bar_->mapFrom(chrome, QPoint(right, 0)).x());
  }
  if ((type == QEvent::KeyPress || type == QEvent::MouseButtonPress || type == QEvent::Wheel) &&
      hidden_password_ && !hidden_locked_ &&
      (!activity_reported_.isValid() || activity_reported_.elapsed() > 60'000)) {
    activity_reported_.start();
    mira_gui::api::NoteHiddenActivityAsync(this);
  }
  // Meant for Settings, which shows once loaded: Ctrl+, then Page Down at once.
  if (type == QEvent::KeyPress && settings_loading_ && isActiveWindow()) {
    const auto* key = static_cast<QKeyEvent*>(event);
    if ((key->modifiers() & ~Qt::KeypadModifier) == Qt::NoModifier &&
        (key->key() == Qt::Key_PageDown || key->key() == Qt::Key_PageUp ||
         key->key() == Qt::Key_Home || key->key() == Qt::Key_End)) {
      settings_keys_.push_back(key->key());
      return true;
    }
  }
  // A grid's width sets the zoom's range, whatever resized it.
  if (type == QEvent::Resize && dynamic_cast<mira_gui::TileView*>(watched) != nullptr)
    SyncZoomSoon();
  return QMainWindow::eventFilter(watched, event);
}

const mira_gui::GameSummary* LibraryWindow::FindGame(const std::string& id) const {
  return library_->Find(id);
}

void LibraryWindow::UpsertGames(const std::vector<mira_gui::GameSummary>& games) {
  // A rename changes the placeholder's initials, and a new source (a game moved to another
  // emulator) its logo, so the rendered tile is stale even though the fetched artwork behind it
  // isn't. Only then: drawn covers are fetched again to be redrawn.
  for (const mira_gui::GameSummary& game : games) {
    HideHoverCardOf(game.id);
    // Its open setup card goes once it's set up, and follows it to another folder.
    if (auto* card = qobject_cast<mira_gui::GameSetupCard*>(sidebar_card_);
        card != nullptr && card_key_ == "setup:" + game.id) {
      if (game.status != "not_set_up")
        CloseSidebarCard();
      else if (card->InstallPath() != game.install_path) {
        const std::string key = card_key_;
        CloseSidebarCard();
        QueueCard(key, [this, id = game.id, key] { LoadSetupCard(id, key); });
      }
    }
    const mira_gui::GameSummary* known = library_->Find(game.id);
    if (known == nullptr || known->name != game.name || known->source != game.source)
      artwork_->InvalidateRendering(game.id);
    artwork_->NoteArt(game.id, game.art);
  }
  library_->Upsert(games);
  if (replay_) replay_->push_back([this, games] { library_->Upsert(games); });
}

void LibraryWindow::RemoveGames(const std::vector<std::string>& ids, bool live) {
  if (ids.empty()) return;
  for (const std::string& id : ids) {
    HideHoverCardOf(id);
    for (const char* kind : {"setup:", "installer-leftover:", "programs-found:"})
      DropCard(kind + id);
  }
  library_->Remove(ids);
  if (replay_) replay_->push_back([this, ids] { library_->Remove(ids); });
  if (live) owned_titles_->Refresh();  // the titles are installable again
}

void LibraryWindow::HideHoverCard() {
  if (hover_card_ != nullptr) hover_card_->hide();
}

void LibraryWindow::HideHoverCardOf(const std::string& id) {
  if (hover_card_ != nullptr && hover_card_->isVisible() && hover_card_->GameId() == id)
    hover_card_->hide();
}

void LibraryWindow::ShowHoverCardFor(const mira_gui::GameSummary& game, const QRect& anchor,
                                     const QString& hint) {
  if (hover_card_ == nullptr) hover_card_ = new mira_gui::HoverCard(this);
  hover_card_->ShowGame(game, game.running, hint);
  hover_card_->PopUpBeside(anchor);
}

bool LibraryWindow::CardsWait() const {
  return !isVisible() || card_loading_ || SettingsOpen() || GameEditOpen() || SidebarCardOpen();
}

void LibraryWindow::QueueCard(const std::string& key, std::function<void()> show) {
  if (key == card_key_ && (card_loading_ || SidebarCardOpen())) return;
  // Never over Settings, a game's card or another card, nor unseen: it waits.
  if (CardsWait()) {
    if (std::ranges::none_of(pending_cards_,
                             [&](const auto& queued) { return queued.first == key; })) {
      pending_cards_.emplace_back(key, std::move(show));
    }
    return;
  }
  card_key_ = key;
  card_show_ = show;
  show();
}

void LibraryWindow::ShowNextCard() {
  // Later, so a card closing itself is fully gone first.
  QTimer::singleShot(0, this, [this] {
    if (pending_cards_.empty() || CardsWait()) return;
    auto [key, show] = std::move(pending_cards_.front());
    pending_cards_.pop_front();
    card_key_ = key;
    card_show_ = show;
    show();
  });
}

void LibraryWindow::DropCard(const std::string& key) {
  std::erase_if(pending_cards_, [&](const auto& queued) { return queued.first == key; });
  if (key != card_key_) return;
  if (SidebarCardOpen()) CloseSidebarCard();
  card_key_.clear();
}

void LibraryWindow::ShowLoadedCard(const std::string& key, QWidget* card) {
  card_loading_ = false;
  // Something opened over it while it loaded (it waits its turn), or what it asks about is gone.
  if (card == nullptr || card_key_ != key || CardsWait()) {
    if (card != nullptr && card_key_ == key) pending_cards_.emplace_front(key, card_show_);
    delete card;
    ShowNextCard();
    return;
  }
  ShowSidebarCard(card);
}

void LibraryWindow::OpenGameSetup(const std::string& id) {
  if (!LeaveOverlays([this, id] { OpenGameSetup(id); })) return;
  OfferSetup(id);
}

void LibraryWindow::OfferSetup(const std::string& id) {
  const mira_gui::GameSummary* found = FindGame(id);
  if (found == nullptr || found->status != "not_set_up") return;
  const std::string key = "setup:" + id;
  // Out of sight, a notification asks; its button brings Mira up on the card.
  const auto queue = [this, id, key] {
    QueueCard(key, [this, id, key] { LoadSetupCard(id, key); });
  };
  if (!isVisible() || isMinimized()) {
    // The notification can outlive this window.
    mira_gui::notify::AskOutOfSight(this, QString::fromStdString(found->name) + " is new",
                                    "Choose the program that starts it", "Set up…",
                                    [self = QPointer<LibraryWindow>(this), queue] {
                                      if (self != nullptr) queue();
                                    });
  }
  queue();
}

void LibraryWindow::LoadSetupCard(const std::string& id, const std::string& key) {
  card_loading_ = true;
  const auto show = [this, id, key](const mira_gui::GameDetail& game,
                                    const mira_gui::InstallerInfoResult& installer) {
    // Asked again later, it may have been set up or removed meanwhile.
    const mira_gui::GameSummary* now = FindGame(id);
    if (now == nullptr || now->status != "not_set_up") return ShowLoadedCard(key, nullptr);
    auto* card = new mira_gui::GameSetupCard(game, installer, artwork_);
    connect(card, &mira_gui::GameSetupCard::CloseRequested, this, &LibraryWindow::CloseSidebarCard);
    ShowLoadedCard(key, card);
  };
  mira_gui::api::GetInstallProgressAsync(
      this, id, [this, id, key, show](mira_gui::InstallProgressResult progress) {
        if (progress.state == "queued" || progress.state == "running")
          return ShowLoadedCard(key, nullptr);
        mira_gui::api::GetGameAsync(
            this, id, [this, id, key, show](mira_gui::GameDetailResult game) {
              if (!game.ok || game.game.status != "not_set_up") return ShowLoadedCard(key, nullptr);
              if (game.game.setup != "install") return show(game.game, {});
              // Read first, so the card shows whole: a disc's installer adds its "Install onto"
              // row.
              mira_gui::api::GetInstallerInfoAsync(
                  this, id, std::string(),
                  [show, game = game.game](mira_gui::InstallerInfoResult info) {
                    show(game, info);
                  });
            });
      });
}

void LibraryWindow::OpenArchive(const QString& path) {
  if (!LeaveOverlays([this, path] { OpenArchive(path); })) return;
  OfferArchive({.path = path.toStdString(), .name = QFileInfo(path).fileName().toStdString()});
}

void LibraryWindow::OfferArchive(const mira_gui::FoundArchive& archive) {
  if (!archive.taken_by.empty()) return;  // Activity says who has it
  const std::string key = "archive:" + archive.path;
  const auto queue = [this, path = archive.path, key] {
    QueueCard(key, [this, path, key] {
      card_loading_ = true;
      mira_gui::api::InspectArchiveAsync(
          this, path, std::string(), [this, key](mira_gui::ArchiveContentsResult contents) {
            if (!contents.ok && contents.error.code != mira::codes::kArchiveNotFound)
              mira_gui::notify::FailedRequest(this, "Could not read an archive", contents.error);
            if (!contents.ok) return ShowLoadedCard(key, nullptr);
            auto* card = new mira_gui::GameSetupCard(contents, artwork_);
            connect(card, &mira_gui::GameSetupCard::CloseRequested, this,
                    &LibraryWindow::CloseSidebarCard);
            ShowLoadedCard(key, card);
          });
    });
  };
  if (!isVisible() || isMinimized()) {
    mira_gui::notify::AskOutOfSight(this, QString::fromStdString(archive.name) + " arrived",
                                    "Extract it and add what's inside?", "Set up…",
                                    [self = QPointer<LibraryWindow>(this), queue] {
                                      if (self != nullptr) queue();
                                    });
  }
  queue();
}

void LibraryWindow::OfferInstallerDelete(const mira_gui::InstallerLeftoverEvent& event) {
  QueueCard("installer-leftover:" + event.id, [this, event] {
    const mira_gui::GameSummary* game = FindGame(event.id);
    if (game == nullptr) {
      ShowNextCard();
      return;
    }
    auto* card =
        new mira_gui::InstallerLeftoverCard(*game, event.installer_dir, event.bytes, artwork_);
    connect(card, &mira_gui::InstallerLeftoverCard::CloseRequested, this,
            &LibraryWindow::CloseSidebarCard);
    ShowSidebarCard(card);
  });
}

void LibraryWindow::OfferPrograms(const mira_gui::ProgramsFoundEvent& event) {
  QueueCard("programs-found:" + event.id, [this, event] {
    const mira_gui::GameSummary* game = FindGame(event.id);
    if (game == nullptr) {
      ShowNextCard();
      return;
    }
    auto* card = new mira_gui::ProgramsFoundCard(*game, event, artwork_);
    connect(card, &mira_gui::ProgramsFoundCard::CloseRequested, this,
            &LibraryWindow::CloseSidebarCard);
    ShowSidebarCard(card);
  });
}

void LibraryWindow::AskUnclearMove(const mira_gui::UnclearMove& move) {
  QueueCard("unclear:" + move.folder, [this, move] {
    auto* card = new mira_gui::UnclearMoveCard(move, library_, artwork_);
    connect(card, &mira_gui::UnclearMoveCard::CloseRequested, this,
            &LibraryWindow::CloseSidebarCard);
    connect(card, &mira_gui::UnclearMoveCard::Chosen, this,
            [this](const std::string& folder, const std::string& id) {
              CloseSidebarCard();
              mira_gui::api::SettleUnclearMoveAsync(
                  this, folder, id, [this](mira_gui::SettleMoveResult result) {
                    if (!result.ok)
                      mira_gui::notify::FailedRequest(this, "Could not settle that folder",
                                                      result.error);
                  });
            });
    ShowSidebarCard(card);
  });
}

void LibraryWindow::AskUnclearDrop(const mira_gui::UnclearDrop& drop) {
  QueueCard("drop:" + drop.path, [this, drop] {
    auto* card = new mira_gui::UnclearDropCard(drop);
    connect(card, &mira_gui::UnclearDropCard::CloseRequested, this,
            &LibraryWindow::CloseSidebarCard);
    connect(card, &mira_gui::UnclearDropCard::Chosen, this,
            [this](const std::string& path, const std::string& choice) {
              CloseSidebarCard();
              mira_gui::api::SortDropAsync(
                  this, path, choice, [this](mira_gui::ImportPathResult result) {
                    if (!result.ok)
                      mira_gui::notify::FailedRequest(this, "Could not sort that", result.error);
                  });
            });
    ShowSidebarCard(card);
  });
}

void LibraryWindow::ExplainDoubleClickOff(const std::string& id) {
  // On the tile itself: a tooltip would close with the double-click's own release.
  const QString note = "Double-click to play is off";
  if (SourcePageShown()) {
    source_page_->ShowTileNote(QString::fromStdString(id), note);
  } else {
    grid_page_->ShowTileNote(id, note);
  }
}

void LibraryWindow::ToggleRunning(const std::string& id) {
  const mira_gui::GameSummary* game = FindGame(id);
  if (game != nullptr && game->running) {
    mira_gui::actions::Stop(this, id);
  } else if (game != nullptr && game->status == "not_set_up") {
    OpenGameSetup(id);
  } else if (game != nullptr) {
    mira_gui::actions::ChoosePlay(
        this, *game, [this, id](const std::string& option) { LaunchGame(id, option); });
  } else {
    LaunchGame(id);
  }
}

void LibraryWindow::LaunchGame(const std::string& id, const std::string& option) {
  library_->SetLaunching(id, true);
  mira_gui::actions::Launch(
      this, id, option,
      [this, id](bool tracked) {
        // Ahead of mirad's own game.state, which says the same. An untracked
        // (Steam) launch never gets one, so it isn't marked at all.
        if (tracked) library_->SetRunning(id, true);
        HideHoverCardOf(id);  // it was shown before the launch
      },
      [this, id] { library_->SetLaunching(id, false); });
}

void LibraryWindow::OpenTitleCover(const QString& source, const QString& ref, const QString& name) {
  if (!LeaveOverlays([this, source, ref, name] { OpenTitleCover(source, ref, name); })) return;
  if (!GameEditOpen()) focus_before_card_ = QApplication::focusWidget();
  if (game_card_ != nullptr) CloseGameEdit();
  SetGridControlsEnabled(false);
  mira_gui::GameSummary title;
  title.id = (source + "-" + ref).toStdString();
  title.name = name.toStdString();
  title.source = source.toStdString();
  title.source_ref = ref.toStdString();
  game_card_ = new mira_gui::GameCard(title, library_, artwork_);
  SizeGameEditCard(game_card_);
  connect(game_card_, &mira_gui::GameCard::CloseRequested, this, &LibraryWindow::CloseGameEdit);
  game_edit_overlay_layout_->addWidget(game_card_, 0, 0, Qt::AlignCenter);
  root_stack_->setCurrentWidget(game_edit_overlay_);
  game_edit_overlay_->show();
  UpdateLibraryNavActive();
}

void LibraryWindow::OpenGameDialog(const std::string& id) {
  if (!LeaveOverlays([this, id] { OpenGameDialog(id); }))
    return;  // a dirty card or Settings page was kept
  if (!GameEditOpen()) focus_before_card_ = QApplication::focusWidget();
  // Fresh instance each time: the card loads its id at construction.
  if (game_card_ != nullptr) CloseGameEdit();
  SetGridControlsEnabled(false);
  game_card_ = new mira_gui::GameCard(id, library_, artwork_);
  SizeGameEditCard(game_card_);
  connect(game_card_, &mira_gui::GameCard::CloseRequested, this, &LibraryWindow::CloseGameEdit);
  connect(game_card_, &mira_gui::GameCard::PlayClicked, this, [this, id] { ToggleRunning(id); });
  connect(game_card_, &mira_gui::GameCard::PrefsChanged, this, &LibraryWindow::ScheduleSavePrefs);
  connect(game_card_, &mira_gui::GameCard::TagFilterRequested, this, [this](const QString& tag) {
    const auto show = [this, tag] { grid_page_->ShowTag(tag); };
    if (LeaveForLibrary(show)) show();
  });
  game_edit_overlay_layout_->addWidget(game_card_, 0, 0, Qt::AlignCenter);
  root_stack_->setCurrentWidget(game_edit_overlay_);
  game_edit_overlay_->show();
  UpdateLibraryNavActive();
}

void LibraryWindow::CloseGameEdit() {
  game_edit_overlay_->hide();
  // Index 0 is chrome (root_stack_ only ever holds these two) -- raising it
  // back on top is cosmetic once the overlay is hidden, but keeps z-order
  // consistent for the next OpenGameDialog.
  root_stack_->setCurrentIndex(0);
  SetGridControlsEnabled(true);
  UpdateLibraryNavActive();
  // The focused widget was hidden with the page under the card, so nothing has the keyboard.
  if (focus_before_card_ != nullptr && focus_before_card_->isVisible())
    focus_before_card_->setFocus(Qt::OtherFocusReason);
  // Torn down rather than left alive off-screen: IsDirty() on a discarded
  // form would otherwise still read dirty, and wrongly prompt again on the
  // next Ctrl+Q from the grid.
  // Its art previews stay until quit, so opening it again doesn't fetch them again.
  if (game_card_ != nullptr) {
    game_edit_overlay_layout_->removeWidget(game_card_);
    game_card_->deleteLater();
    game_card_ = nullptr;
    // The picker's previews are freed once the card is deleted; glibc keeps that memory otherwise.
    QTimer::singleShot(2000, [] { malloc_trim(0); });
  }
  ShowNextCard();
}

void LibraryWindow::RequestCloseGameEdit(std::function<void()> then) {
  if (game_card_ != nullptr) {
    game_card_->RequestClose(std::move(then));  // CloseRequested, once it may
  } else {
    CloseGameEdit();
  }
}

bool LibraryWindow::GameEditOpen() const {
  return game_edit_overlay_ != nullptr && game_edit_overlay_->isVisible();
}

void LibraryWindow::OpenSettings(const QString& focus_key) {
  // Already open, or loading to open: rebuilding would throw away whatever is half-typed.
  if (SettingsOpen() || settings_loading_) {
    if (!focus_key.isEmpty() && settings_panel_ != nullptr) settings_panel_->FocusKey(focus_key);
    return;
  }

  // Ctrl+, works over the keyboard shortcuts window, which would otherwise stay over Settings.
  for (mira_gui::SubWindow* open : findChildren<mira_gui::SubWindow*>()) open->Close();
  focus_before_settings_ = QApplication::focusWidget();
  // Fresh instance each time: starts synced to what's actually saved,
  // not stale edits left in the widgets from a discarded previous open.
  if (settings_page_ != nullptr) {
    content_stack_->removeWidget(settings_page_);
    settings_page_->deleteLater();
  }
  settings_page_ = BuildSettingsPage();
  // Plus the splitter's 1 px handle, which is the sidebar's divider: Settings draws its own at that
  // x.
  settings_panel_->SetNavWidth(sidebar_->width() + splitter_->handleWidth());
  content_stack_->addWidget(settings_page_);
  // Shown once loaded: before that it's half built (one group, every switch off) for a few frames.
  settings_loading_ = true;
  connect(settings_panel_, &mira_gui::SettingsPanel::Ready, this,
          [this, focus_key, panel = settings_panel_] {
            // A load cancelled by going elsewhere can still finish before its panel is deleted.
            if (!settings_loading_ || panel != settings_panel_) return;
            settings_loading_ = false;
            content_stack_->setCurrentWidget(settings_page_);
            SetSettingsChromeVisible(true);
            // Focus can't go into the panel before now: it's disabled while loading.
            if (!focus_key.isEmpty()) settings_panel_->FocusKey(focus_key);
            for (const int key : std::exchange(settings_keys_, {})) {
              if (QWidget* focus = QApplication::focusWidget()) {
                QKeyEvent press(QEvent::KeyPress, key, Qt::NoModifier);
                QApplication::sendEvent(focus, &press);
              }
            }
          });
}

void LibraryWindow::CloseSettings() {
  settings_loading_ = false;  // a load that failed never showed it
  settings_keys_.clear();
  const bool focus_in_settings =
      settings_page_ != nullptr && settings_page_->isAncestorOf(QApplication::focusWidget());
  content_stack_->setCurrentWidget(splitter_);
  SetSettingsChromeVisible(false);
  // The focused control left with the page, and Qt would give the keyboard to the top bar next.
  if (focus_in_settings && focus_before_settings_ != nullptr &&
      focus_before_settings_->isVisible() && focus_before_settings_->isEnabled())
    focus_before_settings_->setFocus(Qt::OtherFocusReason);
  // Torn down rather than left alive off-screen: IsDirty() on a discarded
  // panel would otherwise still read dirty, and wrongly prompt again on the
  // next Ctrl+Q from the grid.
  if (settings_page_ != nullptr) {
    if (settings_panel_ != nullptr)
      disconnect(settings_panel_, &mira_gui::SettingsPanel::Ready, this, nullptr);
    content_stack_->removeWidget(settings_page_);
    settings_page_->deleteLater();
    settings_page_ = nullptr;
    settings_panel_ = nullptr;
  }
  ShowNextCard();
}

bool LibraryWindow::SettingsOpen() const {
  return settings_page_ != nullptr && content_stack_->currentWidget() == settings_page_;
}

void LibraryWindow::SetSettingsChromeVisible(bool settings_open) {
  // The nav rows stay live: each leaves Settings on its way to its page.
  SetGridControlsEnabled(!settings_open);
  UpdateLibraryNavActive();
}

void LibraryWindow::SetGridControlsEnabled(bool enabled) {
  // The grid itself is what's leaving the screen either way -- nothing left
  // to preview.
  if (!enabled) HideHoverCard();
  // These act on a hidden grid. The sidebar's nav rows stay clickable, since
  // they're the way back out. The zoom slider is SyncZoom's.
  grid_page_->SetControlsEnabled(enabled);
  sidebar_->SetActionsEnabled(enabled);
  // Back from Settings onto a source page: the grid is still covered.
  if (enabled && (source_page_ != nullptr || runners_page_ != nullptr ||
                  downloads_page_ != nullptr || TagsShown())) {
    SetSourceControlsEnabled(false);
  }
}

void LibraryWindow::UpdateLibraryNavActive() {
  // Only the pages it acts on show the tile size.
  if (zoom_ != nullptr) {
    const bool source_shown = content_stack_->currentWidget() == splitter_ &&
                              source_page_ != nullptr &&
                              main_stack_->currentWidget() == source_page_;
    zoom_->setVisible(GridShown() || source_shown || TagPickerShown());
  }
  const QString open_source =
      content_stack_->currentWidget() == splitter_ && source_page_ != nullptr
          ? source_page_->property("source_id").toString()
          : QString();
  if (sidebar_ != nullptr) {
    sidebar_->SetActive(GridShown() && !GameEditOpen(),
                        runners_page_ != nullptr && content_stack_->currentWidget() == splitter_,
                        TagsShown() && content_stack_->currentWidget() == splitter_,
                        downloads_page_ != nullptr && content_stack_->currentWidget() == splitter_,
                        open_source);
  }
  // Every page switch ends here, so the slider follows the page too.
  SyncZoom();
  SyncZoomSoon();  // its range, once a page shown for the first time is laid out
}

void LibraryWindow::RequestCloseSettings(std::function<void()> then) {
  if (settings_panel_ == nullptr || !settings_panel_->IsDirty()) return CloseSettings();
  mira_gui::notify::LeaveUnsaved(
      settings_panel_, "Settings changed but not saved",
      [this, then] {
        close_settings_after_save_ = true;
        after_settings_close_ = then;
        settings_panel_->Save();  // SaveFinished, connected in BuildSettingsPage, closes on success
      },
      [this, then] {
        CloseSettings();
        if (then) then();
      });
}

QWidget* LibraryWindow::BuildSettingsPage() {
  auto* page = new QWidget(this);
  auto* layout = new QVBoxLayout(page);
  layout->setContentsMargins(0, 0, 0, 0);
  layout->setSpacing(0);

  mira_gui::SettingsPanel::Previews previews;
  previews.artwork = artwork_;
  for (const mira_gui::GameSummary* game : sidebar_->PinnedGames())
    previews.pinned.push_back(*game);
  for (const mira_gui::GameSummary* game : library_->RecentlyPlayed(10))
    previews.recent.push_back(*game);
  settings_panel_ = new mira_gui::SettingsPanel(std::move(previews), page);
  close_settings_after_save_ = false;
  connect(settings_panel_, &mira_gui::SettingsPanel::LoadFailed, this, [this](QString error) {
    mira_gui::notify::Failed(this, "Could not load the settings", error);
    CloseSettings();
  });
  connect(settings_panel_, &mira_gui::SettingsPanel::SaveFinished, this,
          [this](bool ok, QString error) {
            const bool close = std::exchange(close_settings_after_save_, false);
            const std::function<void()> then = std::exchange(after_settings_close_, nullptr);
            if (!ok) {
              if (!error.isEmpty())
                mira_gui::notify::Failed(this, "Could not save the settings", error);
              return;
            }
            // The change bar going away is the feedback; no notice for a save the user just made.
            sidebar_->RefreshSources();
            if (!close) return;
            CloseSettings();
            if (then) then();
          });
  connect(settings_panel_, &mira_gui::SettingsPanel::PrefsSaved, this,
          &LibraryWindow::ApplySettingsPrefs);
  connect(settings_panel_, &mira_gui::SettingsPanel::SourcesPageRequested, this,
          [this] { OpenSourcesPage(false); });
  layout->addWidget(settings_panel_, /*stretch=*/1);

  auto* header = new QWidget();
  auto* header_layout = new QHBoxLayout(header);
  header_layout->setContentsMargins(0, 0, 0, 0);
  header_layout->setSpacing(6);
  auto* back =
      new mira_gui::IconButton(mira_gui::icons::Glyph::ArrowLeft, "Back to the library", header);
  connect(back, &QToolButton::clicked, this, [this] { RequestCloseSettings(); });
  header_layout->addWidget(back);
  auto* title = new QLabel("Settings", header);
  mira_gui::SetTextStyle(title, mira_gui::text::kHeading);
  // The title goes back too, as a page title beside a back arrow does elsewhere.
  title->setCursor(Qt::PointingHandCursor);
  title->installEventFilter(new ClickFilter(title, [this] { RequestCloseSettings(); }));
  header_layout->addWidget(title, /*stretch=*/0);
  header_layout->addStretch(1);
  settings_panel_->SetHeader(header);

  settings_panel_->AddSectionAction(
      "Library", "Folders", "Move games into Mira's folders",
      "Moves each game's files and its prefix into the default Mira folder's Games and prefixes "
      "folders. Changing the folders above doesn't move anything until you run this.",
      "Move games…", [this] {
        mira_gui::actions::RelocateLibrary(this, [this](const std::string& id) {
          const mira_gui::GameSummary* game = FindGame(id);
          return game != nullptr ? QString::fromStdString(game->name) : QString();
        });
      });
  settings_panel_->AddSectionAction(
      "Application menu", "Menu entries", "Regenerate menu entries",
      "Rewrites Mira's application menu entries now, so changes to these settings apply without "
      "waiting for the next library change.",
      "Regenerate", [this] { mira_gui::actions::SyncDesktopEntries(this); });
  settings_panel_->AddSectionAction("Application menu", "Menu entries", "Remove all menu entries",
                                    "Turns off menu entries and deletes every one Mira made.",
                                    "Remove…",
                                    [this] { mira_gui::actions::RemoveAllDesktopEntries(this); });
  return page;
}

QWidget* LibraryWindow::BuildGameEditOverlay() {
  // Parented to nullptr here -- root_stack_->addWidget(overlay) reparents it
  // to central, same as any other widget added to a layout.
  auto* overlay = new mira_gui::ModalOverlay(nullptr);
  overlay->setObjectName("game_edit_overlay");
  overlay->hide();
  overlay->on_backdrop_clicked = [this] { RequestCloseGameEdit(); };

  game_edit_overlay_layout_ = new QGridLayout(overlay);
  game_edit_overlay_layout_->setContentsMargins(24, 24, 24, 24);
  return overlay;
}

QWidget* LibraryWindow::BuildSidebarCardOverlay() {
  auto* overlay = new mira_gui::ModalOverlay(nullptr);
  overlay->hide();
  overlay->on_backdrop_clicked = [this] { CloseSidebarCard(); };
  sidebar_card_layout_ = new QGridLayout(overlay);
  sidebar_card_layout_->setContentsMargins(24, 24, 24, 24);  // centered on the window
  return overlay;
}

void LibraryWindow::ShowSidebarCard(QWidget* card) {
  if (sidebar_card_overlay_ == nullptr) {
    sidebar_card_overlay_ = BuildSidebarCardOverlay();
    root_stack_->addWidget(sidebar_card_overlay_);
  }
  if (sidebar_card_ != nullptr) sidebar_card_->deleteLater();
  sidebar_card_ = card;
  sidebar_card_layout_->addWidget(card, 0, 0, Qt::AlignCenter);
  SetGridControlsEnabled(false);
  root_stack_->setCurrentWidget(sidebar_card_overlay_);
  sidebar_card_overlay_->show();
}

void LibraryWindow::OpenSidebarStyle() {
  if (!LeaveOverlays([this] { OpenSidebarStyle(); })) return;
  const auto copies = [](const std::vector<const mira_gui::GameSummary*>& games) {
    std::vector<mira_gui::GameSummary> out;
    for (const mira_gui::GameSummary* game : games) out.push_back(*game);
    return out;
  };
  auto* card =
      new mira_gui::SidebarStyleCard(sidebar_->StyleChoices(), copies(sidebar_->PinnedGames()),
                                     copies(library_->RecentlyPlayed(10)), artwork_);
  connect(card, &mira_gui::SidebarStyleCard::Changed, sidebar_,
          &mira_gui::Sidebar::SetStyleChoices);
  connect(card, &mira_gui::SidebarStyleCard::CloseRequested, this,
          &LibraryWindow::CloseSidebarCard);
  ShowSidebarCard(card);
}

void LibraryWindow::AskRemove(const std::vector<std::string>& ids) {
  mira_gui::api::GetRemovalPlansAsync(this, ids, [this, ids](mira_gui::RemovalPlansResult result) {
    if (!result.ok) {
      mira_gui::notify::FailedRequest(this, "Could not remove the games", result.error);
      return;
    }
    std::vector<mira_gui::GameSummary> games;
    std::vector<mira_gui::RemovalPlan> plans;
    for (mira_gui::RemovalPlan& plan : result.plans) {
      const mira_gui::GameSummary* game = FindGame(plan.id);
      if (game == nullptr) continue;  // removed while asking
      games.push_back(*game);
      plans.push_back(std::move(plan));
    }
    if (plans.empty() || !LeaveOverlays([this, ids] { AskRemove(ids); })) return;
    std::vector<std::string> measured;
    for (const mira_gui::RemovalPlan& plan : plans) measured.push_back(plan.id);
    auto* card = new mira_gui::RemoveGamesCard(games, plans, artwork_);
    connect(card, &mira_gui::RemoveGamesCard::CloseRequested, this,
            &LibraryWindow::CloseSidebarCard);
    connect(card, &mira_gui::RemoveGamesCard::Confirmed, this,
            [this, plans](bool delete_saves, bool delete_outside) {
              CloseSidebarCard();
              mira_gui::actions::RemoveGames(this, plans, delete_saves, delete_outside);
            });
    ShowSidebarCard(card);
    mira_gui::api::GetRemovalSizesAsync(card, measured, [card](mira_gui::RemovalSizesResult sizes) {
      if (sizes.ok) card->SetSizes(sizes.sizes);
    });
  });
}

void LibraryWindow::CloseSidebarCard() {
  if (!SidebarCardOpen()) return;
  sidebar_card_overlay_->hide();
  root_stack_->setCurrentIndex(0);
  SetGridControlsEnabled(true);
  if (sidebar_card_ != nullptr) {
    sidebar_card_->deleteLater();  // its own Close may be what got us here
    sidebar_card_ = nullptr;
  }
  sources_page_ = nullptr;
  card_key_.clear();
  UpdateLibraryNavActive();
  ShowNextCard();
}

bool LibraryWindow::ShowCard(QWidget* card) {
  if (!LeaveOverlays()) return false;
  ShowSidebarCard(card);
  card->setFocus();
  return true;
}

void LibraryWindow::ChooseSaves(const std::string& id,
                                std::function<void(std::string choice)> chosen) {
  const mira_gui::GameSummary* game = FindGame(id);
  if (game == nullptr) return chosen({});
  const auto show = [this, id, chosen] {
    const mira_gui::GameSummary* found = FindGame(id);
    if (found == nullptr) return chosen({});
    auto* card = new mira_gui::SavesConflictCard(*found, artwork_);
    // Closed any other way (another card took its place): the launch is cancelled.
    auto answered = std::make_shared<bool>(false);
    connect(card, &QObject::destroyed, this, [answered, chosen] {
      if (!*answered) chosen({});
    });
    connect(card, &mira_gui::SavesConflictCard::Chosen, this,
            [this, answered, chosen](const std::string& choice) {
              *answered = true;
              CloseSidebarCard();
              chosen(choice);
            });
    if (!ShowCard(card)) card->deleteLater();
  };
  // Started from the tray: a notification brings the question up, or the window with no service.
  if (!isVisible() || isMinimized()) {
    const auto ask_here = [self = QPointer<LibraryWindow>(this), show, chosen] {
      if (self != nullptr)
        show();
      else
        chosen({});
    };
    mira_gui::notify::AskOutOfSight(
        this, QString::fromStdString(game->name) + "'s saves changed here and elsewhere",
        "Choose which to start with", "Choose…", ask_here, [chosen] { chosen({}); }, ask_here);
    return;
  }
  show();
}

void LibraryWindow::CloseCard(QWidget* card) {
  if (card == sidebar_card_) CloseSidebarCard();
}

bool LibraryWindow::SidebarCardOpen() const {
  return sidebar_card_overlay_ != nullptr && sidebar_card_overlay_->isVisible();
}

// The panel and two columns of cards, centered on the whole window with the sidebar dimmed under
// it like the rest. A narrower panel and columns on smaller windows, then a compact panel with a
// smaller cover, one column when even that doesn't fit, and no cover when the card is too short for
// it. Follows the window's resizes.
void LibraryWindow::SizeGameEditCard(QWidget* card) {
  if (card == nullptr) return;
  constexpr int kMargin = 24;
  constexpr int kWidePanel = 340;
  constexpr int kNarrowPanel = 268;
  constexpr int kCompactPanel = 220;  // keeps two columns on a 1280 px window (1920 at 150%)
  constexpr int kNarrowColumn = 468;  // at the default text size; grows with it like kCardColumn
  constexpr int kCoverHeight = 860;   // shorter cards leave the cover out
  // The divider, the card's border, the cards' insets and room for the scroll bar.
  constexpr int kSides = 1 + 2 + 2 * mira_gui::kCardInset + 12;
  const int room = width() - 2 * kMargin;
  const int wide_column = mira_gui::CardColumnWidth();
  const int narrow_column = wide_column * kNarrowColumn / mira_gui::kCardColumn;
  const auto needs = [](int panel, int column, int columns) {
    return panel + kSides + mira_gui::ColumnsWidth(columns, column);
  };
  int panel = kWidePanel;
  int column = wide_column;
  int columns = 2;
  if (needs(panel, column, 2) > room) {
    panel = kNarrowPanel;
    column = narrow_column;
    if (needs(kCompactPanel, column, 2) <= room)
      panel = kCompactPanel;
    else if (needs(panel, column, 2) > room)
      columns = 1;
  }
  const int card_height = qRound(height() * 0.88);
  card->setFixedSize(std::min(room, needs(panel, column, columns)), card_height);
  if (auto* game = qobject_cast<mira_gui::GameCard*>(card))
    game->SetLayout(panel, column, card_height >= kCoverHeight, panel == kCompactPanel);
}

bool LibraryWindow::LeaveOverlays(std::function<void()> retry) {
  CloseSidebarCard();                      // nothing unsaved: every choice is stored as it's made
  if (settings_loading_) CloseSettings();  // asked for, not shown yet: going elsewhere wins
  // Each asks on its own: the retry comes back here for the other.
  if (SettingsOpen()) RequestCloseSettings(retry);
  if (!SettingsOpen() && GameEditOpen()) RequestCloseGameEdit(retry);
  // Still open: asking, or saving first. The nav row clicked to get here goes back to the page
  // still shown.
  if (SettingsOpen() || GameEditOpen()) {
    UpdateLibraryNavActive();
    return false;
  }
  return true;
}

void LibraryWindow::OpenSource(const mira_gui::SourceInfo& source) {
  if (!LeaveOverlays([this, source] { OpenSource(source); })) return;
  if (!ConfirmLeaveSource([this, source] { OpenSource(source); })) return;
  CloseRunners();
  CloseDownloadsPage();
  CloseTags();
  CloseSourcesPage();
  if (source_page_ != nullptr) {
    main_stack_->removeWidget(source_page_);
    source_page_->deleteLater();
  }
  source_page_ = new mira_gui::SourcePage(source, library_, artwork_, downloads_, removed_games_,
                                          SourceTileWidth(source.id), this);
  source_page_->SetDragSelectEnabled(drag_select_);
  source_page_->setProperty("source_id", source.id);
  connect(source_page_, &mira_gui::SourcePage::ZoomRequested, this,
          [this](int steps) { StepZoom(steps); });
  connect(source_page_, &mira_gui::SourcePage::PickerToggled, this, [this] { SyncZoomSoon(); });
  // The games themselves arrive as events.
  connect(source_page_, &mira_gui::SourcePage::LibraryChanged, this,
          [this, id = source.id] { sidebar_->NoteImported(id); });
  connect(source_page_, &mira_gui::SourcePage::OpenSettingsRequested, this,
          [this](const QString& key) { OpenSettings(key); });
  connect(source_page_, &mira_gui::SourcePage::Removed, this, [this, id = source.id] {
    if (mira_gui::SourceSettingsCard* card = source_page_->Card()) card->Discard();
    CloseSource();
    sidebar_->ForgetSource(id);
  });
  connect(source_page_, &mira_gui::SourcePage::GameMenuRequested, this,
          [this](const QString& id, const QPoint& pos) {
            menus_->ShowGameMenu(id.toStdString(), pos);
          });
  connect(source_page_, &mira_gui::SourcePage::BatchMenuRequested, this,
          [this](const QStringList& ids, const QPoint& pos) {
            std::vector<std::string> games;
            for (const QString& id : ids) games.push_back(id.toStdString());
            menus_->ShowBatchMenu(games, pos);
          });
  connect(source_page_, &mira_gui::SourcePage::TitleCoverRequested, this,
          &LibraryWindow::OpenTitleCover);
  connect(source_page_, &mira_gui::SourcePage::PlayRequested, this, [this](const QString& id) {
    const mira_gui::GameSummary* game = FindGame(id.toStdString());
    if (game != nullptr && !double_click_play_ && game->status != "not_set_up") {
      ExplainDoubleClickOff(game->id);
    } else if (game != nullptr && mira_gui::CanPlayOrStop(*game)) {
      ToggleRunning(game->id);
    }
  });
  main_stack_->addWidget(source_page_);
  main_stack_->setCurrentWidget(source_page_);
  SetSourceControlsEnabled(false);
  UpdateLibraryNavActive();
}

bool LibraryWindow::ConfirmLeaveSource(std::function<void()> retry) {
  mira_gui::SourceSettingsCard* card = source_page_ != nullptr ? source_page_->Card() : nullptr;
  if (card == nullptr || !card->IsDirty()) return true;
  // Asked from the card: if the page goes meanwhile, so does the question.
  mira_gui::notify::LeaveUnsaved(
      card, "This source's settings changed but aren't saved",
      [this, card, retry] {
        // A failed save stays on the page, with its error on the card.
        connect(
            card, &mira_gui::SourceSettingsCard::SaveFinished, this,
            [retry](bool ok) {
              if (ok) retry();
            },
            Qt::SingleShotConnection);
        card->Save();
      },
      [card, retry] {
        card->Discard();
        retry();
      });
  // The nav row that was clicked checked itself; staying put unchecks it.
  UpdateLibraryNavActive();
  return false;
}

bool LibraryWindow::CloseSource(std::function<void()> retry) {
  if (!retry) retry = [this] { CloseSource(); };
  if (!ConfirmLeaveSource(std::move(retry))) return false;
  main_stack_->setCurrentWidget(grid_page_);
  if (source_page_ != nullptr) {
    main_stack_->removeWidget(source_page_);
    source_page_->deleteLater();
    source_page_ = nullptr;
  }
  SetSourceControlsEnabled(true);
  UpdateLibraryNavActive();
  sidebar_->RefreshSources();  // a sign-in or launcher install there changes the order
  return true;
}

// The grid's search and filter leave with its page; the slider is SyncZoom's.
void LibraryWindow::SetSourceControlsEnabled(bool enabled) {
  if (!enabled) HideHoverCard();
}

bool LibraryWindow::GridShown() const {
  return content_stack_->currentWidget() == splitter_ && main_stack_->currentWidget() == grid_page_;
}

QString LibraryWindow::InstallText(const std::string& id) const {
  using State = mira_gui::DownloadTracker::State;
  const mira_gui::DownloadTracker::Entry* entry =
      downloads_->Find(mira_gui::DownloadTracker::KeyFor(mira_gui::DownloadTracker::Kind::Game,
                                                         QString(), QString::fromStdString(id)));
  if (entry == nullptr || entry->state != State::Running) return QString();
  if (entry->bytes <= 0) return "Installing…";
  return "Installing… " + mira_gui::SizeText(entry->bytes);
}

void LibraryWindow::SyncUpdates() {
  using State = mira_gui::MiraUpdater::State;
  top_bar_->SetUpdatesCount(updates_panel_->Pending());
  const auto show = [this](Notice notice, const QString& text, bool busy, const QString& tooltip,
                           bool lock = false) {
    notice_ = notice;
    top_bar_->SetNotice(text, busy, tooltip, lock);
  };
  switch (mira_updater_->Current()) {
    case State::Downloading:
      return show(Notice::MiraBusy, QString("Updating %1%").arg(mira_updater_->Percent()), true,
                  "Show the update");
    case State::Installing:
      return show(Notice::MiraBusy, "Waiting for your password", true, "Show the update");
    case State::Closing:
      return show(Notice::MiraBusy, "Closing your games…", true, "Show the update");
    case State::Restarting:
      return show(Notice::MiraBusy, "Restarting…", true, "Show the update");
    case State::Idle:
    case State::Failed:
      break;
  }
  // Only the most important one: what's stuck waiting on you, then what went wrong, then news.
  if (const auto waiting = link_downloads_->WaitingForPassword(); !waiting.empty()) {
    const auto count = static_cast<int>(waiting.size());
    return show(Notice::Password,
                count == 1 ? QString("Password") : QString("Passwords: %1").arg(count), false,
                count == 1 ? QString::fromStdString(waiting.front().name) + " needs a password"
                           : QString("%1 downloads need a password").arg(count),
                true);
  }
  if (const int failed = link_downloads_->UnseenFailures(); failed > 0) {
    return show(Notice::Failed,
                failed == 1 ? QString("Download failed") : QString("Failed: %1").arg(failed), false,
                "Open Downloads");
  }
  if (const auto mira = mira_gui::MiraEntry(update_checker_->Updates())) {
    return show(Notice::Update, "Update", false,
                "Update Mira to " + QString::fromStdString(mira->latest));
  }
  show(Notice::None, QString(), false, QString());
}

void LibraryWindow::DownloadChanged(const QString& key) {
  const auto show_count = [this] {
    activity_shown_ = downloads_->RunningCount();
    top_bar_->SetActivityCount(activity_shown_);
  };
  if (activity_timer_ == nullptr) {
    activity_timer_ = new QTimer(this);
    activity_timer_->setSingleShot(true);
    activity_timer_->setInterval(1200);
    connect(activity_timer_, &QTimer::timeout, this, show_count);
  }
  if (downloads_->RunningCount() <= activity_shown_) {
    activity_timer_->stop();
    show_count();
  } else if (!activity_timer_->isActive()) {
    activity_timer_->start();
  }

  // That game's row repaints with its new install text.
  if (key.startsWith("game:")) library_->Touch(key.mid(5).toStdString());

  // A store title's install shows on its search match, and once done it's no longer "not
  // installed".
  const mira_gui::DownloadTracker::Entry* entry = downloads_->Find(key);
  if (entry != nullptr && entry->kind == mira_gui::DownloadTracker::Kind::Title) {
    grid_page_->RefreshOwnedStates();
    if (entry->state == mira_gui::DownloadTracker::State::Finished) owned_titles_->Refresh();
  }
}

void LibraryWindow::ShowGame(const std::string& id) {
  if (!LeaveOverlays([this, id] { ShowGame(id); })) return;
  if (source_page_ != nullptr && !CloseSource([this, id] { ShowGame(id); })) return;
  CloseRunners();
  CloseDownloadsPage();
  CloseTags();
  CloseSourcesPage();
  if (!grid_page_->ShowGame(id)) OpenGameDialog(id);  // filtered out: its settings instead
}

void LibraryWindow::OpenSourcesPage(bool catalog) {
  if (sources_page_ != nullptr) {
    if (catalog) {
      sources_page_->ShowCatalog();
    } else {
      sources_page_->ShowAdded();
    }
    return;
  }
  if (!LeaveOverlays([this, catalog] { OpenSourcesPage(catalog); })) return;
  auto* page = new mira_gui::SourcesPage();
  sources_page_ = page;
  page->SetEntries(sidebar_->SourceEntries());
  page->SetHiddenSidebar(library_->ShowingHidden(), sidebar_->HiddenSidebarMirrors());
  connect(page, &mira_gui::SourcesPage::CloseRequested, this, &LibraryWindow::CloseSidebarCard);
  connect(page, &mira_gui::SourcesPage::HiddenSidebarMirrorsToggled, sidebar_,
          &mira_gui::Sidebar::SetHiddenSidebarMirrors);
  connect(page, &mira_gui::SourcesPage::SidebarToggled, this,
          [this](const QString& id, bool shown) { sidebar_->SetSourceHidden(id, !shown); });
  connect(page, &mira_gui::SourcesPage::InLibraryToggled, sidebar_,
          &mira_gui::Sidebar::SetSourceInLibrary);
  connect(page, &mira_gui::SourcesPage::Imported, sidebar_, &mira_gui::Sidebar::NoteImported);
  connect(page, &mira_gui::SourcesPage::Removed, sidebar_, &mira_gui::Sidebar::ForgetSource);
  connect(page, &mira_gui::SourcesPage::OpenRequested, this, [this](const QString& id) {
    if (const mira_gui::SourceInfo* source = mira_gui::FindSourceInfo(id)) OpenSource(*source);
  });
  connect(page, &mira_gui::SourcesPage::SettingsRequested, this, [this](const QString& id) {
    // Local's settings are the library folders; the others open over their page.
    if (id == "local") return OpenSettings("other_folders");
    const mira_gui::SourceInfo* source = mira_gui::FindSourceInfo(id);
    if (source == nullptr) return;
    OpenSource(*source);
    if (source_page_ != nullptr && source_page_->property("source_id").toString() == id) {
      source_page_->OpenSettingsModal();
    }
  });
  SizeSourcesCard();
  ShowSidebarCard(page);
  if (catalog) {
    page->ShowCatalog();
  } else {
    page->setFocus();
  }
  UpdateLibraryNavActive();
}

void LibraryWindow::CloseSourcesPage() {
  if (sources_page_ != nullptr) CloseSidebarCard();
}

// Over the content beside the sidebar, with the library showing around it.
void LibraryWindow::SizeSourcesCard() {
  const int content = width() - splitter_->widget(0)->width() - mira_gui::kResizeMargin;
  const QSize size(std::clamp(content - 120, 320, 960), std::clamp(height() - 120, 320, 720));
  if (sources_page_ != nullptr) sources_page_->setFixedSize(size);
}

void LibraryWindow::OpenDownloadsPage() {
  if (!LeaveOverlays([this] { OpenDownloadsPage(); })) return;
  if (downloads_page_ != nullptr) {
    UpdateLibraryNavActive();
    return;
  }
  if (source_page_ != nullptr && !CloseSource([this] { OpenDownloadsPage(); })) return;
  CloseRunners();
  CloseTags();
  CloseSourcesPage();
  auto* page = new mira_gui::DownloadsPage(link_downloads_, downloads_, artwork_, this);
  downloads_page_ = page;
  connect(page, &mira_gui::DownloadsPage::CloseRequested, this, &LibraryWindow::CloseDownloadsPage);
  connect(page, &mira_gui::DownloadsPage::SettingsRequested, this,
          [this] { OpenSettings("downloads.speed_limit_mb"); });
  connect(page, &mira_gui::DownloadsPage::ShowGameRequested, this,
          [this](const QString& id) { ShowGame(id.toStdString()); });
  connect(page, &mira_gui::DownloadsPage::LogRequested, this,
          [this](const QString& channel, const QString& title) {
            mira_gui::LogWindow::Open(this, channel, title);
          });
  main_stack_->addWidget(page);
  main_stack_->setCurrentWidget(page);
  SetSourceControlsEnabled(false);
  UpdateLibraryNavActive();
}

void LibraryWindow::CloseDownloadsPage() {
  if (downloads_page_ == nullptr) return;
  main_stack_->setCurrentWidget(grid_page_);
  main_stack_->removeWidget(downloads_page_);
  downloads_page_->deleteLater();  // its own row may be what got us here
  downloads_page_ = nullptr;
  SetSourceControlsEnabled(true);
  UpdateLibraryNavActive();
}

void LibraryWindow::RowClicked(const std::string& id) {
  if (last_row_click_.isValid() && last_row_click_.elapsed() < QApplication::doubleClickInterval())
    return;
  last_row_click_.start();
  const mira_gui::GameSummary* game = FindGame(id);
  if (game != nullptr && mira_gui::CanPlayOrStop(*game)) ToggleRunning(id);
}

bool LibraryWindow::LeaveForLibrary(std::function<void()> retry) {
  if (!LeaveOverlays(retry)) return false;  // a dirty card was kept open
  if (source_page_ != nullptr) CloseSource();
  CloseRunners();
  CloseDownloadsPage();
  CloseTags();
  CloseSourcesPage();
  UpdateLibraryNavActive();
  return true;
}

std::pair<std::vector<mira_gui::page_shortcuts::Target>, std::vector<std::string>>
LibraryWindow::PageChoices() const {
  namespace pages = mira_gui::page_shortcuts;
  const auto filters = mira_gui::LibraryPage::JumpFilters();
  const auto sources = SidebarSources();
  const std::vector<std::string> tags = mira_gui::TagOrder(library_->Games());
  return {pages::Targets(filters, sources, tags), pages::Defaults(filters, sources, tags)};
}

std::vector<std::pair<QString, QString>> LibraryWindow::SidebarSources() const {
  std::vector<std::pair<QString, QString>> sources;
  for (const mira_gui::SourceEntry& entry : sidebar_->SourceEntries()) {
    if (entry.ready && entry.in_sidebar) sources.emplace_back(entry.source.id, entry.source.name);
  }
  return sources;
}

void LibraryWindow::JumpToPage(int digit) {
  namespace pages = mira_gui::page_shortcuts;
  const std::string target = pages::For(digit, PageChoices().second);
  const auto after = [&target](std::string_view prefix) -> std::optional<QString> {
    if (!target.starts_with(prefix)) return std::nullopt;
    return QString::fromStdString(target.substr(prefix.size()));
  };
  if (const auto key = after("library:")) {
    const auto show = [this, key = *key] { grid_page_->ShowFilter(key); };
    if (LeaveForLibrary(show)) show();
  } else if (const auto tag = after("tag:")) {
    const auto show = [this, tag = *tag] { grid_page_->ShowTag(tag); };
    if (LeaveForLibrary(show)) show();
  } else if (const auto id = after("source:")) {
    // A source taken out of the sidebar since keeps its digit but opens nothing.
    if (const mira_gui::SourceInfo* source = mira_gui::FindSourceInfo(*id)) OpenSource(*source);
  } else if (target == "tags") {
    OpenTags();
  } else if (target == "runners") {
    OpenRunners();
  } else if (target == "downloads") {
    OpenDownloadsPage();
  }
}

void LibraryWindow::ShowLibrary() {
  if (settings_loading_) CloseSettings();
  if (tags_page_ != nullptr && !TagsShown()) CloseTags();  // asked for, not shown yet
  if (SettingsOpen()) {
    RequestCloseSettings();
  } else if (GameEditOpen()) {
    RequestCloseGameEdit();
  } else if (source_page_ != nullptr) {
    CloseSource();
  } else if (runners_page_ != nullptr) {
    CloseRunners();
  } else if (downloads_page_ != nullptr) {
    CloseDownloadsPage();
  } else if (TagsShown()) {
    CloseTags();
  } else if (!grid_page_->ClearSearch()) {
    // Already on the library: a click leaves a search first, then shows all of it again.
    grid_page_->ClearFilters();
  }
  UpdateLibraryNavActive();
}

void LibraryWindow::HandleGameEvent(const std::string& type, const std::string& data, bool live) {
  if (type == "stream.live") {
    // A mirad that started with settings it couldn't use says which; told once per list.
    mira_gui::api::CheckHealthAsync(this, [this](mira_gui::HealthStatus status) {
      QStringList problems;
      for (const std::string& problem : status.settings_problems)
        problems << QString::fromStdString(problem);
      const QString text = problems.join("; ");
      if (text.isEmpty() || text == told_settings_problems_) return;
      told_settings_problems_ = text;
      mira_gui::notify::Warn(this, QString("Part of settings.toml isn't used: %1. The file as it "
                                           "was is kept beside it.")
                                       .arg(text));
    });
  }
  if (type == "stream.gap") {
    // This stream fell behind mirad's buffer, so what changed meanwhile has to be asked for.
    RefreshGames();
    sidebar_->RefreshSources();
    downloads_->RecheckJobs();
    downloads_->LoadPaused();
    link_downloads_->Load();
    return;
  }
  if (type == "library.changed") {
    if (live) RefreshGames();
    return;
  }
  if (type == "config.changed") {
    if (!live) return;
    ApplyChangedPrefs(data);
    return;
  }
  // Replayed locks and unlocks are history: the state asked for on connecting is the current one.
  if (mira_gui::events::HiddenStateEvent state;
      mira_gui::events::ParseHiddenState(type, data, &state)) {
    if (live) ApplyHiddenState(state.password, state.locked);
    return;
  }
  if (type == "notification") {
    mira_gui::NotificationEvent event;
    if (live && mira_gui::events::ParseNotification(data, &event)) {
      const QString message = QString::fromStdString(event.message);
      // A launch from here that mirad refused asks in the window instead.
      if (!event.id.empty() && mira_gui::actions::LaunchUnderWay(event.id)) return;
      if (event.quiet) {
        downloads_->AddNotice(message, QString(), /*error=*/false, event.error);
        return;
      }
      // Only an error, or one mirad marks persistent, stays until dismissed; a warning ("no
      // metadata found") is an answer, not an alarm.
      const auto level = mira_gui::notify::LevelFromString(QString::fromStdString(event.level));
      if (event.persistent) {
        mira_gui::notify::Warn(this, message, event.error);
      } else if (level == mira_gui::notify::Level::Error) {
        mira_gui::notify::Warn(this, message);
      } else {
        mira_gui::notify::Notice(this, message, level);
      }
    }
    return;
  }

  // Doesn't consume it: the toasts below still want installs.
  downloads_->HandleEvent(type, data);

  if (mira_gui::StoreEvent store; live && type == "library.install.failed" &&
                                  mira_gui::events::ParseStoreEvent(type, data, &store) &&
                                  store.error.code != mira::codes::kCancelled) {
    const mira_gui::DownloadTracker::Entry* entry =
        downloads_->Find(mira_gui::DownloadTracker::KeyFor(mira_gui::DownloadTracker::Kind::Title,
                                                           QString::fromStdString(store.source),
                                                           QString::fromStdString(store.ref)));
    const QString name =
        entry != nullptr ? downloads_->NameFor(*entry) : QString::fromStdString(store.ref);
    const QString key = QString::fromStdString(store.source + "-" + store.ref);
    if (store.error.fix.kind == "packages" && !package_retries_.remove(key)) {
      // Missing system packages: asked for right away, then it installs again, once.
      package_retries_.insert(key);
      mira_gui::system::EnsurePackages(
          this, store.error.fix.target, name, [self = QPointer(this), store, name](bool ready) {
            if (!ready || !self) return;
            mira_gui::api::InstallStoreTitleAsync(self, store.source, store.ref, store.update,
                                                  [self, name](mira_gui::StoreActionResult result) {
                                                    if (!result.ok && self)
                                                      mira_gui::notify::FailedRequest(
                                                          self, "Could not install " + name + ".",
                                                          result.error);
                                                  });
          });
    } else if (!SourcePageShown()) {
      // From a search, nothing else on screen says it failed; a source page shows its own.
      mira_gui::notify::FailedRequest(this, "Could not install " + name + ".", store.error);
    }
  }

  if (mira_gui::StoreEvent art; mira_gui::events::ParseTitleArtworkEvent(type, data, &art)) {
    if (art.state == "ready") artwork_->TitleArtworkReady(art.source + "-" + art.ref);
    return;
  }

  if (mira_gui::InstallEvent install; mira_gui::events::ParseInstallEvent(type, data, &install)) {
    const mira_gui::GameSummary* game = FindGame(install.id);
    const QString name = game != nullptr ? QString::fromStdString(game->name) : QString("A game");
    if (!live) {
      // History: the grid below still picks up the result.
    } else if (install.state == "failed" && install.error.code != mira::codes::kCancelled) {
      mira_gui::notify::FailedRequest(this, "Could not install " + name + ".", install.error);
    } else if (install.state == "finished") {
      mira_gui::notify::Notice(this, name + " is installed.");
      // Its record comes first; what the installer put there is confirmed now.
      if (live) OfferSetup(install.id);
    }
    // The tile's install text follows the tracker (DownloadChanged); the
    // record itself arrives as game.updated.
    return;
  }

  if (type == "game.removed") {
    const std::string id = mira_gui::events::ParseGameId(data);
    if (!id.empty()) RemoveGames({id}, live);
    return;
  }
  // A source turned on or off brings its games into the library or takes them out.
  if (type == "sources.changed" && live) {
    RefreshGames();
    return;
  }
  if (type == "games.removed") {
    RemoveGames(mira_gui::events::ParseRemovedIds(data), live);
    return;
  }

  if (type == "game.saves_activity") {
    library_->SetSavesDoing(mira_gui::events::ParseGameId(data),
                            mira_gui::events::ParseSavesDoing(data));
    return;
  }

  if (type == "game.state") {
    mira_gui::GameStateEvent state;
    if (!mira_gui::events::ParseGameState(data, &state)) return;
    // The full record, `running` included; a bare {id, state} only moves running.
    if (mira_gui::GameSummary game;
        mira_gui::events::ParseGameSummary(data, &game) && !game.name.empty()) {
      game.running = state.state == "running";
      UpsertGames({game});
      library_->SetRunning(game.id, game.running);  // also ends its Launching label
    } else {
      HideHoverCardOf(state.id);
      library_->SetRunning(state.id, state.state == "running");
    }
    // mirad only reports a real crash, a kill or a failed start; a non-zero exit alone is a normal
    // quit.
    if (live && state.state == "crashed") {
      const mira_gui::GameSummary* crashed = FindGame(state.id);
      const QString name =
          crashed != nullptr ? QString::fromStdString(crashed->name) : QString("The game");
      const std::string& code = state.error.code;
      const QString what = code == mira::codes::kStartFailed ? " couldn't start."
                           : code == mira::codes::kKilled    ? " was killed."
                                                             : " crashed.";
      mira_gui::notify::FailedRequest(this, name + what, state.error);
    }
    return;
  }

  if (type == "game.metadata_ready" || type == "game.metadata_failed") {
    // History's outcomes are already in what the grid fetched at startup.
    mira_gui::MetadataEvent event;
    if (!live || !mira_gui::events::ParseMetadataEvent(data, &event)) return;
    // The cover is fetched again only if this one changed it.
    artwork_->NoteArt(event.id, event.art);
    if (type == "game.metadata_ready") return;
    // The one failure worth interrupting for: it's fixable and never
    // transient: no SteamGridDB key means every non-Steam game keeps its
    // placeholder forever.
    if (event.code == mira::codes::kNoSteamgriddbKey) {
      ShowSteamGridDbNotice(event.error);
      return;
    }

    // Everything else mirad already reports as a `notification` event when
    // the fetch was announced.
    return;
  }

  if (type == "game.artwork_selected") {
    mira_gui::ArtworkSelectEvent event;
    if (!live || !mira_gui::events::ParseArtworkSelectEvent(data, &event)) return;
    if (event.slot == "cover") {
      // A store title's cover is held without its versions to compare: it's fetched again.
      if (library_->Find(event.id) != nullptr) {
        artwork_->NoteArt(event.id, event.art);
      } else {
        artwork_->Invalidate(event.id);
      }
    } else if (event.slot == "hero") {
      if (game_card_ != nullptr) game_card_->RefreshHero(event.id);
    }
    return;
  }

  if (type == "game.installer_leftover") {
    // Asked once, as it happens; history would ask again after every reconnect.
    mira_gui::InstallerLeftoverEvent event;
    if (live && mira_gui::events::ParseInstallerLeftover(data, &event)) OfferInstallerDelete(event);
    return;
  }

  if (type == "game.programs_found") {
    mira_gui::ProgramsFoundEvent event;
    if (live && mira_gui::events::ParseProgramsFound(data, &event)) OfferPrograms(event);
    return;
  }

  if (type == "library.move_unclear") {
    // History's are listed on connect instead.
    mira_gui::UnclearMove move;
    if (live && mira_gui::events::ParseUnclearMove(data, &move) &&
        !settled_.contains("unclear:" + move.folder))
      AskUnclearMove(move);
    return;
  }
  if (type == "library.move_settled") {
    // Settled elsewhere (another client, the CLI) or gone from disk: nothing left to ask.
    const std::string folder = mira_gui::events::ParseSettledFolder(data);
    if (folder.empty()) return;
    settled_.insert("unclear:" + folder);
    DropCard("unclear:" + folder);
    return;
  }

  if (type == "library.drop_unclear") {
    // History's are listed on connect instead.
    mira_gui::UnclearDrop drop;
    if (live && mira_gui::events::ParseUnclearDrop(data, &drop) &&
        !settled_.contains("drop:" + drop.path))
      AskUnclearDrop(drop);
    return;
  }
  if (type == "library.drop_settled") {
    // Sorted elsewhere (another client, the CLI) or gone from disk: nothing left to ask.
    const std::string path = mira_gui::events::ParseSettledPath(data);
    if (path.empty()) return;
    settled_.insert("drop:" + path);
    DropCard("drop:" + path);
    return;
  }

  if (type == "library.archive_found") {
    // History's are listed on connect instead.
    mira_gui::FoundArchive archive;
    if (!live || !mira_gui::events::ParseFoundArchive(data, &archive)) return;
    if (settled_.contains("archive:" + archive.path)) return;
    downloads_->SetArchive(archive);
    if (archive.taken_by.empty()) {
      OfferArchive(archive);
    } else {
      DropCard("archive:" + archive.path);
    }
    return;
  }
  if (type == "library.archive_settled") {
    const std::string path = mira_gui::events::ParseSettledPath(data);
    if (!live || path.empty()) return;
    downloads_->RemoveArchive(QString::fromStdString(path));
    settled_.insert("archive:" + path);
    DropCard("archive:" + path);
    return;
  }

  if (type == "game.launched") {
    // mirad hands a Steam game to steam://rungameid and says whether it is
    // watching the process. Tracked: leave it alone, game.state is coming.
    // Untracked: clear it, since nothing will ever say it stopped.
    mira_gui::GameLaunchedEvent launched;
    if (mira_gui::events::ParseGameLaunched(data, &launched) && !launched.tracked) {
      HideHoverCardOf(launched.id);
      library_->SetRunning(launched.id, false);
    }
    return;
  }

  // Explicitly the two event types that carry a game record, not "anything
  // left over": mirad also publishes runners.download.* and tricks.* here.
  if (type == "games.updated") {
    std::vector<mira_gui::GameSummary> games;
    if (mira_gui::events::ParseGameSummaries(data, &games)) UpsertGames(games);
    return;
  }
  if (type != "game.added" && type != "game.updated") return;

  mira_gui::GameSummary game;
  if (mira_gui::events::ParseGameSummary(data, &game)) UpsertGames({game});

  if (game.id.empty()) return;
  // Set up elsewhere (another client, the CLI): nothing left to ask.
  if (game.status != "not_set_up") return DropCard("setup:" + game.id);
  // Asked as it arrives, unless mirad already runs its installer or a store brought it; history
  // would ask again.
  const bool guessed = game.source == "scan" || game.source == "manual";
  if (live && type == "game.added" && guessed && !mira_gui::events::ParseAutoInstall(data)) {
    if (!skip_setup_path_.empty() && game.install_path == skip_setup_path_)
      skip_setup_path_.clear();
    else
      OfferSetup(game.id);
  }
}

void LibraryWindow::OpenBigScreen() {
  if (mira_gui::display::RestartFor(/*big_screen=*/true)) return;
  if (big_screen_ == nullptr) {
    // A child, so it never outlives the library state it reads.
    big_screen_ = new mira_gui::bigscreen::BigScreenWindow(services(), this);
    big_screen_->setAttribute(Qt::WA_DeleteOnClose);
    connect(big_screen_, &mira_gui::bigscreen::BigScreenWindow::RefreshRequested, this,
            &LibraryWindow::RefreshLibrary);
    connect(big_screen_, &mira_gui::bigscreen::BigScreenWindow::Closed, this, [this] {
      controller_->SetBigScreenOpen(false);
      if (mira_gui::tray::Quitting()) return;  // closed by Quit, not to go back to the desktop
      if (mira_gui::display::RestartFor(/*big_screen=*/false)) return;
      show();
      raise();
      activateWindow();
    });
  }
  controller_->SetBigScreenOpen(true);
  hide();
  // Sized first: without a window manager, fullscreen alone leaves it at its default size.
  big_screen_->setGeometry(screen()->geometry());
  big_screen_->showFullScreen();
  big_screen_->raise();
  big_screen_->activateWindow();
}
