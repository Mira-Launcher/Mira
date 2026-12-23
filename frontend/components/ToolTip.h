#pragma once

#include <QPoint>
#include <QRect>
#include <QString>
#include <optional>

class QWidget;

namespace mira_gui::tooltip {

// A widget (or an item view, for its viewport) with parts that have a tooltip of their own.
class Parts {
 public:
  struct Tip {
    QString text;
    QRect rect;  // the part, for the card to sit under
  };
  virtual ~Parts() = default;
  // The part at `pos`, or none for the widget's own tooltip.
  virtual std::optional<Tip> TipAt(const QPoint& pos) const = 0;
};

// Replaces Qt's tooltips app-wide with a card that looks like HoverCard's,
// placed under the hovered widget (beside a menu item) instead of wherever
// the cursor happens to be. Menu actions' own tooltips show too.
void Install();

// `widget`'s tooltip starts at `edge`'s left side instead of centering under `widget`.
void AlignLeftWith(QWidget* widget, QWidget* edge);

}  // namespace mira_gui::tooltip
