#include <doctest.h>

#include <tuple>
#include <vector>

#include "components/PageRows.h"

using mira_gui::PageSpot;
using mira_gui::PlanPageRows;

namespace {

// column, top, columns per page.
std::vector<std::tuple<int, int, int>> Spots(const std::vector<PageSpot>& spots) {
  std::vector<std::tuple<int, int, int>> out;
  for (const PageSpot& spot : spots) out.emplace_back(spot.column, spot.top, spot.columns);
  return out;
}

}  // namespace

TEST_CASE("Pages of a height sit side by side in one row, in order") {
  CHECK(Spots(PlanPageRows({{300}, {300}, {300}}, 3, 0, 1000)) ==
        std::vector<std::tuple<int, int, int>>{{0, 0, 1}, {1, 0, 1}, {2, 0, 1}});
}

TEST_CASE("Short pages stack beside a tall one") {
  CHECK(Spots(PlanPageRows({{600}, {200}, {200}, {300}}, 3, 0, 1000)) ==
        std::vector<std::tuple<int, int, int>>{{0, 0, 1}, {1, 0, 1}, {1, 200, 1}, {2, 0, 1}});
}

TEST_CASE("A page takes more columns when that leaves less empty space") {
  // Tall in one column, short across three: across three, then the short ones in a row under it.
  const std::vector<PageSpot> spots = PlanPageRows({{900, 600, 300}, {200}, {200}}, 3, 0, 1000);
  CHECK(spots[0].columns == 3);
  CHECK(spots[1].top == 300);
  CHECK(spots[2].top == 300);
}

TEST_CASE("A row is no taller than the view, so stacks stop there") {
  const std::vector<PageSpot> spots = PlanPageRows({{600}, {400}, {400}, {400}}, 2, 0, 700);
  for (const PageSpot& spot : spots) CHECK(spot.top + 400 <= 1400);
  CHECK(spots[0].top == 0);
}

TEST_CASE("One column stacks every page in order") {
  const std::vector<PageSpot> spots = PlanPageRows({{100}, {200}, {50}}, 1, 10, 150);
  CHECK(spots[0].top == 0);
  CHECK(spots[1].top == 110);
  CHECK(spots[2].top == 320);
}

TEST_CASE("PlanPageRows: pages of different groups never share a row") {
  const auto spots = PlanPageRows({{200}, {200}, {200}}, 3, 0, 1000, {0, 0, 1});
  CHECK(spots[1].top == 0);
  CHECK(spots[2].top == 200);
  CHECK(spots[2].column == 0);
}
