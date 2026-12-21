#include "ZoomMotion.h"

#include <QEvent>
#include <QTimer>
#include <QWidget>
#include <QWindow>
#include <algorithm>
#include <cmath>

namespace mira_gui {

ZoomMotion& ZoomMotion::Instance() {
  static ZoomMotion* const instance = new ZoomMotion;
  return *instance;
}

ZoomMotion::ZoomMotion() : fallback_(new QTimer(this)) {
  fallback_->setSingleShot(true);
  fallback_->setInterval(20);
  connect(fallback_, &QTimer::timeout, this, &ZoomMotion::Tick);
}

double ZoomMotion::At(double ms) const {
  const double s = std::clamp(ms / step_ms_, 0.0, 1.0);
  return from_ + (to_ - from_) * (3 - 2 * s) * s * s + speed_ * step_ms_ * (1 - s) * (1 - s) * s;
}

double ZoomMotion::SpeedAt(double ms) const {
  const double s = std::clamp(ms / step_ms_, 0.0, 1.0);
  return (to_ - from_) * 6 * s * (1 - s) / step_ms_ + speed_ * (1 - s) * (1 - 3 * s);
}

void ZoomMotion::Start(QWidget* window, double from, double to, int ms) {
  const double elapsed = clock_.isValid() ? clock_.nsecsElapsed() / 1e6 : 0;
  const double speed = running_ ? SpeedAt(elapsed) : 0;
  from_ = running_ ? At(elapsed) : from;
  to_ = to;
  step_ms_ = ms;
  // Going the new way, up to what eases out from here; turning back starts from rest.
  const double distance = to_ - from_;
  const double fresh = 3 * distance / step_ms_;
  speed_ = !running_              ? fresh
           : distance * speed > 0 ? (std::abs(speed) < std::abs(fresh) ? speed : fresh)
                                  : 0;
  width_ = from_;
  progress_ = 0;
  QWindow* handle = window != nullptr ? window->windowHandle() : nullptr;
  if (handle == nullptr) {
    running_ = false;
    Tick();  // nothing paces it: lands at once
    return;
  }
  if (window_ != window) {
    if (window_ != nullptr) window_->removeEventFilter(this);
    window_ = window;
    window_->installEventFilter(this);
  }
  if (handle_ != handle) {
    if (handle_ != nullptr) handle_->removeEventFilter(this);
    handle_ = handle;
    handle_->installEventFilter(this);
  }
  running_ = true;
  clock_.start();
  ticked_at_ = -1;
  // Not QWindow::requestUpdate(): widgets take that for a repaint of the whole window. The grids'
  // own repaints of each frame ask for the next.
  Tick();
}

void ZoomMotion::Stop() {
  if (!running_) return;
  running_ = false;
  fallback_->stop();
  emit Finished();
}

bool ZoomMotion::eventFilter(QObject* watched, QEvent* event) {
  if (!running_ || event->type() != QEvent::UpdateRequest) return false;
  if (watched != window_ && watched != handle_) return false;
  // The QWindow's request can hand on to the widget's in the same frame.
  if (clock_.nsecsElapsed() - ticked_at_ > 1'000'000) Tick();
  return false;  // the window paints what this frame changed
}

void ZoomMotion::Tick() {
  if (running_) ticked_at_ = clock_.nsecsElapsed();
  const double ms = running_ ? clock_.nsecsElapsed() / 1e6 : step_ms_;
  width_ = At(ms);
  progress_ = to_ != from_ ? std::clamp((width_ - from_) / (to_ - from_), 0.0, 1.0) : 1.0;
  const bool done = ms >= step_ms_;
  if (done) {
    running_ = false;
    fallback_->stop();
  }
  emit Frame();
  if (done) {
    emit Finished();
    return;
  }
  fallback_->start();  // if nothing repaints, as off screen
}

}  // namespace mira_gui
