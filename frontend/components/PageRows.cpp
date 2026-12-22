#include "PageRows.h"

#include <QWidget>
#include <algorithm>
#include <limits>

#include "Metrics.h"
#include "SettingsPage.h"

namespace mira_gui {

namespace {

SettingsPage* PageOf(const QLayoutItem* item) {
  return qobject_cast<SettingsPage*>(item->widget());
}

// One spot in a row, left to right: a page `width` columns wide, or several pages one column wide
// stacked in order.
struct Slot {
  int first = 0;  // its first page
  int end = 0;    // past its last page
  int width = 1;
  int height = 0;
};

// A row's cost, lower is better: its height, which is what empty space costs on screen, then, as a
// tie-break worth less than a pixel, a column ending lower than the one to its left.
long RowCost(const std::vector<Slot>& parts, int gap) {
  int height = 0;
  int rises = 0;
  for (size_t s = 0; s < parts.size(); ++s) {
    height = std::max(height, parts[s].height);
    if (s > 0 && parts[s].height > parts[s - 1].height) ++rises;
  }
  return (static_cast<long>(height) + gap) * 8 + rises;
}

}  // namespace

std::vector<PageSpot> PlanPageRows(const std::vector<std::vector<int>>& heights, int columns,
                                   int gap, int max_row, const std::vector<int>& groups) {
  const int n = static_cast<int>(heights.size());
  const int k = std::max(columns, 1);
  constexpr long kNone = std::numeric_limits<long>::max();
  // best[j]: the least cost of the first j pages in rows; row[j] the parts of its last row.
  std::vector<long> best(n + 1, kNone);
  std::vector<std::vector<Slot>> row(n + 1);
  best[0] = 0;
  std::vector<Slot> parts;
  int start = 0;
  int limit = n;  // the end of start's group
  // Every row from page `start`: parts added left to right while columns are left.
  const auto fill = [&](auto&& self, int page, int used) -> void {
    if (!parts.empty()) {
      const long cost = best[start] + RowCost(parts, gap);
      if (cost < best[page]) {
        best[page] = cost;
        row[page] = parts;
      }
    }
    if (page == limit || used == k) return;
    // The page alone, as wide as it can be within the columns left.
    const int widest = std::min(k - used, static_cast<int>(heights[page].size()));
    for (int w = 1; w <= widest; ++w) {
      parts.push_back({page, page + 1, w, heights[page][w - 1]});
      self(self, page + 1, used + w);
      parts.pop_back();
    }
    // Or it and the pages after it stacked in one column, no taller than a row may be.
    int stack = heights[page][0];
    for (int end = page + 2; end <= limit; ++end) {
      stack += gap + heights[end - 1][0];
      if (stack > max_row) break;
      parts.push_back({page, end, 1, stack});
      self(self, end, used + 1);
      parts.pop_back();
    }
  };
  for (start = 0; start < n; ++start) {
    if (best[start] == kNone) continue;
    limit = start + 1;
    while (limit < n && !groups.empty() && groups[limit] == groups[start]) ++limit;
    if (groups.empty()) limit = n;
    fill(fill, start, 0);
  }

  std::vector<std::vector<Slot>> rows;
  for (int j = n; j > 0; j = row[j].front().first) rows.push_back(row[j]);
  std::ranges::reverse(rows);
  std::vector<PageSpot> spots(heights.size());
  int top = 0;
  for (const std::vector<Slot>& parts_of_row : rows) {
    int column = 0;
    int height = 0;
    for (const Slot& slot : parts_of_row) {
      int y = top;
      for (int p = slot.first; p < slot.end; ++p) {
        spots[p] = {column, y, slot.width};
        y += heights[p][slot.width - 1] + gap;
      }
      column += slot.width;
      height = std::max(height, slot.height);
    }
    top += height + gap;
  }
  return spots;
}

PageRows::PageRows(QWidget* parent) : QLayout(parent) {}

PageRows::~PageRows() {
  while (QLayoutItem* item = takeAt(0)) delete item;
}

void PageRows::AddPage(SettingsPage* page) {
  addChildWidget(page);
  items_.append(new QWidgetItem(page));
  invalidate();
}

void PageRows::SetViewHeight(int height) {
  if (height == view_height_) return;
  view_height_ = height;
  invalidate();
}

void PageRows::addItem(QLayoutItem* item) {
  items_.append(item);
  invalidate();
}

int PageRows::count() const {
  return static_cast<int>(items_.size());
}

QLayoutItem* PageRows::itemAt(int index) const {
  return index >= 0 && index < items_.size() ? items_[index] : nullptr;
}

QLayoutItem* PageRows::takeAt(int index) {
  if (index < 0 || index >= items_.size()) return nullptr;
  return items_.takeAt(index);
}

int PageRows::Arrange(const QRect& rect, bool apply) const {
  const QMargins margins = contentsMargins();
  const QRect inner = rect.marginsRemoved(margins);
  std::vector<SettingsPage*> pages;
  for (QLayoutItem* item : items_) {
    SettingsPage* page = PageOf(item);
    if (page != nullptr && !page->isHidden()) pages.push_back(page);
  }
  if (pages.empty()) return margins.top() + margins.bottom();

  const int frame = std::max(1, pages.front()->FrameColumns(inner.width()));
  const int column = pages.front()->FrameColumnWidth(inner.width());
  const int frame_width = ColumnsWidth(frame, column);
  const int left = inner.x() + std::max(0, (inner.width() - frame_width) / 2);
  const auto width_of = [&](int columns) { return ColumnsWidth(columns, column); };

  // Each page's height at every width it can take, for the plan to choose from.
  std::vector<std::vector<int>> heights;
  std::vector<int> groups;
  for (SettingsPage* page : pages) {
    groups.push_back(page == pages.front() || page->Group() != pages[groups.size() - 1]->Group()
                         ? static_cast<int>(groups.size())
                         : groups.back());
    std::vector<int>& at = heights.emplace_back();
    const int widest = std::min(page->WantedColumns(), frame);
    for (int w = 1; w <= widest; ++w) at.push_back(page->HeightFor(width_of(w), w));
  }
  const std::vector<PageSpot> spots =
      PlanPageRows(heights, frame, spacing_, view_height_ > 0 ? view_height_ : 1 << 20, groups);

  int bottom = inner.y();
  for (size_t i = 0; i < pages.size(); ++i) {
    const PageSpot& spot = spots[i];
    const int height = heights[i][spot.columns - 1];
    const int top = inner.y() + spot.top;
    if (apply) {
      pages[i]->SetColumnsCap(spot.columns);
      pages[i]->setGeometry(left + spot.column * (column + kColumnGap), top, width_of(spot.columns),
                            height);
    }
    bottom = std::max(bottom, top + height);
  }
  return bottom - rect.y() + margins.bottom();
}

int PageRows::heightForWidth(int width) const {
  return Arrange(QRect(0, 0, width, 0), false);
}

QSize PageRows::sizeHint() const {
  const int width = parentWidget() != nullptr ? parentWidget()->width() : 800;
  return {width, heightForWidth(width)};
}

QSize PageRows::minimumSize() const {
  const QMargins margins = contentsMargins();
  return {CardColumnMinWidth() / 2 + margins.left() + margins.right(), 0};
}

void PageRows::setGeometry(const QRect& rect) {
  QLayout::setGeometry(rect);
  Arrange(rect, true);
}

}  // namespace mira_gui
