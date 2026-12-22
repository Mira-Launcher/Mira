#include "ColumnGrid.h"

#include <QWidget>
#include <algorithm>
#include <functional>
#include <limits>
#include <numeric>
#include <ranges>

#include "Metrics.h"

namespace mira_gui {

std::vector<int> FlowColumns(const std::vector<int>& heights, int columns, int gap) {
  const int n = static_cast<int>(heights.size());
  std::vector<int> out(heights.size(), 0);
  const int k = std::min(std::max(columns, 1), n);
  if (k <= 1) return out;

  std::vector<long> prefix(n + 1, 0);
  for (int i = 0; i < n; ++i) prefix[i + 1] = prefix[i] + heights[i];
  const auto run = [&](int from, int to) {  // cards [from, to) stacked
    return prefix[to] - prefix[from] + static_cast<long>(gap) * (to - from - 1);
  };

  // best[c][j]: the tallest run when the first j cards fill c columns; cut[c][j] where the last
  // of those runs starts.
  constexpr long kNone = std::numeric_limits<long>::max();
  std::vector<std::vector<long>> best(k + 1, std::vector<long>(n + 1, kNone));
  std::vector<std::vector<int>> cut(k + 1, std::vector<int>(n + 1, 0));
  for (int j = 1; j <= n; ++j) best[1][j] = run(0, j);
  for (int c = 2; c <= k; ++c) {
    for (int j = c; j <= n; ++j) {
      for (int i = c - 1; i < j; ++i) {
        if (best[c - 1][i] == kNone) continue;
        const long tallest = std::max(best[c - 1][i], run(i, j));
        if (tallest <= best[c][j]) {  // a later cut on a tie, so earlier columns take more
          best[c][j] = tallest;
          cut[c][j] = i;
        }
      }
    }
  }
  for (int c = k, j = n; c >= 1; --c) {
    const int from = c == 1 ? 0 : cut[c][j];
    for (int i = from; i < j; ++i) out[i] = c - 1;
    j = from;
  }
  return out;
}

std::vector<int> BalanceColumns(const std::vector<int>& heights, int columns, int gap) {
  std::vector<int> flowed = FlowColumns(heights, columns, gap);
  const int k = std::min(std::max(columns, 1), static_cast<int>(heights.size()));
  if (k <= 1) return flowed;
  const auto tallest = [&](const std::vector<int>& column_of) {
    std::vector<long> bottoms(k, 0);
    std::vector<bool> started(k, false);
    for (size_t i = 0; i < heights.size(); ++i) {
      const int c = column_of[i];
      bottoms[c] += heights[i] + (started[c] ? gap : 0);
      started[c] = true;
    }
    return *std::ranges::max_element(bottoms);
  };
  std::vector<int> stacked(heights.size(), 0);
  std::vector<long> bottoms(k, 0);
  for (size_t i = 0; i < heights.size(); ++i) {
    // The leftmost of the shortest, so a tie reads left to right.
    const int c = static_cast<int>(std::ranges::min_element(bottoms) - bottoms.begin());
    stacked[i] = c;
    bottoms[c] += heights[i] + gap;
  }
  // Every column must hold a card, or the grid would show an empty one.
  const bool all_used = std::ranges::all_of(std::views::iota(0, k), [&](int c) {
    return std::ranges::find(stacked, c) != stacked.end();
  });
  return all_used && tallest(stacked) < tallest(flowed) ? stacked : flowed;
}

std::vector<int> PackColumns(const std::vector<int>& heights, int columns, int gap) {
  const int n = static_cast<int>(heights.size());
  std::vector<int> out(heights.size(), 0);
  const int k = std::min(std::max(columns, 1), n);
  if (k <= 1) return out;

  // A column's sum counts a gap per card, one more than it shows; the same for every column.
  std::vector<long> sums(k, 0);
  std::vector<int> order(n);
  std::ranges::iota(order, 0);
  std::ranges::stable_sort(order, std::greater<>(), [&](int i) { return heights[i]; });
  for (const int i : order) {
    const int c = static_cast<int>(std::ranges::min_element(sums) - sums.begin());
    out[i] = c;
    sums[c] += heights[i] + gap;
  }
  const auto in_column = [&](int c) { return static_cast<int>(std::ranges::count(out, c)); };
  // Moves and swaps out of the tallest column while one makes it shorter.
  for (int round = 0; round < 64; ++round) {
    const int top = static_cast<int>(std::ranges::max_element(sums) - sums.begin());
    bool improved = false;
    for (int a = 0; a < n && !improved; ++a) {
      if (out[a] != top) continue;
      const long ha = heights[a] + gap;
      for (int c = 0; c < k && !improved; ++c) {
        if (c == top) continue;
        if (in_column(top) > 1 && std::max(sums[top] - ha, sums[c] + ha) < sums[top]) {
          out[a] = c;
          sums[top] -= ha;
          sums[c] += ha;
          improved = true;
          break;
        }
        for (int b = 0; b < n; ++b) {
          if (out[b] != c || heights[b] >= heights[a]) continue;
          const long hb = heights[b] + gap;
          if (std::max(sums[top] - ha + hb, sums[c] - hb + ha) < sums[top]) {
            std::swap(out[a], out[b]);
            sums[top] += hb - ha;
            sums[c] += ha - hb;
            improved = true;
            break;
          }
        }
      }
    }
    if (!improved) break;
  }
  // Tallest column first, so whatever space is left over grows toward the right.
  std::vector<int> by_height(k);
  std::ranges::iota(by_height, 0);
  std::ranges::stable_sort(by_height, std::greater<>(), [&](int c) { return sums[c]; });
  std::vector<int> renumber(k);
  for (int rank = 0; rank < k; ++rank) renumber[by_height[rank]] = rank;
  for (int& c : out) c = renumber[c];
  return out;
}

ColumnGrid::ColumnGrid(QWidget* parent, int max_columns)
    : QLayout(parent), max_columns_(std::max(1, max_columns)) {
  setContentsMargins(0, 0, 0, 0);
}

ColumnGrid::~ColumnGrid() {
  while (QLayoutItem* item = takeAt(0)) delete item;
}

void ColumnGrid::addItem(QLayoutItem* item) {
  entries_.append({item, false, {}});
  flow_ = {};
  invalidate();
}

void ColumnGrid::InsertCard(int index, QWidget* widget) {
  addChildWidget(widget);
  // `index` counts cards only: the headers stay ahead of them.
  int cards = 0;
  int at = 0;
  for (; at < entries_.size(); ++at) {
    if (entries_[at].header) continue;
    if (cards == index) break;
    ++cards;
  }
  entries_.insert(at, {new QWidgetItem(widget), false, {}});
  flow_ = {};
  invalidate();
}

void ColumnGrid::InsertHeader(int index, QWidget* widget) {
  addChildWidget(widget);
  int headers = 0;
  int at = 0;
  for (; at < entries_.size(); ++at) {
    if (!entries_[at].header) continue;
    if (headers == index) break;
    ++headers;
  }
  // Past the last header: right after it, ahead of the cards.
  if (index < 0 || at == entries_.size()) {
    at = 0;
    for (int i = 0; i < entries_.size(); ++i)
      if (entries_[i].header) at = i + 1;
  }
  entries_.insert(at, {new QWidgetItem(widget), true, {}});
  flow_ = {};
  invalidate();
}

void ColumnGrid::Place(QWidget* widget, int columns, int column) {
  for (Entry& entry : entries_) {
    if (entry.item->widget() == widget) {
      entry.placement.insert(columns, column);
      invalidate();
      return;
    }
  }
}

void ColumnGrid::Reflow() {
  flow_ = {};
  invalidate();
}

void ColumnGrid::SetColumnWidth(int width) {
  column_width_ = width;
  invalidate();
}

int ColumnGrid::ColumnWidth() const {
  return column_width_ > 0 ? column_width_ : CardColumnWidth();
}

void ColumnGrid::SetMaxColumnWidth(int width) {
  max_column_width_ = width;
  invalidate();
}

int ColumnGrid::MaxColumnWidth() const {
  return max_column_width_ < 0 ? CardColumnMaxWidth() : max_column_width_;
}

int ColumnGrid::MinColumnWidth() const {
  if (min_column_width_ > 0) return std::min(min_column_width_, ColumnWidth());
  return column_width_ > 0 ? column_width_ : CardColumnMinWidth();
}

void ColumnGrid::SetMinColumnWidth(int width) {
  min_column_width_ = width;
  invalidate();
}

int ColumnGrid::count() const {
  return static_cast<int>(entries_.size());
}

QLayoutItem* ColumnGrid::itemAt(int index) const {
  return index >= 0 && index < entries_.size() ? entries_[index].item : nullptr;
}

QLayoutItem* ColumnGrid::takeAt(int index) {
  if (index < 0 || index >= entries_.size()) return nullptr;
  flow_ = {};
  return entries_.takeAt(index).item;
}

namespace {

int HeightOf(const QLayoutItem* item, int width) {
  return item->hasHeightForWidth() ? item->heightForWidth(width) : item->sizeHint().height();
}

}  // namespace

void ColumnGrid::SetReorder(bool reorder) {
  reorder_ = reorder;
  flow_ = {};
  invalidate();
}

void ColumnGrid::SetColumnsCap(int columns) {
  if (cap_ == columns) return;
  cap_ = columns;
  invalidate();
}

int ColumnGrid::WantedColumns() const {
  int cards = 0;
  for (const Entry& entry : entries_) {
    if (!entry.header && !entry.item->isEmpty()) ++cards;
  }
  return std::clamp(cards, 1, max_columns_);
}

int ColumnGrid::FrameColumns(int width) const {
  return FrameFor(width, max_columns_).columns;
}

int ColumnGrid::FrameColumnWidth(int width) const {
  return FrameFor(width, max_columns_).column_width;
}

int ColumnGrid::HeightFor(int width, int cap) const {
  return Arrange(QRect(0, 0, width, 0), false, cap);
}

ColumnGrid::Frame ColumnGrid::FrameFor(int width, int most) const {
  const int column = ColumnWidth();
  const auto fitting = [&](int each) {
    return std::clamp((width + kColumnGap) / (each + kColumnGap), 1, most);
  };
  // Columns narrow toward the minimum before one is given up, never past it, and grow toward the
  // maximum (if any) to take up the width.
  Frame frame;
  frame.columns = width <= 0 ? most : fitting(MinColumnWidth());
  frame.column_width = column;
  const int shared =
      width > 0 ? (width - (frame.columns - 1) * kColumnGap) / frame.columns : column;
  if (width > 0 && frame.columns > fitting(column))
    frame.column_width = shared;
  else if (frame.columns == 1 && width > 0)
    frame.column_width = std::min(std::max(column, MaxColumnWidth()), width);
  else if (MaxColumnWidth() > column && width > 0)
    frame.column_width = std::clamp(shared, column, MaxColumnWidth());
  return frame;
}

ColumnGrid::Layout ColumnGrid::Fit(int width, int cap) const {
  Layout fit;
  fit.column_of.assign(entries_.size(), -1);
  std::vector<int> cards;  // entries showing as cards, in order
  for (int i = 0; i < entries_.size(); ++i)
    if (!entries_[i].header && !entries_[i].item->isEmpty()) cards.push_back(i);

  const Frame frame = FrameFor(width, cap > 0 ? std::min(cap, max_columns_) : max_columns_);
  const int by_width = frame.columns;
  const int columns = std::max(1, std::min(by_width, static_cast<int>(cards.size())));
  fit.column_width = frame.column_width;
  fit.frame_columns = by_width;
  fit.columns = columns;

  const bool placed =
      std::ranges::any_of(cards, [&](int i) { return entries_[i].placement.contains(by_width); });
  if (by_width > 1 && placed) {
    // The page's own placement, with what it left out in the shortest column, then the empty
    // columns dropped.
    std::vector<int> heights(by_width, 0);
    std::vector<int> column_of(entries_.size(), -1);
    for (const int i : cards) {
      const int height = HeightOf(entries_[i].item, fit.column_width) + kCardGap;
      int at = entries_[i].placement.value(by_width, -1);
      if (at < 0 || at >= by_width)
        at = static_cast<int>(std::ranges::min_element(heights) - heights.begin());
      column_of[i] = at;
      heights[at] += height;
    }
    std::vector<int> renumber(by_width, -1);
    int used = 0;
    for (int c = 0; c < by_width; ++c)
      if (heights[c] > 0) renumber[c] = used++;
    for (const int i : cards) fit.column_of[i] = renumber[column_of[i]];
    fit.columns = std::max(1, used);
    return fit;
  }

  // The split holds while the same cards show in as many columns, until Reflow; one that may
  // reorder splits again whenever the width or a card's height changes.
  const int flow_width = reorder_ ? fit.column_width : 0;
  std::vector<int> heights;
  const auto measure = [&] {
    for (const int i : cards) heights.push_back(HeightOf(entries_[i].item, fit.column_width));
  };
  if (reorder_) measure();
  if (flow_.columns != columns || flow_.cards != cards || flow_.column_width != flow_width ||
      (reorder_ && flow_.heights != heights)) {
    if (!reorder_) measure();
    flow_ = {columns, flow_width, cards,
             reorder_ ? PackColumns(heights, columns, kCardGap)
                      : BalanceColumns(heights, columns, kCardGap),
             reorder_ ? heights : std::vector<int>{}};
  }
  for (size_t n = 0; n < cards.size(); ++n) fit.column_of[cards[n]] = flow_.column_of[n];
  return fit;
}

int ColumnGrid::Columns(int width) const {
  return Fit(width).columns;
}

int ColumnGrid::GridWidth(int width) const {
  const Layout fit = Fit(width);
  return ColumnsWidth(fit.columns, fit.column_width);
}

int ColumnGrid::GridLeft(int width) const {
  const Layout fit = Fit(width);
  return std::max(0, (width - ColumnsWidth(fit.frame_columns, fit.column_width)) / 2);
}

int ColumnGrid::Arrange(const QRect& rect, bool apply, int cap) const {
  const Layout fit = Fit(rect.width(), cap);
  const int frame_width = ColumnsWidth(fit.frame_columns, fit.column_width);
  const int grid_width = ColumnsWidth(fit.columns, fit.column_width);
  const int left = rect.x() + std::max(0, (rect.width() - frame_width) / 2);

  int y = rect.y();
  bool any_header = false;
  for (const Entry& entry : entries_) {
    if (!entry.header || entry.item->isEmpty()) continue;
    if (any_header) y += kTitleGap;
    const int height = HeightOf(entry.item, grid_width);
    if (apply) entry.item->setGeometry(QRect(left, y, grid_width, height));
    y += height;
    any_header = true;
  }
  const int headers_bottom = y;
  if (any_header) y += kTitleGap;

  std::vector<int> bottoms(fit.columns, y);
  std::vector<bool> started(fit.columns, false);
  for (int i = 0; i < entries_.size(); ++i) {
    const int column = fit.column_of[i];
    if (column < 0) continue;
    if (started[column]) bottoms[column] += kCardGap;
    const int height = HeightOf(entries_[i].item, fit.column_width);
    if (apply) {
      const int x = left + column * (fit.column_width + kColumnGap);
      entries_[i].item->setGeometry(QRect(x, bottoms[column], fit.column_width, height));
    }
    bottoms[column] += height;
    started[column] = true;
  }
  if (std::ranges::none_of(started, [](bool s) { return s; })) return headers_bottom - rect.y();
  return *std::ranges::max_element(bottoms) - rect.y();
}

int ColumnGrid::heightForWidth(int width) const {
  return Arrange(QRect(0, 0, width, 0), false);
}

QSize ColumnGrid::sizeHint() const {
  const int width = ColumnsWidth(max_columns_, ColumnWidth());
  return {width, heightForWidth(width)};
}

QSize ColumnGrid::minimumSize() const {
  int width = 0;
  for (const Entry& entry : entries_)
    if (!entry.item->isEmpty()) width = std::max(width, entry.item->minimumSize().width());
  return {std::min(width, ColumnWidth()), 0};
}

void ColumnGrid::setGeometry(const QRect& rect) {
  QLayout::setGeometry(rect);
  Arrange(rect, true);
}

}  // namespace mira_gui
