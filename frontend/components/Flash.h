#pragma once

class QWidget;

namespace mira_gui {

// The property that marks a card's or page's heading label, the one Flash lights.
inline constexpr char kFlashHeading[] = "flash_heading";
// Its value for a page's title, which lines up with the page's cards rather than inside a card.
inline constexpr char kFlashPage[] = "page";

// Briefly puts an accent band across `target`'s heading row (its first visible label marked with
// kFlashHeading) and fades it out, to show where a jump landed. A second flash restarts it.
void Flash(QWidget* target);

}  // namespace mira_gui
