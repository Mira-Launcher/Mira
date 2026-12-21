#pragma once

#include <QElapsedTimer>
#include <QMainWindow>
#include <QPointer>
#include <QSet>
#include <QString>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "../app/PageShortcuts.h"
#include "../app/Shortcuts.h"
#include "../client/Async.h"
#include "../client/Types.h"
#include "../components/WindowCards.h"
#include "../library/GameActions.h"

class QGridLayout;
class QLabel;
class QSlider;
class QSplitter;
class QStackedLayout;
class QStackedWidget;
class QTimer;

namespace mira_gui {
namespace bigscreen {
class BigScreenWindow;
}
class ArtworkStore;
class DownloadsPage;
class LinkDownloads;
class PasswordPopup;
class DaemonSupervisor;
class DesktopController;
class DownloadTracker;
class DownloadsPanel;
class MiraUpdater;
class RunnerUpdater;
class UpdateChecker;
class UpdatesPanel;
class GameCard;
class GameLibraryModel;
class GameMenus;
class HoverCard;
class LibraryPage;
class OwnedTitles;
class RemovedGames;
struct TileRow;
class RunnersPage;
class SourcesPage;
class TagsPage;
class SettingsPanel;
class SetupWindow;
class Sidebar;
class SourcePage;
class TopBar;
struct SourceInfo;

// The library state LibraryWindow keeps current from mirad's events, for
// other windows to read instead of loading their own copy.
struct LibraryServices {
  GameLibraryModel* library = nullptr;
  ArtworkStore* artwork = nullptr;
  DownloadTracker* downloads = nullptr;
  OwnedTitles* owned_titles = nullptr;
  GameMenus* menus = nullptr;
};
}  // namespace mira_gui

