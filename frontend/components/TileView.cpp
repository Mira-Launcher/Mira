#include "TileView.h"

#include <QAbstractScrollArea>
#include <QApplication>
#include <QCursor>
#include <QHoverEvent>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPaintEvent>
#include <QPainter>
#include <QRubberBand>
#include <QScrollBar>
#include <QTimer>
#include <QToolTip>
#include <algorithm>
#include <cmath>
#include <utility>

#include "../theme/Theme.h"
#include "LayeredTileDelegate.h"
#include "Motion.h"
#include "ZoomMotion.h"

namespace mira_gui {

TileView::TileView(QWidget* parent) : QListView(parent) {
  setSelectionMode(QAbstractItemView::ExtendedSelection);
  setMouseTracking(true);
  // A drag's box follows the tiles as they scroll, however they scroll (the wheel glides).
  connect(verticalScrollBar(), &QScrollBar::valueChanged, this, [this] {
    if (rubber_band_ != nullptr) UpdateDrag();
  });
}

void TileView::SetDragSelectEnabled(bool enabled) {
  drag_select_enabled_ = enabled;
  if (!enabled) EndDrag();
}

void TileView::KeepAnimating(const QRect& tile) {
  // Only the tiles that move repaint, not the whole grid.
  animating_ |= tile;
  if (animation_timer_ == nullptr) {
    animation_timer_ = new QTimer(this);
    animation_timer_->setSingleShot(true);
    animation_timer_->setInterval(33);
    connect(animation_timer_, &QTimer::timeout, this,
            [this] { viewport()->update(std::exchange(animating_, QRect())); });
  }
  if (!animation_timer_->isActive()) animation_timer_->start();
}

void TileView::mousePressEvent(QMouseEvent* event) {
  // A plain click between or below the tiles deselects, like a file manager.
  if (event->button() == Qt::LeftButton && !indexAt(event->pos()).isValid() &&
      !(event->modifiers() & (Qt::ControlModifier | Qt::ShiftModifier))) {
    clearSelection();
    setCurrentIndex(QModelIndex());
  }
  if (event->button() == Qt::LeftButton && drag_select_enabled_) {
    drag_origin_ = event->pos() + Offset();
    drag_modifiers_ = event->modifiers();
    tracking_drag_ = true;
  }
  QListView::mousePressEvent(event);
}

void TileView::BeginDragAt(const QPoint& pos, Qt::KeyboardModifiers modifiers) {
  if (!drag_select_enabled_) return;
  drag_origin_ = pos + Offset();
  drag_modifiers_ = modifiers;
  tracking_drag_ = true;
}

void TileView::MoveDragTo(const QPoint& pos) {
  if (!tracking_drag_) return;
  drag_pos_ = pos;
  UpdateDrag();
}

void TileView::mouseMoveEvent(QMouseEvent* event) {
  // The release went somewhere else (alt-tab, a desktop switch): drop the
  // drag instead of resuming it from the old origin.
  if (tracking_drag_ && !(event->buttons() & Qt::LeftButton)) EndDrag();
  if (event->buttons() & Qt::LeftButton) {
    if (tracking_drag_) {
      drag_pos_ = event->pos();
      UpdateDrag();
    }
    return;
  }
  // Qt repeats a move under a still pointer after a scroll or layout: that one only restarts the
  // dwell. A real move makes the tile under it the current one, where the arrow keys go from.
  const bool moved = MovedFrom(move_seen_, event->globalPosition().toPoint());
  if (!hover_quiet_) {
    const QModelIndex index = indexAt(event->pos());
    hover_.Track(index);
    if (moved && index.isValid() && index != currentIndex() && selectionModel() != nullptr) {
      // Without autoScroll off, Qt scrolls to the new current tile: a pointer on a half-shown
      // tile at the screen's edge would scroll the page.
      const bool auto_scroll = hasAutoScroll();
      setAutoScroll(false);
      selectionModel()->setCurrentIndex(index, QItemSelectionModel::NoUpdate);
      setAutoScroll(auto_scroll);
    }
  }
  QListView::mouseMoveEvent(event);
}

bool TileView::MovedFrom(QPoint& seen, const QPoint& global) {
  const bool moved = global != seen;
  seen = global;
  if (moved) PointerMoved();
  return moved;
}

bool TileView::viewportEvent(QEvent* event) {
  if (event->type() == QEvent::HoverEnter || event->type() == QEvent::HoverMove) {
    MovedFrom(hover_seen_, static_cast<QHoverEvent*>(event)->globalPosition().toPoint());
    if (hover_quiet_) return true;
  }
  return QListView::viewportEvent(event);
}

void TileView::currentChanged(const QModelIndex& current, const QModelIndex& previous) {
  QListView::currentChanged(current, previous);
  // Moved by a key (not the pointer, a click or code): the hover card follows it.
  if (!from_keys_) return;
  QuietHover();
  hover_.Track(current);
}

void TileView::keyPressEvent(QKeyEvent* event) {
  from_keys_ = true;
  QListView::keyPressEvent(event);
  from_keys_ = false;
}

void TileView::PointerMoved() {
  if (!hover_quiet_) return;
  // Back from the keyboard: the tile it selected stops reading as chosen, unless it chose more.
  if (selectionModel() != nullptr && selectionModel()->selectedIndexes().size() == 1 &&
      selectionModel()->isSelected(currentIndex()))
    clearSelection();
  WakeHover();
}

void TileView::WakeHover() {
  if (!hover_quiet_) return;
  hover_quiet_ = false;
  viewport()->unsetCursor();
}

void TileView::QuietHover() {
  if (hover_quiet_) return;
  hover_quiet_ = true;
  // A pointer left resting on another tile would read as a second mark.
  viewport()->setCursor(Qt::BlankCursor);
  const QPointF outside(-1, -1);
  QHoverEvent leave(QEvent::HoverLeave, outside, outside, outside);
  QListView::viewportEvent(&leave);  // drops the tile's hover look
}

void TileView::mouseReleaseEvent(QMouseEvent* event) {
  const bool was_dragging = rubber_band_ != nullptr;
  EndDrag();
  if (was_dragging) return;  // the drag already applied the selection; not a click
  QListView::mouseReleaseEvent(event);
}

void TileView::leaveEvent(QEvent* event) {
  hover_.Track(QModelIndex());
  QListView::leaveEvent(event);
}

void TileView::focusOutEvent(QFocusEvent* event) {
  EndDrag();
  if (hover_quiet_) {
    StopHover();  // the card was the keyboard's
    WakeHover();
  }
  // Moving on by keyboard or controller: the selection's border would read as where focus still is.
  // Leaving by mouse, a menu or another window keeps it.
  if (event->reason() == Qt::TabFocusReason || event->reason() == Qt::BacktabFocusReason)
    clearSelection();
  QListView::focusOutEvent(event);
}

void TileView::changeEvent(QEvent* event) {
  if (event->type() == QEvent::ActivationChange && !isActiveWindow()) EndDrag();
  QListView::changeEvent(event);
}

void TileView::wheelEvent(QWheelEvent* event) {
  hover_.Track(QModelIndex());
  QListView::wheelEvent(event);
}

void TileView::SetGridSize(QSize size) {
  if (size == gridSize()) return;
  setGridSize(size);
  doItemsLayout();  // repaints the whole viewport
}

void TileView::ZoomTowards(QSize size) {
  if (model() == nullptr || size.width() <= 0 || !isVisible()) return;
  const int to = std::max(1, Row().room / size.width());
  if (ZoomPainting()) {
    // A step taken while one moves carries on from where its tiles are drawn now.
    reflow_from_ = PaintedColumns();
    reflow_to_ = to;
    // A drag can go far: past a sixth of the size they were drawn at, they're drawn again.
    if (std::abs(gridSize().width() - snapshot_width_) * 6 > snapshot_width_) {
      snapshots_.clear();
      snapshot_width_ = gridSize().width();
    }
    return;
  }
  reflow_from_ = Columns();
  reflow_to_ = to;
  zoom_model_rows_ = model()->rowCount(rootIndex());
  zoom_rows_.clear();
  for (int row = 0; row < zoom_model_rows_; ++row)
    if (!isRowHidden(row)) zoom_rows_.push_back(row);
  snapshots_.clear();
  snapshot_width_ = gridSize().width();
  zooming_ = true;
  // It fills its own background meanwhile: see-through, every frame would repaint each layer of
  // the window under it first.
  viewport()->setAttribute(Qt::WA_OpaquePaintEvent);
  if (!zoom_connected_) {
    zoom_connected_ = true;
    ZoomMotion& motion = ZoomMotion::Instance();
    connect(&motion, &ZoomMotion::Frame, this, [this] {
      if (zooming_) viewport()->update();
    });
    connect(&motion, &ZoomMotion::Finished, this, &TileView::EndZoom);
  }
  // The tiles on screen, drawn now while their covers are ready at this size: each frame of the
  // step only moves and scales these pictures.
  const QRect shown = viewport()->visibleRegion().boundingRect();
  for (const int row : zoom_rows_) {
    if (visualRect(model()->index(row, modelColumn(), rootIndex())).intersects(shown))
      Snapshot(row, false, false);
  }
}

void TileView::EndZoom() {
  if (!zooming_) return;
  zooming_ = false;
  snapshots_.clear();
  zoom_rows_.clear();
  viewport()->setAttribute(Qt::WA_OpaquePaintEvent, false);
  // Qt keeps the tile hovered before the zoom until the pointer moves: the one under it now.
  if (viewport()->underMouse() && !hover_quiet_) {
    const QPointF global = QCursor::pos();
    const QPointF pos = viewport()->mapFromGlobal(global);
    QHoverEvent move(QEvent::HoverMove, pos, global, pos);
    QListView::viewportEvent(&move);
  }
  viewport()->update();
}

double TileView::PaintedColumns() const {
  if (ReduceAnimations()) return Columns();  // no tucking: rows change at once
  return reflow_from_ + (reflow_to_ - reflow_from_) * ZoomMotion::Instance().StepProgress();
}

bool TileView::ZoomPainting() const {
  return zooming_ && model() != nullptr && zoom_model_rows_ == model()->rowCount(rootIndex()) &&
         !zoom_rows_.empty() && !isRowHidden(zoom_rows_.front());
}

QStyleOptionViewItem TileView::ItemOption(const QModelIndex& index, bool hovered) const {
  QStyleOptionViewItem option;
  initViewItemOption(&option);
  if (selectionModel() != nullptr && selectionModel()->isSelected(index))
    option.state |= QStyle::State_Selected;
  if (!(model()->flags(index) & Qt::ItemIsEnabled)) option.state &= ~QStyle::State_Enabled;
  if ((hasFocus() || viewport()->hasFocus()) && index == currentIndex())
    option.state |= QStyle::State_HasFocus;
  option.state.setFlag(QStyle::State_MouseOver, hovered);
  return option;
}

const QPixmap& TileView::Snapshot(int row, bool hovered, bool whole) {
  QPixmap& shot = snapshots_[row * 4 + (whole ? 2 : 0) + (hovered ? 1 : 0)];
  if (!shot.isNull()) return shot;
  const QModelIndex index = model()->index(row, modelColumn(), rootIndex());
  // At its place in the grid, as what the tile asks of the view (a busy tile's repaints) goes by
  // its rect.
  QRect rect = visualRect(index);
  if (rect.isEmpty()) rect = QRect(QPoint(), gridSize());
  QStyleOptionViewItem option = ItemOption(index, hovered);
  option.rect = rect;
  QAbstractItemDelegate* delegate = itemDelegateForIndex(index);
  const auto* layered = whole ? nullptr : dynamic_cast<const LayeredTileDelegate*>(delegate);
  // A layered tile's art alone, edge to edge.
  const QRect area = layered != nullptr ? layered->ArtRect(option) : rect;
  if (area.isEmpty()) return shot;
  const qreal ratio = viewport()->devicePixelRatioF();
  shot = QPixmap(area.size() * ratio);
  shot.setDevicePixelRatio(ratio);
  shot.fill(Qt::transparent);
  QPainter painter(&shot);
  painter.setFont(viewport()->font());
  painter.translate(-area.topLeft());
  if (layered != nullptr) {
    layered->PaintArt(&painter, option, index);
  } else {
    delegate->paint(&painter, option, index);
  }
  return shot;
}

void TileView::dataChanged(const QModelIndex& top_left, const QModelIndex& bottom_right,
                           const QList<int>& roles) {
  if (zooming_) {
    for (int row = top_left.row(); row <= bottom_right.row(); ++row)
      for (int variant = 0; variant < 4; ++variant) snapshots_.erase(row * 4 + variant);
  }
  QListView::dataChanged(top_left, bottom_right, roles);
}

void TileView::paintEvent(QPaintEvent* event) {
  if (ZoomPainting()) {
    PaintZoom(event);
  } else {
    QListView::paintEvent(event);
  }
}

void TileView::PaintZoom(QPaintEvent* event) {
  QPainter painter(viewport());
  // Opaque while zooming: what would show through it.
  painter.fillRect(event->rect(), theme::Page(theme::Current()));
  // The first cell, wherever the layout puts it.
  const QRect origin = visualRect(model()->index(zoom_rows_.front(), modelColumn(), rootIndex()));
  const QRect area = event->rect() & viewport()->visibleRegion().boundingRect();
  if (area.isEmpty() || origin.isEmpty()) return;
  // The layout rounds the motion's width; cells drawn at the exact width move the far columns as
  // evenly as the first.
  const double width = ZoomMotion::Instance().Width();
  const double scale = width > 0 ? width / std::max(1L, std::lround(width)) : 1.0;
  const QSizeF cell(gridSize().width() * scale, gridSize().height() * scale);
  const QSizeF tile(origin.width() * scale, origin.height() * scale);
  if (cell.isEmpty()) return;
  const double columns = PaintedColumns();
  const int count = static_cast<int>(zoom_rows_.size());
  const int top = std::max(0, static_cast<int>((area.top() - origin.top()) / cell.height()));
  const int bottom = std::max(0, static_cast<int>((area.bottom() - origin.top()) / cell.height()));
  const QPoint cursor = viewport()->underMouse() && !hover_quiet_
                            ? viewport()->mapFromGlobal(QCursor::pos())
                            : QPoint(-1, -1);
  painter.setRenderHint(QPainter::SmoothPixmapTransform);
  for (int row = top; row <= bottom; ++row) {
    for (const TuckPiece& piece : TuckRow(row, columns, count)) {
      // Each edge rounded on its own, so neighbours meet without a gap.
      const double left = origin.left() + piece.column * cell.width();
      const double y = origin.top() + row * cell.height();
      const QRect rect(
          QPoint(qRound(left), qRound(y)),
          QPoint(qRound(left + piece.width * tile.width()) - 1, qRound(y + tile.height()) - 1));
      if (rect.width() <= 0 || !rect.intersects(area)) continue;
      const int row_index = zoom_rows_[piece.index];
      const bool hovered = rect.contains(cursor);
      // A tile leaving a row is squeezed whole from its left edge into what's left of its cell.
      const bool whole = piece.width < 1;
      const QPixmap& shot = Snapshot(row_index, hovered, whole);
      const QModelIndex index = model()->index(row_index, modelColumn(), rootIndex());
      const auto* layered = dynamic_cast<const LayeredTileDelegate*>(itemDelegateForIndex(index));
      if (whole || layered == nullptr) {
        painter.drawPixmap(rect, shot);
        continue;
      }
      QStyleOptionViewItem option = ItemOption(index, hovered);
      option.rect = rect;
      layered->PaintUnder(&painter, option, index);
      // Cropped to a narrower shape, as the art fitted there will be; stretched to a wider one.
      // On whole screen pixels, as the delegate puts the cover and its edges at rest.
      const QTransform to_device = painter.deviceTransform();
      const QRectF device = to_device.mapRect(QRectF(layered->ArtRect(option)));
      const QRectF art = to_device.inverted().mapRect(
          QRectF(std::round(device.left()), std::round(device.top()), std::round(device.width()),
                 std::round(device.height())));
      QRectF from(QPointF(), shot.deviceIndependentSize());
      const double narrower = from.width() - from.height() * art.width() / art.height();
      if (narrower > 0) from.adjust(narrower / 2, 0, -narrower / 2, 0);
      // The scaled art and its shading at its own size, put together apart and drawn once.
      const qreal ratio = viewport()->devicePixelRatioF();
      const QSize pixels(std::lround(art.width() * ratio), std::lround(art.height() * ratio));
      if (composed_.size() != pixels)
        composed_ = QImage(pixels, QImage::Format_ARGB32_Premultiplied);
      composed_.setDevicePixelRatio(ratio);
      composed_.fill(Qt::transparent);
      {
        QPainter into(&composed_);
        into.setRenderHint(QPainter::SmoothPixmapTransform);
        into.drawPixmap(QRectF(QPointF(), art.size()), shot,
                        QRectF(from.topLeft() * shot.devicePixelRatio(),
                               from.size() * shot.devicePixelRatio()));
        into.setCompositionMode(QPainter::CompositionMode_SourceAtop);
        into.translate(-art.topLeft());
        layered->PaintShading(&into, option, index);
      }
      painter.drawImage(art.topLeft(), composed_);
      // Text, badges and borders crisp at their own size over the scaled art.
      layered->PaintOverlay(&painter, option, index);
    }
  }
}

void TileView::SetPadding(int padding) {
  padding_ = padding;
  setViewportMargins(padding, padding, padding, padding);
}

void TileView::updateGeometries() {
  QListView::updateGeometries();
  // A zoom moves every tile: a card or tooltip still up belongs to whatever tile was under the
  // cursor.
  if (gridSize() != laid_out_cell_) {
    laid_out_cell_ = gridSize();
    StopHover();
    QToolTip::hideText();
  }
  // Rows that overflow only into blank space (the gap under the last tiles, then the bottom
  // padding) fit: the padding gives way first, and a scrollbar would only reveal the gap.
  const int gap = theme::Current().tile_spacing;
  const int bottom = viewportMargins().bottom();
  const int overflow = contentsSize().height() - (viewport()->height() + bottom - padding_);
  const int trim = overflow > gap && overflow <= gap + padding_ ? overflow - gap : 0;
  if (bottom != padding_ - trim) {
    setViewportMargins(padding_, padding_, padding_, padding_ - trim);  // lays out again
    return;
  }
  QScrollBar* bar = verticalScrollBar();
  if (bar->maximum() > 0 && bar->maximum() <= gap) bar->setRange(0, 0);
}

void TileView::UpdateDrag() {
  if (model() == nullptr) return;
  const QPoint current = drag_pos_ + Offset();
  if (rubber_band_ == nullptr) {
    // A click that wobbles a few pixels stays a click.
    if ((current - drag_origin_).manhattanLength() < QApplication::startDragDistance()) return;
    // A fresh drag replaces the selection unless it started with a
    // modifier held; either way, what's selected now is the floor a
    // shrinking rect won't clear again.
    if (!(drag_modifiers_ & (Qt::ControlModifier | Qt::ShiftModifier))) clearSelection();
    base_selection_ = selectionModel()->selection();
    hover_.Track(QModelIndex());  // a dwell started before the drag would pop up mid-drag
    rubber_band_ =
        new QRubberBand(QRubberBand::Rectangle, band_host_ != nullptr ? band_host_ : viewport());
    rubber_band_->raise();
    rubber_band_->show();
    if (autoscroll_timer_ == nullptr) {
      autoscroll_timer_ = new QTimer(this);
      autoscroll_timer_->setInterval(16);
      connect(autoscroll_timer_, &QTimer::timeout, this, &TileView::AutoScrollStep);
    }
    autoscroll_timer_->start();
  }
  QRect rect = QRect(drag_origin_, current).normalized();
  QRect band = rect.translated(-Offset());
  if (band_host_ != nullptr) {
    band.moveTopLeft(viewport()->mapTo(band_host_, band.topLeft()));
    QRect bounds = band_host_->rect();
    if (band_bounds_ != nullptr)
      bounds = QRect(band_bounds_->mapTo(band_host_, QPoint()), band_bounds_->size());
    if (band_area) bounds = band_area();
    band = band.intersected(bounds);
    // What the box covers is what it selects.
    rect = QRect(viewport()->mapFrom(band_host_, band.topLeft()) + Offset(), band.size());
  }
  rubber_band_->setGeometry(band);
  // One select() call, not one per tile: each of those emits its own
  // selectionChanged.
  QItemSelection selection = base_selection_;
  for (int row = 0; row < model()->rowCount(rootIndex()); ++row) {
    if (isRowHidden(row)) continue;
    const QModelIndex index = model()->index(row, 0, rootIndex());
    if (rect.intersects(visualRect(index).translated(Offset()))) selection.select(index, index);
  }
  selectionModel()->select(selection, QItemSelectionModel::ClearAndSelect);
}

// Speed grows with how far into (or past) the edge band the cursor is.
void TileView::AutoScrollStep() {
  const int height = viewport()->height();
  int delta = 0;
  if (drag_pos_.y() < kAutoScrollEdge) {
    delta = drag_pos_.y() - kAutoScrollEdge;
  } else if (drag_pos_.y() > height - kAutoScrollEdge) {
    delta = drag_pos_.y() - (height - kAutoScrollEdge);
  }
  if (delta == 0) return;
  delta = std::clamp(delta / 2, -40, 40);
  if (delta == 0) delta = drag_pos_.y() < kAutoScrollEdge ? -1 : 1;
  verticalScrollBar()->setValue(verticalScrollBar()->value() + delta);  // the box follows
}

void TileView::EndDrag() {
  tracking_drag_ = false;
  if (autoscroll_timer_ != nullptr) autoscroll_timer_->stop();
  setState(QAbstractItemView::NoState);
  if (rubber_band_ == nullptr) return;
  // Deleted now, not deleteLater(): a second drag can start before a
  // deferred delete runs.
  delete rubber_band_;
  rubber_band_ = nullptr;
  base_selection_.clear();
}

}  // namespace mira_gui
