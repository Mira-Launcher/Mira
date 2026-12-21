#pragma once

#include <QElapsedTimer>
#include <QObject>
#include <QPointer>

class QTimer;
class QWidget;
class QWindow;

namespace mira_gui {

// The library zoom's tile width, eased out cubically, moved once per frame the window paints (Qt's
// animations step on a 16 ms timer: a third of the frames at 165 Hz) by the time each frame says.
// Widgets paint on an update request sent to the window widget or to its QWindow, whichever the
// platform uses, so either one moves it; each frame's new width asks for the next.
class ZoomMotion : public QObject {
  Q_OBJECT

 public:
  static constexpr int kStepMs = 180;
  // A slider drag's: just enough to smooth the pointer's jumps.
  static constexpr int kDragMs = 90;

  static ZoomMotion& Instance();

  // Moves the width to `to` over a step, from `from` when still. While moving (Ctrl+wheel notches
  // come faster than a step), it starts at the speed it was going rather than a new step's: each
  // notch restarting the ease-out surges then brakes.
  // `window` (a top-level widget) paces the frames; `ms` is how long the move takes.
  void Start(QWidget* window, double from, double to, int ms = kStepMs);
  // Leaves the width where it is.
  void Stop();
  bool Running() const { return running_; }
  double Width() const { return width_; }
  double Target() const { return to_; }
  // How far along the current step, 0 to 1.
  double StepProgress() const { return progress_; }

 signals:
  // A new width for this frame, before it paints.
  void Frame();
  // Landed, or stopped.
  void Finished();

 protected:
  bool eventFilter(QObject* watched, QEvent* event) override;

 private:
  ZoomMotion();
  void Tick();

  QPointer<QWidget> window_;
  QPointer<QWindow> handle_;
  QTimer* fallback_ = nullptr;  // frames stop coming while the window is hidden
  QElapsedTimer clock_;         // since the step started
  qint64 ticked_at_ = -1;       // clock_ nanoseconds, so one frame moves it once
  // A cubic from `from_` at `speed_` (width per ms) to `to_` at rest: eased out from rest
  // (speed 3 * distance / step_ms_), never past `to_`.
  double At(double ms) const;
  double SpeedAt(double ms) const;
  double step_ms_ = kStepMs;
  double from_ = 0;
  double to_ = 0;
  double speed_ = 0;
  double width_ = 0;
  double progress_ = 1;
  bool running_ = false;
};

}  // namespace mira_gui
