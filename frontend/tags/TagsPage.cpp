#include "TagsPage.h"

#include <QDir>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QPainter>
#include <QPointer>
#include <QPushButton>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QStackedWidget>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>
#include <algorithm>
#include <cmath>
#include <memory>
#include <unordered_set>
#include <utility>

#include "../app/Notify.h"
#include "../client/EventHub.h"
#include "../client/Events.h"
#include "../client/JsonMapping.h"
#include "../client/api/Config.h"
#include "../client/api/Tags.h"
#include "../components/Button.h"
#include "../components/Card.h"
#include "../components/ChangeBar.h"
#include "../components/Format.h"
#include "../components/Labels.h"
#include "../components/MenuPlacement.h"
#include "../components/Metrics.h"
#include "../components/PageHeader.h"
#include "../components/SearchField.h"
#include "../components/SettingRow.h"
#include "../components/Switch.h"
#include "../library/ArtworkStore.h"
#include "../theme/Icons.h"
#include "../theme/Theme.h"
#include "TagPicker.h"

namespace mira_gui {
namespace {

// Steam was asked for missing tags this session. Not the page's: it's built anew on every open, and
// a new one mustn't ask again.
bool g_fetching_steam = false;

constexpr int kCountWidth = 64;

QString FoldersMove(int count) {
  return count == 1 ? QString("1 game folder moves") : QString("%1 game folders move").arg(count);
}

QLabel* CountLabel(QWidget* parent) {
  auto* count = new QLabel(parent);
  SetTextStyle(count, text::kSubtle);
  count->setFixedWidth(kCountWidth);
  count->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
  return count;
}

QToolButton* MoreButton(QWidget* parent) {
  auto* more = new QToolButton(parent);
  more->setAutoRaise(true);
  icons::Follow(more, icons::Glyph::More, &theme::Tokens::text_muted);
  return more;
}

QLabel* ColumnHeading(const QString& text, int width, Qt::Alignment align, QWidget* parent) {
  auto* heading = new QLabel(text.toUpper(), parent);
  SetTextStyle(heading, text::kGroup);
  heading->setFixedWidth(width);
  heading->setAlignment(align | Qt::AlignVCenter);
  return heading;
}

// Column headings over a card's rows, built as a row so they line up with the rows' controls.
SettingRow* HeadingsRow(QWidget* parent) {
  auto* row = new SettingRow(QString(), {}, parent);
  row->SetFlat();
  row->setFixedHeight(theme::TextPx(22));
  return row;
}

QString FolderName(const std::string& root) {
  return QDir(QString::fromStdString(root)).dirName();
}

// The same folder however a setting spells it: "~/Mira/Games", "/home/me/Mira/Games/".
bool SameFolder(const std::string& a, const std::string& b) {
  const auto expanded = [](const std::string& path) {
    return QDir::cleanPath(ExpandHome(QString::fromStdString(path)));
  };
  return expanded(a) == expanded(b);
}

std::vector<std::string> With(std::vector<std::string> list, const std::string& item, bool in) {
  std::erase_if(list, [&](const std::string& entry) { return SameTag(entry, item); });
  if (in) list.push_back(item);
  return list;
}

}  // namespace

// Rows in as many equal columns as fit, read across, with lines between them like a card's.
class RowColumns : public QWidget {
 public:
  explicit RowColumns(QWidget* parent) : QWidget(parent) {}

  // Takes `row`, or moves it, to `index` in the reading order. Relayout places it.
  void Place(QWidget* row, int index) {
    rows_.removeAll(row);
    if (row->parent() != this) row->setParent(this);
    rows_.insert(std::clamp(index, 0, static_cast<int>(rows_.size())), row);
  }
  void Remove(QWidget* row) {
    rows_.removeAll(row);
    delete row;
  }
  // After rows were placed, removed, shown or hidden.
  void Relayout() {
    updateGeometry();
    Lay();
    update();
  }

  bool hasHeightForWidth() const override { return true; }
  int heightForWidth(int width) const override {
    const int shown = static_cast<int>(Shown().size());
    const int columns = Columns(width);
    return (shown + columns - 1) / columns * RowHeight();
  }
  QSize sizeHint() const override {
    return {kMinColumn, heightForWidth(width() > 0 ? width() : kMinColumn)};
  }
  QSize minimumSizeHint() const override { return {kMinColumn, 0}; }

 protected:
  void resizeEvent(QResizeEvent* event) override {
    QWidget::resizeEvent(event);
    Lay();
  }
  void paintEvent(QPaintEvent*) override {
    const QList<QWidget*> shown = Shown();
    if (shown.isEmpty()) return;
    QPainter painter(this);
    QColor line = theme::Current().border;
    line.setAlpha(150);
    painter.setPen(line);
    const int columns = Columns(width());
    const int lines = (static_cast<int>(shown.size()) + columns - 1) / columns;
    for (int i = 1; i < lines; ++i)
      painter.drawLine(1, i * RowHeight(), width() - 2, i * RowHeight());
    for (int c = 1; c < columns && c < shown.size(); ++c) {
      const int x = shown[c]->x();
      painter.drawLine(x, 6, x, lines * RowHeight() - 6);
    }
  }

 private:
  static constexpr int kMinColumn = 250;

  QList<QWidget*> Shown() const {
    QList<QWidget*> shown;
    for (QWidget* row : rows_) {
      if (!row->isHidden()) shown.append(row);
    }
    return shown;
  }
  static int Columns(int width) { return std::max(1, width / kMinColumn); }
  int RowHeight() const {
    int height = 0;
    for (const QWidget* row : rows_) height = std::max(height, row->sizeHint().height());
    return height;
  }
  void Lay() {
    const QList<QWidget*> shown = Shown();
    const int columns = Columns(width());
    const int height = RowHeight();
    for (int i = 0; i < shown.size(); ++i) {
      const int column = i % columns;
      const int left = width() * column / columns;
      const int right = width() * (column + 1) / columns;
      shown[i]->setGeometry(left, i / columns * height, right - left, height);
    }
  }

