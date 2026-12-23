#include "FilterSortPill.h"

#include <QAbstractButton>
#include <QButtonGroup>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QListWidget>
#include <QMouseEvent>
#include <QPainter>
#include <QPushButton>
#include <QToolButton>
#include <QVBoxLayout>

#include "../components/Labels.h"
#include "../components/NavRow.h"
#include "../components/Popover.h"
#include "../components/TabRow.h"
#include "../theme/Icons.h"
#include "../theme/Theme.h"
#include "LibrarySort.h"

namespace mira_gui {
namespace {

struct FilterEntry {
  const char* label;
  const char* key;
  icons::Glyph icon;
};

const FilterEntry kFilters[] = {
    {"All games", "all", icons::Glyph::Filter},
    {"Playing now", "running", icons::Glyph::Play},
    {"Ready", "ready", icons::Glyph::CheckCircle},
    {"Not set up", "not_set_up", icons::Glyph::Warning},
    {"Setting up", "setting_up", icons::Glyph::Clock},
    {"Updating", "updating", icons::Glyph::Clock},
    {"Missing", "missing", icons::Glyph::CircleX},
    {"Never played", "never", icons::Glyph::Moon},
    {"Needs attention", "attention", icons::Glyph::Warning},
    {"Apps", "apps", icons::Glyph::Wrench},
    {"Games", "games", icons::Glyph::Target},
};

// Icon + label + a live count. Transparent background: the list's own
// selection highlight marks the active row.
QWidget* MakeFilterRow(icons::Glyph glyph, const QString& label, QWidget* parent) {
  auto* row = new QWidget(parent);
  auto* layout = new QHBoxLayout(row);
  layout->setContentsMargins(6, 3, 6, 3);
  layout->setSpacing(8);
  auto* icon = new QLabel(row);
  icon->setObjectName("icon");
  icons::Follow(icon, glyph, 14);
  layout->addWidget(icon);
  auto* text = new QLabel(label, row);
  layout->addWidget(text, /*stretch=*/1);
  auto* count = new QLabel(row);
  count->setObjectName("count");
  SetTextStyle(count, text::kDetail);
  layout->addWidget(count);
  return row;
}

}  // namespace

// One tag in the Tags section: its name and how many games have it, picked or not.
// The grid gives every toggle the same width; a long name is cut short with an ellipsis.
class TagToggle : public QAbstractButton {
 public:
  TagToggle(const FilterSortPill::TagCount& tag, QWidget* parent)
      : QAbstractButton(parent), tag_(tag) {
    setCheckable(true);
    setCursor(Qt::PointingHandCursor);
    setAttribute(Qt::WA_Hover, true);
    setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    setText(tag.tag);
    setToolTip(tag.tag);
  }

  void SetCount(int count) {
    if (count == tag_.count) return;
    tag_.count = count;
    updateGeometry();
    update();
  }

  QSize sizeHint() const override {
    const QFontMetrics metrics(font());
    return {kPad + metrics.horizontalAdvance(tag_.tag) + kGap + Small().horizontalAdvance(Count()) +
                kPad,
            metrics.height() + 8};
  }

 protected:
  void paintEvent(QPaintEvent*) override {
    const theme::Tokens& t = theme::Current();
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    const QRectF box = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
    const bool on = isChecked();
    painter.setPen(on ? t.accent : (underMouse() ? t.text_muted : t.border));
    painter.setBrush(on ? t.accent : t.surface_alt);
    painter.drawRoundedRect(box, box.height() / 2, box.height() / 2);
    // The count sits at the right edge, so counts line up down each column.
    const int count_width = Small().horizontalAdvance(Count());
    const QRect count_box(width() - kPad - count_width, 0, count_width, height());
    painter.setFont(SmallFont());
    painter.setPen(on ? t.on_accent : t.text_muted);
    painter.drawText(count_box, Qt::AlignVCenter | Qt::AlignRight, Count());
    painter.setFont(font());
    painter.setPen(on ? t.on_accent : t.text);
    const QRect name_box(kPad, 0, count_box.left() - kGap - kPad, height());
    painter.drawText(name_box, Qt::AlignVCenter,
                     fontMetrics().elidedText(tag_.tag, Qt::ElideRight, name_box.width()));
  }

 private:
  static constexpr int kPad = 10;
  static constexpr int kGap = 6;

  QString Count() const { return QString::number(tag_.count); }
  QFont SmallFont() const {
    QFont small = font();
    small.setPixelSize(theme::Current().font_size_small);
    return small;
  }
  QFontMetrics Small() const { return QFontMetrics(SmallFont()); }

