#pragma once

#include <QWidget>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

#include "../client/Async.h"
#include "../client/Types.h"
#include "../components/TileView.h"

class QGridLayout;
class QLabel;
class QLineEdit;
class QPushButton;
class QStackedWidget;
class QTimer;

namespace mira_gui {

class ArtworkStore;
class ChangeBar;
class CountPill;
class ElidedLabel;
class RowColumns;
class SettingRow;
class Card;
class SteamTagRow;
class Switch;
class TagPicker;

// The library window's Tags page: the library's tags with how many games have each, folder tags
// first in the order that picks a game's folder, the Steam tags on its games to add as tags, and
// the tag settings. Your tags and the settings share a column only as wide as they need, Steam's
// tags fill the rest in as many columns as fit. The cards scroll inside, so the settings stay in
// view. Rows are updated in place as the tags change. Adding or choosing games opens a picker in
// place of the cards. Changes that move folders say how many first, in a bar at the bottom.
class TagsPage : public QWidget {
  Q_OBJECT

 public:
  explicit TagsPage(ArtworkStore* artwork, QWidget* parent = nullptr);
  ~TagsPage() override;

  // The whole library, for the picker and the library folders' names.
  void SetGames(const std::vector<GameSummary>& games);
  // The picker's covers, as wide as the library's tiles.
  void SetTileWidth(int width);
  // The open picker's row its tiles snap to fill; room 0 when it's closed.
  TileRow Row() const;
  bool PickerOpen() const;
  // Back from the picker, its choices dropped, as its back arrow; the window's Esc.
  void ClosePicker();
  // Hidden mode: counts are of hidden games only, else of the rest, and so are the picker's covers.
  // Drops the Steam rows before the window's restyle; the next SetGames builds the new mode's.
  void SetShowingHidden(bool showing);
  // The window is leaving the page: a rename being typed, an open picker and a question in the bar
  // are all dropped, as Esc or Cancel would.
  void Leave();

 signals:
  // The tags and the tag settings are in and shown, once; or the first load failed, already said.
  void Ready();
  void LoadFailed();
  // Records a request changed, for the window to apply without waiting for their events.
  void GamesChanged(const std::vector<GameSummary>& games);
  // Ctrl+wheel over the picker's covers, one step per notch; the window owns the zoom.
  void ZoomRequested(int steps);
  void PickerToggled();

 protected:
  void resizeEvent(QResizeEvent* event) override;

 private:
  struct Settings {
    std::vector<std::string> roots;  // config::LibraryRootTexts as written (library_folders)
    std::vector<std::string> sorted_roots;
    std::vector<std::string> folders;  // in the order that picks a game's folder
    bool steam = true;
    bool steam_new_games = true;
    bool steam_by_name = true;
  };
  // One of Your tags' rows, kept across refreshes and updated in place.
  struct MineRow {
    SettingRow* row = nullptr;
    QLabel* icon = nullptr;
    QLabel* count = nullptr;
    Switch* folder = nullptr;
  };
  struct SteamRow {
    SteamTagRow* row = nullptr;
    CountPill* count = nullptr;
  };

  void Refresh();
  void RefreshSoon();
  void Sync();
  void SyncMine();
  void SyncSteam();
  void FilterSteam();
  void SyncSettings();
  void Arrange();
  // The left column's width, and Your tags' least height, from their rows.
  void FitLeft();
  MineRow& MineRowFor(const std::string& name);
  SteamRow& SteamRowFor(const std::string& name);
  void OpenPicker(const QString& name, bool existing);
  void ShowMenu(const std::string& name, QWidget* anchor);
  void StartRename(const std::string& name);
  // Renames `from` everywhere, after asking in the bar when folders would move, and always before
  // a merge into a tag the library already has.
  void Rename(const std::string& from, const std::string& to);
  void FoldersReordered();
  // Asks in the bar before a change that would move folders, after the preview says how many;
  // applies at once when none would, unless `always_ask` (a change that can't be undone).
  // `question` takes the count; `tags` are games' tags as the change would leave them.
  void AskThenApply(std::optional<std::vector<std::string>> folders,
                    std::optional<std::vector<std::string>> sorted_roots,
                    std::function<QString(int)> question, const QString& apply_label,
                    std::function<void()> apply,
                    const std::map<std::string, std::vector<std::string>>& tags = {},
                    bool always_ask = false);
  void SetFolder(const std::string& name, bool folder);
  void SetSorted(const std::string& root, bool sorted);
  void PatchSetting(const std::string& key, const std::string& type, const std::string& value);
  void Failed(const QString& what, const ApiError& error);
  const TagSummary* Mine(const std::string& name) const;