  QList<QWidget*> rows_;
};

namespace {

// Where `games` sits between two games (the fewest listed until the one-game tags are shown) and
// `most`, from 0 to 1, on a log scale so the many small counts spread out.
double Share(std::size_t games, std::size_t most) {
  if (most <= 2) return 1.0;
  const double t =
      std::log(static_cast<double>(games) / 2) / std::log(static_cast<double>(most) / 2);
  return std::clamp(t, 0.0, 1.0);
}

// WCAG's contrast ratio between two opaque colors.
double Contrast(const QColor& a, const QColor& b) {
  const auto luminance = [](const QColor& color) {
    const auto channel = [](double c) {
      return c <= 0.03928 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4);
    };
    return 0.2126 * channel(color.redF()) + 0.7152 * channel(color.greenF()) +
           0.0722 * channel(color.blueF());
  };
  const double la = luminance(a);
  const double lb = luminance(b);
  return (std::max(la, lb) + 0.05) / (std::min(la, lb) + 0.05);
}

}  // namespace

// A Steam tag's count, in an accent pill that's stronger the more games have the tag.
class CountPill : public QWidget {
 public:
  explicit CountPill(QWidget* parent) : QWidget(parent) {}

  void Set(std::size_t games, std::size_t most) {
    games_ = games;
    most_ = most;
    setToolTip(Counted(games, "game"));
    updateGeometry();
    update();
  }

  QSize sizeHint() const override {
    const QFontMetrics metrics(Font());
    return {std::max(24, metrics.horizontalAdvance(QString::number(games_)) + 14),
            metrics.height() + 2};
  }

 protected:
  void paintEvent(QPaintEvent*) override {
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    const QRectF box = QRectF(rect()).adjusted(0, (height() - sizeHint().height()) / 2.0, 0,
                                               -(height() - sizeHint().height()) / 2.0);
    const theme::Tokens& t = theme::Current();
    // The accent mixed into the card's surface, opaque, so the text can be picked by its contrast.
    const double strength = 0.12 + 0.88 * Share(games_, most_);
    const auto mix = [&](int surface, int accent) {
      return static_cast<int>(std::lround(surface + (accent - surface) * strength));
    };
    const QColor fill(mix(t.surface.red(), t.accent.red()),
                      mix(t.surface.green(), t.accent.green()),
                      mix(t.surface.blue(), t.accent.blue()));
    painter.setPen(Qt::NoPen);
    painter.setBrush(fill);
    painter.drawRoundedRect(box, box.height() / 2, box.height() / 2);
    painter.setPen(Contrast(fill, t.on_accent) >= Contrast(fill, t.text) ? t.on_accent : t.text);
    painter.setFont(Font());
    painter.drawText(box, Qt::AlignCenter, QString::number(games_));
  }

 private:
  QFont Font() const {
    QFont small = font();
    small.setPointSizeF(small.pointSizeF() * 0.88);
    small.setBold(true);
    return small;
  }

  std::size_t games_ = 0;
  std::size_t most_ = 1;
};

// One of From Steam's rows; its plus button fills while the pointer is anywhere on it.
class SteamTagRow : public QWidget {
 public:
  explicit SteamTagRow(QWidget* parent) : QWidget(parent) { setAttribute(Qt::WA_Hover, true); }

 protected:
  void enterEvent(QEnterEvent* event) override {
    QWidget::enterEvent(event);
    update();
  }
  void leaveEvent(QEvent* event) override {
    QWidget::leaveEvent(event);
    update();
  }
};

namespace {

// A round plus, filled with the accent while its row is under the pointer.
class PlusButton : public QAbstractButton {
 public:
  explicit PlusButton(QWidget* parent) : QAbstractButton(parent) {
    setCursor(Qt::PointingHandCursor);
    setFixedSize(24, 24);
  }

 protected:
  void paintEvent(QPaintEvent*) override {
    const theme::Tokens& t = theme::Current();
    const bool lit =
        isDown() || (parentWidget() != nullptr && parentWidget()->underMouse()) || hasFocus();
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(lit ? t.accent : t.border);
    painter.setBrush(lit ? t.accent : t.surface);
    painter.drawEllipse(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5));
    QPen plus(lit ? t.on_accent : t.accent, 2, Qt::SolidLine, Qt::RoundCap);
    painter.setPen(plus);
    const QPointF c = QRectF(rect()).center();
    painter.drawLine(c + QPointF(-4.5, 0), c + QPointF(4.5, 0));
    painter.drawLine(c + QPointF(0, -4.5), c + QPointF(0, 4.5));
  }
};

// Esc in a field calls `cancel` instead of reaching the window's own Esc.
class EscapeCancels : public QObject {
 public:
  EscapeCancels(QObject* parent, std::function<void()> cancel)
      : QObject(parent), cancel_(std::move(cancel)) {}

 protected:
  bool eventFilter(QObject* watched, QEvent* event) override {
    if ((event->type() != QEvent::ShortcutOverride && event->type() != QEvent::KeyPress) ||
        static_cast<QKeyEvent*>(event)->key() != Qt::Key_Escape) {
      return QObject::eventFilter(watched, event);
    }
    event->accept();
    if (event->type() == QEvent::KeyPress) cancel_();
    return true;
  }

 private:
  std::function<void()> cancel_;
};

// Events after which the tags or their counts may say something else.
bool ChangesTags(const std::string& type) {
  return type == "games.updated" || type == "game.updated" || type == "game.added" ||
         type == "game.removed" || type == "games.removed" || type == "game.metadata_ready" ||
         type == "hidden.changed";
}

}  // namespace

