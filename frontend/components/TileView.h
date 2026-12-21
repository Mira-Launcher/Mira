#pragma once

#include <QImage>
#include <QItemSelection>
#include <QListView>
#include <QPixmap>
#include <QStyleOptionViewItem>
#include <algorithm>
#include <functional>
#include <unordered_map>
#include <vector>

#include "HoverDwell.h"
#include "Reflow.h"
#include "TileFit.h"

class QRubberBand;
class QTimer;

namespace mira_gui {

// A grid of cover tiles over any model, with the hover card dwell and
// drag-to-select that every tile grid shares. Tiles fill their whole cell,
// so Qt's own rubber band (empty-space presses only) has nowhere to start;
// this one starts on a tile too. Left-button moves never reach QListView,
// because Qt's own drag-select state survives a swallowed release and then
// draws a second, dead rubber band on the next plain hover.
class TileView : public QListView {
 public:
  explicit TileView(QWidget* parent = nullptr);

  // An index after the cursor rests on it, an invalid one once it moves off.
  std::function<void(const QModelIndex&)> on_hover;

  // A pixel less: QListView wraps a tile that ends exactly at the row's edge.
  TileRow Row() const { return {viewport()->width() - 1, 0}; }
  // How many tiles a row holds, by the same rule as Row().
  int Columns() const { return std::max(1, Row().room / std::max(1, gridSize().width())); }
  // A new tile size, laid out at once: QListView lays out inside the next paint, which may cover
  // only a region queued earlier (one tile) and draw it at the new layout over the old frame.
  void SetGridSize(QSize size);
  // A zoom step is on its way to tiles of `size`, moved by ZoomMotion: until it stops, the tiles
  // are drawn once and each frame places them at the motion's exact width, with tiles that change
  // rows tucked from one row into the next.
  void ZoomTowards(QSize size);
  // Background around the tiles, as viewport margins so the scrollbar stays at the edge.
  void SetPadding(int padding);
  void SetDragSelectEnabled(bool enabled);
  // A drag-select pressed outside the grid (the page around a grid sized to its tiles), with the
  // page passing on its moves and release. Points are in this view's viewport coordinates.
  void BeginDragAt(const QPoint& pos, Qt::KeyboardModifiers modifiers);
  void MoveDragTo(const QPoint& pos);
  void FinishDrag() { EndDrag(); }
  // Draws the drag's box on `host` (an ancestor) rather than inside this view, so a drag from the
  // page around the grid shows from its start, kept within `bounds` (the grid's section, between
  // the two) so it never reaches another grid. Null: this view's viewport.
  void SetBandHost(QWidget* host, QWidget* bounds) {
    band_host_ = host;
    band_bounds_ = bounds;
  }
  // Where the box may go, in the host's coordinates, instead of `bounds`: for a page whose cover
  // area goes on past the grid's own section.
  std::function<QRect()> band_area;
  // A tile (at `tile`, in the viewport) painted something that moves (a busy progress rail):
  // that tile repaints soon. Stops by itself once no paint asks again.
  void KeepAnimating(const QRect& tile);

 protected:
  void mousePressEvent(QMouseEvent* event) override;
  void mouseMoveEvent(QMouseEvent* event) override;
  void mouseReleaseEvent(QMouseEvent* event) override;
  void leaveEvent(QEvent* event) override;
  void focusOutEvent(QFocusEvent* event) override;
  void changeEvent(QEvent* event) override;
  void wheelEvent(QWheelEvent* event) override;
  bool viewportEvent(QEvent* event) override;
  void currentChanged(const QModelIndex& current, const QModelIndex& previous) override;
  void keyPressEvent(QKeyEvent* event) override;
  void updateGeometries() override;
  void paintEvent(QPaintEvent* event) override;
  void dataChanged(const QModelIndex& top_left, const QModelIndex& bottom_right,
                   const QList<int>& roles = QList<int>()) override;
  // The tile is about to scroll out from under its card.
  void StopHover() { hover_.Track(QModelIndex()); }
  // A key moved the current tile and the pointer hasn't moved since: it's hidden.
  bool HoverQuiet() const { return hover_quiet_; }

 private:
  // Within this far of the top/bottom edge (or past it), a drag scrolls.
  static constexpr int kAutoScrollEdge = 40;

  // Viewport to content coordinates, so a drag's origin stays put while
  // the grid scrolls under it.
  QPoint Offset() const { return QPoint(horizontalOffset(), verticalOffset()); }
  void UpdateDrag();
  void AutoScrollStep();
  void EndDrag();

  // The keyboard moved the current tile: no hover look and no pointer until it really moves, so a
  // pointer left resting on a tile doesn't take it back.
  void QuietHover();
  // Hover and the pointer itself show again.
  void WakeHover();
  // The pointer really moved: wakes hover and drops a single tile the keyboard selected.
  void PointerMoved();
  // Whether the pointer really moved since `seen` (then recorded), calling PointerMoved if so.
  bool MovedFrom(QPoint& seen, const QPoint& global);

  bool ZoomPainting() const;
  void EndZoom();
  // Tiles a row as drawn now, between two counts while a row tucks.
  double PaintedColumns() const;
  QStyleOptionViewItem ItemOption(const QModelIndex& index, bool hovered) const;
  // Model row `row` drawn once for this zoom, at the size it was first asked at: a layered
  // delegate's art alone, unless `whole`.
  const QPixmap& Snapshot(int row, bool hovered, bool whole);
  void PaintZoom(QPaintEvent* event);

  int padding_ = 0;
  bool hover_quiet_ = false;
  bool from_keys_ = false;  // inside keyPressEvent
  QPoint move_seen_;        // global, at the last mouse move
  QPoint hover_seen_;       // global, at the last hover event
  QSize laid_out_cell_;
  bool drag_select_enabled_ = true;
  bool tracking_drag_ = false;
  QPoint drag_origin_;                    // content coordinates
  QPoint drag_pos_;                       // viewport coordinates, last seen
  Qt::KeyboardModifiers drag_modifiers_;  // at the press
  QRubberBand* rubber_band_ = nullptr;
  QWidget* band_host_ = nullptr;
  QWidget* band_bounds_ = nullptr;
  QTimer* autoscroll_timer_ = nullptr;
  QTimer* animation_timer_ = nullptr;
  QRect animating_;                // the moving tiles to repaint next
  QItemSelection base_selection_;  // what was selected when the drag began
  bool zooming_ = false;
  bool zoom_connected_ = false;
  std::vector<int> zoom_rows_;  // the model rows shown when the zoom began, in order
  int zoom_model_rows_ = 0;     // and how many rows the model had
  std::unordered_map<int, QPixmap> snapshots_;  // by row * 4 + whole * 2 + hovered
  QImage composed_;                             // a tile's art and shading for one frame of a zoom
  int snapshot_width_ = 0;                      // the cell width snapshots_ were drawn at
  double reflow_from_ = 1;  // tiles a row as the step began, part of one mid-tuck
  int reflow_to_ = 1;       // and after
  HoverDwell hover_{[this](const QModelIndex& index) {
    if (on_hover) on_hover(index);
  }};
};

}  // namespace mira_gui
