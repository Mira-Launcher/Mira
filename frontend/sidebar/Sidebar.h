#pragma once

#include <QElapsedTimer>
#include <QHash>
#include <QList>
#include <QPoint>
#include <QPointer>
#include <QSet>
#include <QString>
#include <QWidget>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "../client/Async.h"
#include "../client/Types.h"
#include "../sources/AddedSources.h"
#include "SidebarGames.h"
#include "SidebarStyleCard.h"

class QIcon;
class QLabel;
class QMenu;
class QPushButton;
class QTimer;
class QToolButton;
class QVBoxLayout;

namespace mira_gui {

class Dot;
class StatusLine;

class ArtworkStore;
class GameLibraryModel;
class OwnedTitles;
class RemovedGames;
class UpdateChecker;
struct SourceInfo;

// The window's left side: Library (with its count of games), then (scrolling)
// PINNED (only with pins), SOURCES and RECENTLY PLAYED, then Add games, Settings, the Downloads,
// Tags and Runners tiles, and a line while mirad can't be reached. Source rows drag to reorder, and
// only show once their source is set up (signed in, installed, or with games) and not hidden or
// turned off.
class Sidebar : public QWidget {
  Q_OBJECT

 public:
  // `prefs` is frontend.toml as read at startup.
  Sidebar(GameLibraryModel* library, ArtworkStore* artwork, UpdateChecker* updates,
          const FrontendPrefs& prefs, QWidget* parent = nullptr);

  // What Settings saved: which sources show and in what order, the source
  // rows' counts and covers, and how PINNED and RECENTLY PLAYED look.
  void ApplyPrefs(const FrontendPrefs& prefs);
  // Highlights the row of the page on screen; none of them for Settings.
  void SetActive(bool library, bool runners, bool tags, bool downloads, const QString& source_id);
  // Says under the buttons when mirad can't be reached.
  void SetMiradReachable(bool reachable);
  // Add games, Downloads, Tags and Settings, while the grid is covered.
  void SetActionsEnabled(bool enabled);

  // Lists the set-up sources mirad reports, and asks
  // which stores are signed in and which launchers installed.
  void RefreshSources();
  std::vector<SourceEntry> SourceEntries() const;
  void SetSourceHidden(const QString& id, bool hidden);
  // Whether hidden mode's sidebar lists what the normal one does; off keeps a copy of its own.
  bool HiddenSidebarMirrors() const { return hidden_sidebar_mirrors_; }
  void SetHiddenSidebarMirrors(bool mirrors);
  // What each store owns, so its row counts installed games out of them ("2/229 games").
  void SetOwnedTitles(OwnedTitles* titles);
  // The removed games, for Local's row ("15 games · 9 removed").
  void SetRemovedGames(RemovedGames* removed);
  // Shows and stores a new order.
  void SetSourceOrder(std::vector<QString> order);
  // Turns a source on or off in mirad's config.
  void SetSourceInLibrary(const QString& id, bool in_library);
  void NoteImported(const QString& id);
  // A source was removed: drop its games and turn its row off.
  void ForgetSource(const QString& id);

  // What PINNED lists.
  std::vector<const GameSummary*> PinnedGames() const;
  SidebarStyleCard::Choices StyleChoices() const;
  // Redraws both sections and stores the choices.
  void SetStyleChoices(const SidebarStyleCard::Choices& choices);

 signals:
  void LibraryClicked();
  void RunnersClicked();
  void DownloadsClicked();
  // Empty `focus_key` opens Settings at its start.
  void SettingsRequested(const QString& focus_key);
  void SourceClicked(const SourceInfo& source);
  void ManageSourcesRequested();
  void StyleRequested();
  void TagsClicked();
  // A pinned or recently played row's click.
  void PlayRequested(std::string id);
  void GameMenuRequested(std::string id, QPoint global_pos);
  // A game row's hover card after its dwell (`anchor` is global), and its end.
  void HoverRequested(const std::string& id, const QRect& anchor, const QString& hint);
  void HoverEnded();
  // Something the Sources page shows changed.
  void SourcesChanged();
  // Removed from its row's menu.
  void SourceRemoved(const QString& id);

 protected:
  bool eventFilter(QObject* watched, QEvent* event) override;

 private:
  // What's asked again beside the source list: nothing, the launchers' and emulators' installs
  // (and a store's account only if never asked), or every store's account too.
  enum class Recheck { None, Tools, All };
  void LoadSources(Recheck recheck);
  QWidget* BuildGameHeading(QWidget* parent, const QString& text, QToolButton*& button);
  // Redrawn rather than stored: each glyph is painted in the theme's colors.
  void ApplyIcons();
  // The rows' checked state and icons, for the page SetActive last named.
  void ShowActive();
  // Greys out and moves down the sources with nothing set up yet.
  void UpdateSources();
  void UpdateSourcesSoon();
  std::vector<QString> SourceOrder() const;
  // Moves `id` to just before the visible row `before` (end if -1).
  void MoveSource(const QString& id, int before);
  int SourceDropRow(int y) const;
  void ShowSourceMenu(const SourceInfo& source, const QPoint& global_pos);
  void ShowMenu(const QPoint& global_pos);
  // Which sources' tools or emulators have a newer release, from UpdateChecker.
  void RefreshUpdates();
  void UpdateSourceTool(const SourceInfo& source);
  // "19 games" under Library.
  void UpdateLibraryCount();
  // Both sections, if what they'd show changed.
  void RefreshGames();
  // Rebuilds one section's rows in `style`, only if what they'd show differs
  // from `signature`. `recent` rows say when each was last played. With no games, `empty_text`
  // shows; the section is only as tall as its games.
  void FillSection(QWidget* heading, QVBoxLayout* layout,
                   const std::vector<const GameSummary*>& games, sidebar::Style style, bool recent,
                   const QString& empty_text, QString& signature);
  // A row or cover's click, menu and hover card.
  void WireGame(QPushButton* row, const GameSummary& game);
  // A game row is drawn from this game's art.
  bool ShowsArtOf(const QString& id) const;

