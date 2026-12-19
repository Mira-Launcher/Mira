#include "TileView.h"

#include <QAbstractScrollArea>
#include <QApplication>
#include <QCursor>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPaintEvent>
#include <QPainter>
#include <QRubberBand>
#include <QScrollBar>
#include <QTimer>
#include <QToolTip>
#include <QVariantAnimation>
#include <algorithm>
#include <unordered_map>
#include <utility>

#include "../theme/Theme.h"
#include "Motion.h"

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

void TileView::ReflowTowards(QSize size) {
  if (ReduceAnimations() || model() == nullptr || size.width() <= 0) return;
  const int to = std::max(1, Row().room / size.width());
  if (Reflowing()) {
    // A step taken while one moves carries on from where its tiles are drawn now.
    reflow_from_ = ReflowColumns(reflow_animation_->currentValue().toReal());
  } else {
    if (to == Columns()) return;
    reflow_from_ = Columns();
  }
  reflow_to_ = to;
  reflow_model_rows_ = model()->rowCount(rootIndex());
  reflow_rows_.clear();
  for (int row = 0; row < reflow_model_rows_; ++row)
    if (!isRowHidden(row)) reflow_rows_.push_back(row);
  if (reflow_animation_ == nullptr) {
    reflow_animation_ = new QVariantAnimation(this);
    reflow_animation_->setDuration(kZoomMs);
    reflow_animation_->setEasingCurve(QEasingCurve::OutCubic);
    reflow_animation_->setStartValue(0.0);
    reflow_animation_->setEndValue(1.0);
    // Repainted only once the folds have moved by a pixel: a zoom frame that changes the tile size
    // repaints the grid anyway, and at the start nothing has moved yet.
    connect(reflow_animation_, &QVariantAnimation::valueChanged, this,
            [this](const QVariant& value) {
              if (reflow_animation_->state() == QAbstractAnimation::Running &&
                  FoldPixels(ReflowColumns(value.toReal())) != reflow_painted_)
                viewport()->update();
            });
    connect(reflow_animation_, &QVariantAnimation::finished, viewport(),
            qOverload<>(&QWidget::update));
  }
  reflow_animation_->stop();
  reflow_painted_ = FoldPixels(reflow_from_);
  reflow_animation_->start();
}

double TileView::ReflowColumns(double t) const {
  return reflow_from_ + (reflow_to_ - reflow_from_) * t;
}

int TileView::FoldPixels(double columns) const {
  return qRound(columns * gridSize().width());
}

bool TileView::Reflowing() const {
  return reflow_animation_ != nullptr &&
         reflow_animation_->state() == QAbstractAnimation::Running && model() != nullptr &&
         reflow_model_rows_ == model()->rowCount(rootIndex()) && !reflow_rows_.empty() &&
         !isRowHidden(reflow_rows_.front());
}

void TileView::paintEvent(QPaintEvent* event) {
  if (Reflowing()) {
    PaintReflow(event);
  } else {
    QListView::paintEvent(event);
  }
}

void TileView::PaintReflow(QPaintEvent* event) {
  // As QListView paints its items, at the cells the step has carried them to.
  if (reflow_rows_.empty()) return;
  const QAbstractItemModel* items = model();
  // The first cell, wherever the layout puts it.
  const QRect origin = visualRect(items->index(reflow_rows_.front(), modelColumn(), rootIndex()));
  const QSize cell = gridSize();
  const QRect area = event->rect() & viewport()->visibleRegion().boundingRect();
  if (area.isEmpty() || cell.isEmpty()) return;
  const double columns = ReflowColumns(reflow_animation_->currentValue().toReal());
  reflow_painted_ = FoldPixels(columns);
  const int count = static_cast<int>(reflow_rows_.size());
  // Only the rows on screen.
  const int top = std::max(0, (area.top() - origin.top()) / cell.height());
  const int bottom = std::max(0, (area.bottom() - origin.top()) / cell.height());

  QStyleOptionViewItem option;
  initViewItemOption(&option);
  const QStyle::State state = option.state;
  const QModelIndex current = currentIndex();
  const bool focus = (hasFocus() || viewport()->hasFocus()) && current.isValid();
  const QModelIndex hover =
      viewport()->underMouse() ? indexAt(viewport()->mapFromGlobal(QCursor::pos())) : QModelIndex();
  const qreal ratio = viewport()->devicePixelRatioF();
  QPainter painter(viewport());
  std::unordered_map<int, QPixmap> squeezed;  // the tiles changing rows, drawn whole
  for (int row = top; row <= bottom; ++row) {
    for (const TuckPiece& piece : TuckRow(row, columns, count)) {
      const QRect rect(
          origin.topLeft() + QPoint(qRound(piece.column * cell.width()), row * cell.height()),
          origin.size());
      const int width = qRound(piece.width * rect.width());
      if (width <= 0 || !QRect(rect.topLeft(), QSize(width, rect.height())).intersects(area))
        continue;
      const QModelIndex index = items->index(reflow_rows_[piece.index], modelColumn(), rootIndex());
      option.state = state;
      if (selectionModel() != nullptr && selectionModel()->isSelected(index))
        option.state |= QStyle::State_Selected;
      if (!(items->flags(index) & Qt::ItemIsEnabled)) option.state &= ~QStyle::State_Enabled;
      if (focus && index == current) option.state |= QStyle::State_HasFocus;
      option.state.setFlag(QStyle::State_MouseOver, index == hover);
      QAbstractItemDelegate* delegate = itemDelegateForIndex(index);
      if (piece.width >= 1) {
        option.rect = rect;
        delegate->paint(&painter, option, index);
        continue;
      }
      // Squeezed: drawn whole once for both rows it shows in, then the picture scaled into its
      // share, rather than the tile drawn through a scaled painter.
      QPixmap& whole = squeezed[piece.index];
      if (whole.isNull()) {
        whole = QPixmap(rect.size() * ratio);
        whole.setDevicePixelRatio(ratio);
        whole.fill(Qt::transparent);
        QPainter into(&whole);
        into.setFont(painter.font());
        // At its place in the grid, as what the tile asks of the view (a busy tile's repaints)
        // goes by its rect.
        into.translate(-rect.topLeft());
        option.rect = rect;
        delegate->paint(&into, option, index);
      }
      painter.setRenderHint(QPainter::SmoothPixmapTransform);
      painter.drawPixmap(QRect(rect.topLeft(), QSize(width, rect.height())), whole);
      painter.setRenderHint(QPainter::SmoothPixmapTransform, false);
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
