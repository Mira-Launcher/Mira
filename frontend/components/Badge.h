#pragma once

#include <QWidget>

#include "Variants.h"

class QPainter;

namespace mira_gui {

// A small outlined label beside a name ("Beta", "Default", "Flatpak", "Saves in the cloud"): its
// text and border in the tone's color, muted by default. Filled, it's a rating (a ProtonDB tier):
// its color behind, text in whichever of black or white reads on it. Not a control: it takes no
// focus or clicks.
class Badge : public QWidget {
  Q_OBJECT

 public:
  explicit Badge(const QString& text, Tone tone = Tone::Muted, QWidget* parent = nullptr);

  void SetText(const QString& text);
  QString Text() const { return text_; }
  void SetTone(Tone tone);
  // A color of its own in place of the tone's (a ProtonDB tier); an invalid color goes back to it.
  void SetColor(const QColor& color);
  void SetFilled(bool filled);

  QSize sizeHint() const override;
  QSize minimumSizeHint() const override { return sizeHint(); }

 protected:
  void paintEvent(QPaintEvent* event) override;
  void changeEvent(QEvent* event) override;

 private:
  QFont TextFont() const;

  QString text_;
  Tone tone_ = Tone::Muted;
  QColor color_;
  bool filled_ = false;
};

// A filled Badge drawn without the widget, for a delegate (a tile's ProtonDB tier), so it reads the
// same as the widget at the same font. `base` is the font the badge's text size derives from.
QSize FilledBadgeSize(const QFont& base, const QString& text);
void PaintFilledBadge(QPainter& painter, const QRectF& rect, const QFont& base, const QString& text,
                      const QColor& fill);

}  // namespace mira_gui
