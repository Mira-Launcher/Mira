#pragma once

#include <QColor>
#include <QWidget>
#include <functional>

namespace mira_gui {

// A backdrop for a card laid over the window, dimmed by ModalScrim. A click that lands here (never
// on the card itself, which is a child widget and consumes its own clicks first) closes the card,
// same as clicking outside any other modal.
class ModalOverlay : public QWidget {
 public:
  explicit ModalOverlay(QWidget* parent);

  // Lays it over all of `window` (a top-level), following its size.
  void CoverWindow(QWidget* window);

  std::function<void()> on_backdrop_clicked;
  // What Esc does while it's the topmost one with this set, ahead of the window's own Esc (which
  // would otherwise close the page under it too).
  std::function<void()> on_escape;

 protected:
  void paintEvent(QPaintEvent* event) override;
  void mousePressEvent(QMouseEvent* event) override;
  bool eventFilter(QObject* watched, QEvent* event) override;
};

// What a modal dims the window with: plain black, since the theme's dark surfaces already sit close
// to black and tinting toward them barely dims anything.
QColor ModalScrim();

}  // namespace mira_gui
