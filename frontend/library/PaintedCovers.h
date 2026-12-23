#pragma once

#include <QCache>
#include <QPixmap>
#include <QString>

namespace mira_gui {

// Copies of tiles' covers with something painted on them (a scrim, a fade), each kept until its
// cover or the paint changes. One per tile, so a new size, new art or an animation's next frame
// replaces the last. Bounded, as a store's Not installed list is long.
class PaintedCovers {
 public:
  explicit PaintedCovers(int max_kib);
  ~PaintedCovers();

  // The copy kept for this tile, if it was painted `from` the same thing; else null.
  const QPixmap* Find(const QString& tile, const QString& from) const;
  void Keep(const QString& tile, const QString& from, const QPixmap& pixmap);

  // Drops every copy; each is painted again when its tile is next drawn.
  static void ForgetAll();

 private:
  struct Copy {
    QString from;
    QPixmap pixmap;
  };
  QCache<QString, Copy> copies_;
};

}  // namespace mira_gui
