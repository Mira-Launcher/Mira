#include "TagsPage.h"

#include <QPainter>
#include <QPainterPath>
#include <algorithm>
#include <cmath>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "../components/Format.h"
#include "../components/paint/Pill.h"
#include "../library/ArtworkStore.h"
#include "../library/GameLibraryModel.h"
#include "../theme/Theme.h"
#include "BigScreenWindow.h"

namespace mira_gui::bigscreen {
namespace {

// In units (see Unit).
constexpr double kMargin = 2.6, kTop = 6.4, kListTop = 10.0, kListW = 17, kRowH = 2.7,
                 kListGap = 2.4, kTileW = 10, kTileGap = 1.3, kBottom = 4.5;

// Moves `index` one step through a grid `columns` wide; false at an edge.
bool Move(int& index, Nav nav, int columns, int count) {
  int next = index;
  switch (nav) {
    case Nav::Left:
      next = index % columns > 0 ? index - 1 : -1;
      break;
    case Nav::Right:
      next = index % columns < columns - 1 ? index + 1 : count;
      break;
    case Nav::Up:
      next = index - columns;
      break;
    case Nav::Down:
      next = index + columns;
      break;
    default:
      return false;
  }
  if (next < 0 || next >= count) return false;
  index = next;
  return true;
}

// Where `games` sits between two games and `most`, from 0 to 1, on a log scale so the many small
// counts spread out, as the desktop Tags page shades its counts.
double Share(size_t games, size_t most) {
  if (most <= 2) return 1.0;
  return std::clamp(std::log(double(games) / 2) / std::log(double(most) / 2), 0.0, 1.0);
}

}  // namespace

TagsPage::TagsPage(BigScreenWindow* window) : Page(window) {
  const LibraryServices& services = window->services();
  connect(services.library, &GameLibraryModel::Changed, this, [this] {
    if (isVisible())
      Rebuild();
    else
      library_stale_ = true;
  });
  connect(services.artwork, &ArtworkStore::CoverChanged, this, qOverload<>(&QWidget::update));
  connect(services.artwork, &ArtworkStore::RequestsDropped, this, qOverload<>(&QWidget::update));
}

void TagsPage::Shown() {
  Rebuild();
  FocusChanged();
}

void TagsPage::Rebuild() {
  // Keep the focus on the same tag and game across the rebuild.
  const QString tag = tags_.empty() ? QString() : Current().name;
  const QString key = tags_.empty() || game_ >= int(Current().items.size())
                          ? QString()
                          : Current().items[size_t(game_)].key;

  std::vector<GameSummary> games;
  for (const GameSummary& game : window_->services().library->Games()) {
    if (window_->Browsable(game)) games.push_back(game);
  }
  // As SameTag compares tags.
  const auto key_of = [](const std::string& name) {
    return QString::fromStdString(name).toLower().toStdString();
  };
  std::unordered_set<std::string> folders;
  for (const GameSummary& game : games) {
    for (const std::string& folder : game.folder_tags.value_or(std::vector<std::string>()))
      folders.insert(key_of(folder));
  }
  std::unordered_map<std::string, std::vector<Item>> having;
  for (const GameSummary& game : games) {
    const Item item = window_->ItemFor(game);
    for (const std::string& name : game.tags) {  // once, whatever spellings it has
      std::vector<Item>& items = having[key_of(name)];
      if (items.empty() || items.back().key != item.key) items.push_back(item);
    }
  }
  tags_.clear();
  for (const std::string& name : TagOrder(games)) {
    Tag entry{QString::fromStdString(name), folders.contains(key_of(name))};
    entry.items = std::move(having[key_of(name)]);
    // A folder tag no game has yet has nothing to show here.
    if (entry.items.empty()) continue;
    std::ranges::sort(entry.items, [](const Item& a, const Item& b) {
      return a.name.compare(b.name, Qt::CaseInsensitive) < 0;
    });
    tags_.push_back(std::move(entry));
  }

  const auto found = std::ranges::find_if(
      tags_, [&](const Tag& t) { return t.name.compare(tag, Qt::CaseInsensitive) == 0; });
  tag_ = found == tags_.end() ? 0 : int(found - tags_.begin());
  if (found == tags_.end()) in_games_ = false;
  game_ = 0;
  if (!tags_.empty()) {
    const std::vector<Item>& items = Current().items;
    const auto at = std::ranges::find(items, key, &Item::key);
    if (at != items.end()) game_ = int(at - items.begin());
  }
  update();
  emit HintsChanged();
}

void TagsPage::FocusChanged() {
  if (!tags_.empty()) window_->ShowHero(Current().items[size_t(in_games_ ? game_ : 0)], this);
  update();
  emit HintsChanged();
}

QRectF TagsPage::GridArea() const {
  const double u = window_->unit();
  const double left = (kMargin + kListW + kListGap) * u;
  return {left, kListTop * u, width() - left - kMargin * u, height() - (kListTop + kBottom) * u};
}

int TagsPage::Columns() const {
  const double u = window_->unit();
  return std::max(1, int((GridArea().width() + kTileGap * u) / ((kTileW + kTileGap) * u)));
}

bool TagsPage::Navigate(Nav nav) {
  if (tags_.empty()) return false;
  const int count = int(Current().items.size());
  switch (nav) {
    case Nav::Up:
    case Nav::Down:
      if (in_games_) {
        if (!Move(game_, nav, Columns(), count)) window_->Bump();
      } else {
        const int next = std::clamp(tag_ + (nav == Nav::Down ? 1 : -1), 0, int(tags_.size()) - 1);
        if (next == tag_) window_->Bump();
        tag_ = next;
        game_ = 0;
      }
      break;
    case Nav::Left:
      if (!in_games_) return false;
      if (game_ % Columns() == 0) {
        in_games_ = false;
      } else {
        --game_;
      }
      break;
    case Nav::Right:
      if (in_games_) {
        if (!Move(game_, nav, Columns(), count)) window_->Bump();
      } else {
        in_games_ = true;
        game_ = 0;
      }
      break;
    case Nav::Accept:
      if (!in_games_) {
        in_games_ = true;
        game_ = 0;
        break;
      }
      if (const Item& item = Current().items[size_t(game_)];
          window_->QuickActionLabel(item).isEmpty()) {
        window_->OpenGame(item);
      } else {
        window_->QuickAction(item);
      }
      return true;
    case Nav::Action:
      if (!in_games_) return false;
      window_->OpenGame(Current().items[size_t(game_)]);
      return true;
    case Nav::Back:
      if (!in_games_) return false;
      in_games_ = false;
      break;
    default:
      return false;
  }
  FocusChanged();
  return true;
}

QList<Hint> TagsPage::Hints() const {
  if (tags_.empty()) return {};
  if (!in_games_) return {{Nav::Accept, "Games"}};
  const QString label = window_->QuickActionLabel(Current().items[size_t(game_)]);
  return {{Nav::Accept, label.isEmpty() ? QString("Details") : label},
          {Nav::Action, "Details"},
          {Nav::Back, "Tags"}};
}

void TagsPage::PaintList(QPainter& painter) const {
  const theme::Tokens& tokens = theme::Current();
  const double u = window_->unit();
  const double row_h = kRowH * u;
  const double bottom = height() - kBottom * u;
  // Scrolled so the focused tag and one past it stay in view.
  const int fits = std::max(1, int((bottom - kListTop * u) / row_h));
  const int first = std::clamp(tag_ + 2 - fits, 0, std::max(0, int(tags_.size()) - fits));
  size_t most = 0;
  for (const Tag& tag : tags_) most = std::max(most, tag.items.size());
  const QRectF list((kMargin - 0.8) * u, kListTop * u, (kListW + 0.8) * u, bottom - kListTop * u);
  painter.save();
  painter.setClipRect(list.adjusted(-u * 0.3, -u * 0.3, u * 0.3, u * 0.3));
  for (int i = first; i < int(tags_.size()); ++i) {
    const Tag& tag = tags_[size_t(i)];
    const QRectF row(list.left(), list.top() + (i - first) * row_h, list.width(), row_h - u * 0.3);
    if (row.top() > bottom) break;
    const bool current = i == tag_;
    if (current) {
      // The tag whose games show; outlined while the list has focus.
      QColor fill = tokens.text;
      fill.setAlpha(in_games_ ? 18 : 32);
      painter.setPen(in_games_ ? QPen(Qt::NoPen) : QPen(Accent(), u * 0.12));
      painter.setBrush(fill);
      painter.drawRoundedRect(row, u * 0.5, u * 0.5);
    }
    // The count, in an accent pill that's stronger the more games have the tag.
    painter.setFont(Font(u, 0.85, QFont::Bold));
    const QString count = QString::number(tag.items.size());
    const double pill_h = u * 1.5;
    const double pill_w =
        std::max(pill_h * 1.5, painter.fontMetrics().horizontalAdvance(count) + u * 1.0);
    const QRectF pill(row.right() - u * 0.8 - pill_w, row.center().y() - pill_h / 2, pill_w,
                      pill_h);
    const double share = 0.25 + 0.75 * Share(tag.items.size(), most);
    QColor accent = Accent();
    accent.setAlphaF(share);
    paint::Pill(painter, pill, pill_h / 2, accent);
    painter.setPen(share > 0.6 ? QColor(10, 12, 20) : tokens.text);
    painter.drawText(pill, Qt::AlignCenter, count);
    double name_right = pill.left() - u * 0.6;
    if (tag.folder) {
      // A folder outline: games with this tag are sorted into its folder.
      const double s = u * 1.0;
      const QRectF icon(pill.left() - u * 0.6 - s, row.center().y() - s * 0.4, s, s * 0.8);
      QPainterPath folder;
      folder.moveTo(icon.bottomLeft());
      folder.lineTo(icon.topLeft());
      folder.lineTo(icon.left() + s * 0.4, icon.top());
      folder.lineTo(icon.left() + s * 0.5, icon.top() + s * 0.15);
      folder.lineTo(icon.topRight() + QPointF(0, s * 0.15));
      folder.lineTo(icon.bottomRight());
      folder.closeSubpath();
      painter.setPen(QPen(tokens.text_muted, u * 0.1));
      painter.setBrush(Qt::NoBrush);
      painter.drawPath(folder);
      name_right = icon.left() - u * 0.5;
    }
    painter.setFont(Font(u, 1.1, current ? QFont::Bold : QFont::Normal));
    painter.setPen(current ? tokens.text : tokens.text_muted);
    const double name_x = kMargin * u;
    painter.drawText(
        QRectF(name_x, row.top(), name_right - name_x, row.height()),
        Qt::AlignVCenter | Qt::AlignLeft,
        painter.fontMetrics().elidedText(tag.name, Qt::ElideRight, qRound(name_right - name_x)));
  }
  painter.restore();
}

void TagsPage::paintEvent(QPaintEvent*) {
  QPainter painter(this);
  painter.setRenderHint(QPainter::Antialiasing);
  painter.setRenderHint(QPainter::TextAntialiasing);
  const theme::Tokens& tokens = theme::Current();
  const double u = window_->unit();
  painter.fillRect(rect(),
                   QColor(tokens.window.red(), tokens.window.green(), tokens.window.blue(), 170));
  painter.setFont(Font(u, 2.0, QFont::ExtraBold));
  painter.setPen(tokens.text);
  painter.drawText(QPointF(kMargin * u, (kTop + 1.6) * u), "Tags");
  if (tags_.empty()) {
    painter.setFont(Font(u, 1.3, QFont::Bold));
    painter.drawText(QRectF(0, height() * 0.42 - u * 2, width(), u * 2), Qt::AlignCenter,
                     "No tags yet");
    painter.setFont(Font(u, 1.05));
    painter.setPen(tokens.text_muted);
    painter.drawText(QRectF(0, height() * 0.42 + u * 0.4, width(), u * 2), Qt::AlignCenter,
                     "Tag games on the desktop's Tags page and they show up here.");
    return;
  }
  PaintList(painter);

  // The focused tag's games, its name over them on the title's line.
  const Tag& current = Current();
  QRectF area = GridArea();
  painter.setFont(Font(u, 1.5, QFont::Bold));
  painter.setPen(tokens.text);
  const QPointF heading(area.left(), (kTop + 1.6) * u);
  painter.drawText(heading, current.name);
  const double name_w = painter.fontMetrics().horizontalAdvance(current.name);
  painter.setFont(Font(u, 1.0));
  painter.setPen(tokens.text_muted);
  painter.drawText(heading + QPointF(name_w + u * 0.8, 0),
                   Counted(int(current.items.size()), "game"));

  const int columns = Columns();
  const double gap = kTileGap * u;
  // Left-aligned under the heading: the grid centers its tiles in the width it's given.
  const double tile_w =
      std::min((area.width() - gap * (columns - 1)) / columns, ((area.height() - gap) / 2) / 1.5);
  area.setWidth(tile_w * columns + gap * (columns - 1));
  const CoverGrid grid(area, columns, gap, game_ / columns);
  // Ends above the hints; the focus ring and glow may spill into the margin.
  painter.setClipRect(QRectF(area.left() - u, area.top() - u, width(), area.height() + u * 2));
  for (int i = 0; i < int(current.items.size()); ++i) {
    const QRectF box = grid.Box(i);
    if (box.bottom() < area.top()) continue;
    if (box.top() > area.bottom()) break;
    const Item& item = current.items[size_t(i)];
    const bool focus = in_games_ && i == game_;
    if (focus) DrawGlow(painter, box, u);
    DrawCover(painter, box, window_->Cover(item, grid.Tile()), u, focus, !item.installed(),
              window_->Progress(item));
  }
}

void TagsPage::showEvent(QShowEvent* event) {
  Page::showEvent(event);
  if (std::exchange(library_stale_, false)) Rebuild();
}

}  // namespace mira_gui::bigscreen
