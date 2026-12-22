#pragma once

#include <QLayout>
#include <QList>
#include <vector>

namespace mira_gui {

class SettingsPage;

// Where each page goes: its first column, its top and how many columns it takes.
struct PageSpot {
  int column = 0;
  int top = 0;
  int columns = 1;
};
// Pages, in order, in rows, given each page's height at each width it can take (heights[p][w - 1]
// for w columns). A row holds, left to right, pages side by side, each as wide as chosen, or pages
// one column wide stacked in order, at most `max_row` tall. The plan is the one whose rows add up
// to the least height, which is the least empty space; on a tie, columns that end no lower than the
// one to their left. Pages of different `groups` (one per page, or none) never share a row.
std::vector<PageSpot> PlanPageRows(const std::vector<std::vector<int>>& heights, int columns,
                                   int gap, int max_row, const std::vector<int>& groups = {});

// Settings pages down the scroll, always in their order, laid out by PlanPageRows: each page at the
// width, and beside or under the pages, that leaves the least empty space. Every column is as wide
// as on a page of its own, so cards line up across pages.
class PageRows : public QLayout {
 public:
  explicit PageRows(QWidget* parent);
  ~PageRows() override;

  void AddPage(SettingsPage* page);
  // The height of the view the pages scroll in, which a page spreads into more columns to fit.
  void SetViewHeight(int height);
  void setSpacing(int spacing) override { spacing_ = spacing; }
  int spacing() const override { return spacing_; }

  void addItem(QLayoutItem* item) override;
  int count() const override;
  QLayoutItem* itemAt(int index) const override;
  QLayoutItem* takeAt(int index) override;
  Qt::Orientations expandingDirections() const override { return {}; }
  bool hasHeightForWidth() const override { return true; }
  int heightForWidth(int width) const override;
  QSize sizeHint() const override;
  QSize minimumSize() const override;
  void setGeometry(const QRect& rect) override;

 private:
  int Arrange(const QRect& rect, bool apply) const;

  QList<QLayoutItem*> items_;
  int spacing_ = 36;
  int view_height_ = 0;
};

}  // namespace mira_gui
