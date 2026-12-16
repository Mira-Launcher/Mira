#pragma once

#include <QColor>
#include <QLabel>
#include <QString>
#include <Qt>

#include "Text.h"

class QWidget;

namespace mira_gui {

// A label in `style` (components/Text). Wraps unless told not to.
QLabel* MakeLabel(QWidget* parent, const QString& text, TextStyle style = text::kBody,
                  bool wrap = true);

// A small caps-style group heading ("PINNED", "SORT") in the muted color.
QLabel* MakeGroupHeading(QWidget* parent, const QString& text);

// A 1 px line in the theme's border color, following theme changes.
// `length` fixes its long side; 0 lets the layout stretch it.
QWidget* MakeDivider(QWidget* parent, Qt::Orientation orientation, int length = 0);

// `widget` keeps its space in the layout while hidden, so showing it doesn't shift its neighbours.
void KeepSpaceWhenHidden(QWidget* widget, bool keep = true);

// What a search that matches nothing says, e.g. No games match “celest”.
QString NoMatchText(const QString& items, const QString& search);

// One line of text that shrinks with an ellipsis instead of pushing what's
// beside it out of view; the full text is its tooltip while cut.
class ElidedLabel : public QLabel {
  Q_OBJECT

 public:
  explicit ElidedLabel(const QString& text = {}, QWidget* parent = nullptr);
  QSize minimumSizeHint() const override;

 protected:
  void paintEvent(QPaintEvent* event) override;
};

// Wrapped text cut to `max_lines` lines, the last ending in an ellipsis; the full text is its
// tooltip while cut.
class ClampedLabel : public QLabel {
  Q_OBJECT

 public:
  explicit ClampedLabel(int max_lines, QWidget* parent = nullptr);
  void SetFullText(const QString& text);

 protected:
  void resizeEvent(QResizeEvent* event) override;

 private:
  void Fit();
  int max_lines_;
  QString full_;
};

// Text on one line while there's room, wrapping onto more only when squeezed. A plain wrapping
// QLabel asks for a narrow width and wraps short text even with room to spare.
class WrapWhenNarrowLabel : public QLabel {
  Q_OBJECT

 public:
  explicit WrapWhenNarrowLabel(const QString& text = {}, QWidget* parent = nullptr);
  QSize sizeHint() const override;
};

}  // namespace mira_gui
