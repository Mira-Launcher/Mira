#include "HomePage.h"

#include <QGuiApplication>
#include <QPainter>
#include <QScreen>
#include <algorithm>
#include <cmath>
#include <map>
#include <numbers>
#include <ranges>
#include <utility>

#include "../client/api/Stores.h"
#include "../components/Motion.h"
#include "../library/ArtworkStore.h"
#include "../library/GameLibraryModel.h"
#include "../library/GamePresentation.h"
#include "../theme/Theme.h"
#include "BigScreenWindow.h"

namespace mira_gui::bigscreen {
namespace {

// In units (see Unit).
constexpr double kMargin = 2.6;
constexpr double kInfoTop = 5.0;
constexpr double kRowsTop = 23.2;
// While a trailer plays the rows sink until the focused one shows this much (in units) above the
// screen's bottom edge, about half of its covers, and the other tiles turn see-through, more
// so the further they are from the focused one.
constexpr double kTrailerRowShown = 9;
constexpr double kRowHeight = 18.6;
constexpr double kTileW = 10, kTileH = 15, kTileGap = 1.1;

bool ByName(const Item& a, const Item& b) {
  return a.name.compare(b.name, Qt::CaseInsensitive) < 0;
}

}  // namespace

HomePage::HomePage(BigScreenWindow* window) : Page(window) {
  // Ticks at the screen's refresh rate; the easing goes by elapsed time, so it runs at one speed
  // on any display.
  animation_.setTimerType(Qt::PreciseTimer);
  const QScreen* screen = QGuiApplication::primaryScreen();
  const double hz = screen != nullptr && screen->refreshRate() > 0 ? screen->refreshRate() : 60;
  animation_.setInterval(std::max(4, int(1000 / hz)));
  connect(&animation_, &QTimer::timeout, this, &HomePage::Animate);
  // Bursts of library events become one rebuild.
  rebuild_.setSingleShot(true);
  rebuild_.setInterval(50);
  connect(&rebuild_, &QTimer::timeout, this, &HomePage::Rebuild);
  const LibraryServices& services = window->services();
  // Out of sight (another page, or big screen hidden for a game) it's rebuilt as it's shown.
  connect(services.library, &GameLibraryModel::Changed, this, [this] {
    if (isVisible())
      rebuild_.start();
    else
      library_stale_ = true;
  });
  connect(services.downloads, &DownloadTracker::Progressed, this, qOverload<>(&QWidget::update));
  connect(services.downloads, &DownloadTracker::Changed, this, [this] {
    QStringList keys;
    for (const Item& item : Installs()) keys << item.key;
    if (keys != installs_) rebuild_.start();
    update();
    emit HintsChanged();
  });
  connect(services.artwork, &ArtworkStore::CoverChanged, this, qOverload<>(&QWidget::update));
  connect(services.artwork, &ArtworkStore::RequestsDropped, this, qOverload<>(&QWidget::update));
  Rebuild();
  LoadSourceOrder();
}

void HomePage::LoadSourceOrder() {
  api::ListSourcesAsync(this, [this](SourcesResult result) {
    if (!result.ok) return;
    std::vector<QString> order;
    for (const SourceState& source : result.sources)
      order.push_back(QString::fromStdString(source.id));
    if (order == source_order_) return;
    source_order_ = std::move(order);
    Rebuild();
  });
}

void HomePage::Shown() {
  LoadSourceOrder();
  Rebuild();
  FocusChanged();
}

void HomePage::Rebuild() {
  // Keep each row's focused game where it was.
  std::map<QString, QString> focused;
  for (const Row& row : rows_) {
    if (!row.items.empty()) focused[row.id] = row.items[size_t(row.focus)].key;
  }
  const QString focused_row = rows_.empty() ? QString() : rows_[size_t(row_)].id;

  const LibraryServices& services = window_->services();
  std::vector<Row> rows;
  Row downloading{"Downloading", kDownloadingRow, Installs()};
  installs_.clear();
  for (const Item& item : downloading.items) installs_ << item.key;
  Row recent{"Continue playing", "recent"};
  for (const GameSummary* game : services.library->RecentlyPlayed(12)) {
    if (window_->Browsable(*game) && (game->last_played_at || game->running))
      recent.items.push_back(window_->ItemFor(*game));
  }
  Row installed{"Installed", "installed"};
  Row pinned{"Pinned", "pinned"};
  // Media apps get their own row; other apps (when shown) go last.
  Row media{"Media", "media"};
  Row apps{"Apps", "apps"};
  // A row per source and per tag, ordered below.
  std::map<QString, Row> by_source, by_tag;
  std::vector<GameSummary> browsable;
  for (const GameSummary& game : services.library->Games()) {
    if (!window_->Browsable(game)) continue;
    const Item item = window_->ItemFor(game);
    if (IsPinned(game)) pinned.items.push_back(item);
    if (HasTag(game, "media")) {
      media.items.push_back(item);
      continue;
    }
    if (IsApp(game)) {
      apps.items.push_back(item);
      continue;
    }
    installed.items.push_back(item);
    const QString source = GameSourceName(QString::fromStdString(game.source));
    by_source.try_emplace(source, Row{source, "source:" + source})
        .first->second.items.push_back(item);
    for (const std::string& tag : game.tags) {
      if (IsMeaningTag(tag) || tag == "media") continue;
      // Keyed as SameTag compares tags, so two spellings make one row.
      const QString name = QString::fromStdString(tag);
      by_tag.try_emplace(name.toLower(), Row{name, "tag:" + name.toLower()})
          .first->second.items.push_back(item);
    }
    browsable.push_back(game);
  }
  // As on the desktop: what's going on, then the library, its sources as the sidebar lists them,
  // its tags as the Tags page lists them, and apps last. Owned games that aren't installed are
  // found in Search, not here.
  std::vector<Row*> order{&downloading, &recent, &pinned, &installed};
  // One source would only repeat Installed.
  if (by_source.size() > 1) {
    std::vector<Row*> sources;
    for (auto& [name, row] : by_source) sources.push_back(&row);
    const auto rank = [this](const Row* row) {
      const auto at = std::ranges::find_if(
          source_order_, [&](const QString& id) { return GameSourceName(id) == row->label; });
      return at - source_order_.begin();
    };
    std::ranges::stable_sort(sources, {}, rank);
    order.insert(order.end(), sources.begin(), sources.end());
  }
  for (const std::string& tag : TagOrder(browsable)) {
    const auto at = by_tag.find(QString::fromStdString(tag).toLower());
    if (at != by_tag.end()) order.push_back(&at->second);
  }
  order.push_back(&media);
  order.push_back(&apps);
  for (Row* row : order) {
    if (row != &downloading) SortRow(*row);
  }
  for (Row* row : order) {
    if (row->items.empty()) continue;
    if (const auto found = focused.find(row->id); found != focused.end()) {
      const auto at = std::ranges::find(row->items, found->second, &Item::key);
      if (at != row->items.end()) row->focus = int(at - row->items.begin());
    }
    for (const Row& old : rows_) {
      if (old.id == row->id) row->scroll = old.scroll;
    }
    rows.push_back(std::move(*row));
  }
  rows_ = std::move(rows);
  row_ = 0;
  for (size_t i = 0; i < rows_.size(); ++i) {
    if (rows_[i].id == focused_row) row_ = int(i);
  }
  FocusChanged();
}

std::vector<Item> HomePage::Installs() const {
  std::vector<Item> items;
  const DownloadTracker& downloads = *window_->services().downloads;
  for (const DownloadTracker::Entry& entry : downloads.Entries()) {
    const bool live = entry.state == DownloadTracker::State::Running ||
                      entry.state == DownloadTracker::State::Paused;
    if (!live ||
        (entry.kind != DownloadTracker::Kind::Title && entry.kind != DownloadTracker::Kind::Game))
      continue;
    const QString key =
        entry.kind == DownloadTracker::Kind::Game ? entry.ref : entry.source + "-" + entry.ref;
    if (window_->IsHiddenKey(key)) continue;
    Item item = window_->Find(key);
    if (item.key.isEmpty())
      item = {key, downloads.NameFor(entry), entry.source, entry.ref, std::nullopt};
    // A title's install is tracked by source and ref even once the game exists.
    if (entry.kind == DownloadTracker::Kind::Title) item.ref = entry.ref;
    items.push_back(std::move(item));
  }
  std::ranges::stable_sort(items, std::greater{}, [this](const Item& item) {
    const DownloadTracker::Entry* entry = window_->Download(item);
    return entry != nullptr && entry->state == DownloadTracker::State::Running;
  });
  return items;
}

void HomePage::FocusRow(const QString& id) {
  Rebuild();
  const auto at = std::ranges::find(rows_, id, &Row::id);
  if (at == rows_.end()) return;
  row_ = int(at - rows_.begin());
  FocusChanged();
}

HomePage::Order HomePage::OrderOf(const Row& row) const {
  // Continue playing is most recent first unless changed; the rest go by name.
  return orders_.value(row.id, row.id == "recent" ? Order::Recent : Order::Name);
}

void HomePage::SortRow(Row& row) const {
  const Order order = OrderOf(row);
  const auto played = [](const Item& item) { return item.game ? item.game->play_seconds : 0; };
  const auto last = [](const Item& item) {
    return item.game ? item.game->last_played_at.value_or(0) : 0;
  };
  switch (order) {
    case Order::Name:
      std::ranges::stable_sort(row.items, ByName);
      break;
    case Order::Recent:
      std::ranges::stable_sort(row.items, std::greater{}, last);
      break;
    case Order::MostPlayed:
      std::ranges::stable_sort(row.items, std::greater{}, played);
      break;
    default:
      break;
  }
}

const Item* HomePage::Focused() const {
  if (rows_.empty()) return nullptr;
  const Row& row = rows_[size_t(row_)];
  return &row.items[size_t(row.focus)];
}

void HomePage::FocusChanged() {
  const Item* focused = Focused();
  // The tile rises when focus gets to it, not when its row is only rebuilt.
  const QString tile = focused == nullptr ? QString() : rows_[size_t(row_)].id + "/" + focused->key;
  if (std::exchange(lifted_, tile) != tile) lift_ = 0;
  // A new game's name and details slide in.
  if (const Item* item = focused; item != nullptr && item->key != info_key_) {
    info_key_ = item->key;
    info_ = 0;
  }
  if (focused != nullptr) window_->ShowHero(*focused, this);
  animation_.start();
  update();
  emit HintsChanged();
}

bool HomePage::Navigate(Nav nav) {
  if (rows_.empty()) return false;
  Row& row = rows_[size_t(row_)];
  switch (nav) {
    case Nav::Left:
    case Nav::Right: {
      const int next =
          std::clamp(row.focus + (nav == Nav::Right ? 1 : -1), 0, int(row.items.size()) - 1);
      if (next == row.focus) {
        StartBump(nav == Nav::Right ? 1 : -1, 0);
        return true;
      }
      row.focus = next;
      break;
    }
    case Nav::Up:
    case Nav::Down: {
      const int next = std::clamp(row_ + (nav == Nav::Down ? 1 : -1), 0, int(rows_.size()) - 1);
      if (next == row_) {
        StartBump(0, nav == Nav::Down ? 1 : -1);
        return true;
      }
      row_ = next;
      break;
    }
    case Nav::Accept:
      // Mid-download there's nothing to play, so A opens the game instead.
      if (window_->QuickActionLabel(*Focused()).isEmpty())
        window_->OpenGame(*Focused());
      else
        window_->QuickAction(*Focused());
      return true;
    case Nav::Action:
      window_->OpenGame(*Focused());
      return true;
    case Nav::PrevLetter:
    case Nav::NextLetter: {
      // The first game of the next (or this, then previous) letter.
      const auto letter = [&row](int i) { return row.items[size_t(i)].name.left(1).toUpper(); };
      const int count = int(row.items.size());
      int at = row.focus;
      if (nav == Nav::NextLetter) {
        while (at < count && letter(at) == letter(row.focus)) ++at;
        if (at >= count) {
          window_->Bump();
          return true;
        }
      } else {
        // Back to the start of this letter, or of the previous one when already there.
        if (at > 0 && letter(at - 1) == letter(at)) {
          while (at > 0 && letter(at - 1) == letter(row.focus)) --at;
        } else if (at > 0) {
          --at;
          while (at > 0 && letter(at - 1) == letter(at)) --at;
        } else {
          window_->Bump();
          return true;
        }
      }
      row.focus = at;
      break;
    }
    case Nav::Sort: {
      // The running install leads, whatever the order.
      if (row.id == kDownloadingRow) return false;
      const QString key = row.items[size_t(row.focus)].key;
      orders_[row.id] = Order((int(OrderOf(row)) + 1) % int(Order::kCount));
      SortRow(row);
      // The same game stays focused, wherever it moved to.
      const auto at = std::ranges::find(row.items, key, &Item::key);
      row.focus = at == row.items.end() ? 0 : int(at - row.items.begin());
      break;
    }
    default:
      return false;
  }
  FocusChanged();
  return true;
}

QList<Hint> HomePage::Hints() const {
  QList<Hint> hints;
  if (const Item* item = Focused()) {
    QString quick = window_->QuickActionLabel(*item);
    // The last game played, first thing on Home.
    if (quick == "Play" && row_ == 0 && rows_.front().label == "Continue playing" &&
        rows_.front().focus == 0)
      quick = "Continue";
    hints.append({Nav::Accept, quick.isEmpty() ? "Details" : quick});
    hints.append({Nav::Action, "Details"});
    static const char* const kOrderNames[] = {"A–Z", "Recent", "Most played"};
    // The row's order now; View moves to the next.
    const Row& row = rows_[size_t(row_)];
    if (row.id != kDownloadingRow) {
      hints.append({Nav::Sort, QString("Sorted: ") + kOrderNames[int(OrderOf(row))]});
      if (OrderOf(row) == Order::Name) hints.append({Nav::NextLetter, "Next letter"});
    }
  }
  hints.append({Nav::Search, "Search"});
  return hints;
}

double HomePage::TargetScroll(const Row& row) const {
  const double u = window_->unit();
  const double step = (kTileW + kTileGap) * u;
  const double content = double(row.items.size()) * step - kTileGap * u + kMargin * u * 2;
  const double max = std::max(0.0, content - width());
  // One tile stays visible to the left of the focused one.
  return std::clamp((row.focus - 1) * step, 0.0, max);
}

void HomePage::StartBump(int x, int y) {
  window_->Bump();
  bump_x_ = x;
  bump_y_ = y;
  bump_ = 0;
  animation_.start();
}

void HomePage::Animate() {
  // `rate` is the share of the way covered per 60 Hz frame, scaled to the time that really passed.
  const double frames =
      std::clamp(double(frame_clock_.isValid() ? frame_clock_.restart() : 16), 1.0, 50.0) /
      (1000.0 / 60);
  if (!frame_clock_.isValid()) frame_clock_.start();
  bool moving = false;
  const bool reduce = ReduceAnimations();
  const auto ease = [&moving, frames, reduce](double& value, double target, double snap,
                                              double rate = 0.25) {
    if (reduce || std::abs(target - value) < snap) {
      value = target;
    } else {
      value += (target - value) * (1 - std::pow(1 - rate, frames));
      moving = true;
    }
  };
  const auto advance = [&moving, frames, reduce](double& value, double ms) {
    if (value >= 1) return;
    if (reduce) {
      value = 1;
      return;
    }
    value = std::min(1.0, value + frames * (1000.0 / 60) / ms);
    moving = true;
  };
  advance(info_, 260);
  advance(bump_, 220);
  ease(row_scroll_, row_, 0.002);
  ease(lift_, 1.0, 0.01);
  ease(drop_, window_->Showcasing() ? 1.0 : 0.0, 0.002, 0.1);
  for (Row& row : rows_) ease(row.scroll, TargetScroll(row), 0.5);
  window_->SetRowsDrop(drop_);
  update();
  if (!moving) {
    animation_.stop();
    frame_clock_.invalidate();
  }
}

void HomePage::paintEvent(QPaintEvent*) {
  QPainter painter(this);
  painter.setRenderHint(QPainter::Antialiasing);
  painter.setRenderHint(QPainter::TextAntialiasing);
  const theme::Tokens& tokens = theme::Current();
  const double u = window_->unit();
  const Item* focused = Focused();
  if (focused == nullptr) {
    painter.setPen(tokens.text_muted);
    painter.setFont(Font(u, 1.3));
    painter.drawText(rect(), Qt::AlignCenter, "No games yet. Add some from the desktop window.");
    return;
  }

  // The focused game: name, status, how much it was played, sliding in as focus arrives.
  const double arrive = 1 - std::pow(1 - info_, 3);
  painter.save();
  painter.setOpacity(arrive);
  painter.translate((1 - arrive) * u * 1.6, 0);
  const double info_w = std::min(44 * u, width() - kMargin * u * 2);
  painter.setPen(tokens.text);
  const QRectF title_box(kMargin * u, kInfoTop * u, info_w, 7.2 * u);
  const QRectF title_used = DrawTitle(painter, title_box, u, 3.1, focused->name);
  const double progress = window_->Progress(*focused);
  const DownloadTracker::Entry* download = window_->Download(*focused);
  const bool paused = download && download->state == DownloadTracker::State::Paused;
  QPointF at(kMargin * u, title_used.bottom() + u * 0.9);
  at.rx() += DrawPill(painter, at, u, StatusText(*focused, progress, paused),
                      StatusColor(*focused, progress)) +
             u * 0.5;
  at.rx() += DrawPill(painter, at, u, GameSourceName(focused->source)) + u * 0.9;
  painter.setFont(Font(u, 0.95));
  painter.setPen(tokens.text_muted);
  QStringList meta;
  if (focused->game) {
    if (focused->game->play_seconds > 0) meta << FormatPlaytime(focused->game->play_seconds);
    meta << FormatPlayedAgo(focused->game->last_played_at);
  }
  painter.drawText(QPointF(at.x(), at.y() + u * 1.05), meta.join("   ·   "));
  painter.restore();

  // A knock at the end of a row or the list: a short push that springs back.
  const double knock = std::sin(bump_ * std::numbers::pi) * u * 0.7;

  // The rows, the focused one at kRowsTop, lower while a trailer plays.
  const double rows_top =
      kRowsTop + drop_ * std::max(0.0, height() / u - kTrailerRowShown - kRowsTop);
  // How see-through something `distance` tiles from the focused game is while a trailer plays.
  const auto faded = [this](double distance) {
    return drop_ * std::min(0.85, 0.2 + 0.12 * distance);
  };
  const double step = (kTileW + kTileGap) * u;
  const Row& focus_row = rows_[size_t(row_)];
  const double focus_x = kMargin * u + double(focus_row.focus) * step - focus_row.scroll;
  painter.setClipRect(QRectF(0, (rows_top - 1.5) * u, width(), height()));
  const QSize tile(qRound(kTileW * u), qRound(kTileH * u));
  for (size_t r = 0; r < rows_.size(); ++r) {
    const Row& row = rows_[r];
    const double offset = double(r) - row_scroll_;
    const double top = (rows_top + offset * kRowHeight) * u + bump_y_ * knock;
    if (top > height() || offset < -1) continue;
    const bool active = int(r) == row_;
    const double row_opacity = offset < 0 ? std::max(0.0, 1 + offset * 2) : active ? 1.0 : 0.55;
    painter.setOpacity(row_opacity * (1 - faded(std::abs(offset) * 1.2 + 0.5)));
    painter.setFont(Font(u, 1.15, QFont::Bold));
    painter.setPen(tokens.text);
    painter.drawText(QPointF(kMargin * u, top + u * 1.0), row.label);
    const double label_w = painter.fontMetrics().horizontalAdvance(row.label);
    painter.setFont(Font(u, 0.9));
    painter.setPen(tokens.text_muted);
    painter.drawText(QPointF(kMargin * u + label_w + u * 0.6, top + u * 1.0),
                     QString::number(row.items.size()));
    const double tiles_top = top + u * 2.3;
    for (size_t i = 0; i < row.items.size(); ++i) {
      const double x = kMargin * u + double(i) * (kTileW + kTileGap) * u - row.scroll +
                       (active ? bump_x_ * knock : 0);
      if (x > width() || x + tile.width() < 0) continue;
      const Item& item = row.items[i];
      const bool focus = active && int(i) == row.focus;
      QRectF box(x, tiles_top, tile.width(), tile.height());
      // The focused tile lifts as focus lands on it.
      if (focus) {
        const double scale = 1 + 0.08 * lift_;
        box = QRectF(box.center() - QPointF(box.width(), box.height()) * scale / 2,
                     box.size() * scale);
      }
      const double distance = std::hypot((x - focus_x) / step, offset * 1.2);
      painter.setOpacity(focus ? row_opacity : row_opacity * (1 - faded(distance)));
      if (focus) DrawGlow(painter, box, u);
      DrawCover(painter, box, window_->Cover(item, tile), u, focus, !item.installed(),
                window_->Progress(item));
    }
  }
}

void HomePage::showEvent(QShowEvent* event) {
  Page::showEvent(event);
  if (std::exchange(library_stale_, false)) rebuild_.start();
}

}  // namespace mira_gui::bigscreen
