#include "Metrics.h"

#include <algorithm>

#include "../theme/Theme.h"

namespace mira_gui {

int CardColumnWidth() {
  return std::max(kCardColumn, theme::TextPx(kCardColumn));
}

int CardWidthPx(CardWidth width) {
  const int tuned = width == CardWidth::Narrow ? 440 : width == CardWidth::Medium ? 560 : 620;
  return std::max(tuned, theme::TextPx(tuned));
}

int ColumnsWidth(int columns, int column_width) {
  return columns * column_width + (columns - 1) * kColumnGap;
}

}  // namespace mira_gui