TagsPage::TagsPage(ArtworkStore* artwork, QWidget* parent) : QWidget(parent), artwork_(artwork) {
  setObjectName("tags_page");
  auto* outer = new QVBoxLayout(this);
  outer->setContentsMargins(0, 0, 0, 0);
  stack_ = new QStackedWidget(this);
  outer->addWidget(stack_);

  overview_ = new QWidget(stack_);
  overview_->setObjectName("settings_canvas");
  auto* overview_layout = new QVBoxLayout(overview_);
  overview_layout->setContentsMargins(0, 0, 0, 0);
  overview_layout->setSpacing(0);
  overview_layout->addWidget(new PageHeader("Tags", overview_));
  grid_ = new QGridLayout();
  grid_->setSpacing(16);
  // The header's own bottom margin and this make the usual gap under a title.
  grid_->setContentsMargins(kPageStart, kTitleGap - 6, kTopBarEnd, 24);
  overview_layout->addLayout(grid_, /*stretch=*/1);

  const int more_width = std::unique_ptr<QToolButton>(MoreButton(nullptr))->sizeHint().width();

  mine_ = new Card("Your tags", overview_);
  auto* add = new Button("New tag", ButtonKind::Link, mine_);
  icons::Follow(add, icons::Glyph::Plus);
  connect(add, &QPushButton::clicked, this, [this] { OpenPicker(QString(), /*existing=*/false); });
  mine_->AddHeaderWidget(add);
  mine_->SetScrollable();
  auto* mine_headings = HeadingsRow(mine_);
  mine_headings->AddControl(ColumnHeading("Games", kCountWidth, Qt::AlignRight, mine_headings));
  auto* folder_heading = ColumnHeading("Folder", 0, Qt::AlignHCenter, mine_headings);
  folder_heading->ensurePolished();  // its style's font, letter spacing included, sets its width
  folder_heading->setMinimumWidth(0);
  folder_width_ = std::max(folder_heading->sizeHint().width(), Switch().sizeHint().width()) + 4;
  folder_heading->setFixedWidth(folder_width_);
  mine_headings->AddControl(folder_heading);
  auto* more_space = new QWidget(mine_headings);
  more_space->setFixedWidth(more_width);
  mine_headings->AddControl(more_space);
  mine_->SetPinnedRow(mine_headings);
  // Over no tags they head nothing; their room stays, so the first tag doesn't move the card.
  KeepSpaceWhenHidden(mine_headings);
  mine_headings_ = mine_headings;
  mine_note_ = NoteRow("No tags yet. Add one from Steam's, or a new one.", mine_);
  mine_->AddRow(mine_note_);
  connect(mine_, &Card::RowsReordered, this, &TagsPage::FoldersReordered);

  settings_card_ = new Card("Tag settings", overview_);

  left_ = new QWidget(overview_);
  auto* left_layout = new QVBoxLayout(left_);
  left_layout->setContentsMargins(0, 0, 0, 0);
  left_layout->setSpacing(grid_->spacing());
  // The settings at the bottom, Your tags all the height above them, scrolling past it.
  left_layout->addWidget(mine_, /*stretch=*/1);
  left_layout->addWidget(settings_card_);

  steam_ = new Card("From Steam", overview_);
  steam_search_ = new SearchField("Find a tag", steam_);
  steam_search_->setFixedWidth(180);
  connect(steam_search_, &QLineEdit::textChanged, this, &TagsPage::FilterSteam);
  steam_->AddHeaderWidget(steam_search_);
  steam_->SetScrollable();
  steam_note_ = NoteRow(QString(), steam_);
  steam_->AddRow(steam_note_);
  steam_columns_ = new RowColumns(steam_);
  steam_->AddRow(steam_columns_);
  steam_rare_row_ = new SettingRow(QString(), {}, steam_);
  steam_rare_ = new Button(QString(), ButtonKind::Link, steam_rare_row_);
  connect(steam_rare_, &QPushButton::clicked, this, [this] {
    show_rare_steam_ = !show_rare_steam_;
    FilterSteam();
  });
  steam_rare_row_->Label()->hide();
  steam_rare_row_->SetLeading(steam_rare_);
  steam_->AddRow(steam_rare_row_);
  Arrange();

  stack_->addWidget(overview_);
  picker_ = new TagPicker(artwork_, stack_);
  stack_->addWidget(picker_);
  connect(picker_, &TagPicker::Closed, this, [this] {
    stack_->setCurrentWidget(overview_);
    picker_->Clear();
    emit PickerToggled();
    Refresh();
  });
  connect(picker_, &TagPicker::Applied, this, &TagsPage::GamesChanged);
  connect(picker_, &TagPicker::ZoomRequested, this, &TagsPage::ZoomRequested);

  bar_ = new ChangeBar(overview_);
  connect(bar_, &ChangeBar::DiscardClicked, this, [this] {
    ++asked_;
    bar_->SetText(QString());
    Sync();  // the switch or row that asked goes back
  });
  connect(bar_, &ChangeBar::SaveClicked, this, [this] {
    bar_->SetText(QString());
    if (auto apply = std::exchange(bar_apply_, nullptr)) apply();
  });

  refresh_timer_ = new QTimer(this);
  refresh_timer_->setSingleShot(true);
  refresh_timer_->setInterval(300);
  connect(refresh_timer_, &QTimer::timeout, this, &TagsPage::Refresh);
  connect(EventHub::Instance(), &EventHub::Received, this,
          [this](const std::string& type, const std::string& data, bool live) {
            const bool tag_settings =
                type == "config.changed" && events::ChangedAmong(data, [](const std::string& key) {
                  return key.starts_with("tags.") || key == "library_folders" ||
                         key == "metadata.steam_by_name";
                });
            if (!live) return;
            if (tag_settings) settings_stale_ = true;
            if (ChangesTags(type) || tag_settings) RefreshSoon();
          });
  Refresh();
}

