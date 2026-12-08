#include "RatingChips.h"

#include <QGridLayout>

#include "../components/Chip.h"
#include "../components/FlowLayout.h"
#include "../components/Labels.h"
#include "GamePresentation.h"

namespace mira_gui {
namespace {}  // namespace

RatingChips::RatingChips(QWidget* parent) : QWidget(parent) {
  auto* grid = new QGridLayout(this);
  grid->setContentsMargins(0, 0, 0, 0);
  grid->setHorizontalSpacing(10);
  grid->setVerticalSpacing(6);
  grid->setColumnStretch(1, 1);

  const auto row = [&](int at, const QString& label, const QString& help) {
    auto* name = MakeLabel(this, label, text::kDetail, /*wrap=*/false);
    name->setFixedWidth(104);
    name->setToolTip(help);
    grid->addWidget(name, at, 0, Qt::AlignTop);
    auto* chips = new QWidget(this);
    (new FlowLayout(chips, 6))->SetPreferOneLine(true);
    grid->addWidget(chips, at, 1);
    return chips;
  };
  const auto chip = [this](QWidget* row_widget) {
    auto* button = new Chip(QString(), row_widget);
    button->setCheckable(true);
    row_widget->layout()->addWidget(button);
    connect(button, &Chip::toggled, this, &RatingChips::Toggle);
    return button;
  };

  category_row_ = row(0, "Category", "The kind of game, as the source groups them.");
  category_label_ = grid->itemAtPosition(0, 0)->widget();
  category_label_->hide();
  category_row_->hide();
  QWidget* tiers =
      row(1, "ProtonDB", "How well each game runs through Proton, from ProtonDB's reports.");
  for (const char* tier : kProtonDbFilterTiers) {
    Chip* button = chip(tiers);
    if (*tier != '\0') button->SetTint(ProtonDbTierColor(tier));
    tier_chips_[tier] = button;
  }
  QWidget* reviews =
      row(2, "Steam reviews",
          "Steam's user reviews. Games from other stores use the Steam game of the same name while "
          "matching by name is on.");
  for (const ReviewBucket bucket : kReviewBuckets) {
    review_chips_[bucket] = chip(reviews);
    review_chips_[bucket]->SetTint(ReviewBucketColor(bucket));
  }
  SetTitles({});
}

void RatingChips::SetTitles(const std::vector<Title>& titles) {
  std::map<std::string, int> tiers;
  std::map<ReviewBucket, int> reviews;
  for (const Title& title : titles) {
    ++tiers[ProtonDbFilterTier(title.protondb_tier)];
    ++reviews[ReviewBucketOf(title.review_summary)];
  }
  for (const auto& [tier, button] : tier_chips_) {
    button->setText(ProtonDbTierName(tier));
    button->SetCount(tiers[tier]);
  }
  for (const auto& [bucket, button] : review_chips_) {
    button->setText(ReviewBucketName(bucket));
    button->SetCount(reviews[bucket]);
  }
}

void RatingChips::SetCategories(const std::vector<std::pair<QString, int>>& categories) {
  bool same = categories.size() == category_chips_.size();
  for (size_t i = 0; same && i < categories.size(); ++i)
    same = categories[i].first == category_chips_[i].first;
  if (!same) {
    for (const auto& [name, button] : category_chips_) delete button;
    category_chips_.clear();
    std::set<QString> kept;
    for (const auto& [name, count] : categories) {
      auto* button = new Chip(name, category_row_);
      button->setCheckable(true);
      button->setChecked(categories_.contains(name));
      if (button->isChecked()) kept.insert(name);
      category_row_->layout()->addWidget(button);
      connect(button, &Chip::toggled, this, &RatingChips::ToggleCategory);
      category_chips_.emplace_back(name, button);
    }
    categories_ = std::move(kept);  // a picked category that's gone stops narrowing
  }
  for (size_t i = 0; i < categories.size(); ++i)
    category_chips_[i].second->SetCount(categories[i].second);
  category_label_->setVisible(!categories.empty());
  category_row_->setVisible(!categories.empty());
}

void RatingChips::ToggleCategory() {
  categories_.clear();
  for (const auto& [name, button] : category_chips_)
    if (button->isChecked()) categories_.insert(name);
  emit CategoriesChanged();
}

void RatingChips::Clear() {
  if (!categories_.empty()) {
    for (const auto& [name, button] : category_chips_) {
      const QSignalBlocker block(button);
      button->setChecked(false);
    }
    ToggleCategory();
  }
  for (const auto& [tier, button] : tier_chips_) {
    const QSignalBlocker block(button);
    button->setChecked(false);
  }
  for (const auto& [bucket, button] : review_chips_) {
    const QSignalBlocker block(button);
    button->setChecked(false);
  }
  Toggle();
}

void RatingChips::Toggle() {
  filter_.tiers.clear();
  filter_.reviews.clear();
  for (const auto& [tier, button] : tier_chips_) {
    if (button->isChecked()) filter_.tiers.insert(tier);
  }
  for (const auto& [bucket, button] : review_chips_) {
    if (button->isChecked()) filter_.reviews.insert(bucket);
  }
  emit Changed();
}

}  // namespace mira_gui