// The main window: the top bar over the sidebar and, beside it, the library
// page, a source page or Runners; Settings full-screen in their place; and a
// game's card or a sidebar card in an overlay above. Frameless, so it owns
// its own move/resize/minimize/maximize/close. This class puts the pieces
// together: it decides what's on screen and routes each piece's requests.
class LibraryWindow : public QMainWindow,
                      public mira_gui::CardHost,
                      public mira_gui::actions::SavesChooser {
  Q_OBJECT

 public:
  // Cards shown with cards::Show go in the sidebar card's place.
  bool ShowCard(QWidget* card) override;
  void CloseCard(QWidget* card) override;
  // A card in the sidebar card's place, or out of sight a notification that brings it up.
  void ChooseSaves(const std::string& id, std::function<void(std::string choice)> chosen) override;
  // `prefs` is frontend.toml as read at startup; the theme is already applied.
  explicit LibraryWindow(const mira_gui::FrontendPrefs& prefs, QWidget* parent = nullptr);
  // The saved table the window opened with, so the first config.changed after a layout save
  // doesn't apply every setting again (and scroll the library to the top).
  void SeedAppliedPrefs(std::string fingerprint) { applied_prefs_ = std::move(fingerprint); }
  mira_gui::LibraryServices services() const {
    return {library_, artwork_, downloads_, owned_titles_, menus_};
  }
  // Opens big screen mode (or raises it), hiding this window until it closes.
  void OpenBigScreen();
  // Opens Set up Mira's window, on first launch. `prefs` is frontend.toml as it stands. The
  // window's slow work belongs to this window, so it carries on after the setup window closes.
  mira_gui::SetupWindow* OpenSetup(const mira_gui::FrontendPrefs& prefs);

 private:
  mira_gui::Sidebar* BuildSidebar(const mira_gui::FrontendPrefs& prefs);
  mira_gui::LibraryPage* BuildLibraryPage(const mira_gui::FrontendPrefs& prefs, int tile_width);
  QWidget* BuildSettingsPage();
  void BuildShortcuts();

  // Frontend's own state (size, tile size, which filter) round-trips through
  // frontend.toml, not settings.toml. The window's own layout is read in the
  // constructor; these are what the settings screen also changes.
  void ApplySettingsPrefs(const mira_gui::FrontendPrefs& prefs);
  // A config.changed event's prefs, made by another client (the CLI, another window).
  void ApplyChangedPrefs(const std::string& payload);
  // The layout this window owns (size, zoom, filter, sort, sidebar), saved
  // in the background a moment after it last changed, so a crash loses at
  // most that moment. FlushPrefs writes a pending one now: waiting for it
  // when quitting, in the background when only hiding to the tray.
  mira_gui::FrontendPrefs LayoutPrefs() const;
  void ScheduleSavePrefs();
  void FlushPrefs(bool quitting = true);
  void resizeEvent(QResizeEvent* event) override;
  // Files and folders dropped on the window are added to the library.
  void dragEnterEvent(QDragEnterEvent* event) override;
  void dragMoveEvent(QDragMoveEvent* event) override;
  void dragLeaveEvent(QDragLeaveEvent* event) override;
  void dropEvent(QDropEvent* event) override;
  // Moves a dropped `path` in by mirad's guess, or opens its page in Add games when that's unclear.
  void ImportDropped(const QString& path);
  // Opens Add games, on the page for `path` unless that's empty.
  void OpenAddGames(const QString& path = {});
  void closeEvent(QCloseEvent* event) override;
  // What quitting asks first (running downloads, unsaved edits), each over the window it's about;
  // once every answer lets it go, Quit again.
  void AskBeforeQuit();
  bool QuitAsks() const;
  void QuitOrClose();
  void changeEvent(QEvent* event) override;
  void showEvent(QShowEvent* event) override;

  // Ctrl+R and the refresh button: the scan, and every store's owned list asked again.
  void RefreshLibrary();
  // `done` runs once the new list is in the library.
  // `done` runs once a list lands (a failed one leaves it for the next); `failed` when one fails.
  void RefreshGames(std::function<void()> done = {}, std::function<void()> failed = {});
  void ConnectionChanged(bool connected);

  // After any change to library_: the footer, an open card, Runners.
  void LibraryChanged();
  // Hidden mode turned on or off: the theme, the top bar's note and every page follow.
  void ShowingHiddenChanged(bool showing);
  // Ctrl+H: into hidden mode, asking for the password first while hidden games are locked, or out.
  void ToggleHiddenMode();
  // hidden.changed, or GET /v1/hidden's answer: leaves hidden mode once they lock, and lists the
  // games again when what mirad shows changed.
  void ApplyHiddenState(bool password, bool locked);
  // Tells mirad someone is using Mira (at most once a minute), so unlocked hidden games stay so.
  bool eventFilter(QObject* watched, QEvent* event) override;
  // The games the hidden mode lists.
  std::vector<mira_gui::GameSummary> ShownGames() const;
  // The top bar's update button and count, from what's available and Mira's own update.
  void SyncUpdates();
  // What toggles hidden mode, as the user has it bound.
  QString HiddenShortcut() const;
  void UpsertGames(const std::vector<mira_gui::GameSummary>& games);
  // `live`: news, not replayed history, so the stores' lists are asked again too.
  void RemoveGames(const std::vector<std::string>& ids, bool live = true);
  const mira_gui::GameSummary* FindGame(const std::string& id) const;

  // The slider moved: resizes whichever page is showing.
  void Zoom(int width);
  // Eases the tiles to `width` over `ms`, tucking any that change rows.
  void EaseTileWidth(int width, int ms);
  // Ctrl+plus/minus and Ctrl+wheel: `steps` slider page steps, positive to grow.
  void StepZoom(int steps);
  // Zooming by rows, the grid's height changed: its tiles snap to the nearest whole-row fit again.
  void RefitRows();
  void ApplyTileWidth(int width);
  int ShownTileWidth() const;
  mira_gui::TileRow ShownTileRow() const;
  int SourceTileWidth(const QString& id) const;
  // The tag picker's ("tags") or hidden mode's ("hidden") width: the library's until zoomed.
  int PageTileWidth(const std::string& key) const;
  // Points the slider at the page on screen, and off where there's no grid.
  void SyncZoom();
  // The same once the grids are laid out, after one resizes or a page shows, refitting rows first.
  void SyncZoomSoon();
  bool SourcePageShown() const;
  // The Tags page's game picker, whose covers have their own zoom.
  bool TagPickerShown() const;
  bool TagsShown() const;

  // One persistent HoverCard for every tile and sidebar row. `anchor` is
  // global; the card goes beside it.
  void ShowHoverCardFor(const mira_gui::GameSummary& game, const QRect& anchor,
                        const QString& hint = QString());
  void HideHoverCard();
  // When the card shows `id`, whose record just changed or went.
  void HideHoverCardOf(const std::string& id);
  void ToggleRunning(const std::string& id);
  // A double-click that didn't play anything says why, on that game's tile, for a few seconds.
  void ExplainDoubleClickOff(const std::string& id);
  // Asks how to set a game up: as it arrives, or (Open) because the user wants to now.
  void OfferSetup(const std::string& id);
  void OpenGameSetup(const std::string& id);
  void LoadSetupCard(const std::string& id, const std::string& key);
  // Asks what to do with an archive found in a library or Mira folder.
  void OpenArchive(const QString& path);
  void OfferArchive(const mira_gui::FoundArchive& archive);
  // The card that offers to delete an installer folder an install left behind.
  void OfferInstallerDelete(const mira_gui::InstallerLeftoverEvent& event);
  void OfferPrograms(const mira_gui::ProgramsFoundEvent& event);
  // The card that asks which game a folder moved by hand is, when several could be.
  void AskUnclearMove(const mira_gui::UnclearMove& move);
  // The card that asks where something dropped into a library folder goes, when Mira can't tell.
  void AskUnclearDrop(const mira_gui::UnclearDrop& drop);
  // Shows a prompt card now, or once Settings, a game's card and other cards have closed.
  // One per `key`; a second ask while it waits is dropped.
  void QueueCard(const std::string& key, std::function<void()> show);
  void ShowNextCard();
  // Whether a card has to wait, for what's open or for the window to show.
  bool CardsWait() const;
  // Takes the card off the queue, or closes it: nothing is left to ask.
  void DropCard(const std::string& key);
  // Shows the card QueueCard started loading, null when there's nothing to ask after all.
  void ShowLoadedCard(const std::string& key, QWidget* card);
  void LaunchGame(const std::string& id, const std::string& option = {});
  void OpenGameDialog(const std::string& id);
  // The same card for a store title that isn't installed: its cover only.
  void OpenTitleCover(const QString& source, const QString& ref, const QString& name);
  // Scrim + centered card slot, built once. Shown/hidden per open rather
  // than swapped into content_stack_, so the grid and sidebar stay live
  // underneath it.
  QWidget* BuildGameEditOverlay();
  void SizeGameEditCard(QWidget* card);
  void CloseGameEdit();
  // Confirms first if the card has unsaved edits; the sidebar's Library nav
  // row, and a click on the scrim. When it asks, `then` runs once the card has closed.
  void RequestCloseGameEdit(std::function<void()> then = {});
  bool GameEditOpen() const;
  // `focus_key` jumps straight to that schema field once loaded.
  void OpenSettings(const QString& focus_key = QString());
  void CloseSettings();
  // Confirms first if settings_panel_ is dirty; the settings page's own
  // Back button. When it asks, `then` runs once Settings has closed.
  void RequestCloseSettings(std::function<void()> then = {});
  bool SettingsOpen() const;
  // Greys out the library controls behind Settings while it's open.
  void SetSettingsChromeVisible(bool settings_open);
  // Shared by SetSettingsChromeVisible and the per-game edit page: neither
  // filtering nor sorting means anything while the grid isn't on screen.
  void SetGridControlsEnabled(bool enabled);
  // Points the sidebar's highlight and the slider at what's on screen.
  void UpdateLibraryNavActive();
  void ShowLibrary();
  // Closes the pages over the library, after asking about a dirty card; false when it was kept,
  // and `retry` runs once it has closed.
  bool LeaveForLibrary(std::function<void()> retry = {});
  // Ctrl+(digit + 1): the page Settings › Shortcuts picked for it, else its default.
  void JumpToPage(int digit);
  // What a Ctrl+digit can open now, and what each opens by default.
  std::pair<std::vector<mira_gui::page_shortcuts::Target>, std::vector<std::string>> PageChoices()
      const;
  // The sources the sidebar lists, id and name, in its order.
  std::vector<std::pair<QString, QString>> SidebarSources() const;
  // The Sources page, in the grid's place like the Runners page. `catalog` shows Add source.
  void OpenSourcesPage(bool catalog);
  void CloseSourcesPage();
  // Sources or Downloads, sized to the space beside the sidebar.
  void SizeSourcesCard();
  void OpenDownloadsPage();
  void CloseDownloadsPage();
  // A card that changes the sidebar (the pinned and recently played style),
  // over the content with the sidebar left undimmed as its
  // preview. Showing one replaces any other.
  QWidget* BuildSidebarCardOverlay();
  void ShowSidebarCard(QWidget* card);
  void CloseSidebarCard();
  bool SidebarCardOpen() const;
  void OpenSidebarStyle();
  // Asks what removing these games should take with them (RemoveGamesCard), then removes them.
  void AskRemove(const std::vector<std::string>& ids);
  // A sidebar row or card's click. Ignores the second click of a double
  // click, which would otherwise land on whatever row moved under it.
  void RowClicked(const std::string& id);
  // Closes Settings and a game's card, asking first if either has unsaved
  // edits. False while one stays open; `retry` then runs once it has closed (discarded, or
  // saved), to take the step that asked.
  bool LeaveOverlays(std::function<void()> retry = {});
  // The Runners page, in the grid's place like a source page.
  void OpenRunners();
  void CloseRunners();
  // The Tags page, built on each open off screen and shown once loaded, like Settings.
  void BuildTagsPage();
  // Hiding to the tray: closes the open page (unless it holds unsaved edits), so the window comes
  // back on the library.
  void ClosePagesForTray();
  void OpenTags();
  // Deletes the page, shown or still loading.
  void CloseTags();
  void OpenAbout();
  // A store or launcher's page, rebuilt fresh on each open.
  void OpenSource(const mira_gui::SourceInfo& source);
  // False while the page stays: its settings card's edits were kept, or are
  // saving first, and then `retry` runs (CloseSource itself when empty).
  bool CloseSource(std::function<void()> retry = {});
  // Asks about the open source page's unsaved settings; CloseSource's rules.
  bool ConfirmLeaveSource(std::function<void()> retry);
  void SetSourceControlsEnabled(bool enabled);
  // The grid is what's on screen: not Settings, Runners, or a source page.
  bool GridShown() const;
  // A download or install moved along: tile text and the top bar's count.
  void DownloadChanged(const QString& key);
  // Back to the grid with this game selected; its settings if filtered out.
  void ShowGame(const std::string& id);
  // "Installing… 1.2 GB" for a game mid-install, else empty.
  QString InstallText(const std::string& id) const;
  void FetchMissingArtwork();
  void ShowSteamGridDbNotice(const mira_gui::ApiError& error);
  // Routes app/ErrorHelp's fix-it buttons to this window's pages.
  void InstallErrorNavigator();
  void UpdateTileCover(const QString& id);

  // `live` is false for mirad's replayed history: applied, never announced.
  void HandleGameEvent(const std::string& type, const std::string& data, bool live);
  QString told_settings_problems_;  // the settings problems already shown

  mira_gui::TopBar* top_bar_ = nullptr;
  QAction* hidden_action_ = nullptr;  // toggles hidden mode
  bool hidden_password_ = false;      // as mirad last said
  bool hidden_locked_ = false;
  QElapsedTimer activity_reported_;  // see eventFilter
  QLabel* drop_overlay_ = nullptr;   // "Drop to add to Mira", shown while a drag is over the window
  QSlider* zoom_ = nullptr;
  bool zoom_connected_ = false;  // to ZoomMotion
  mira_gui::Sidebar* sidebar_ = nullptr;
  QWidget* sidebar_column_ = nullptr;  // the sidebar's color behind it and the brand above it
  QWidget* top_bar_tint_ = nullptr;
  // Set by "Save and leave", so the save that follows closes Settings.
  bool close_settings_after_save_ = false;
  bool quit_answered_ = false;  // AskBeforeQuit's questions came back yes: the next close quits
  std::function<void()> after_settings_close_;  // RequestCloseSettings' `then`, waiting on the save
  QWidget* sidebar_card_overlay_ = nullptr;
  QGridLayout* sidebar_card_layout_ = nullptr;
  QWidget* sidebar_card_ = nullptr;
  // Cards waiting for Settings, a game's card or another card to close, or the window to show.
  std::deque<std::pair<std::string, std::function<void()>>> pending_cards_;  // key, show
  std::string card_key_;             // the queued card shown or loading; empty for any other
  std::function<void()> card_show_;  // shows it again, when it has to wait after loading
  bool card_loading_ = false;        // it's being read, to show whole
  QElapsedTimer last_row_click_;
  bool drag_select_ = true;
  bool double_click_play_ = true;
  bool close_to_tray_ = true;
  // Source pages' own tile widths, unless tile_size_synced_.
  std::map<std::string, int> source_tile_widths_;
  // The tag picker's and hidden mode's (see PageTileWidth), likewise.
  std::map<std::string, int> page_tile_widths_;
  // The library's own width; the grid shows hidden mode's while in it.
  int library_tile_width_ = 0;
  bool tile_size_synced_ = false;
  // The next added game was added as it is: its setup card isn't offered.
  std::string skip_setup_path_;  // a game just added without setting it up
  bool zoom_by_rows_ = false;
  mira_gui::SourcePage* source_page_ = nullptr;
  mira_gui::RunnersPage* runners_page_ = nullptr;
  mira_gui::TagsPage* tags_page_ = nullptr;
  QPointer<mira_gui::SourcesPage> sources_page_;  // the sidebar card while it shows Sources
  mira_gui::DownloadsPage* downloads_page_ = nullptr;

  QSplitter* splitter_ = nullptr;
  // The splitter's right side: grid_page_, source_page_, runners_page_ or downloads_page_.
  QStackedWidget* main_stack_ = nullptr;
  mira_gui::LibraryPage* grid_page_ = nullptr;
  // Swaps the splitter out for Settings, full-screen. A game's card is a
  // separate overlay (game_edit_overlay_) that stays over the grid instead.
  QStackedWidget* content_stack_ = nullptr;
  // Rebuilt on every OpenSettings() so it starts synced to what's actually
  // saved, not stale edits left over from a discarded previous open.
  QWidget* settings_page_ = nullptr;
  bool settings_loading_ = false;   // built, and shown once its panel is Ready
  std::vector<int> settings_keys_;  // page keys pressed while it loads, for it once shown
  mira_gui::SettingsPanel* settings_panel_ = nullptr;
  // A chrome sibling, not a content_stack_ page, so the grid stays visible
  // (dimmed) underneath the game's card.
  QWidget* game_edit_overlay_ = nullptr;
  QGridLayout* game_edit_overlay_layout_ = nullptr;
  mira_gui::GameCard* game_card_ = nullptr;
  QPointer<QWidget> focus_before_card_;      // gets the keyboard back when the card closes
  QPointer<QWidget> focus_before_settings_;  // and when Settings does
  // Owns chrome (top_bar_ + content_stack_) at index 0 and the overlays
  // after it. StackAll shows them all; this decides which one is raised.
  QStackedLayout* root_stack_ = nullptr;
  mira_gui::HoverCard* hover_card_ = nullptr;

  mira_gui::GameLibraryModel* library_ = nullptr;
  std::set<std::string> library_ids_;  // the games last seen, to tell when one comes or goes
  mira_gui::GameMenus* menus_ = nullptr;
  mira_gui::DownloadTracker* downloads_ = nullptr;
  QSet<QString> package_retries_;  // store titles reinstalled after a package prompt
  mira_gui::OwnedTitles* owned_titles_ = nullptr;    // what a library search finds in the stores
  mira_gui::RemovedGames* removed_games_ = nullptr;  // Local's page and the sidebar's count
  mira_gui::DaemonSupervisor* daemon_supervisor_ = nullptr;  // "Start mirad" from a failure
  int refreshing_ = 0;                                       // parts of a refresh still running
  int refresh_round_ = 0;                                    // which refresh those parts are of
  bool stream_dropped_ = false;  // the event stream lost mirad; its return resyncs the list
  // Bumped per RefreshGames, so an older reply landing late can't undo a newer one.
  mira_gui::async::Latest games_request_;
  std::set<std::string>
      settled_;  // card keys settled since the unclear and archive lists were asked
  // While a list is out: the game events since, applied again over it.
  std::optional<std::vector<std::function<void()>>> replay_;
  std::vector<std::function<void()>>
      refresh_done_;  // RefreshGames callbacks waiting on the latest reply
  std::vector<std::function<void()>> refresh_failed_;  // and those to run if it fails
  QTimer* save_prefs_timer_ = nullptr;                 // see ScheduleSavePrefs
  bool zoom_sync_queued_ = false;                      // see SyncZoomSoon
  mira_gui::DownloadsPanel* downloads_panel_ = nullptr;
  mira_gui::UpdateChecker* update_checker_ = nullptr;
  mira_gui::RunnerUpdater* runner_updater_ = nullptr;
  mira_gui::MiraUpdater* mira_updater_ = nullptr;
  mira_gui::UpdatesPanel* updates_panel_ = nullptr;
  mira_gui::LinkDownloads* link_downloads_ = nullptr;
  mira_gui::PasswordPopup* password_popup_ = nullptr;
  // What the top bar's notice is now, so a click does the right thing.
  enum class Notice { None, MiraBusy, Password, Failed, Update };
  Notice notice_ = Notice::None;
  // game.added events asking for their settings to open, gathered briefly
  // so a scan's burst of them opens nothing.
  // A rise in the activity count waits a moment, so a job over in a blink (a refresh's scan)
  // doesn't flash a number that shifts the top bar.
  QTimer* activity_timer_ = nullptr;
  int activity_shown_ = 0;
  bool steamgriddb_notice_shown_ = false;
  // Set by a refresh fetching missing art: its fetches were asked for, so a
  // missing SteamGridDB key is worth reporting.
  bool artwork_fetch_requested_ = false;
  // The tile width Ctrl+0 returns to, and the one a frontend.toml with
  // no tile_width starts at.
  static constexpr int kDefaultTileWidth = 168;
  static constexpr int kMinTileWidth = 120;
  static constexpr int kMaxTileWidth = 260;
  // Zooming by rows goes bigger, so two rows can fill a tall window.
  static constexpr int kMaxRowsTileWidth = 400;
  static int MaxTileWidth(bool rows) { return rows ? kMaxRowsTileWidth : kMaxTileWidth; }
  static constexpr int kDefaultSourceTileWidth = 150;  // smaller: a source page holds two grids
  std::string
      applied_prefs_;  // the frontend table (minus window layout) last applied from config.changed
  // Keyed by "<id>@<tile width>". A generated cover is cheap but not free,
  // and a filter or search change redraws every visible tile.
  mira_gui::ArtworkStore* artwork_ = nullptr;
  QPointer<mira_gui::bigscreen::BigScreenWindow> big_screen_;
  mira_gui::DesktopController* controller_ = nullptr;
  mira_gui::shortcuts::Common common_;
};