TagsPage::~TagsPage() {
  // A reply dropped with the page would leave the flag set.
  if (fetching_steam_) g_fetching_steam = false;
}

void TagsPage::SetGames(const std::vector<GameSummary>& games) {
  games_ = games;
  hidden_ids_.clear();
  for (const GameSummary& game : games_) {
    if (IsHidden(game)) hidden_ids_.insert(game.id);
  }
  RecountSoon();  // a game hidden or shown changes the counts
}

bool TagsPage::Settled() const {
  // Not while asking or picking: rows changed under the question would lose what it's about.
  return stack_->currentWidget() == overview_ && bar_->isHidden();
}

bool TagsPage::Recounts() const {
  return tags_loaded_ && Settled();
}

void TagsPage::RecountSoon() {
  if (Recounts()) Sync();
}

std::size_t TagsPage::ShownCount(const std::vector<std::string>& ids) const {
  return std::ranges::count_if(
      ids, [&](const std::string& id) { return hidden_ids_.contains(id) == showing_hidden_; });
}

void TagsPage::SetTileWidth(int width) {
  picker_->SetTileWidth(width);
}

TileRow TagsPage::Row() const {
  return PickerOpen() ? picker_->Row() : TileRow{};
}

bool TagsPage::PickerOpen() const {
  return stack_->currentWidget() == picker_;
}

void TagsPage::ClosePicker() {
  if (PickerOpen()) emit picker_->Closed();
}

void TagsPage::SetShowingHidden(bool showing) {
  showing_hidden_ = showing;
  picker_->SetShowingHidden(showing);
  // Every Steam row goes when the next SetGames builds the new mode's: the restyle in between
  // repolishes a row for about 8 times what building it costs.
  if (!Recounts()) return;
  for (const auto& [name, entry] : steam_rows_) steam_columns_->Remove(entry.row);
  steam_rows_.clear();
}

void TagsPage::Leave() {
  if (end_rename_) end_rename_();
  if (PickerOpen()) emit picker_->Closed();
  emit bar_->DiscardClicked();  // also drops a question whose preview hasn't answered yet
}

void TagsPage::resizeEvent(QResizeEvent* event) {
  QWidget::resizeEvent(event);
  Arrange();
}

void TagsPage::Arrange() {
  // Below this the Steam list is better under the other cards than squeezed beside them.
  constexpr int kTwoColumnWidth = 1000;
  const bool wide = width() >= kTwoColumnWidth;
  grid_->removeWidget(left_);
  grid_->removeWidget(steam_);
  for (int i = 0; i < 2; ++i) {
    grid_->setRowStretch(i, 0);
    grid_->setColumnStretch(i, 0);
  }
  grid_->addWidget(left_, 0, 0);
  if (wide) {
    grid_->addWidget(steam_, 0, 1);
    grid_->setColumnStretch(1, 1);
    grid_->setRowStretch(0, 1);
  } else {
    grid_->addWidget(steam_, 1, 0);
    grid_->setColumnStretch(0, 1);
    grid_->setRowStretch(1, 1);
  }
  FitLeft();
}

void TagsPage::FitLeft() {
  // A little wider than the widest row needs, so the switches keep some room from the names.
  constexpr int kSpare = 48;
  const bool wide = grid_->itemAtPosition(0, 1) != nullptr;
  const int needed =
      std::max(mine_->sizeHint().width(), settings_card_->sizeHint().width()) + kSpare;
  left_->setMinimumWidth(wide ? needed : 0);
  left_->setMaximumWidth(wide ? needed : QWIDGETSIZE_MAX);
  // Never so short that only a few rows show, as when the page stacks under 1000 px.
  const QScrollArea* scroll = mine_->Scroll();
  const int rows_height = mine_->sizeHint().height() - scroll->sizeHint().height() +
                          scroll->widget()->sizeHint().height();
  mine_->setMinimumHeight(std::min(rows_height, 240));
}

void TagsPage::RefreshSoon() {
  if (Settled()) refresh_timer_->start();
}

void TagsPage::Refresh() {
  const auto serial = refresh_serial_.Next();
  api::GetTagsAsync(this, [this, serial](TagsResult result) {
    if (!serial.Current()) return;  // a newer refresh is in flight
    if (!result.ok) return Failed("Could not list the tags", result.error);
    tags_ = std::move(result);
    tags_loaded_ = true;
    Sync();
    // Games fetched before Steam tags were get them now, once a session.
    if (tags_.steam_missing > 0 && settings_loaded_ && settings_.steam && !g_fetching_steam) {
      g_fetching_steam = true;
      fetching_steam_ = true;
      SyncSteam();
      api::FetchSteamTagsAsync(this, [this](SteamTagsFetchResult fetched) {
        fetching_steam_ = false;
        if (!fetched.ok) {
          g_fetching_steam = false;  // asked again on the next refresh
          return Failed("Could not get tags from Steam", fetched.error);
        }
        Refresh();
      });
    }
  });
  // The settings only when they changed: a game's edit changes the tags, not them.
  if (settings_loaded_ && !settings_stale_) return;
  settings_stale_ = false;
  const auto settings_serial = settings_serial_.Next();
  api::GetConfigAsync(this, [this, settings_serial](ConfigResult result) {
    if (!settings_serial.Current()) return;  // a newer one is on its way
    if (!result.ok) {
      settings_stale_ = true;
      return Failed("Could not read the tag settings", result.error);
    }
    const auto value = [&](const char* key) {
      const auto found = result.values.find(key);
      return found != result.values.end() ? found->second : std::string();
    };
    settings_.roots = mapping::ParseListText(value("library_folders"));
    settings_.sorted_roots = mapping::ParseListText(value("tags.sorted_roots"));
    settings_.folders = mapping::ParseListText(value("tags.folders"));
    settings_.steam = value("tags.steam") != "false";
    settings_.steam_new_games = value("tags.steam_new_games") != "false";
    settings_.steam_by_name = value("metadata.steam_by_name") != "false";
    const bool first = !std::exchange(settings_loaded_, true);
    Sync();
    if (first && tags_loaded_ && tags_.steam_missing > 0) Refresh();  // asks Steam if it's on
  });
}

