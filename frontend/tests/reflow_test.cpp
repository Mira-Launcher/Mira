#include "components/Reflow.h"

#include <doctest.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <vector>

using namespace mira_gui;

namespace {

constexpr int kTiles = 40;

struct Part {
  int row;
  double column;
  double width;
};

// Every tile's parts at `columns` tiles a row.
std::map<int, std::vector<Part>> Parts(double columns) {
  std::map<int, std::vector<Part>> parts;
  for (int row = 0; row * std::floor(columns) < kTiles; ++row) {
    for (const TuckPiece& piece : TuckRow(row, columns, kTiles))
      parts[piece.index].push_back({row, piece.column, piece.width});
  }
  return parts;
}

}  // namespace

TEST_CASE("Tucking tiles sit whole in their cells at a whole row length") {
  for (const int columns : {8, 7, 4, 1}) {
    CAPTURE(columns);
    const auto parts = Parts(columns);
    REQUIRE(parts.size() == kTiles);
    for (const auto& [index, at] : parts) {
      CAPTURE(index);
      REQUIRE(at.size() == 1);
      CHECK(at[0].row == index / columns);
      CHECK(at[0].column == index % columns);
      CHECK(at[0].width == 1);
    }
  }
}

TEST_CASE("Tucking tiles keep every row packed and move without jumping, across several counts") {
  // From 8 tiles a row down to 5 and back, in small steps, as zooms and steps taken mid-fold do.
  constexpr int kSteps = 600;
  std::map<int, std::vector<Part>> before = Parts(8);
  for (int step = 1; step <= 2 * kSteps; ++step) {
    const double columns =
        step <= kSteps ? 8 - 3.0 * step / kSteps : 5 + 3.0 * (step - kSteps) / kSteps;
    CAPTURE(columns);
    const auto now = Parts(columns);
    REQUIRE(now.size() == kTiles);
    for (int row = 0; row * std::floor(columns) < kTiles; ++row) {
      // From the row's start, no gap opens and nothing overlaps.
      double column = 0;
      for (const TuckPiece& piece : TuckRow(row, columns, kTiles)) {
        CHECK(piece.column == doctest::Approx(column));
        column += piece.width;
      }
    }
    for (const auto& [index, at] : now) {
      CAPTURE(index);
      // Whatever part of it leaves one row shows in the other.
      double width = 0;
      for (const Part& part : at) width += part.width;
      CHECK(width == doctest::Approx(1));
      // Each part was there a moment ago, close by, unless it is only starting to show; and each
      // part that went was only a sliver.
      const auto near = [](const Part& part, const std::vector<Part>& others) {
        return std::ranges::any_of(others, [&part](const Part& other) {
          return other.row == part.row && std::abs(other.column - part.column) < 0.05 &&
                 std::abs(other.width - part.width) < 0.05;
        });
      };
      for (const Part& part : at) CHECK((near(part, before.at(index)) || part.width < 0.05));
      for (const Part& part : before.at(index)) CHECK((near(part, at) || part.width < 0.05));
    }
    before = now;
  }
}
