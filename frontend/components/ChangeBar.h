#pragma once

#include <QFrame>

class QBoxLayout;
class QHBoxLayout;
class QLabel;
class QPushButton;

namespace mira_gui {

class Button;

// "2 unsaved changes  [Discard] [Save]", only shown while there is something to save. Floating at
// the bottom of `over`, RoomChanged tells the scrolls under it how much room to keep at their
// bottom, so it never covers a row. Made with no `over`, it's laid out by its parent instead (the
// game card's panel), with its text centered over its buttons when they don't fit beside it.
class ChangeBar : public QFrame {
  Q_OBJECT

 public:
  explicit ChangeBar(QWidget* over, bool docked = false);
  void SetCount(int count);
  // Another message and button labels, e.g. for a picked cover. Empty `text` hides the bar.
  // `destructive` makes the save button red, for a question whose answer deletes.
  void SetText(const QString& text, const QString& save = "Save",
               const QString& discard = "Discard", bool destructive = false);
  void SetBusy(bool busy);  // while a save runs
  // The space it takes at the bottom of `over`, gap included.
  int RoomNeeded() const;

 signals:
  void DiscardClicked();
  void SaveClicked();
  // The room the bar takes at the bottom of `over` now, 0 while hidden.
  void RoomChanged(int room);

 protected:
  bool eventFilter(QObject* watched, QEvent* event) override;
  void resizeEvent(QResizeEvent* event) override;

 private:
  void Place();
  void Arrange();  // docked: the buttons beside the text, or under it when they don't fit

  bool docked_ = false;
  QBoxLayout* layout_ = nullptr;
  QHBoxLayout* buttons_ = nullptr;

  QLabel* text_ = nullptr;
  QPushButton* discard_ = nullptr;
  Button* save_ = nullptr;
};

}  // namespace mira_gui