void TagsPage::Sync() {
  if (!tags_loaded_ || !settings_loaded_) return;
  SyncMine();
  SyncSteam();
  SyncSettings();
  if (!std::exchange(ready_, true)) emit Ready();
}

const TagSummary* TagsPage::Mine(const std::string& name) const {
  const auto found =
      std::ranges::find_if(tags_.tags, [&](const TagSummary& t) { return t.name == name; });
  return found != tags_.tags.end() ? &*found : nullptr;
}

TagsPage::MineRow& TagsPage::MineRowFor(const std::string& name) {
  if (auto found = mine_rows_.find(name); found != mine_rows_.end()) return found->second;
  MineRow& entry = mine_rows_[name];
  const QString label = QString::fromStdString(name);
  entry.row = new SettingRow(label, {}, mine_);
  entry.row->SetGripShown(false);
  entry.row->Grip()->setToolTip(
      "A game with several folder tags goes in the one listed first. Drag to reorder, or press "
      "Alt+Up or "
      "Alt+Down");
  // In every row, shown or not while any tag is a folder, so the names line up.
  entry.icon = new QLabel(entry.row);
  icons::Follow(entry.icon, icons::Glyph::Folder, 14, &theme::Tokens::accent);
  entry.icon->setFixedSize(16, 16);
  entry.icon->setToolTip("A folder tag");
  entry.row->SetLeading(entry.icon);
  entry.count = CountLabel(entry.row);
  entry.row->AddControl(entry.count);
  // Centered in a column as wide as its heading.
  auto* folder_column = new QWidget(entry.row);
  folder_column->setFixedWidth(folder_width_);
  auto* folder_layout = new QHBoxLayout(folder_column);
  folder_layout->setContentsMargins(0, 0, 0, 0);
  entry.folder = new Switch(folder_column);
  entry.folder->setToolTip("A folder for it in each library folder sorted by tag");
  entry.folder->setAccessibleName(QString("%1 is a folder").arg(label));
  connect(entry.folder, &Switch::clicked, this, [this, name](bool on) { SetFolder(name, on); });
  folder_layout->addWidget(entry.folder, 0, Qt::AlignCenter);
  entry.row->AddControl(folder_column);
  auto* more = MoreButton(entry.row);
  more->setToolTip(QString("More for %1").arg(label));
  connect(more, &QToolButton::clicked, this, [this, name, more] { ShowMenu(name, more); });
  entry.row->AddControl(more);
  mine_->AddRow(entry.row);
  return entry;
}

void TagsPage::SyncMine() {
  // Folder tags first, in the order that picks a game's folder, then the rest, most games first.
  std::vector<const TagSummary*> order;
  for (const std::string& folder : settings_.folders) {
    const auto found = std::ranges::find_if(
        tags_.tags, [&](const TagSummary& t) { return SameTag(t.name, folder); });
    if (found != tags_.tags.end() && !std::ranges::contains(order, &*found))
      order.push_back(&*found);
  }
  for (const TagSummary& tag : tags_.tags) {
    if (!std::ranges::contains(order, &tag)) order.push_back(&tag);
  }

  for (auto it = mine_rows_.begin(); it != mine_rows_.end();) {
    if (Mine(it->first) == nullptr) {
      mine_->RemoveRow(it->second.row);
      it = mine_rows_.erase(it);
    } else {
      ++it;
    }
  }
  mine_note_->setVisible(order.empty());
  mine_headings_->setVisible(!order.empty());
  mine_->MoveRow(mine_note_, 0);
  // With no folder tag, no row leaves room for a grip and folder icon.
  const bool any_folder = std::ranges::any_of(order, [&](const TagSummary* tag) {
    return std::ranges::any_of(settings_.folders,
                               [&](const std::string& f) { return SameTag(f, tag->name); });
  });
  for (std::size_t i = 0; i < order.size(); ++i) {
    const TagSummary& tag = *order[i];
    MineRow& entry = MineRowFor(tag.name);
    const bool folder = std::ranges::any_of(
        settings_.folders, [&](const std::string& f) { return SameTag(f, tag.name); });
    entry.row->SetGripShown(folder);
    KeepSpaceWhenHidden(entry.row->Grip(), any_folder);
    KeepSpaceWhenHidden(entry.icon, any_folder);
    entry.icon->setVisible(folder);
    entry.count->setText(QString::number(ShownCount(tag.ids)));
    entry.count->setToolTip(Counted(ShownCount(tag.ids), "game"));
    const QSignalBlocker block(entry.folder);
    entry.folder->setChecked(folder);
    mine_->MoveRow(entry.row, static_cast<int>(i) + 1);
  }
  // Once the layout has shown the new rows, which it does on the next pass of the event loop.
  QTimer::singleShot(0, this, &TagsPage::FitLeft);
}

TagsPage::SteamRow& TagsPage::SteamRowFor(const std::string& name) {
  if (auto found = steam_rows_.find(name); found != steam_rows_.end()) return found->second;
  SteamRow& entry = steam_rows_[name];
  const QString label = QString::fromStdString(name);
  // A SettingRow's shape, but a long name shrinks with an ellipsis to fit its column.
  entry.row = new SteamTagRow(steam_columns_);
  auto* line = new QHBoxLayout(entry.row);
  line->setContentsMargins(24, 8, 14, 8);
  line->setSpacing(8);
  auto* name_label = new ElidedLabel(label, entry.row);
  name_label->setMinimumHeight(30);
  line->addWidget(name_label, /*stretch=*/1);
  entry.count = new CountPill(entry.row);
  line->addWidget(entry.count);
  auto* add = new PlusButton(entry.row);
  add->setToolTip(QString("Choose the games to tag %1").arg(label));
  add->setAccessibleName(QString("Add %1").arg(label));
  connect(add, &QAbstractButton::clicked, this,
          [this, label] { OpenPicker(label, /*existing=*/false); });
  line->addWidget(add);
  return entry;
}

