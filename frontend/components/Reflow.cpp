#include "Reflow.h"

#include <algorithm>
#include <cmath>

namespace mira_gui {

std::vector<TuckPiece> TuckRow(int row, double columns, int count) {
  constexpr double kEpsilon = 1e-6;
  // Between `more` and `fewer` tiles a row, `fewer` reached by `t`. Either way of zooming draws the
  // same at the same count, so a step taken mid-fold carries on from where the folds are.
  const int fewer = std::max(1, static_cast<int>(std::floor(columns + kEpsilon)));
  const int more = std::max(fewer, static_cast<int>(std::ceil(columns - kEpsilon)));
  const double t = more - std::max(columns, 1.0);
  std::vector<TuckPiece> pieces;
  const int first = row * fewer;
  const int end = std::min(count, (row + 1) * more);
  double column = 0;
  for (int index = first; index < end; ++index) {
    const bool was = index / more == row;
    const bool now = index / fewer == row;
    const double width = was && now ? 1 : was ? 1 - t : now ? t : 0;
    if (width <= kEpsilon) continue;
    pieces.push_back({index, column, width});
    column += width;
  }
  return pieces;
}

}  // namespace mira_gui
