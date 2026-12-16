#pragma once

#include <QFrame>
#include <QPixmap>
#include <QPointer>
#include <QWidget>
#include <deque>
#include <map>
#include <string>
#include <vector>

#include "../client/Types.h"

class QGridLayout;
class QLabel;
class QScrollArea;

namespace mira_gui {

class AchievementIcon;
class ProgressRail;

// One achievement: its icon, name, description, when it was unlocked and how rare it is. A hidden
// one that's still locked shows as a hidden achievement until clicked.
class AchievementTile : public QFrame {
  Q_OBJECT

 public:
  AchievementTile(const Achievement& item, QWidget* parent = nullptr);

  const Achievement& item() const { return item_; }
  bool Masked() const;
  void SetIcon(const QPixmap& icon);

 signals:
  // A hidden one was clicked and now shows what it is.
  void Revealed();

 protected:
  void mouseReleaseEvent(QMouseEvent* event) override;
  void keyPressEvent(QKeyEvent* event) override;

 private:
  void Reveal();
  void Fill();

  Achievement item_;
  bool revealed_ = false;
  QPixmap pixmap_;
  AchievementIcon* icon_ = nullptr;
  QLabel* name_ = nullptr;
  QLabel* description_ = nullptr;
  QLabel* when_ = nullptr;
  QLabel* rarity_ = nullptr;
};

// The game card's Achievements page: every achievement as a tile, in the store's order or the one
// picked, with the count, its progress rail and the order in Controls for the card's panel. Icons
// load as the page shows them and go with it.
class AchievementsPage : public QWidget {
  Q_OBJECT

 public:
  explicit AchievementsPage(std::string id, QWidget* parent = nullptr);

  // Shows `set`, keeping the icons already loaded for items whose pictures didn't change.
  void Show(const AchievementsResult& set);
  // The count and its rail, for the host to show beside the page.
  QWidget* Controls() const { return controls_; }
  // The order every game's page opens in, kept in the frontend's prefs: "game" (the store's),
  // "unlocked" (most recently unlocked first), "rarest" or "common".
  static std::string RememberedOrder();
  static void SetRememberedOrder(const std::string& order);

 signals:
  // Another order was picked, for the frontend's prefs.
  void OrderPicked();

 protected:
  void resizeEvent(QResizeEvent* event) override;

 private:
  // Places the tiles in as many columns as fit.
  void Arrange();
  // The tiles in the picked order, laid out again.
  void Sort();
  void LoadIcon(AchievementTile* tile);
  // Starts queued icon requests while fewer than kIconRequests are out.
  void NextIcons();

  std::string id_;
  // Each request holds a thread here and in mirad until answered, so a page of 200 asks a few
  // at a time.
  static constexpr int kIconRequests = 4;
  std::deque<QPointer<AchievementTile>> icon_queue_;
  int icon_requests_ = 0;
  QWidget* controls_ = nullptr;
  QLabel* count_ = nullptr;
  ProgressRail* rail_ = nullptr;
  class FlatCombo* order_ = nullptr;
  QScrollArea* scroll_ = nullptr;
  QGridLayout* grid_ = nullptr;
  std::vector<AchievementTile*> tiles_;  // in the order shown
  std::vector<AchievementTile*> made_;   // in the store's order
  int columns_ = 0;
  // Loaded icons by key, state and version, so a refresh that changes nothing reloads none.
  std::map<std::string, QPixmap> icons_;
};

}  // namespace mira_gui