void TagsPage::SyncSteam() {
  const auto listed = [this](const std::string& name) {
    return std::ranges::any_of(tags_.steam,
                               [&](const SteamTagSuggestion& t) { return t.name == name; });
  };
  for (auto it = steam_rows_.begin(); it != steam_rows_.end();) {
    if (!settings_.steam || !listed(it->first)) {
      steam_columns_->Remove(it->second.row);
      it = steam_rows_.erase(it);
    } else {
      ++it;
    }
  }
  steam_most_ = 1;
  for (const SteamTagSuggestion& tag : tags_.steam)
    steam_most_ = std::max(steam_most_, ShownCount(tag.ids));
  FilterSteam();
}

void TagsPage::FilterSteam() {
  const QString search = steam_search_->text().trimmed();
  int shown = 0;
  int rare = 0;
  int place = 0;
  static const std::vector<SteamTagSuggestion> kNone;
  for (const SteamTagSuggestion& tag : settings_.steam ? tags_.steam : kNone) {
    const std::size_t games = ShownCount(tag.ids);
    // On no game shown in this mode (only hidden games', outside hidden mode): not listed at all.
    const bool is_rare = games == 1;
    rare += is_rare;
    const bool show = games > 0 && (search.isEmpty() ? !is_rare || show_rare_steam_
                                                     : QString::fromStdString(tag.name).contains(
                                                           search, Qt::CaseInsensitive));
    shown += show;
    // Only shown rows exist: most of Steam's tags are on one game and stay hidden, and a restyle
    // would polish every row there is.
    if (!show) {
      if (const auto built = steam_rows_.find(tag.name); built != steam_rows_.end()) {
        steam_columns_->Remove(built->second.row);
        steam_rows_.erase(built);
      }
      continue;
    }
    SteamRow& entry = SteamRowFor(tag.name);
    entry.count->Set(games, steam_most_);
    steam_columns_->Place(entry.row, place++);
    entry.row->show();
  }
  // Tags on one game are most of Steam's and say little about a library; search still finds them.
  steam_rare_row_->setVisible(search.isEmpty() && rare > 0);
  steam_rare_->setText(show_rare_steam_ ? QString("Hide the %1 on one game each").arg(rare)
                                        : QString("Show %1 more on one game each").arg(rare));
  QString note;
  if (!settings_.steam) {
    note = "Getting tags from Steam is off (Tag settings)";
  } else if (g_fetching_steam && tags_.steam_missing > 0) {
    note = "Getting tags from Steam…";
  } else if (shown == 0 && rare == 0) {
    note = search.isEmpty() ? QString("No Steam tags on your games yet")
                            : QString("No Steam tag matches");
  } else if (shown == 0 && !search.isEmpty()) {
    note = "No Steam tag matches";
  }
  steam_note_->Label()->setText(note);
  steam_note_->setVisible(!note.isEmpty());
  steam_columns_->Relayout();
}

void TagsPage::SyncSettings() {
  // Rebuilt only when the library folders change; otherwise the switches follow in place.
  if (settings_roots_ != settings_.roots || setting_switches_.empty()) {
    settings_roots_ = settings_.roots;
    settings_card_->ClearRows();
    setting_switches_.clear();
    const auto add = [this](const std::string& key, const QString& label, const QString& doc,
                            std::function<void(bool)> changed) {
      auto* row = new SettingRow(label, doc, settings_card_);
      auto* toggle = new Switch(row);
      connect(toggle, &Switch::clicked, this, std::move(changed));
      row->AddControl(toggle);
      settings_card_->AddRow(row);
      setting_switches_[key] = toggle;
    };
    for (const std::string& root : settings_.roots) {
      add("sort:" + root, QString("Sort %1 into folders by tag").arg(FolderName(root)),
          "Moves each game's folder into the folder of its folder tag, and hidden games into "
          ".hidden. Moving "
          "a game's folder by hand changes its tags to match.",
          [this, root](bool on) { SetSorted(root, on); });
    }
    add("tags.steam", "Get tags from Steam",
        "Fetch each game's Steam tags with its other store info, to suggest them here. They're "
        "never added to "
        "a game on their own.",
        [this](bool on) { PatchSetting("tags.steam", "a boolean", on ? "true" : "false"); });
    add("tags.steam_new_games", "Tag new games (tag source: Steam)",
        "When a game is added, it gets each of your tags that it has on Steam. Steam tags you "
        "haven't added yourself are never added, and existing games are not retagged.",
        [this](bool on) {
          PatchSetting("tags.steam_new_games", "a boolean", on ? "true" : "false");
        });
    add("metadata.steam_by_name", "Match other games to Steam by name",
        "Also get Steam tags, reviews and a ProtonDB rating for a game from another source from "
        "the Steam game of its name. This sends the game's name to Steam's public search.",
        [this](bool on) {
          PatchSetting("metadata.steam_by_name", "a boolean", on ? "true" : "false");
        });
  }
  const auto set = [this](const std::string& key, bool on) {
    Switch* toggle = setting_switches_.at(key);
    const QSignalBlocker block(toggle);
    toggle->setChecked(on);
  };
  for (const std::string& root : settings_.roots) {
    set("sort:" + root, std::ranges::any_of(settings_.sorted_roots, [&](const std::string& r) {
          return SameFolder(r, root);
        }));
  }
  set("tags.steam", settings_.steam);
  set("tags.steam_new_games", settings_.steam_new_games);
  // Only does anything while Steam's tags are fetched.
  setting_switches_.at("tags.steam_new_games")->parentWidget()->setEnabled(settings_.steam);
  set("metadata.steam_by_name", settings_.steam_by_name);
  QTimer::singleShot(0, this, &TagsPage::FitLeft);
}

