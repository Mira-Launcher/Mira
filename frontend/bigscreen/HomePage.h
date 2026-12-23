#pragma once

#include <QElapsedTimer>
#include <QHash>
#include <QTimer>
#include <vector>

#include "Page.h"

namespace mira_gui::bigscreen {

// Rows of covers in the desktop's order (Downloading, Continue playing, Pinned, Installed, each
// source as the sidebar orders them, each tag as the Tags page orders them, Media, Apps)
// under the focused game's name and status. View cycles a row's order. The focused row stays put
// and rows above it slide out of view.
class HomePage : public Page {
  Q_OBJECT

 public:
  explicit HomePage(BigScreenWindow* window);

  bool Navigate(Nav nav) override;
  QList<Hint> Hints() const override;
  void Shown() override;
  void StartBump(int x, int y);
  // Moves focus to the row with this id, when it's shown.
  void FocusRow(const QString& id);
  // The running and paused installs, while there are any.
  static inline const QString kDownloadingRow = "downloading";
  // Rows ease down while the hero is showcased, and back after.
  void ShowcaseChanged() { animation_.start(); }

 protected:
  // A library change while out of sight (another page, big screen hidden for a game) waits for it.
  void showEvent(QShowEvent* event) override;
  void paintEvent(QPaintEvent* event) override;

 private:
  bool library_stale_ = false;
  struct Row {
    QString label;
    QString id;  // stable key for focus and scroll memory
    std::vector<Item> items;
    int focus = 0;
    double scroll = 0;  // shown, eased toward the focused tile's target
  };

  void Rebuild();
  // The running and paused installs of games and store titles big screen lists, running first.
  std::vector<Item> Installs() const;
  const Item* Focused() const;
  void FocusChanged();
  double TargetScroll(const Row& row) const;
  void Animate();
  enum class Order { Name, Recent, MostPlayed, kCount };
  Order OrderOf(const Row& row) const;
  void SortRow(Row& row) const;

  // Each row's order, by label, when changed from its own.
  QHash<QString, Order> orders_;
  // The installs the Downloading row was built from, to rebuild when one starts or ends.
  QStringList installs_;
  // Source ids in the sidebar's order, from mirad.
  std::vector<QString> source_order_;
  void LoadSourceOrder();

  std::vector<Row> rows_;
  int row_ = 0;
  double row_scroll_ = 0;  // shown, in rows
  double lift_ = 1;        // the focused tile's rise, 0 to 1
  QString lifted_;         // the tile it is for, by row and game
  double drop_ = 0;        // how far the rows have moved down for a trailer, 0 to 1
  double info_ = 1;        // the focused game's name and details sliding in, 0 to 1
  QString info_key_;
  // The knock at the end of a row or the list: progress 0 to 1, and its direction.
  double bump_ = 1;
  int bump_x_ = 0, bump_y_ = 0;
  QElapsedTimer frame_clock_;  // since the last animation tick
  QTimer animation_;
  QTimer rebuild_;
};

}  // namespace mira_gui::bigscreen
