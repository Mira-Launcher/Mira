#pragma once

#include <vector>

namespace mira_gui {

// One tile's part of a row while a zoom step tucks tiles from one row into the next: where it
// starts and how much of a cell it takes, in cells, squeezed from its left edge.
struct TuckPiece {
  int index;  // among the shown tiles
  double column;
  double width;
};

// Row `row`'s pieces of `count` tiles at `columns` tiles a row, which a zoom step moves smoothly
// from the old count to the new one. At a whole count every tile is whole in its cell; between
// two, each row packs in order its tiles arriving, staying and leaving, so a leaving tile folds
// into the row's end as it unfolds out of the next row's start.
std::vector<TuckPiece> TuckRow(int row, double columns, int count);

}  // namespace mira_gui