void TagsPage::OpenPicker(const QString& name, bool existing) {
  std::vector<TagPicker::Section> sections;
  bool folder = false;
  if (existing) {
    const TagSummary* tag = Mine(name.toStdString());
    if (tag == nullptr) return;
    folder = tag->folder;
    std::vector<std::string> steam_only;
    for (const std::string& id : tag->steam_ids) {
      if (!std::ranges::contains(tag->ids, id)) steam_only.push_back(id);
    }
    sections.push_back({QString("Tagged %1").arg(name), tag->ids, true});
    sections.push_back({QString("Steam also tags these %1").arg(name), steam_only, false});
  } else if (!name.isEmpty()) {
    const auto tag = std::ranges::find_if(
        tags_.steam, [&](const SteamTagSuggestion& t) { return t.name == name.toStdString(); });
    if (tag != tags_.steam.end())
      sections.push_back({QString("Tagged %1 on Steam").arg(name), tag->ids, true});
  }
  picker_->Open(name, existing, std::move(sections), games_, folder, tags_.tags);
  // An open or pending folder question would save the tag's games from before the picker.
  emit bar_->DiscardClicked();
  stack_->setCurrentWidget(picker_);
  emit PickerToggled();
}

void TagsPage::ShowMenu(const std::string& name, QWidget* anchor) {
  const TagSummary* tag = Mine(name);
  if (tag == nullptr) return;
  auto* menu = new QMenu(this);
  const QString label = QString::fromStdString(name);
  menu->addAction("Choose games…", this, [this, label] { OpenPicker(label, /*existing=*/true); });
  // Once the menu has closed and handed focus back, or the edit would lose it at once and end.
  menu->addAction("Rename…", this, [this, name] {
    QTimer::singleShot(0, this, [this, name] { StartRename(name); });
  });
  menu->addSeparator();
  menu->addAction("Remove from every game…", this, [this, name, label, count = tag->ids.size()] {
    ++asked_;
    bar_apply_ = [this, name] {
      api::RemoveTagAsync(this, name, [this, write = ++writes_](PatchGamesResult result) {
        if (!result.ok) return Failed("Could not remove that tag", result.error);
        Apply(write, result.games);
        Refresh();
      });
    };
    bar_->SetText(QString("Remove %1 from %2?").arg(label, Counted(count, "game")), "Remove",
                  "Cancel", /*destructive=*/true);
  });
  PopupInWindow(menu, anchor->mapToGlobal(QPoint(0, anchor->height())));
}

void TagsPage::StartRename(const std::string& name) {
  // In place of its row's name: Enter renames, Esc or leaving it keeps the old name.
  const auto found = mine_rows_.find(name);
  if (found == mine_rows_.end()) return;
  // One rename at a time: a menu takes focus without ending the last one's edit.
  if (end_rename_) end_rename_();
  SettingRow* row = found->second.row;
  auto* edit = new QLineEdit(QString::fromStdString(name), row);
  // As wide as the room between the name and the count, so the row's controls stay in the card.
  const int room = found->second.count->x() - row->Label()->x() - 12;
  edit->setFixedWidth(std::clamp(room, 80, 260));
  row->Label()->hide();
  row->SetLeading(edit);
  // Ends the edit at once; what follows (asking, the request) never touches the row, which a
  // refresh may replace meanwhile, so this checks both are still there.
  const auto finish = [row = QPointer<SettingRow>(row), edit = QPointer<QLineEdit>(edit)] {
    if (edit == nullptr || edit->isHidden()) return;
    edit->hide();
    edit->deleteLater();
    if (row != nullptr) row->Label()->show();
  };
  end_rename_ = finish;
  edit->installEventFilter(new EscapeCancels(edit, finish));
  // After the menu that asked closes, which hands focus back to where it was.
  QTimer::singleShot(0, edit, [edit] {
    edit->setFocus();
    edit->selectAll();
  });
  connect(edit, &QLineEdit::returnPressed, this, [this, name, edit, finish] {
    const std::string to = edit->text().trimmed().toStdString();
    finish();
    if (!to.empty() && to != name) Rename(name, to);
  });
  connect(edit, &QLineEdit::editingFinished, this, [edit, finish] {
    if (!edit->hasFocus()) finish();
  });
}

void TagsPage::Rename(const std::string& from, const std::string& to) {
  // Into a tag the library already has (not just a new spelling of this one): a merge, for good.
  const auto existing = std::ranges::find_if(tags_.tags, [&](const TagSummary& t) {
    return SameTag(t.name, to) && !SameTag(t.name, from);
  });
  const bool merge = existing != tags_.tags.end();
  const auto renamed = [&](std::vector<std::string> list) {
    for (std::string& tag : list) {
      if (SameTag(tag, from)) tag = to;
    }
    std::vector<std::string> unique;
    for (const std::string& tag : list) {
      if (std::ranges::none_of(unique, [&](const std::string& u) { return SameTag(u, tag); }))
        unique.push_back(tag);
    }
    return unique;
  };
  std::optional<std::vector<std::string>> folders;
  if (std::ranges::any_of(settings_.folders,
                          [&](const std::string& f) { return SameTag(f, from); }))
    folders = renamed(settings_.folders);
  // The games with it, as the rename leaves them, so the preview counts their folders' moves.
  std::map<std::string, std::vector<std::string>> after;
  if (const TagSummary* tag = Mine(from)) {
    for (const std::string& id : tag->ids) {
      const auto game = std::ranges::find(games_, id, &GameSummary::id);
      if (game != games_.end()) after[id] = renamed(game->tags);
    }
  }
  const QString from_label = QString::fromStdString(from);
  const QString to_label =
      merge ? QString::fromStdString(existing->name) : QString::fromStdString(to);
  AskThenApply(
      folders, std::nullopt,
      [merge, from_label, to_label](int moving) {
        const QString moves = moving > 0 ? QString(" %1.").arg(FoldersMove(moving)) : QString();
        return merge ? QString("Merge %1 into %2? This can't be undone.%3")
                           .arg(from_label, to_label, moves)
                     : QString("Rename %1 to %2?%3").arg(from_label, to_label, moves);
      },
      merge ? "Merge" : "Rename",
      [this, from, to] {
        api::RenameTagAsync(this, from, to, [this, write = ++writes_](PatchGamesResult result) {
          if (!result.ok) return Failed("Could not rename that tag", result.error);
          Apply(write, result.games);
          Refresh();
        });
      },
      after, merge);
}

