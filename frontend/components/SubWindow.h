#pragma once

#include <QPointer>
#include <QWidget>
#include <functional>

#include "Metrics.h"
#include "ModalOverlay.h"

class QHBoxLayout;

namespace mira_gui {

class SheetCard;

// A window inside the window: a SheetCard centered over the rest, dimmed, for the settings of one
// thing (an emulator, a store, the keyboard shortcuts). Every one is built the same: a heading
// with a close button, its rows (scrolling once they're taller than the window), and a row of
// buttons. It opens nothing over itself but a file picker or a small question (PopupDialog).
// Esc, a click beside it or the close button closes it, which deletes it.
class SubWindow : public ModalOverlay {
  Q_OBJECT

 public:
  SubWindow(QWidget* from, const QString& title, const QString& subtitle = {},
            CardWidth width = CardWidth::Medium);

  SheetCard* Card() const { return card_; }
  // A widget at the header's end, before the close button, e.g. a search field.
  void AddHeaderWidget(QWidget* widget);
  // The buttons under the rows; a "Done" that closes it is already last.
  QHBoxLayout* ButtonRow();
  void Open();
  void Close();
  // As tall as its rows again, e.g. after a search hid some; past the window's height they scroll.
  void FitHeight();

 signals:
  // Just before it's deleted, its rows still in it, so they can be taken back.
  void Closing();

 protected:
  bool eventFilter(QObject* watched, QEvent* event) override;

 private:
  SheetCard* card_ = nullptr;
  bool closing_ = false;
};

}  // namespace mira_gui
