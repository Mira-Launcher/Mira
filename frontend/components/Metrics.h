#pragma once

#include <QMargins>

class QWidget;

// The sizes cards, rows and the settings column share, so everything in them lines up.
namespace mira_gui {

// Every control's height in a card (base.qss), so a row is as tall whatever it holds.
constexpr int kControlHeight = 32;
// The space between the top bar's last button and the window's content edge; the library's search
// field ends there too.
constexpr int kTopBarEnd = 6;
// Where a page right of the sidebar starts its content, and its top row's top and height (the
// library's tabs, a source page's tools, a page's title), so every page lines up with the library.
constexpr int kPageStart = 22;
constexpr int kPageTop = 14;
constexpr int kTopRowHeight = 36;
// The space either side of a row in a card or a popover: before its first part, after its last.
constexpr int kRowPaddingX = 18;
// The space after a frameless button (an icon or a link) that ends a row or a card header: its
// glyph sits inside its hover box, so the box reaches past the rows' controls to end its ink there.
constexpr int kFramelessEndPadding = kRowPaddingX - 8;
// Where a row's label starts in its card (the line's margin, the dot and the spaces after it), and
// so where a card's title and anything else under it start.
constexpr int kLabelInset = 8 + 6 + 6 + 4;
// A row of text or links in a card, starting where the card's title starts.
inline constexpr QMargins kTextRowMargins(kLabelInset, 6, 12, 6);
// A text field in a row, with its buttons (Browse…, Open), so every field starts at one line.
constexpr int kFieldColumnWidth = 240;
// A number box in a row, wide enough for its unit, so a card's boxes line up on both edges.
constexpr int kNumberWidth = 120;
// The gap under a page's title, on the page and in the header that sticks while scrolling.
constexpr int kTitleGap = 12;

// A column of cards on a Settings page or a game's card, at the tuned text size, and the gap
// between two columns.
constexpr int kCardColumn = 516;
constexpr int kColumnGap = 12;
// A column's width at the current text size: wider at a larger one, so labels still fit.
int CardColumnWidth();
// How narrow a column may get to keep one more beside it (a 1920 px screen at 150% fits two of
// these on a Settings page), at the current text size.
constexpr int kCardColumnMin = 480;
int CardColumnMinWidth();
// How wide a Settings column may grow to take up a wide window before the rest is left as margin.
constexpr int kCardColumnMax = 660;
int CardColumnMaxWidth();
// The widths of a card that stands alone (SheetCard), at the tuned text size: Narrow for a question
// or a short form, Medium for most, Wide for one with long paths or several choices side by side.
enum class CardWidth { Narrow, Medium, Wide };
// Its width at the current text size.
int CardWidthPx(CardWidth width);
// How wide `columns` columns of cards `column_width` px wide are, with the gaps between them.
int ColumnsWidth(int columns, int column_width);

// The space after the control that ends a row or card header: kFramelessEndPadding when its ink
// sits inside a hover box (an icon or link button, a flat dropdown, a group ending in one), else
// kRowPaddingX.
int EndPadding(const QWidget* control);

}  // namespace mira_gui
