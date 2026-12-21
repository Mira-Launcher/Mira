#pragma once

class QVariantAnimation;

namespace mira_gui {

// Settings › Advanced › Reduce animations: moves and fades land at once. Loading spinners and
// animated covers still move, since they show something is happening.
void SetReduceAnimations(bool reduce);
bool ReduceAnimations();

// Starts `animation` over `ms`, or lands it on its end at once while animations are reduced
// (its value and finished signals still come, so what follows the animation still runs).
void StartAnimation(QVariantAnimation* animation, int ms);

}  // namespace mira_gui
