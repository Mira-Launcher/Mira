#include "PaintedCovers.h"

#include <QList>
#include <algorithm>

namespace mira_gui {
namespace {

QList<PaintedCovers*>& All() {
  static QList<PaintedCovers*> all;
  return all;
}

}  // namespace

PaintedCovers::PaintedCovers(int max_kib) : copies_(max_kib) {
  All().append(this);
}

PaintedCovers::~PaintedCovers() {
  All().removeOne(this);
}

const QPixmap* PaintedCovers::Find(const QString& tile, const QString& from) const {
  const Copy* copy = copies_.object(tile);
  return copy != nullptr && copy->from == from ? &copy->pixmap : nullptr;
}

void PaintedCovers::Keep(const QString& tile, const QString& from, const QPixmap& pixmap) {
  copies_.insert(tile, new Copy{from, pixmap},
                 std::max<qsizetype>(1, qsizetype(pixmap.width()) * pixmap.height() * 4 / 1024));
}

void PaintedCovers::ForgetAll() {
  for (PaintedCovers* covers : All()) covers->copies_.clear();
}

}  // namespace mira_gui
