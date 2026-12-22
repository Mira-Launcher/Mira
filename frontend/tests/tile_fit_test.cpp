#include <doctest.h>

#include <algorithm>
#include <vector>

#include "components/TileFit.h"

using namespace mira_gui;

namespace {

constexpr int kMin = 120;
constexpr int kMax = 260;
constexpr int kStep = 10;

// The widths a run of Ctrl+plus (`dir` 1) or Ctrl+minus (-1) presses lands on, from `start`.
std::vector<int> Presses(TileRow row, int start, int dir, int count) {
  std::vector<int> widths;
  int value = start;
  for (int i = 0; i < count; ++i) {
    const int width = std::clamp(value + dir * kStep, kMin, kMax);
    value = FitTileWidth(width, value, row, kMin, kMax);
    widths.push_back(value);
  }
  return widths;
}

int PerRow(TileRow row, int width) {
  return (row.room + row.gap) / (width + row.gap);
}

}  // namespace

TEST_CASE(
    "Zoom steps change the column count each press and stop at the last width that fills the row") {
  for (const TileRow row : {TileRow{2113, 0}, TileRow{1180, 0}, TileRow{1500, 12}}) {
    CAPTURE(row.room);
    CAPTURE(row.gap);
    const int smallest = FitTileWidth(kMin, kMin, row, kMin, kMax);
    const int largest = FitTileWidth(kMax, kMax, row, kMin, kMax);

    const std::vector<int> in = Presses(row, smallest, 1, 30);
    for (std::size_t i = 1; i < in.size() && in[i] != in[i - 1]; ++i)
      CHECK(PerRow(row, in[i]) == PerRow(row, in[i - 1]) - 1);
    CHECK(in.back() == largest);
    CHECK((row.room + row.gap) % (in.back() + row.gap) < PerRow(row, in.back()));

    const std::vector<int> out = Presses(row, largest, -1, 30);
    for (std::size_t i = 1; i < out.size() && out[i] != out[i - 1]; ++i)
      CHECK(PerRow(row, out[i]) == PerRow(row, out[i - 1]) + 1);
    CHECK(out.back() == smallest);
    CHECK((row.room + row.gap) % (out.back() + row.gap) < PerRow(row, out.back()));
  }
}

TEST_CASE("A size snaps to the nearest width that fills the row") {
  const TileRow row{2113, 0};
  CHECK(FitTileWidth(200, 200, row, kMin, kMax) == 2113 / 11);
  // A row narrower than the smallest tile has no fit: the width is kept.
  CHECK(FitTileWidth(150, 160, TileRow{100, 0}, kMin, kMax) == 150);
}

TEST_CASE("Zoom goes from sixteen tiles a row to four") {
  for (const TileRow row : {TileRow{2320, 0}, TileRow{1451, 0}, TileRow{1500, 12}}) {
    const int max = MaxTileWidth(row);
    CHECK(FitTileWidth(max, max, row, MinTileWidth(row), max) == max);
    CHECK(PerRow(row, max) == 4);
  }
  const TileRow row{1451, 0};
  const int min = MinTileWidth(row);
  CHECK(PerRow(row, FitTileWidth(min, min, row, min, MaxTileWidth(row))) == 16);
  // A wide window still fits more small ones, and a small window fewer big ones.
  CHECK(MinTileWidth(TileRow{2320, 0}) == 120);
  CHECK(MinTileWidth(TileRow{800, 0}) == 80);
  CHECK(MaxTileWidth(TileRow{800, 0}) == 260);
}

TEST_CASE(
    "Zooming by rows lands on sizes whose rows fill the height, one row more or less a step") {
  const TileRow rows{850, 0, true};
  constexpr int kRowsMax = 400;
  const auto per_column = [&rows](int width) { return rows.room / TileHeight(width, rows); };
  const int smallest = FitTileWidth(kMin, kMin, rows, kMin, kRowsMax);
  const int largest = FitTileWidth(kRowsMax, kRowsMax, rows, kMin, kRowsMax);
  CHECK(per_column(smallest) == 4);
  CHECK(per_column(largest) == 2);
  int width = smallest;
  for (int expected = 3; expected >= 2; --expected) {
    width = FitTileWidth(width + kStep, width, rows, kMin, kRowsMax);
    CHECK(per_column(width) == expected);
    // Whole rows, under a pixel a row short of the room: less than the gap a cover sits in.
    CHECK(rows.room - per_column(width) * TileHeight(width, rows) < per_column(width));
  }
  CHECK(FitTileWidth(width + kStep, width, rows, kMin, kRowsMax) == width);
  const TileRow tall{971, 0, true};
  const int four = FitTileWidth(161, 161, tall, kMin, kRowsMax);
  CHECK(tall.room - 4 * TileHeight(four, tall) < 4);
  CHECK(TileHeight(four, TileRow{}) == four * 3 / 2);  // a width zoom keeps covers 2:3
}