  GameLibraryModel* library_ = nullptr;
  ArtworkStore* artwork_ = nullptr;
  OwnedTitles* owned_titles_ = nullptr;
  // Owned titles per source, under hidden mode; counted again only once the titles or mode change.
  const std::map<std::string, int>& OwnedCounts() const;
  RemovedGames* removed_games_ = nullptr;

  QPushButton* library_nav_ = nullptr;
  QLabel* library_tile_ = nullptr;
  QLabel* library_name_ = nullptr;
  QLabel* library_detail_ = nullptr;  // "19 games"
  QToolButton* runners_nav_ = nullptr;
  QPushButton* settings_button_ = nullptr;
  QWidget* sources_heading_ = nullptr;
  QToolButton* manage_sources_button_ = nullptr;
  QPushButton* add_source_button_ = nullptr;  // shown until another source is added
  QPushButton* add_games_ = nullptr;
  QToolButton* tags_ = nullptr;       // checked on the Tags page
  QToolButton* downloads_ = nullptr;  // beside Add games, checked on the Downloads page
  StatusLine* offline_ = nullptr;     // under the buttons while mirad can't be reached
  bool library_active_ = true;
  bool runners_active_ = false;
  QString active_source_;

  // A source's row: the button draws only the background, and its parts are the deck of covers
  // (or a dot), the name with a line under it, and the trailing count shown only without covers.
  struct SourceRow {
    QPushButton* nav = nullptr;
    QLabel* deck = nullptr;
    QLabel* name = nullptr;
    QLabel* detail = nullptr;
    QLabel* count = nullptr;
    Dot* signed_out = nullptr;  // before the count
    QString deck_key;           // what the deck shows; see SetDeck
  };
  // Gives the row's deck what `draw` makes, unless it already shows `key`. Rows update for every
  // cover that lands, and a QLabel keeps each new pixmap in QPixmapCache (Qt 6.9 and later).
  static void SetDeck(SourceRow& row, const QString& key, const std::function<QPixmap()>& draw);
  // One per AllSources() entry, same order. A row is built the first time it shows, so the
  // sources never in the sidebar cost nothing when the app restyles.
  std::vector<SourceRow> source_rows_;
  SourceRow& BuildSourceRow(int index);
  // The AllSources() index of a source row's button, or -1.
  int SourceIndexOf(const QObject* nav) const;
  // Whether the sidebar lists `id` in the current mode.
  bool InSidebar(const QString& id) const;
  bool InLibrary(const QString& id) const;
  QVBoxLayout* source_nav_layout_ = nullptr;
  QLabel* sources_empty_ = nullptr;     // shown while no source row is
  QSet<QString> added_sources_;         // set up; the Sources page adds the rest
  QSet<QString> hidden_sources_;        // unticked "In sidebar"
  QSet<QString> hidden_mode_hidden_;    // hidden mode's own unticked ones, unless it mirrors
  bool hidden_sidebar_mirrors_ = true;  // hidden mode lists what hidden_sources_ leaves
  std::vector<QString> source_order_;   // saved order; see SourceOrder()
  // Store signed in / launcher installed, by source id, as last asked.
  QHash<QString, bool> source_ready_;
  QHash<QString, QString> source_account_;         // signed-in account, where a store says
  QHash<QString, qint64> source_imported_at_;      // last import, unix seconds
  async::Latest sources_request_;                  // RefreshSources keeps only the newest answer
  std::map<QString, async::Latest> store_status_;  // one per store, as each is asked on its own
  async::Latest launchers_reply_;
  async::Latest emulators_reply_;
  // Source id to what has a newer release ("butler v15.32.0"), from GET /v1/updates.
  QHash<QString, QString> source_updates_;
  UpdateChecker* updates_ = nullptr;
  bool show_source_counts_ = true;
  bool show_source_covers_ = true;
  QSet<QString> source_cover_ids_;  // the games source rows show covers of
  mutable std::optional<std::map<std::string, int>> owned_counts_;
  // Art that loaded meanwhile: covers load in bursts, so their rows redraw once per burst.
  bool art_games_ = false;
  bool art_sources_ = false;
  bool sources_soon_ = false;
  QSet<QString> empty_decks_;                // sources whose rows have no covers to show
  QWidget* source_nav_container_ = nullptr;  // accepts source row drops
  QWidget* source_drop_line_ = nullptr;
  QPushButton* source_drag_row_ = nullptr;
  QPoint source_drag_start_;

  QWidget* pinned_heading_ = nullptr;
  QVBoxLayout* pinned_layout_ = nullptr;
  QString pinned_signature_;  // what the rows show now; see FillSection
  QWidget* recent_heading_ = nullptr;
  QVBoxLayout* recent_layout_ = nullptr;
  QString recent_signature_;
  QToolButton* pinned_customize_ = nullptr;
  QToolButton* recent_customize_ = nullptr;
  SidebarStyleCard::Choices style_;
  // Dwell before a game row's hover card.
  QTimer* hover_timer_ = nullptr;
  QPointer<QWidget> hover_row_;
};

}  // namespace mira_gui
