#include "SettingsNav.h"

#include <QAction>
#include <QEvent>
#include <QFocusEvent>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPointer>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QStackedWidget>
#include <QTimer>
#include <QVBoxLayout>
#include <algorithm>

#include "../components/Card.h"
#include "../components/Metrics.h"
#include "../components/NavRow.h"
#include "../components/PageRows.h"
#include "../components/Scrolling.h"
#include "../components/SearchField.h"
#include "../components/SectionNav.h"
#include "../components/SettingRow.h"
#include "../components/SettingsPage.h"
#include "../components/Text.h"
#include "../theme/Theme.h"
#include "SettingsSearch.h"

namespace mira_gui {

QString CategoryNavGroup(const QString& category) {
  static const QList<std::pair<QString, QStringList>> kGroups = {
      {"Look and feel", {"Interface", "Big screen"}},
      {"Sources", {"Emulators", "Sources", "Downloads and installers"}},
      {"Game data", {"Saves", "Art and store info", "Application menu"}},
      {"Advanced", {"Scanning", "Advanced"}},
  };
  for (const auto& [group, categories] : kGroups)
    if (categories.contains(category)) return group;
  return "Games";
}

icons::Glyph CategoryGlyph(const QString& category) {
  using icons::Glyph;
  static const QHash<QString, Glyph> kGlyphs = {
      {"Interface", Glyph::Monitor},
      {"Big screen", Glyph::Gamepad},
      {"Shortcuts", Glyph::Keyboard},
      {"Library", Glyph::Folder},
      {"Launching", Glyph::PlayCircle},
      {"Runners", Glyph::Runner},
      {"Saves", Glyph::Save},
      {"Sources", Glyph::Layers},
      {"Emulators", Glyph::Chip},
      {"Art and store info", Glyph::Image},
      {"Downloads and installers", Glyph::Download},
      {"Scanning", Glyph::Refresh},
      {"Application menu", Glyph::Grid},
      {"Advanced", Glyph::Sliders},
  };
  return kGlyphs.value(category, Glyph::Settings);
}

namespace {

constexpr int kPagePadX = 32;
constexpr int kPagePadBottom = 22;
// Space above a page's title once scrolled to it.
constexpr int kTitleClearance = 14;

template <typename T>
T* AncestorOf(QWidget* widget) {
  for (QWidget* at = widget; at != nullptr; at = at->parentWidget()) {
    if (auto* match = qobject_cast<T*>(at)) return match;
  }
  return nullptr;
}

}  // namespace

SettingsNavWidget::SettingsNavWidget(QWidget* parent) : QWidget(parent) {
  auto* outer = new QHBoxLayout(this);
  outer->setContentsMargins(0, 0, 0, 0);
  outer->setSpacing(0);

  left_ = new QWidget(this);
  left_->setObjectName("settings_nav");
  left_->setAttribute(Qt::WA_StyledBackground);
  left_->setFixedWidth(236);
  // The sidebar's margins, so its rows and these sit in the same column; one more on the
  // right for the border, which beside the sidebar is the splitter's handle instead. The nav's
  // scroll area reaches the edge, its scroll bar in that margin, so the rows keep their width
  // (as wide as the search box) on a window short enough to scroll them.
  constexpr int kRight = 11;
  auto* column = new QVBoxLayout(left_);
  column->setContentsMargins(10, 10, 0, 10);
  column->setSpacing(10);
  left_layout_ = new QVBoxLayout();
  left_layout_->setContentsMargins(0, 0, kRight, 0);
  left_layout_->setSpacing(10);
  column->addLayout(left_layout_);

  search_ = new SearchField("Search settings…", left_);
  search_->setObjectName("settings_search");
  connect(search_, &QLineEdit::textChanged, this, [this] {
    ApplyFilter();
    sections_nav_->Stop();
    scroll_->verticalScrollBar()->setValue(0);
  });
  left_layout_->addWidget(search_);
  search_button_ = new QPushButton(left_);
  search_button_->setFlat(true);
  search_button_->setToolTip("Search settings");
  search_button_->setIcon(icons::For(icons::Glyph::Search, theme::Current().text_muted));
  search_button_->hide();
  connect(search_button_, &QPushButton::clicked, this, [this] {
    searching_in_rail_ = true;
    SetRail(false);
    search_->setFocus();
  });
  search_->installEventFilter(this);
  left_layout_->addWidget(search_button_);

  auto* scroll = new QScrollArea(left_);
  scroll->setWidgetResizable(true);
  scroll->setFrameShape(QFrame::NoFrame);
  scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
  nav_ = new QWidget(scroll);
  nav_layout_ = new QVBoxLayout(nav_);
  nav_layout_->setSpacing(2);  // the sidebar's row gap
  nav_layout_->addStretch(1);
  scroll->setWidget(nav_);
  column->addWidget(scroll, /*stretch=*/1);
  nav_layout_->setContentsMargins(0, 0, kRight, 0);
  outer->addWidget(left_);

  scroll_ = new QScrollArea(this);
  scroll_->setObjectName("settings_page");
  scroll_->setWidgetResizable(true);
  scroll_->setFrameShape(QFrame::NoFrame);
  scroll_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
  canvas_ = new QWidget(scroll_);
  canvas_->setObjectName("settings_canvas");
  sections_ = new PageRows(canvas_);
  sections_->setContentsMargins(kPagePadX, kTitleClearance, kPagePadX, kPagePadBottom);
  sections_->setSpacing(36);
  scroll_->setWidget(canvas_);
  SetUpScrolling(scroll_, this);  // the nav column and search box beside it page the settings too
  canvas_->installEventFilter(this);
  scroll_->viewport()->installEventFilter(this);
  connect(scroll_->verticalScrollBar(), &QScrollBar::valueChanged, this,
          &SettingsNavWidget::SyncToScroll);
  sections_nav_ = new SectionNav(scroll_, kTitleClearance, this);
  sections_nav_->SetHighlight(false);

  empty_state_ = new QLabel("No settings match your search", this);
  empty_state_->setAlignment(Qt::AlignCenter);
  SetTextStyle(empty_state_, text::kDetail);

  content_stack_ = new QStackedWidget(this);
  content_stack_->addWidget(scroll_);
  content_stack_->addWidget(empty_state_);
  outer->addWidget(content_stack_, /*stretch=*/1);

  connect(theme::Notifier::Instance(), &theme::Notifier::Changed, this,
          &SettingsNavWidget::RefreshIcons);
}

bool SettingsNavWidget::eventFilter(QObject* watched, QEvent* event) {
  // Back to the rail once the search is left empty; its own menu or another window isn't leaving.
  if (watched == search_ && event->type() == QEvent::FocusOut && searching_in_rail_) {
    const Qt::FocusReason reason = static_cast<QFocusEvent*>(event)->reason();
    if (reason != Qt::PopupFocusReason && reason != Qt::ActiveWindowFocusReason) {
      QTimer::singleShot(0, this, [this] {
        if (search_->hasFocus()) return;
        searching_in_rail_ = false;
        FitRail();
      });
    }
  }
  if (watched == scroll_->viewport() && event->type() == QEvent::Resize)
    sections_->SetViewHeight(scroll_->viewport()->height() - kTitleClearance);
  if ((watched == canvas_ || watched == scroll_->viewport()) && event->type() == QEvent::Resize)
    SyncToScroll();
  if (watched == canvas_ && event->type() == QEvent::Resize && held_row_ != nullptr) {
    QTimer::singleShot(0, this, [this] {
      if (held_row_ == nullptr) return;
      if (scroll_->verticalScrollBar()->value() == held_at_ && search_->text().isEmpty())
        HoldAtTop(held_row_);
      else
        held_row_ = nullptr;
    });
  }
  return QWidget::eventFilter(watched, event);
}

void SettingsNavWidget::RearrangePages() {
  for (const Category& category : categories_) category.page->Rearrange();
}

void SettingsNavWidget::SetBottomRoom(int height) {
  bottom_room_ = height;
  SyncToScroll();
}

void SettingsNavWidget::SyncToScroll() {
  const Category* last = nullptr;  // the page that ends lowest
  for (const Category& category : categories_) {
    if (category.page->isHidden()) continue;
    if (last == nullptr || category.page->geometry().bottom() > last->page->geometry().bottom())
      last = &category;
  }

  // Enough room under the last page for a jump to bring its title to the top.
  if (last != nullptr) {
    const int below_top = last->page->height() + kTitleClearance;
    const int bottom =
        std::max(kPagePadBottom + bottom_room_, scroll_->viewport()->height() - below_top);
    if (sections_->contentsMargins().bottom() != bottom) {
      sections_->setContentsMargins(kPagePadX, kTitleClearance, kPagePadX, bottom);
    }
  }

  sections_nav_->Sync();
}

void SettingsNavWidget::SetNavWidth(int width) {
  nav_width_ = width;
  if (!rail_) left_->setFixedWidth(width);
  FitRail();
}

void SettingsNavWidget::resizeEvent(QResizeEvent* event) {
  QWidget::resizeEvent(event);
  FitRail();
}

void SettingsNavWidget::FitRail() {
  const int needs = nav_width_ + 2 * kPagePadX + CardColumnMinWidth();
  // Never over a search, whose box would be out of sight while it still filters.
  SetRail(width() > 0 && width() < needs && !searching_in_rail_ && search_->text().isEmpty());
}

void SettingsNavWidget::SetRail(bool rail) {
  if (rail == rail_) return;
  rail_ = rail;
  constexpr int kRailWidth = 56;
  left_->setFixedWidth(rail ? kRailWidth : nav_width_);
  search_->setVisible(!rail);
  search_button_->setVisible(rail);
  if (header_widget_ != nullptr) {
    // The back arrow stays; the title beside it doesn't fit.
    for (QLabel* label : header_widget_->findChildren<QLabel*>()) label->setVisible(!rail);
  }
  for (const Category& category : categories_) FitToRail(category);
  if (!categories_.empty()) ApplyFilter();  // which headings show
}

void SettingsNavWidget::FitToRail(const Category& category) {
  const QString title = category.page->Title();
  category.button->setText(rail_ ? QString() : title);
  category.button->setToolTip(rail_ ? title : QString());
  category.count->setVisible(!rail_);
  if (category.group_heading != nullptr) category.group_heading->setVisible(!rail_);
}

void SettingsNavWidget::FocusSearch() {
  if (search_->isVisible())
    search_->setFocus(Qt::OtherFocusReason);
  else
    search_button_->setFocus(Qt::OtherFocusReason);  // the rail's
}

QWidget* SettingsNavWidget::ContentArea() const {
  return content_stack_;
}

SettingsPage* SettingsNavWidget::AddCategory(const QString& title, icons::Glyph glyph,
                                             const QString& nav_group) {
  if (nav_group != current_group_) {
    current_group_ = nav_group;
    current_heading_ = nullptr;
    if (!nav_group.isEmpty()) {
      current_heading_ = new QLabel(nav_group.toUpper(), nav_);
      SetTextStyle(current_heading_, text::kGroup);
      current_heading_->setContentsMargins(4, 12, 4, 3);
      nav_layout_->insertWidget(nav_layout_->count() - 1, current_heading_);
    }
  }

  auto* page = new SettingsPage(title, canvas_);
  // On every page, so a page reads the same reached by a click or a scroll.
  if (current_heading_ != nullptr) page->SetGroupHeading(current_group_);
  sections_->AddPage(page);

  auto* button = new NavRow(title, nav_);
  button->setCheckable(true);
  button->setCursor(Qt::PointingHandCursor);
  QLabel* count = button->Note();
  nav_layout_->insertWidget(nav_layout_->count() - 1, button);

  Category category;
  category.button = button;
  category.count = count;
  category.group_heading = current_heading_;
  category.page = page;
  category.glyph = glyph;
  categories_.push_back(category);
  FitToRail(category);
  sections_nav_->AddSection(button, page);
  connect(button, &QPushButton::toggled, this, [this] { RefreshIcons(); });
  RefreshIcons();
  return page;
}

void SettingsNavWidget::RefreshIcons() {
  const theme::Tokens& tokens = theme::Current();
  for (const Category& category : categories_) {
    const QColor color = category.button->isChecked() ? tokens.on_accent : tokens.text_muted;
    category.button->setIcon(icons::For(category.glyph, color));
    theme::SetStyleSheet(category.count, QString("color: %1;").arg(color.name()));
  }
}

void SettingsNavWidget::RegisterRow(QWidget* row_widget, const QString& searchable_text) {
  auto* page = AncestorOf<SettingsPage>(row_widget);
  const auto category = std::ranges::find(categories_, page, &Category::page);
  if (category == categories_.end()) return;  // not on one of these pages

  RowEntry row;
  row.row_widget = row_widget;
  row.card = AncestorOf<Card>(row_widget);
  row.expander = AncestorOf<ExpanderRow>(row_widget);
  row.search_text = settings_search::Normalize(searchable_text);
  row.category_index = static_cast<int>(category - categories_.begin());
  rows_.push_back(row);
  row_index_by_widget_.insert(row_widget, static_cast<int>(rows_.size()) - 1);
  if (row.expander != nullptr)
    connect(row.expander, &ExpanderRow::Opening, this, &SettingsNavWidget::ShowWhole,
            Qt::UniqueConnection);
  category->total_rows++;
  // A row rebuilt later (Card::ClearRows) leaves the search with it.
  connect(row_widget, &QObject::destroyed, this, [this, row_widget] { UnregisterRow(row_widget); });
}

void SettingsNavWidget::RehomeRows(Card* card) {
  const auto category =
      std::ranges::find(categories_, AncestorOf<SettingsPage>(card), &Category::page);
  if (category == categories_.end()) return;
  for (RowEntry& row : rows_) {
    if (row.card != card) continue;
    categories_[size_t(row.category_index)].total_rows--;
    row.category_index = static_cast<int>(category - categories_.begin());
    category->total_rows++;
  }
}

SettingsNavWidget::~SettingsNavWidget() {
  for (const RowEntry& row : rows_) disconnect(row.row_widget, nullptr, this, nullptr);
}

void SettingsNavWidget::UnregisterRow(QWidget* row_widget) {
  const auto it = row_index_by_widget_.constFind(row_widget);
  if (it == row_index_by_widget_.constEnd()) return;
  categories_[size_t(rows_[size_t(it.value())].category_index)].total_rows--;
  rows_.erase(rows_.begin() + it.value());
  row_index_by_widget_.clear();
  for (int i = 0; i < int(rows_.size()); ++i)
    row_index_by_widget_.insert(rows_[size_t(i)].row_widget, i);
}

void SettingsNavWidget::SetRowGateVisible(QWidget* row_widget, bool visible) {
  SetRowsGateVisible({{row_widget, visible}});
}

void SettingsNavWidget::SetRowsGateVisible(const QList<std::pair<QWidget*, bool>>& rows) {
  bool changed = false;
  for (const auto& [row_widget, visible] : rows) {
    const auto it = row_index_by_widget_.constFind(row_widget);
    if (it == row_index_by_widget_.constEnd()) continue;
    bool& gate = rows_[it.value()].gate_visible;
    changed = changed || gate != visible;
    gate = visible;
  }
  if (changed) ApplyFilter();  // once for the lot: it lays every row out again
}

void SettingsNavWidget::ApplyFilter() {
  const QString query = search_->text().trimmed();
  const bool searching = !query.isEmpty();
  std::vector<int> visible_count(categories_.size(), 0);
  QHash<Card*, int> card_visible;
  QHash<ExpanderRow*, int> expander_visible;

  for (const RowEntry& row : rows_) {
    const bool visible = row.gate_visible && settings_search::Matches(row.search_text, query);
    row.row_widget->setVisible(visible);
    if (row.card != nullptr) card_visible[row.card] += visible ? 1 : 0;
    if (row.expander != nullptr) expander_visible[row.expander] += visible ? 1 : 0;
    if (visible) visible_count[row.category_index]++;
  }

  // Likewise an expander row: searching opens one with a match.
  for (auto it = expander_visible.cbegin(); it != expander_visible.cend(); ++it) {
    ExpanderRow* expander = it.key();
    expander->setVisible(it.value() > 0);
    if (searching && it.value() > 0) {
      if (!closed_before_search_.contains(expander))
        closed_before_search_.insert(expander, !expander->Expanded());
      expander->SetExpanded(true);
    } else if (!searching && closed_before_search_.contains(expander)) {
      expander->SetExpanded(!closed_before_search_.take(expander));
    }
  }

  // A card shows while any of its rows does. Searching unfolds a folded card
  // with a match, and clearing the search folds it again.
  for (const Category& category : categories_) {
    for (Card* card : category.page->findChildren<Card*>()) {
      if (!card_visible.contains(card)) {
        card->setVisible(!searching);  // no searchable rows: only shown outside a search
        continue;
      }
      card->setVisible(card_visible.value(card) > 0);
      if (!card->Collapsible()) continue;
      if (searching && card_visible.value(card) > 0) {
        if (!folded_before_search_.contains(card))
          folded_before_search_.insert(card, !card->Expanded());
        card->SetExpanded(true);
      } else if (!searching && folded_before_search_.contains(card)) {
        card->SetExpanded(!folded_before_search_.take(card));
      }
    }
  }

  // A page with no match hides from the scroll and dims in the nav, with its
  // match count beside the rest. One the gate empties (nothing overridable) hides from both.
  bool any_visible = false;
  QHash<QLabel*, bool> heading_visible;
  for (size_t i = 0; i < categories_.size(); ++i) {
    const Category& category = categories_[i];
    const bool gated_out =
        category.total_rows > 0 && std::ranges::none_of(rows_, [&](const RowEntry& row) {
          return row.category_index == static_cast<int>(i) && row.gate_visible;
        });
    const bool show = category.total_rows == 0 ? !searching : visible_count[i] > 0;
    category.page->setVisible(show);
    category.button->setVisible(!gated_out);
    category.button->setEnabled(show);
    category.count->setText(searching && show && category.total_rows > 0
                                ? QString::number(visible_count[i])
                                : QString());
    if (category.group_heading != nullptr) heading_visible[category.group_heading] |= !gated_out;
    any_visible = any_visible || show;
  }
  for (auto it = heading_visible.cbegin(); it != heading_visible.cend(); ++it)
    it.key()->setVisible(it.value() && !rail_);

  content_stack_->setCurrentWidget(searching && !any_visible ? static_cast<QWidget*>(empty_state_)
                                                             : scroll_);
  canvas_->layout()->activate();
  SyncToScroll();
}

void SettingsNavWidget::ShowWhole(ExpanderRow* expander) {
  if (search_->text().isEmpty()) return;
  search_->clear();
  SettleLayout(canvas_);
  scroll_->verticalScrollBar()->setValue(expander->mapTo(canvas_, QPoint(0, 0)).y() -
                                         kTitleClearance);
}

void SettingsNavWidget::RevealRow(QWidget* row_widget, QWidget* focus) {
  const auto it = row_index_by_widget_.constFind(row_widget);
  if (it == row_index_by_widget_.constEnd()) return;
  const RowEntry& row = rows_[it.value()];

  if (!search_->text().isEmpty()) search_->clear();  // triggers ApplyFilter via textChanged

  if (row.card != nullptr && row.card->Collapsible()) row.card->SetExpanded(true);
  if (row.expander != nullptr && row.expander->OpensWindow()) {
    // Its row's window opens on it, over the page scrolled to the item.
    QTimer::singleShot(
        0, this,
        [this, expander = QPointer<ExpanderRow>(row.expander),
         row_widget = QPointer<QWidget>(row_widget), focus = QPointer<QWidget>(focus)] {
          if (expander == nullptr) return;
          SettleLayout(canvas_);
          const int top = expander->mapTo(canvas_, QPoint(0, 0)).y();
          scroll_->verticalScrollBar()->setValue(top - kTitleClearance);
          expander->OpenWindow(row_widget, focus);
        });
    return;
  }
  if (row.expander != nullptr) row.expander->SetExpanded(true);
  // After the unfolded card has its size, at the top: scrolling
  // only until it's in view leaves it at the bottom, under the rows above it.
  QTimer::singleShot(0, this, [this, row_widget = QPointer<QWidget>(row_widget)] {
    if (row_widget != nullptr) HoldAtTop(row_widget);
  });
}

void SettingsNavWidget::HoldAtTop(QWidget* row_widget) {
  SettleLayout(canvas_);
  scroll_->verticalScrollBar()->setValue(row_widget->mapTo(canvas_, QPoint(0, 0)).y() -
                                         kTitleClearance);
  held_row_ = row_widget;
  held_at_ = scroll_->verticalScrollBar()->value();
}

void SettingsNavWidget::RevealPage(SettingsPage* page) {
  if (!search_->text().isEmpty()) search_->clear();
  const auto it = std::ranges::find(categories_, page, &Category::page);
  if (it == categories_.end()) return;
  const int index = static_cast<int>(it - categories_.begin());
  QTimer::singleShot(0, this, [this, index] { sections_nav_->Select(index); });
}

void SettingsNavWidget::SetHeaderWidget(QWidget* widget) {
  if (header_widget_ != nullptr) {
    left_layout_->removeWidget(header_widget_);
    header_widget_->deleteLater();
  }
  header_widget_ = widget;
  left_layout_->insertWidget(0, widget);
}

std::vector<CategoryRows> GroupByCategory(const std::vector<std::string>& categories) {
  std::vector<CategoryRows> out;
  for (size_t i = 0; i < categories.size(); ++i) {
    const QString name =
        categories[i].empty() ? QString("General") : QString::fromStdString(categories[i]);
    auto it = std::ranges::find(out, name, &CategoryRows::name);
    if (it == out.end()) it = out.insert(out.end(), CategoryRows{name, {}});
    it->rows.push_back(i);
  }
  return out;
}

}  // namespace mira_gui