  // Sync now, unless a picker or question is open.
  // The overview with no picker or question open, where rows may change.
  bool Settled() const;
  // Whether RecountSoon syncs now, rather than once the picker or question is gone.
  bool Recounts() const;
  void RecountSoon();
  // How many of `ids` the hidden mode shows.
  std::size_t ShownCount(const std::vector<std::string>& ids) const;

  ArtworkStore* artwork_ = nullptr;
  std::vector<GameSummary> games_;
  std::unordered_set<std::string> hidden_ids_;  // of games_, for the counts
  bool showing_hidden_ = false;
  TagsResult tags_;
  Settings settings_;
  bool tags_loaded_ = false;
  bool fetching_steam_ = false;  // this page started the Steam fetch in g_fetching_steam
  bool settings_loaded_ = false;
  bool settings_stale_ = false;   // a tag setting changed since they were read
  bool ready_ = false;            // Ready sent
  bool show_rare_steam_ = false;  // the Steam tags on only one game, which are many and say little
  int folder_width_ = 0;          // the Folder column's, as wide as its heading or a switch

  QStackedWidget* stack_ = nullptr;
  QWidget* overview_ = nullptr;
  QGridLayout* grid_ = nullptr;
  QWidget* left_ = nullptr;  // Your tags over the tag settings
  Card* mine_ = nullptr;
  Card* steam_ = nullptr;
  Card* settings_card_ = nullptr;
  std::map<std::string, MineRow> mine_rows_;
  SettingRow* mine_note_ = nullptr;
  QWidget* mine_headings_ = nullptr;  // GAMES and FOLDER over the rows
  // Only the rows shown now; see FilterSteam.
  std::map<std::string, SteamRow> steam_rows_;
  std::size_t steam_most_ = 1;  // the most games any Steam tag is on, for the pills' strength
  RowColumns* steam_columns_ = nullptr;  // the Steam rows, in as many columns as fit
  SettingRow* steam_note_ = nullptr;
  QPushButton* steam_rare_ = nullptr;  // shows or hides the Steam tags on one game
  SettingRow* steam_rare_row_ = nullptr;
  std::map<std::string, Switch*> setting_switches_;  // by setting key, or "sort:<root>"
  std::vector<std::string> settings_roots_;          // the roots the settings rows were made for
  QLineEdit* steam_search_ = nullptr;
  TagPicker* picker_ = nullptr;
  ChangeBar* bar_ = nullptr;
  std::function<void()> bar_apply_;   // what the bar's primary button does while it asks
  std::function<void()> end_rename_;  // ends the open rename's edit, if one is still open
  int asked_ = 0;                     // so a slow preview never answers a newer question
  // Tag writes sent, and the newest whose games were passed on: an older reply landing after it
  // is dropped (games.updated brings the rest), but one whose newer write failed still counts.
  int writes_ = 0;
  int applied_ = 0;
  void Apply(int write, const std::vector<GameSummary>& games);
  async::Latest refresh_serial_;  // so an older refresh reply never overwrites a newer one
  async::Latest settings_serial_;
  QTimer* refresh_timer_ = nullptr;
};

}  // namespace mira_gui
