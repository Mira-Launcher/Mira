#pragma once

#include <QString>
#include <QWidget>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "TitleRatings.h"

namespace mira_gui {

class Chip;

// Not-installed titles filtered by chips: a row of the source's categories (when it has them), one
// of ProtonDB tiers, one of Steam review groups, each chip with how many titles it holds. Chips in
// a row add up, none picked is all; the rows narrow each other.
class RatingChips : public QWidget {
  Q_OBJECT

 public:
  explicit RatingChips(QWidget* parent = nullptr);

  struct Title {
    std::string protondb_tier;
    std::string review_summary;
  };
  void SetTitles(const std::vector<Title>& titles);
  // The categories in the list's order, with how many titles each has; none hides the row.
  void SetCategories(const std::vector<std::pair<QString, int>>& categories);
  const TitleFilter& Filter() const { return filter_; }
  const std::set<QString>& Categories() const { return categories_; }
  bool Empty() const { return filter_.Empty() && categories_.empty(); }
  void Clear();

 signals:
  void Changed();
  void CategoriesChanged();

 private:
  void Toggle();
  void ToggleCategory();

  TitleFilter filter_;
  std::map<std::string, Chip*> tier_chips_;
  std::map<ReviewBucket, Chip*> review_chips_;
  QWidget* category_label_ = nullptr;
  QWidget* category_row_ = nullptr;
  std::vector<std::pair<QString, Chip*>> category_chips_;
  std::set<QString> categories_;
};

}  // namespace mira_gui
