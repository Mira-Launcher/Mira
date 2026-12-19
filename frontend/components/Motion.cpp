#include "Motion.h"

#include <QVariantAnimation>

namespace mira_gui {

namespace {

bool reduce_animations = false;

}  // namespace

void SetReduceAnimations(bool reduce) {
  reduce_animations = reduce;
}

bool ReduceAnimations() {
  return reduce_animations;
}

void StartAnimation(QVariantAnimation* animation, int ms) {
  animation->setDuration(ms);
  animation->start();
  // Reduced, it jumps to its end within this call: it still sends that value while running, which
  // zoom and the glides wait for, and finishes. (A zero-length one would hold its end value before
  // it starts and send nothing.)
  if (reduce_animations)
    animation->setCurrentTime(animation->direction() == QAbstractAnimation::Forward ? ms : 0);
}

}  // namespace mira_gui
