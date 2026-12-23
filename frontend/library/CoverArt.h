#pragma once

#include <QColor>
#include <QPixmap>
#include <QSize>
#include <QString>

class QPainter;

namespace mira_gui {

// Placeholder cover art, for a game with no fetched artwork: a grid of
// identical grey rectangles is unusable. Derived from the game's id, so it
// stays stable across restarts, renames, and every machine showing the
// same library.

QColor PlaceholderBase(const QString& seed);

// Up to two initials, from the first two words that start with a letter or
// digit. "The Witcher 3" reads better as "TW" than as "T3", so the numeric
// tail of a title is only used when there is nothing else.
QString CoverInitials(const QString& name);

// `pixmap` scaled to fit a `side` square, centred on `centre`.
void DrawFitted(QPainter* painter, const QPointF& centre, qreal side, const QPixmap& pixmap);

// `logo` (an emulator's, for its games) takes the initials' place.
QPixmap PlaceholderCover(const QString& name, const QString& seed, QSize size, qreal dpr,
                         const QPixmap& logo = {});

// A cover scaled down to a few pixels and back up to `size`: a wash of its
// colors, for backdrops where a slice of a portrait cover would read as noise. What doesn't fit
// `size` is cropped, around the middle or keeping the top left corner. `shrink` makes it that much
// smaller than `size`, for the painter to stretch: the wash looks the same.
QPixmap BlurredCover(const QPixmap& cover, QSize size, Qt::Alignment part = Qt::AlignCenter,
                     int shrink = 1);

// The mean of the most colorful hue that covers a fair share of `art`, not the whole average:
// averaging most real art gives grey or brown. `grey_art` says the art had no such hue and this is
// its grey. Invalid for an empty image. Safe off the GUI thread.
QColor MainColor(const QImage& art, bool* grey_art = nullptr);

// The color `art` sits on: the biggest color in a band around its four edges, shades of one color
// counted together. Art with no clear one there (a scene running off every edge) gets that color
// quietened, so it doesn't claim a hue the art only half has. Invalid for an empty image. Safe off
// the GUI thread.
QColor BackdropColor(const QImage& art);
// The size BackdropColor reads the art at; a caller may hand it art already scaled to it.
inline constexpr QSize kBackdropSample(96, 64);

// `art` without a flat frame of one color along its edges (a store's border or a thin line), each
// side at most 3% of the art: a band that wide or wider is taken for part of the picture. Safe off
// the GUI thread.
QImage TrimFrame(const QImage& art);

// MainColor clamped so it reads on both light and dark themes; invalid for none.
QColor DominantColor(const QPixmap& art);

}  // namespace mira_gui
