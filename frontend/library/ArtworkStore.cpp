#include "ArtworkStore.h"

#include <QBuffer>
#include <QImage>
#include <QImageReader>
#include <QMovie>
#include <QPainter>
#include <QPainterPath>
#include <QPixmapCache>
#include <algorithm>
#include <cmath>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

#include "../client/Async.h"
#include "../client/api/Artwork.h"
#include "../sources/Sources.h"
#include "../theme/Theme.h"
#include "CoverArt.h"
#include "Memory.h"
#include "PaintedCovers.h"

namespace mira_gui {
namespace {

// mirad's own cap for a cover, so one is drawn as saved.
const QSize kMaxArt(900, 1350);
// Big enough for the sidebar's small covers and a dominant color, small enough to keep for every
// game.
const QSize kThumbArt(128, 128);
// What the sidebar keeps for its games: a 40 px banner or small cover never needs more.
const QSize kSidebarArt(640, 640);

// Covers drawn at tile size held at once; the least recently drawn beyond this are dropped.
constexpr int kMaxDrawn = 250;
constexpr int kKeepDrawn = 200;

// A store title asked for and not drawn since has scrolled away; its request is dropped.
constexpr qint64 kStaleMs = 500;

struct Decoded {
  QImage image;
  bool failed = false;   // mirad didn't answer, which says nothing about the art
  bool reduced = false;  // decoded at the asked sizes only, smaller than the file
  QImage thumb;
  QImage sidebar;              // for a game the sidebar shows
  std::vector<QImage> fitted;  // the sizes asked for when the fetch started, in order
  QByteArray animated;         // the file, when it has more than one frame
};

// Real artwork isn't always 2:3 like the tile, so it's scaled to cover and
// centre-cropped rather than letterboxed: a cropped edge reads as a cover,
// a background band reads as a broken image.
//
// Rounded here to the live radius_tile, not a fixed constant: GameTileDelegate
// re-clips the grid's own copy to the same token on every paint, but a plain
// QLabel (the sidebar's cover) has no such second clip, so an unrounded or
// wrongly-rounded pixmap here would show through as-is.
//
// A template so a fetch's worker thread can do the same to a QImage, with the radius read
// beforehand.
template <typename Image>
Image FitAnyToTile(const Image& source, QSize tile, qreal device_pixel_ratio, int radius,
                   bool quick = false) {
  const QSize target = tile * device_pixel_ratio;
  // A copy fitted earlier carries its scale, which scaled() keeps and drawing at a point honours:
  // it would land in the top-left at 1/scale of the tile.
  Image plain = source;
  plain.setDevicePixelRatio(1);

  Image out;
  if constexpr (std::is_same_v<Image, QImage>) {
    out = QImage(target, QImage::Format_ARGB32_Premultiplied);
  } else {
    out = QPixmap(target);
  }
  out.fill(Qt::transparent);
  {
    QPainter painter(&out);
    painter.setRenderHint(QPainter::Antialiasing);
    QPainterPath clip;
    if (radius > 0) {
      clip.addRoundedRect(QRectF(QPointF(0, 0), QSizeF(target)), radius * device_pixel_ratio,
                          radius * device_pixel_ratio);
    } else {
      clip.addRect(QRectF(QPointF(0, 0), QSizeF(target)));
    }
    painter.setClipPath(clip);
    const auto draw = [&painter](QPoint at, const Image& image) {
      if constexpr (std::is_same_v<Image, QImage>) {
        painter.drawImage(at, image);
      } else {
        painter.drawPixmap(at, image);
      }
    };
    // Far wider than the tile (itch.io's landscape covers): the whole picture on the color it sits
    // on, rather than its middle cut out, darkening toward the tile's top and bottom.
    const bool wide = 2 * plain.width() * target.height() > 3 * plain.height() * target.width();
    if (wide) {
      QImage sample;
      if constexpr (std::is_same_v<Image, QImage>) {
        sample = plain;
      } else {
        sample =
            plain.scaled(kBackdropSample, Qt::IgnoreAspectRatio, Qt::FastTransformation).toImage();
      }
      QColor backdrop = BackdropColor(sample);
      if (!backdrop.isValid()) backdrop = Qt::black;
      const Image fitted = plain.scaled(target, Qt::KeepAspectRatio,
                                        quick ? Qt::FastTransformation : Qt::SmoothTransformation);
      const QPoint at((target.width() - fitted.width()) / 2,
                      (target.height() - fitted.height()) / 2);
      QLinearGradient fade(0, 0, 0, target.height());
      const QColor edge = theme::Mix(backdrop, Qt::black, 0.35);
      const qreal art_top = qreal(at.y()) / target.height();
      fade.setColorAt(0, edge);
      fade.setColorAt(art_top, backdrop);
      fade.setColorAt(1 - art_top, backdrop);
      fade.setColorAt(1, edge);
      painter.fillRect(QRect(QPoint(0, 0), target), fade);
      draw(at, fitted);
    } else {
      const Image filled = plain.scaled(target, Qt::KeepAspectRatioByExpanding,
                                        quick ? Qt::FastTransformation : Qt::SmoothTransformation);
      draw(QPoint((target.width() - filled.width()) / 2, (target.height() - filled.height()) / 2),
           filled);
    }
  }
  out.setDevicePixelRatio(device_pixel_ratio);
  return out;
}

// "id@120x180@2.5": a copy is only right for its own tile shape and screen scale, which differ
// between windows on two screens.
QString ScaledKey(const QString& id, QSize tile, qreal device_pixel_ratio) {
  return QString("%1@%2x%3@%4")
      .arg(id)
      .arg(tile.width())
      .arg(tile.height())
      .arg(device_pixel_ratio);
}

QPixmap FitToTile(const QPixmap& source, QSize tile, qreal device_pixel_ratio, bool quick = false) {
  return FitAnyToTile(source, tile, device_pixel_ratio, theme::Current().radius_tile, quick);
}

// A cover fitted at one size, quickly to another while a zoom moves. Covers are a tile less its
// inset, so their shape changes a little with the size: cropping a copy already cropped to the old
// shape down to a wider one would cut its height and show it larger than the art fitted again once
// the zoom stops. Stretched to a wider shape instead, as the art fitted again would show more of
// its width, and cropped to a narrower one as that would be.
QPixmap RefitQuickly(const QPixmap& fitted, QSize tile, qreal device_pixel_ratio) {
  const QSize from = fitted.size();
  const QSize target = tile * device_pixel_ratio;
  if (qint64(from.width()) * target.height() >= qint64(target.width()) * from.height())
    return FitToTile(fitted, tile, device_pixel_ratio, /*quick=*/true);
  QPixmap out = fitted.scaled(target, Qt::IgnoreAspectRatio, Qt::FastTransformation);
  out.setDevicePixelRatio(device_pixel_ratio);
  return out;
}

constexpr const char* kSlots[] = {"hero"};

QString SlotKey(const QString& id, const std::string& slot) {
  return id + "#" + QString::fromStdString(slot);
}

}  // namespace

ArtworkStore::ArtworkStore(QObject* parent) : QObject(parent) {
  clock_.start();
  return_memory_.setSingleShot(true);
  return_memory_.setInterval(2000);
  connect(&return_memory_, &QTimer::timeout, this, [] { mira::core::TrimHeap(); });
  const theme::Tokens& tokens = theme::Current();
  drawn_with_ =
      std::tuple(tokens.radius_tile, tokens.placeholder_saturation, tokens.placeholder_value);
}

void ArtworkStore::SetQuickScaling(bool quick) {
  zooming_ = std::max(0, zooming_ + (quick ? 1 : -1));
  quick_ = zooming_ > 0;
  if (quick_ || drawn_quickly_.isEmpty()) return;
  // Queued: a view closed mid-zoom turns this off from its destructor, mid-teardown.
  QTimer::singleShot(0, this, [this] {
    if (quick_) return;  // another zoom started: its end announces them
    for (const QString& id : std::exchange(drawn_quickly_, {})) emit CoverChanged(id);
  });
}

bool ArtworkStore::Drop(const QString& key) {
  sidebar_.remove(key);
  wanted_.remove(key);
  return thumbs_.remove(key) > 0;
}

QPixmap ArtworkStore::Held(const QString& key) const {
  if (const auto kept = sidebar_.constFind(key); kept != sidebar_.constEnd()) return *kept;
  // A sidebar copy still on its way: nothing, for its placeholder, rather than the small copy
  // stretched.
  if (WantsSidebarCopy(key)) return QPixmap();
  return thumbs_.value(key);
}

bool ArtworkStore::WantsSidebarCopy(const QString& key) const {
  return key.contains('#') ? kept_.contains(key.section('#', 0, 0)) : banner_covers_.contains(key);
}

QPixmap ArtworkStore::BannerCover(const std::string& id) {
  const QString key = QString::fromStdString(id);
  if (kept_.contains(key) && !banner_covers_.contains(key)) {
    banner_covers_.insert(key);
    if (thumbs_.contains(key)) refetching_.insert(key);
    if (thumbs_.contains(key) || !answered_.contains(key)) Request(key);
  }
  return Held(key);
}

void ArtworkStore::Keep(const QSet<QString>& ids) {
  if (released_kept_) {
    released_kept_ = ids;  // fetched on Restore
    return;
  }
  if (ids == kept_) return;
  kept_ = ids;
  banner_covers_.intersect(kept_);
  sidebar_.removeIf([this](const auto& copy) { return !WantsSidebarCopy(copy.key()); });
  // Newly kept: their banners, fetched again where only the small copy is held.
  for (const QString& id : kept_) {
    const QString key = SlotKey(id, kSlots[0]);
    if (thumbs_.contains(key) && !sidebar_.contains(key)) {
      refetching_.insert(key);
      Request(key);
    }
  }
}

void ArtworkStore::LetGoWidth(int width) {
  if (--held_widths_[width] <= 0) held_widths_.remove(width);
}

void ArtworkStore::ForgetWidth(int width, int now) {
  if (held_widths_.contains(width)) return;  // another view draws at it
  const QString size = QString::number(width) + 'x';
  const auto at_width = [&size](const auto& copy) {
    return copy.key().section('@', 1, 1).startsWith(size);
  };
  scaled_.removeIf(at_width);
  loading_.removeIf(at_width);
  if (now >= width) return;
  // What a game out of sight shows until it's fetched at the new size: no bigger than that.
  for (QPixmap& last : last_drawn_) {
    if (qRound(last.deviceIndependentSize().width()) != width) continue;
    const qreal ratio = last.devicePixelRatio();
    last.setDevicePixelRatio(1);
    last = last.scaledToWidth(std::max(1, qRound(now * ratio)), Qt::SmoothTransformation);
    last.setDevicePixelRatio(ratio);
  }
}

void ArtworkStore::Release() {
  if (released_kept_) return;
  scaled_.clear();
  loading_.clear();
  last_drawn_.clear();
  sidebar_.clear();
  thumbs_.clear();
  drawn_.clear();
  animations_.clear();
  // Asked again when next drawn. What's queued isn't fetched, and what's in flight is dropped.
  ++generation_;
  pending_.clear();
  ahead_.clear();
  queued_.clear();
  wanted_.clear();
  refetching_.clear();
  ask_again_.clear();
  answered_.clear();
  failed_.clear();
  PaintedCovers::ForgetAll();
  released_kept_ = std::exchange(kept_, {});
  QPixmapCache::clear();
  ReturnMemory();
}

void ArtworkStore::Restore() {
  if (!released_kept_) return;
  QSet<QString> kept = std::move(*released_kept_);
  released_kept_.reset();
  Keep(kept);
  // The sidebar's covers first, before the grid's.
  for (const QString& id : kept_)
    if (!answered_.contains(id)) Request(id);
}

QPixmap ArtworkStore::Cover(const GameSummary& game, QSize tile, qreal device_pixel_ratio) {
  return CoverById(QString::fromStdString(game.id), QString::fromStdString(game.name), tile,
                   device_pixel_ratio, QString::fromStdString(game.source));
}

QPixmap ArtworkStore::TitleCover(const QString& source, const QString& ref, const QString& title,
                                 QSize tile, qreal device_pixel_ratio) {
  const QString id = source + "-" + ref;
  titles_.insert(id, {source.toStdString(), ref.toStdString()});
  return Draw(id, title, tile, device_pixel_ratio);
}

QPixmap ArtworkStore::CoverById(const QString& id, const QString& name, QSize tile,
                                qreal device_pixel_ratio, const QString& source) {
  library_.insert(id);  // a store title's id once installed: its copies are the library's now
  return Draw(id, name, tile, device_pixel_ratio, source);
}

QPixmap ArtworkStore::Draw(const QString& id, const QString& name, QSize tile,
                           qreal device_pixel_ratio, const QString& source) {
  const QString scaled_key = ScaledKey(id, tile, device_pixel_ratio);
  Touch(id);
  if (const auto playing = animations_.find(id); playing != animations_.end()) {
    Animation& animation = *playing->second;
    animation.drawn_at = clock_.elapsed();
    const auto size = std::ranges::find_if(animation.sizes, [&](const Animation::Size& s) {
      return s.tile == tile && s.device_pixel_ratio == device_pixel_ratio;
    });
    if (size != animation.sizes.end())
      size->drawn_at = animation.drawn_at;
    else
      animation.sizes.push_back({tile, device_pixel_ratio, animation.drawn_at});
    if (animation.movie->state() != QMovie::Running) animation.movie->setPaused(false);
  }
  // Only what zooms is drawn quickly. The sidebar's covers keep their size and are drawn when
  // they change, so one drawn quickly in a grid's zoom would stay a stand-in.
  const bool quick = quick_ && !kept_.contains(id);
  if (quick) drawn_quickly_.insert(id);
  // Before the cached copy, which may be a placeholder drawn for a request since dropped.
  if (!answered_.contains(id)) {
    // Drawn at this size as soon as it lands, also when asked already without a size (the
    // sidebar's Keep, a CoverColor), which would otherwise take a second fetch for it.
    if (!quick) {
      QList<std::pair<QSize, qreal>>& sizes = wanted_[id];
      if (!queued_.contains(id)) {
        sizes = {{tile, device_pixel_ratio}};
      } else if (!sizes.contains(std::pair{tile, device_pixel_ratio})) {
        sizes.append({tile, device_pixel_ratio});
      }
    }
    Request(id);
  }
  if (const auto cached = scaled_.constFind(scaled_key); cached != scaled_.constEnd())
    return *cached;

  // The zoom moving: the newest copy scaled quickly, and drawn smooth once it stops.
  if (quick) {
    if (const auto last = last_drawn_.constFind(id); last != last_drawn_.constEnd())
      return RefitQuickly(*last, tile, device_pixel_ratio);
  }
  if (thumbs_.contains(id)) {
    // Fetched again for this size, the last sharp copy stretched meanwhile (a settled zoom), else
    // the placeholder; never kept as its cover. One that failed waits for RetryFailed, or every
    // repaint would ask.
    if (!quick && !failed_.contains(id)) Refetch(id, tile, device_pixel_ratio);
    if (const auto loading = loading_.constFind(scaled_key); loading != loading_.constEnd())
      return *loading;
    const auto last = last_drawn_.constFind(id);
    return loading_
        .insert(scaled_key, last != last_drawn_.constEnd()
                                ? FitToTile(*last, tile, device_pixel_ratio)
                                : Placeholder(id, name, tile, device_pixel_ratio, source))
        .value();
  }
  const QPixmap cover = Placeholder(id, name, tile, device_pixel_ratio, source);
  KeepScaled(scaled_key, cover);
  return cover;
}

QPixmap ArtworkStore::Placeholder(const QString& id, const QString& name, QSize tile,
                                  qreal device_pixel_ratio, const QString& source) const {
  // Keyed on the id, not the name, so it survives a rename. An emulator's game shows its emulator.
  const SourceInfo* info = FindSourceInfo(source);
  const QPixmap logo = info != nullptr && info->kind == SourceInfo::Kind::Emulator
                           ? SourceLogo(*info, tile.width() / 2, device_pixel_ratio)
                           : QPixmap();
  // The size asked for and rounded like fitted art, so it's drawn 1:1 wherever a cover is.
  return FitToTile(PlaceholderCover(name, id, tile, device_pixel_ratio, logo), tile,
                   device_pixel_ratio);
}

void ArtworkStore::Refetch(const QString& id, QSize tile, qreal device_pixel_ratio) {
  QList<std::pair<QSize, qreal>>& sizes = wanted_[id];
  if (!sizes.contains(std::pair{tile, device_pixel_ratio}))
    sizes.append({tile, device_pixel_ratio});
  if (!queued_.contains(id)) refetching_.insert(id);
  Request(id);
}

void ArtworkStore::PrefetchCover(const QString& id, QSize tile, qreal device_pixel_ratio) {
  if (!thumbs_.contains(id) || scaled_.contains(ScaledKey(id, tile, device_pixel_ratio))) return;
  Refetch(id, tile, device_pixel_ratio);
}

void ArtworkStore::KeepScaled(const QString& key, const QPixmap& cover) {
  scaled_.insert(key, cover);
  loading_.remove(key);
  const QString id = key.section('@', 0, 0);
  if (library_.contains(id)) last_drawn_.insert(id, cover);
}

void ArtworkStore::Touch(const QString& id) {
  last_draw_ = clock_.elapsed();
  drawn_.insert(id, last_draw_);
  if (drawn_.size() <= kMaxDrawn || trim_queued_) return;
  // After the paint, so every tile it drew is marked first.
  trim_queued_ = true;
  QTimer::singleShot(0, this, &ArtworkStore::Trim);
}

void ArtworkStore::Trim() {
  trim_queued_ = false;
  // Down to kKeepDrawn at once, so this sort runs once per 50 new covers.
  // Anything drawn in the last second is on screen or just was, and stays however many that is.
  TrimTo(kKeepDrawn, clock_.elapsed() - 1000);
}

void ArtworkStore::ForgetDrawnBefore(qint64 mark) {
  TrimTo(0, mark);
  PaintedCovers::ForgetAll();
  ReturnMemory();
}

void ArtworkStore::ReturnMemory() {
  return_memory_.start();
}

void ArtworkStore::RetryFailed() {
  for (const QString& key : std::exchange(failed_, {})) {
    if (!thumbs_.contains(key)) {
      answered_.remove(key);
    } else if (WantsSidebarCopy(key) && !sidebar_.contains(key)) {
      refetching_.insert(key);
      Request(key);
    }
    if (key.contains('#')) {
      emit SlotArtChanged(key.section('#', 0, 0));
    } else {
      emit CoverChanged(key);
    }
  }
}

void ArtworkStore::TrimTo(int keep, qint64 recent) {
  std::vector<std::pair<qint64, QString>> by_use;
  by_use.reserve(drawn_.size());
  for (auto it = drawn_.cbegin(); it != drawn_.cend(); ++it)
    by_use.emplace_back(it.value(), it.key());
  std::ranges::sort(by_use);
  for (const auto& [used, old] : by_use) {
    if (drawn_.size() <= keep || used > recent) break;
    // A sidebar cover is on screen all along, however long since it was last drawn.
    if (queued_.contains(old) || kept_.contains(old)) continue;
    drawn_.remove(old);
    // A game's small copy stays for the sidebar and its color; a store title's goes too.
    InvalidateRendering(old.toStdString());
    if (library_.contains(old)) continue;
    Drop(old);
    answered_.remove(old);
    refetching_.remove(old);
  }
}

void ArtworkStore::PrefetchTitle(const QString& source, const QString& ref, QSize tile,
                                 qreal device_pixel_ratio) {
  const QString id = source + "-" + ref;
  titles_.insert(id, {source.toStdString(), ref.toStdString()});
  Touch(id);
  if (quick_ || queued_.contains(id)) return;
  const bool held = thumbs_.contains(id);
  // A placeholder is cached too, so only an answered title's copy counts.
  if (answered_.contains(id) && scaled_.contains(ScaledKey(id, tile, device_pixel_ratio))) return;
  if (answered_.contains(id) && !held) return;  // it has none
  wanted_[id] = {{tile, device_pixel_ratio}};
  if (held) refetching_.insert(id);
  Request(id, /*ahead=*/true);
}

QColor ArtworkStore::CoverColor(const QString& id) {
  if (const auto cached = colors_.constFind(id); cached != colors_.constEnd()) return *cached;
  if (!answered_.contains(id)) Request(id);
  QColor color;
  if (const auto art = thumbs_.constFind(id); art != thumbs_.constEnd())
    color = DominantColor(*art);
  if (!color.isValid()) color = PlaceholderBase(id);
  colors_.insert(id, color);
  return color;
}

QPixmap ArtworkStore::SlotArt(const std::string& id, const std::string& slot) {
  const QString key = SlotKey(QString::fromStdString(id), slot);
  if (QPixmap art = Held(key); !art.isNull()) return art;
  // A record that lists its art and leaves this slot out has none to ask for.
  const auto version = slot_versions_.constFind(key);
  if (!answered_.contains(key) && (version == slot_versions_.constEnd() || !version->isEmpty()))
    Request(key);
  return QPixmap();
}

bool ArtworkStore::LacksSlotArt(const std::string& id, const std::string& slot) const {
  const QString key = SlotKey(QString::fromStdString(id), slot);
  if (thumbs_.contains(key)) return false;
  const auto version = slot_versions_.constFind(key);
  return (version != slot_versions_.constEnd() && version->isEmpty()) || answered_.contains(key);
}

bool ArtworkStore::HasArtwork(const std::string& id) const {
  return thumbs_.contains(QString::fromStdString(id));
}

QPixmap ArtworkStore::RawArtwork(const std::string& id) const {
  return Held(QString::fromStdString(id));
}

void ArtworkStore::EnsureRequested(const std::string& id) {
  const QString key = QString::fromStdString(id);
  if (!answered_.contains(key)) Request(key);
}

void ArtworkStore::NoteArt(const std::string& id, const std::optional<ArtVersions>& art) {
  if (!art) return;
  const QString key = QString::fromStdString(id);
  for (const char* slot : kSlots) {
    const QString slot_key = SlotKey(key, slot);
    const auto found = art->find(slot);
    const QString version = found != art->end() ? QString::fromStdString(found->second) : QString();
    const auto known = slot_versions_.constFind(slot_key);
    if (known != slot_versions_.constEnd() && *known == version) continue;
    const bool first = known == slot_versions_.constEnd();
    slot_versions_.insert(slot_key, version);
    // Never asked for: SlotArt asks when wanted. A first version with an image in hand is that
    // image.
    if (first && (!answered_.contains(slot_key) || thumbs_.contains(slot_key))) continue;
    // Asked before: drop the old answer, and ask again if there's an image now.
    if (queued_.contains(slot_key)) {
      ask_again_.insert(slot_key);
      continue;
    }
    answered_.remove(slot_key);
    const bool had = Drop(slot_key);
    if (!version.isEmpty()) {
      Request(slot_key);
    } else if (had) {
      emit SlotArtChanged(key);
    }
  }
  const auto cover = art->find("cover");
  const QString version = cover != art->end() ? QString::fromStdString(cover->second) : QString();
  const auto known = versions_.constFind(key);
  const bool first = known == versions_.constEnd();
  if (!first && *known == version) return;
  versions_.insert(key, version);

  if (version.isEmpty()) {
    answered_.insert(key);
    if (Drop(key)) {
      InvalidateRendering(id);
      emit CoverChanged(key);
    }
    return;
  }
  if (queued_.contains(key)) {
    ask_again_.insert(key);  // its answer may be the old image
  } else if (answered_.contains(key) && (!first || !thumbs_.contains(key))) {
    // A first version with an image already in hand is that image.
    answered_.remove(key);
    Request(key);
  }
}

void ArtworkStore::Invalidate(const std::string& id) {
  const QString key = QString::fromStdString(id);
  Drop(key);
  answered_.remove(key);
  InvalidateRendering(id);
  Request(key);
  // The other slots are asked again by whoever draws them next.
  for (const char* slot : kSlots) {
    const QString slot_key = SlotKey(key, slot);
    answered_.remove(slot_key);
    slot_versions_.remove(slot_key);
    if (Drop(slot_key)) emit SlotArtChanged(key);
  }
}

void ArtworkStore::TitleArtworkReady(const std::string& id) {
  const QString key = QString::fromStdString(id);
  if (!titles_.contains(key) || thumbs_.contains(key)) return;
  if (queued_.contains(key)) {
    ask_again_.insert(key);  // its answer may predate the fetch
  } else if (answered_.contains(key)) {
    Invalidate(id);
  }
}

void ArtworkStore::InvalidateRendering(const std::string& id) {
  // Every scaled copy, not just the current tile size. A GIF starts again when next decoded.
  animations_.erase(QString::fromStdString(id));
  const QString prefix = QString::fromStdString(id) + '@';
  for (auto it = scaled_.begin(); it != scaled_.end();) {
    if (it.key().startsWith(prefix)) {
      it = scaled_.erase(it);
    } else {
      ++it;
    }
  }
  for (auto it = loading_.begin(); it != loading_.end();) {
    if (it.key().startsWith(prefix)) {
      it = loading_.erase(it);
    } else {
      ++it;
    }
  }
  last_drawn_.remove(QString::fromStdString(id));
  colors_.remove(QString::fromStdString(id));
}

void ArtworkStore::ThemeChanged() {
  const theme::Tokens& tokens = theme::Current();
  const auto drawn_with =
      std::tuple(tokens.radius_tile, tokens.placeholder_saturation, tokens.placeholder_value);
  if (drawn_with == drawn_with_) return;
  drawn_with_ = drawn_with;
  scaled_.clear();
  loading_.clear();
  last_drawn_.clear();
  colors_.clear();  // placeholders' colors follow the theme
}

void ArtworkStore::Request(const QString& id, bool ahead) {
  if (queued_.contains(id)) {
    // Drawn now: no longer behind the tiles below the screen.
    if (!ahead && ahead_.removeOne(id)) pending_.enqueue(id);
    return;
  }
  queued_.insert(id);
  (ahead ? ahead_ : pending_).enqueue(id);
  Pump();
}

bool ArtworkStore::NextRequest(QQueue<QString>& queue, QString* id) {
  const qint64 since = clock_.elapsed() - kStaleMs;
  while (!queue.isEmpty()) {
    QString next = queue.dequeue();
    // Only store titles: everything that draws them repaints on RequestsDropped.
    const auto used = drawn_.constFind(next);
    if (!titles_.contains(next) || library_.contains(next) || used == drawn_.constEnd() ||
        *used >= since) {
      *id = std::move(next);
      return true;
    }
    queued_.remove(next);
    wanted_.remove(next);
    refetching_.remove(next);
    // Still on screen if it is drawn again, which asks again.
    if (!drop_signal_queued_) {
      drop_signal_queued_ = true;
      QTimer::singleShot(0, this, [this] {
        drop_signal_queued_ = false;
        emit RequestsDropped();
      });
    }
  }
  return false;
}

void ArtworkStore::Pump() {
  QString id;
  while (in_flight_ < kMaxInFlight && (NextRequest(pending_, &id) || NextRequest(ahead_, &id))) {
    ++in_flight_;
    std::optional<std::pair<std::string, std::string>> title;
    if (const auto found = titles_.constFind(id); found != titles_.constEnd()) title = *found;
    // Fetched and decoded off the UI thread: a library's worth of covers
    // decoding here is what made the window stutter while they arrived.
    // Loaded from bytes, not a path: the image lives in mirad's own cache
    // directory, which the frontend has no business knowing.
    // "id#slot" is a SlotArt fetch; a plain id is the cover.
    const qsizetype hash = id.indexOf('#');
    const std::string game = (hash < 0 ? id : id.left(hash)).toStdString();
    const std::string slot = hash < 0 ? std::string("cover") : id.mid(hash + 1).toStdString();
    // Fitted to the tile there too: a smooth scale per cover on this thread is a stutter per cover.
    const QList<std::pair<QSize, qreal>> sizes =
        hash < 0 ? wanted_.value(id) : QList<std::pair<QSize, qreal>>();
    const int radius = theme::Current().radius_tile;
    const bool sidebar = WantsSidebarCopy(id);
    const bool hash_slot_cover = hash < 0;
    auto fetch = [game, slot, title, sizes, radius, sidebar, hash_slot_cover] {
      const ArtworkResult result = title ? api::GetTitleArtworkBlocking(title->first, title->second)
                                         : api::GetArtworkBlocking(game, slot);
      Decoded decoded;
      decoded.failed = !result.ok && !result.missing;
      if (!result.ok) return decoded;
      QByteArray bytes =
          QByteArray::fromRawData(result.bytes.data(), static_cast<qsizetype>(result.bytes.size()));
      QBuffer buffer(&bytes);
      QImageReader reader(&buffer);
      // Never drawn bigger than the largest tile on a HiDPI screen; a bigger image is decoded
      // straight at that size, which for a JPEG skips most of the work.
      const QSize size = reader.size();
      QSize decode = size.width() > kMaxArt.width() || size.height() > kMaxArt.height()
                         ? size.scaled(kMaxArt, Qt::KeepAspectRatio)
                         : size;
      // Only the tile sizes asked for, when nothing needs the whole image: a JPEG decodes at a
      // fraction of its size for a fraction of the work.
      if (!sidebar && !sizes.isEmpty() && size.isValid()) {
        QSize need;
        for (const auto& [tile, dpr] : sizes)
          need = need.expandedTo(size.scaled(tile * dpr, Qt::KeepAspectRatioByExpanding));
        if (need.width() < decode.width()) {
          decode = need;
          decoded.reduced = true;
        }
      }
      if (decode != size) reader.setScaledSize(decode);
      if (!reader.read(&decoded.image)) return Decoded();
      if (hash_slot_cover && reader.supportsAnimation() && reader.imageCount() > 1) {
        decoded.animated =
            QByteArray(result.bytes.data(), static_cast<qsizetype>(result.bytes.size()));
      } else if (hash_slot_cover) {
        // A store's frame around a still cover would show as lines along the tile's edges.
        decoded.image = TrimFrame(decoded.image);
      }
      decoded.thumb =
          decoded.image.scaled(kThumbArt, Qt::KeepAspectRatio, Qt::SmoothTransformation);
      for (const auto& [tile, dpr] : sizes)
        decoded.fitted.push_back(FitAnyToTile(decoded.image, tile, dpr, radius));
      if (sidebar) {
        const QSize size = decoded.image.size();
        decoded.sidebar =
            size.width() > kSidebarArt.width() || size.height() > kSidebarArt.height()
                ? decoded.image.scaled(kSidebarArt, Qt::KeepAspectRatio, Qt::SmoothTransformation)
                : decoded.image;
      }
      return decoded;
    };
    const int generation = generation_;
    async::Run<Decoded>(
        this, std::move(fetch), [this, id, hash, sizes, generation](Decoded decoded) {
          --in_flight_;
          if (generation != generation_) return Pump();  // asked before Release
          queued_.remove(id);
          // Answered covers all three outcomes on purpose: re-asking on every
          // repaint would turn an empty library into a request loop. Only
          // Invalidate reopens the question.
          answered_.insert(id);
          if (decoded.failed) {
            // What's held still stands: asked again once mirad is back, or now if it said there's
            // new art.
            wanted_.remove(id);
            refetching_.remove(id);
            if (ask_again_.remove(id)) {
              answered_.remove(id);
              Request(id);
            } else {
              failed_.insert(id);
            }
            return Pump();
          }
          failed_.remove(id);
          // Read before the image is moved out, which leaves it null.
          const bool found = !decoded.image.isNull();
          // Fetched again only for a size or for the sidebar: the same art, so what's drawn stays.
          const bool same_art = refetching_.remove(id) && !ask_again_.contains(id) && found;
          const QString game = hash < 0 ? id : id.left(hash);
          const bool had = thumbs_.contains(id);
          bool sidebar_missing = false;
          const QList<std::pair<QSize, qreal>> wanted = wanted_.take(id);
          QList<std::pair<QSize, qreal>> missing;
          if (found) {
            const QPixmap full = QPixmap::fromImage(std::move(decoded.image));
            // The same art fetched again for a size keeps its small copies: a new pixmap would read
            // as a new cover to the sidebar, which rebuilds its rows for one.
            if (!same_art || !thumbs_.contains(id))
              thumbs_.insert(id, QPixmap::fromImage(std::move(decoded.thumb)));
            if (WantsSidebarCopy(id) && (!same_art || !sidebar_.contains(id))) {
              if (!decoded.sidebar.isNull()) {
                sidebar_.insert(id, QPixmap::fromImage(std::move(decoded.sidebar)));
              } else if (decoded.reduced) {
                sidebar_missing = true;  // wanted after the fetch began: too small here
              } else {
                sidebar_.insert(
                    id, full.scaled(kSidebarArt, Qt::KeepAspectRatio, Qt::SmoothTransformation));
              }
            }
            if (hash < 0) {
              if (!same_art) InvalidateRendering(id.toStdString());
              if (!decoded.animated.isEmpty()) Animate(id, std::move(decoded.animated));
              for (const auto& size : wanted) {
                const auto& [tile, dpr] = size;
                const qsizetype fitted = sizes.indexOf(size);
                if (fitted >= 0 && fitted < static_cast<qsizetype>(decoded.fitted.size())) {
                  KeepScaled(ScaledKey(id, tile, dpr),
                             QPixmap::fromImage(std::move(decoded.fitted[fitted])));
                } else if (decoded.reduced) {
                  missing.append(size);  // asked for after the fetch began: too small here
                } else {
                  KeepScaled(ScaledKey(id, tile, dpr), FitToTile(full, tile, dpr));
                }
              }
            }
          } else {
            Drop(id);  // a refetch found it gone
            animations_.erase(id);
          }
          if (had || thumbs_.contains(id)) {
            if (hash >= 0) {
              emit SlotArtChanged(game);
            } else if (same_art && quick_) {
              // A zoom's next step draws from it anyway; a repaint now would only delay that step.
              drawn_quickly_.insert(id);  // announced once the zoom stops
            } else {
              if (!found) InvalidateRendering(id.toStdString());
              emit CoverChanged(id);
            }
          } else if (hash >= 0) {
            emit SlotArtChanged(game);  // it has none: what stands in for it can show
          }
          if (ask_again_.remove(id)) {
            answered_.remove(id);
            Request(id);
          } else if (!missing.isEmpty() || sidebar_missing) {
            // Added to, not replacing: a view drawing it at another size on CoverChanged may have
            // asked again already, and losing that size would ask for it forever.
            QList<std::pair<QSize, qreal>>& sizes = wanted_[id];
            for (const auto& size : missing)
              if (!sizes.contains(size)) sizes.append(size);
            refetching_.insert(id);
            Request(id);
          }
          Pump();
        });
  }
}

void ArtworkStore::Animate(const QString& id, QByteArray bytes) {
  auto animation = std::make_unique<Animation>();
  animation->bytes = std::move(bytes);
  animation->buffer = std::make_unique<QBuffer>(&animation->bytes);
  animation->movie = std::make_unique<QMovie>(animation->buffer.get());
  animation->drawn_at = clock_.elapsed();
  connect(animation->movie.get(), &QMovie::frameChanged, this, [this, id] { NextFrame(id); });
  animation->movie->start();
  animations_[id] = std::move(animation);
}

void ArtworkStore::NextFrame(const QString& id) {
  const auto playing = animations_.find(id);
  if (playing == animations_.end()) return;
  Animation& animation = *playing->second;
  // Out of sight a moment: paused until it's drawn again.
  if (clock_.elapsed() - animation.drawn_at > 1000) {
    animation.movie->setPaused(true);
    return;
  }
  const QPixmap frame = animation.movie->currentPixmap();
  if (frame.isNull()) return;
  // Only the sizes still drawn: a zoom passes through dozens, each of which would otherwise be
  // rendered again every frame from then on.
  const qint64 now = clock_.elapsed();
  std::erase_if(animation.sizes,
                [now](const Animation::Size& size) { return now - size.drawn_at > 1000; });
  for (const Animation::Size& size : animation.sizes) {
    KeepScaled(ScaledKey(id, size.tile, size.device_pixel_ratio),
               FitToTile(frame, size.tile, size.device_pixel_ratio, quick_));
  }
  emit CoverFrame(id);
}

}  // namespace mira_gui
