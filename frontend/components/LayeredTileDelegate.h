#pragma once

class QModelIndex;
class QPainter;
class QRect;
class QStyleOptionViewItem;

namespace mira_gui {

// A tile delegate drawn in layers, so a zoom can scale a picture of the art alone (edge to edge, so
// scaling blends no clear border into its edges) and draw the rest crisp at its own size around it
// each frame. Its paint() draws them all.
class LayeredTileDelegate {
 public:
  virtual ~LayeredTileDelegate() = default;
  // Under the art and around it: the hover shadow.
  virtual void PaintUnder(QPainter* painter, const QStyleOptionViewItem& option,
                          const QModelIndex& index) const = 0;
  // What scales with the tile, within ArtRect: the cover.
  virtual void PaintArt(QPainter* painter, const QStyleOptionViewItem& option,
                        const QModelIndex& index) const = 0;
  // What darkens the art at its own size, painted onto it alone (CompositionMode_SourceAtop) so
  // the two share one edge: drawn over it on screen, two antialiased edges stack into a light line.
  virtual void PaintShading(QPainter* painter, const QStyleOptionViewItem& option,
                            const QModelIndex& index) const = 0;
  // Where the art goes within option.rect.
  virtual QRect ArtRect(const QStyleOptionViewItem& option) const = 0;
  // What keeps its size: text, badges, buttons, borders.
  virtual void PaintOverlay(QPainter* painter, const QStyleOptionViewItem& option,
                            const QModelIndex& index) const = 0;
};

}  // namespace mira_gui