  FilterSortPill::TagCount tag_;
};

FilterSortPill::FilterSortPill(const std::string& sort_key, bool sort_descending, QWidget* parent)
    : QWidget(parent), sort_key_(sort_key), sort_descending_(sort_descending) {
  setObjectName("filter_sort_button");
  setCursor(Qt::PointingHandCursor);
  setAttribute(Qt::WA_Hover, true);
  setFocusPolicy(Qt::TabFocus);
  setFixedHeight(TabRow::kControlHeight);

  auto* layout = new QHBoxLayout(this);
  layout->setContentsMargins(8, 0, 8, 0);
  layout->setSpacing(6);
  filter_icon_ = new QLabel(this);
  layout->addWidget(filter_icon_);
  filter_label_ = new QLabel(this);
  layout->addWidget(filter_label_, /*stretch=*/1);
  layout->addWidget(MakeDivider(this, Qt::Vertical, 14));
  sort_icon_ = new QLabel(this);
  layout->addWidget(sort_icon_);
  sort_label_ = new QLabel(this);
  SetTextStyle(sort_label_, text::kSubtle);
  layout->addWidget(sort_label_);
  chevron_ = new QLabel(this);
  layout->addWidget(chevron_);

  popover_ = BuildPopover();
  ApplyIcons();
  connect(theme::Notifier::Instance(), &theme::Notifier::Changed, this,
          &FilterSortPill::ApplyIcons);
}

FilterSortPill::~FilterSortPill() {
  delete popover_;
}  // parentless; see BuildPopover

Popover* FilterSortPill::BuildPopover() {
  // No parent: as the pill's child it would sit inside the tab row, whose
  // checked-button style would then override the sort rows'.
  auto* popover = new Popover();
  popover->setObjectName("filter_sort_popover");
  auto* layout = new QVBoxLayout(popover);
  layout->setContentsMargins(8, 8, 8, 8);
  layout->setSpacing(2);

  layout->addWidget(MakeGroupHeading(popover, "FILTER"));
  filters_ = new QListWidget(popover);
  filters_->setObjectName("filter_list");
  filters_->setFrameShape(QFrame::NoFrame);
  filters_->setSelectionMode(QAbstractItemView::SingleSelection);
  filters_->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
  for (const FilterEntry& entry : kFilters) {
    auto* item = new QListWidgetItem(filters_);
    item->setData(Qt::UserRole, QString(entry.key));
    auto* row = MakeFilterRow(entry.icon, entry.label, filters_);
    item->setSizeHint(row->sizeHint());
    filters_->setItemWidget(item, row);
  }
  filters_->setCurrentRow(0);
  connect(filters_, &QListWidget::currentRowChanged, this, [this] {
    RestyleFilterRows();
    UpdateSummary();
    emit FilterChanged();
  });
  // QListWidget's own sizeHint doesn't grow with its item count: fit
  // exactly the rows it has, rather than an arbitrary scrollable box.
  int filters_height = 2 * filters_->frameWidth();
  for (int row = 0; row < filters_->count(); ++row) filters_height += filters_->sizeHintForRow(row);
  filters_->setFixedHeight(filters_height);
  layout->addWidget(filters_);

  // Hidden mode applies on top of the filter, so it's a switch rather than a filter row.
  hidden_ = new NavRow("Hidden games", popover);
  hidden_->setCheckable(true);
  connect(hidden_, &QPushButton::clicked, this, [this] {
    hidden_->setChecked(!hidden_->isChecked());  // the mode's own change sets it
    popover_->hide();
    emit HiddenToggled();
  });
  layout->addWidget(hidden_);

  layout->addWidget(MakeDivider(popover, Qt::Horizontal));

  // Tags: pick any number; a game has to have all of them.
  tags_heading_ = new QWidget(popover);
  auto* tags_heading = new QHBoxLayout(tags_heading_);
  tags_heading->setContentsMargins(0, 0, 0, 0);
  tags_heading->addWidget(MakeGroupHeading(tags_heading_, "TAGS"), /*stretch=*/1);
  clear_tags_ = new QToolButton(tags_heading_);
  clear_tags_->setText("Clear");
  clear_tags_->setAutoRaise(true);
  // Its space stays, so the pills don't shift down under the pointer as the first is picked.
  KeepSpaceWhenHidden(clear_tags_);
  clear_tags_->hide();
  connect(clear_tags_, &QToolButton::clicked, this, [this] { SetPickedTags({}); });
  tags_heading->addWidget(clear_tags_);
  layout->addWidget(tags_heading_);
  tags_box_ = new QWidget(popover);
  auto* tags_grid = new QGridLayout(tags_box_);
  tags_grid->setContentsMargins(0, 2, 0, 6);
  tags_grid->setSpacing(6);
  tags_grid->setColumnStretch(0, 1);
  tags_grid->setColumnStretch(1, 1);
  layout->addWidget(tags_box_);
  tags_divider_ = MakeDivider(popover, Qt::Horizontal);
  layout->addWidget(tags_divider_);
  RebuildTags();

  auto* sort_heading_row = new QHBoxLayout();
  sort_heading_row->addWidget(MakeGroupHeading(popover, "SORT"), /*stretch=*/1);
  sort_direction_ = new QToolButton(popover);
  sort_direction_->setAutoRaise(true);
  connect(sort_direction_, &QToolButton::clicked, this, [this] {
    sort_descending_ = !sort_descending_;
    UpdateSummary();
    emit SortChanged();
  });
  sort_heading_row->addWidget(sort_direction_);
  layout->addLayout(sort_heading_row);

  // Full-width rows, same shape as the filter list above (and the sidebar's
  // own nav rows): a segmented row cramped "Last played"/"Playtime" down
  // to unreadable widths.
  auto* sort_group = new QButtonGroup(popover);
  for (const SortOption& option : SortOptions()) {
    auto* button = new NavRow(option.label, popover);
    button->setCheckable(true);
    button->setChecked(option.key == sort_key_);
    const std::string key = option.key;
    // One sort at a time, so picking it is the last step; the direction and tags stay open.
    connect(button, &QPushButton::clicked, this, [this, key] {
      sort_key_ = key;
      UpdateSummary();
      popover_->hide();
      emit SortChanged();
    });
    sort_group->addButton(button);
    sort_buttons_.append(button);
    layout->addWidget(button);
  }
  return popover;
}

QString FilterSortPill::FilterKey() const {
  const QListWidgetItem* item = filters_->currentItem();
  return item != nullptr ? item->data(Qt::UserRole).toString() : QString("all");
}

std::vector<std::pair<QString, QString>> FilterSortPill::Filters() {
  std::vector<std::pair<QString, QString>> filters;
  for (const FilterEntry& entry : kFilters) filters.emplace_back(entry.key, entry.label);
  return filters;
}

QStringList FilterSortPill::FilterKeys() const {
  QStringList keys;
  for (const FilterEntry& entry : kFilters) keys << entry.key;
  return keys;
}

int FilterSortPill::FilterRow(const QString& key) const {
  for (int row = 0; row < filters_->count(); ++row) {
    if (filters_->item(row)->data(Qt::UserRole).toString() == key) return row;
  }
  return -1;
}

void FilterSortPill::SetFilterRow(int row) {
  filters_->setCurrentRow(row);
}

void FilterSortPill::SetCount(const QString& key, int count) {
  const int row = FilterRow(key);
  if (row < 0) return;
  if (auto* label = filters_->itemWidget(filters_->item(row))->findChild<QLabel*>("count")) {
    label->setText(QString::number(count));
  }
}

void FilterSortPill::SetShowingHidden(bool showing, const QString& shortcut) {
  hidden_->setChecked(showing);
  hidden_->setToolTip(
      QString(showing ? "Leave hidden mode (%1)" : "Show only hidden games (%1)").arg(shortcut));
}

void FilterSortPill::SetFilterOffered(const QString& key, bool offered) {
  if (const int row = FilterRow(key); row >= 0) filters_->item(row)->setHidden(!offered);
}

void FilterSortPill::SetTags(const QList<TagCount>& tags) {
  tags_ = tags;
  RebuildTags();
}

void FilterSortPill::SetPickedTags(const QStringList& tags) {
  if (tags == picked_) return;
  picked_ = tags;
  RebuildTags();
  UpdateSummary();
  emit TagsChanged();
}

void FilterSortPill::RebuildTags() {
  QList<TagCount> shown = tags_;
  for (const QString& tag : picked_) {
    if (std::ranges::none_of(shown, [&](const TagCount& t) { return t.tag == tag; }))
      shown.append({tag, 0});
  }
  clear_tags_->setVisible(!picked_.isEmpty());
  // The same tags keep their toggles, and the keyboard's place among them.
  if (std::ranges::equal(shown, toggles_, {}, &TagCount::tag, &TagToggle::text)) {
    for (qsizetype i = 0; i < shown.size(); ++i) {
      toggles_[i]->SetCount(shown[i].count);
      toggles_[i]->setChecked(picked_.contains(shown[i].tag));
    }
    return;
  }
  toggles_.clear();
  auto* grid = static_cast<QGridLayout*>(tags_box_->layout());
  for (QWidget* old : tags_box_->findChildren<QWidget*>(Qt::FindDirectChildrenOnly)) {
    grid->removeWidget(old);
    old->deleteLater();
  }
  for (int i = 0; i < shown.size(); ++i) {
    const TagCount& tag = shown[i];
    auto* toggle = new TagToggle(tag, tags_box_);
    toggle->setChecked(picked_.contains(tag.tag));
    connect(toggle, &QAbstractButton::clicked, this, [this, name = tag.tag](bool on) {
      QStringList picked = picked_;
      if (on && !picked.contains(name)) picked.append(name);
      if (!on) picked.removeAll(name);
      SetPickedTags(picked);
    });
    toggles_.append(toggle);
    grid->addWidget(toggle, i / 2, i % 2);
  }
  const bool any = !shown.isEmpty();
  tags_heading_->setVisible(any);
  tags_box_->setVisible(any);
  tags_divider_->setVisible(any);
  if (popover_ != nullptr) popover_->adjustSize();
}

void FilterSortPill::ClearFilters() {
  SetFilterRow(0);
  SetPickedTags({});
}

void FilterSortPill::mousePressEvent(QMouseEvent* event) {
  if (event->button() == Qt::MiddleButton) return emit ClearClicked();
  if (event->button() != Qt::LeftButton) return QWidget::mousePressEvent(event);
  OpenPopover();
}

void FilterSortPill::keyPressEvent(QKeyEvent* event) {
  const int key = event->key();
  if (key != Qt::Key_Return && key != Qt::Key_Enter && key != Qt::Key_Space)
    return QWidget::keyPressEvent(event);
  OpenPopover();
}

void FilterSortPill::OpenPopover() {
  // Wide enough for two columns of whole tag names, up to a point; longer ones are cut short.
  constexpr int kMaxWidth = 360;
  int widest = 0;
  for (const QAbstractButton* toggle : tags_box_->findChildren<QAbstractButton*>()) {
    widest = qMax(widest, toggle->sizeHint().width());
  }
  const QMargins margins = popover_->layout()->contentsMargins();
  const int fits_tags = 2 * widest +
                        static_cast<QGridLayout*>(tags_box_->layout())->horizontalSpacing() +
                        margins.left() + margins.right();
  popover_->setFixedWidth(qMax(qMax(240, width()), qMin(fits_tags, kMaxWidth)));
  popover_->PopUpBelow(this, popup::Align::Start);
  // The filters take the arrow keys, however the popover was opened.
  filters_->setFocus(Qt::PopupFocusReason);
}

void FilterSortPill::UpdateSummary() {
  const int row = filters_->currentRow();
  QString filter = row >= 0 && row < static_cast<int>(std::size(kFilters))
                       ? QString(kFilters[row].label)
                       : QString("All games");
  // Picked tags show after the filter, so a narrowed library never reads as all of it.
  if (!picked_.isEmpty()) {
    filter += QString::fromUtf8(" \xc2\xb7 ") + picked_.mid(0, 2).join(", ");
    if (picked_.size() > 2) filter += QString(" +%1").arg(picked_.size() - 2);
  }
  filter_label_->setText(filter);

  QString sort_label = "Name";
  for (const SortOption& option : SortOptions()) {
    if (option.key == sort_key_) {
      sort_label = option.label;
      break;
    }
  }
  sort_label_->setText(QString("%1 %2").arg(sort_label, sort_descending_
                                                            ? QString::fromUtf8("\xe2\x86\x93")
                                                            : QString::fromUtf8("\xe2\x86\x91")));
  // The popover's own button shows the current direction too.
  sort_direction_->setArrowType(sort_descending_ ? Qt::DownArrow : Qt::UpArrow);
  sort_direction_->setToolTip(sort_descending_ ? "Descending. Click for ascending."
                                               : "Ascending. Click for descending.");
}

// setItemWidget bypasses QSS's ::item:selected, so the rows restyle by hand
// (icon included): on_accent when active, else muted.
void FilterSortPill::RestyleFilterRows() {
  for (int row = 0; row < filters_->count(); ++row) {
    QWidget* row_widget = filters_->itemWidget(filters_->item(row));
    const bool current = row == filters_->currentRow();
    const QColor color = current ? theme::Current().on_accent : theme::Current().text_muted;
    for (QLabel* label : row_widget->findChildren<QLabel*>()) {
      if (label->objectName() == "icon") {
        label->setPixmap(icons::For(kFilters[row].icon, color).pixmap(14, 14));
      } else {
        // Count included: on_accent for contrast against the accent
        // background, not left at its ordinary muted gray.
        theme::SetStyleSheet(label, current ? QString("color: %1;").arg(color.name()) : QString());
      }
    }
  }
}

void FilterSortPill::ApplyIcons() {
  const QColor muted = theme::Current().text_muted;
  filter_icon_->setPixmap(icons::For(icons::Glyph::Filter, muted).pixmap(14, 14));
  sort_icon_->setPixmap(icons::For(icons::Glyph::SortArrows, muted).pixmap(13, 13));
  chevron_->setPixmap(icons::For(icons::Glyph::ChevronDown, muted).pixmap(12, 12));
  RestyleFilterRows();
  UpdateSummary();
}

}  // namespace mira_gui
