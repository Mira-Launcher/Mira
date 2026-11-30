#pragma once

class QWidget;

namespace mira_gui {

// Briefly rings `target` in the accent color and fades out, to show where a jump landed. A second
// flash on the same widget restarts it.
void Flash(QWidget* target);

}  // namespace mira_gui