void TagsPage::FoldersReordered() {
  std::vector<std::string> folders;
  for (QWidget* row : mine_->Rows()) {
    const auto entry =
        std::ranges::find_if(mine_rows_, [&](const auto& pair) { return pair.second.row == row; });
    if (entry == mine_rows_.end()) continue;
    // As the setting spells it.
    const auto spelled = std::ranges::find_if(
        settings_.folders, [&](const std::string& f) { return SameTag(f, entry->first); });
    if (spelled != settings_.folders.end()) folders.push_back(*spelled);
  }
  if (folders == settings_.folders) return;
  AskThenApply(
      folders, std::nullopt,
      [](int moving) { return QString("Use this folder order? %1.").arg(FoldersMove(moving)); },
      "Reorder",
      [this, folders] {
        // In the order asked, over the folders as they are now: one added or removed meanwhile
        // keeps that change.
        std::vector<std::string> now;
        for (const std::string& folder : folders)
          if (std::ranges::contains(settings_.folders, folder)) now.push_back(folder);
        for (const std::string& folder : settings_.folders)
          if (!std::ranges::contains(now, folder)) now.push_back(folder);
        PatchSetting("tags.folders", "an array of strings", mapping::ListText(now));
      });
}

void TagsPage::AskThenApply(std::optional<std::vector<std::string>> folders,
                            std::optional<std::vector<std::string>> sorted_roots,
                            std::function<QString(int)> question, const QString& apply_label,
                            std::function<void()> apply,
                            const std::map<std::string, std::vector<std::string>>& tags,
                            bool always_ask) {
  const int asked = ++asked_;
  api::PreviewTagsAsync(
      this, std::move(folders), std::move(sorted_roots), tags,
      [this, asked, question, apply_label, apply, always_ask](FolderTagsPreviewResult result) {
        if (asked != asked_) return;
        if (!result.ok) {
          Sync();
          return Failed("Could not check what would move", result.error);
        }
        const int moving = static_cast<int>(result.moving.size());
        // Nothing on disk changes, so nothing to ask.
        if (moving == 0 && !always_ask) return apply();
        bar_apply_ = apply;
        bar_->SetText(question(moving), apply_label, "Cancel");
      });
}

void TagsPage::SetFolder(const std::string& name, bool folder) {
  const TagSummary* tag = Mine(name);
  if (tag == nullptr) return;
  const QString label = QString::fromStdString(name);
  AskThenApply(
      With(settings_.folders, name, folder), std::nullopt,
      [label, folder](int moving) {
        return folder ? QString("Use %1 as a folder? %2.").arg(label, FoldersMove(moving))
                      : QString("Stop using %1 as a folder? %2.").arg(label, FoldersMove(moving));
      },
      folder ? "Use as folder" : "Stop using as folder",
      [this, name, folder] {
        // Only the folder flag: games tagged meanwhile keep it.
        api::SetTagAsync(this, name, std::nullopt, folder,
                         [this, write = ++writes_](PatchGamesResult result) {
                           if (!result.ok) {
                             Sync();
                             return Failed("Could not change that folder tag", result.error);
                           }
                           Apply(write, result.games);
                           Refresh();
                         });
      });
}

void TagsPage::SetSorted(const std::string& root, bool sorted) {
  std::vector<std::string> roots = settings_.sorted_roots;
  std::erase_if(roots, [&](const std::string& r) { return SameFolder(r, root); });
  if (sorted) roots.push_back(root);
  const QString name = FolderName(root);
  AskThenApply(
      std::nullopt, roots,
      [name, sorted](int moving) {
        return sorted ? QString("Sort %1 into folders by tag? %2, hidden ones into .hidden.")
                            .arg(name, FoldersMove(moving))
                      : QString("Stop sorting %1 by tag? %2 back.").arg(name, FoldersMove(moving));
      },
      sorted ? "Sort by tag" : "Stop sorting",
      [this, root, sorted] {
        // From the roots as they are now: another changed meanwhile keeps its change.
        std::vector<std::string> now = settings_.sorted_roots;
        std::erase_if(now, [&](const std::string& r) { return SameFolder(r, root); });
        if (sorted) now.push_back(root);
        PatchSetting("tags.sorted_roots", "an array of strings", mapping::ListText(now));
      });
}

void TagsPage::Apply(int write, const std::vector<GameSummary>& games) {
  if (write < applied_) return;
  applied_ = write;
  emit GamesChanged(games);
}

void TagsPage::PatchSetting(const std::string& key, const std::string& type,
                            const std::string& value) {
  api::PatchConfigAsync(this, {{key, type, value}}, [this](PatchConfigResult result) {
    if (!result.ok) {
      Sync();
      return Failed("Could not save that setting", result.error);
    }
    g_fetching_steam = false;  // Steam turned on, or matching widened: what's missing is fetched
    Refresh();
  });
}

void TagsPage::Failed(const QString& what, const ApiError& error) {
  notify::FailedRequest(window(), what, error);
  if (!ready_) emit LoadFailed();
}

}  // namespace mira_gui
