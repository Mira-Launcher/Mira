#include "GameTileDelegate.h"

#include <QAbstractItemView>
#include <QCache>
#include <QFontMetrics>
#include <QLinearGradient>
#include <QListView>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>
#include <QStandardItem>
#include <QTimer>
#include <QTransform>
#include <algorithm>
#include <cmath>

#include "../components/Badge.h"
#include "../components/TileView.h"
#include "../components/paint/Pill.h"
#include "../components/paint/Rail.h"
#include "../sources/Sources.h"
#include "../theme/Icons.h"
#include "../theme/Theme.h"
#include "ArtworkStore.h"
#include "GamePresentation.h"
#include "TitleRatings.h"

namespace mira_gui {
namespace {
// A cover partly gray, made once per cover drawn (its cache key) and bounded, so a store's long
// Not installed list costs about what scaling its covers does.
QPixmap Faded(const QPixmap& cover) {
  static QCache<qint64, QPixmap> faded(32 * 1024);  // KiB
  if (const QPixmap* known = faded.object(cover.cacheKey())) return *known;
  auto* made = new QPixmap(cover);
  {
    QPainter blend(made);
    blend.setOpacity(0.45);
    blend.drawImage(0, 0, cover.toImage().convertToFormat(QImage::Format_Grayscale8));
  }
  const QPixmap result = *made;
  faded.insert(cover.cacheKey(), made,
               std::max<qsizetype>(1, made->width() * made->height() * 4 / 1024));
  return result;
}

// `rect` moved by under a screen pixel so it starts on one. Text drawn between pixels is drawn
// differently at each offset: as a zoom moves a tile through them, its lines shimmer.
QRectF OnPixel(const QPainter* painter, const QRectF& rect) {
  const QTransform to_device = painter->deviceTransform();
  const QPointF at = to_device.map(rect.topLeft());
  const QPointF snapped(std::round(at.x()), std::round(at.y()));
  const QTransform from_device = to_device.inverted();
  return rect.translated(from_device.map(snapped) - from_device.map(at));
}

// `rect` covering whole screen pixels: its corner rounded to one, its size to whole ones, as a
// pixmap fitted to it is.
QRectF OnPixels(const QPainter* painter, const QRect& rect) {
  const QTransform to_device = painter->deviceTransform();
  const QRectF device = to_device.mapRect(QRectF(rect));
  const QRectF snapped(std::round(device.left()), std::round(device.top()),
                       std::round(device.width()), std::round(device.height()));
  return to_device.inverted().mapRect(snapped);
}

constexpr int kScrimHeight = 62;
constexpr int kActionHeight = 24;

// Taller under an install's two lines.
int ScrimHeight(int tile_height, bool installing) {
  return qMin(tile_height, installing ? kScrimHeight + 28 : kScrimHeight);
}

QLinearGradient ScrimGradient(const QRectF& scrim) {
  QLinearGradient gradient(scrim.bottomLeft(), scrim.topLeft());
  gradient.setColorAt(0.0, QColor(0, 0, 0, theme::Current().scrim_alpha));
  gradient.setColorAt(1.0, QColor(0, 0, 0, 0));
  return gradient;
}

// A cover with its scrim (and a not-set-up tile's dimming) painted onto it, within its own rounded
// edge, made once per cover and kept like Faded. Drawn over it through the tile's clip instead, the
// two antialiased edges stack: at a fractional scale the cover's edge row is left half darkened, a
// light line along a bright cover's bottom.
QPixmap Shaded(const QPixmap& cover, int scrim_height, bool not_set_up) {
  static QCache<QString, QPixmap> shaded(64 * 1024);  // KiB
  const QString key = QString("%1/%2/%3/%4")
                          .arg(cover.cacheKey())
                          .arg(scrim_height)
                          .arg(not_set_up)
                          .arg(theme::Current().scrim_alpha);
  if (const QPixmap* known = shaded.object(key)) return *known;
  auto* made = new QPixmap(cover);
  {
    QPainter paint(made);
    paint.setCompositionMode(QPainter::CompositionMode_SourceAtop);  // only over the cover
    const QSizeF size = made->deviceIndependentSize();
    if (not_set_up) paint.fillRect(QRectF(QPointF(), size), QColor(0, 0, 0, 110));
    const QRectF scrim(0, size.height() - scrim_height, size.width(), scrim_height);
    paint.fillRect(scrim, ScrimGradient(scrim));
  }
  const QPixmap result = *made;
  shaded.insert(key, made, std::max<qsizetype>(1, made->width() * made->height() * 4 / 1024));
  return result;
}

// What both layers of a tile go by.
struct TileLook {
  TileLook(const QPainter* painter, const QStyleOptionViewItem& option, const QModelIndex& index)
      : tokens(theme::Current()),
        selected(option.state & QStyle::State_Selected),
        hovered(option.state & QStyle::State_MouseOver),
        // The gap between tiles is this inset, not QListView::spacing: the grid cell stays the
        // size the zoom slider asked for either way. On hover, the tile grows into part of that
        // gap -- never past it, so it can't touch a neighbor -- and what's left of the gap becomes
        // room for a soft shadow, grown outward from the un-hovered inset so neither ever crosses
        // into the next cell.
        inset(tokens.tile_spacing),
        grow(hovered ? qMin(inset, 2) : 0),
        rect(option.rect.adjusted(inset - grow, inset - grow, -(inset - grow), -(inset - grow))),
        name(index.data(GameTileDelegate::NameRole).toString()),
        status(index.data(GameTileDelegate::StatusRole).toString().toStdString()),
        running(index.data(GameTileDelegate::RunningRole).toBool()),
        progress(index.data(GameTileDelegate::ProgressRole)),
        not_set_up(status == "not_set_up" && !running && !progress.isValid()),
        art(OnPixels(painter, rect)) {
    if (tokens.radius_tile > 0) {
      path.addRoundedRect(art, tokens.radius_tile, tokens.radius_tile);
    } else {
      path.addRect(art);
    }
  }

  const theme::Tokens& tokens;
  const bool selected;
  const bool hovered;
  const int inset;
  const int grow;
  const QRect rect;
  const QString name;
  const std::string status;
  const bool running;
  const QVariant progress;
  const bool not_set_up;
  // `rect` as drawn: on whole screen pixels, so its cover is drawn 1:1 and its edges alike in every
  // frame of a zoom.
  const QRectF art;
  QPainterPath path;
};

}  // namespace

void GameTileDelegate::PrefetchShown(QListView* view, ArtworkStore* artwork, QSize tile) {
  if (view == nullptr || artwork == nullptr || view->model() == nullptr || !view->isVisible() ||
      tile.isEmpty())
    return;
  const QRect shown = view->viewport()->visibleRegion().boundingRect();
  if (shown.isEmpty()) return;
  const QModelIndex first = view->indexAt(shown.topLeft());
  const int fit = std::max(1, shown.width() / tile.width()) * (shown.height() / tile.height() + 2);
  const qreal dpr = view->devicePixelRatioF();
  int fetched = 0;
  for (int row = first.isValid() ? first.row() : 0;
       row < view->model()->rowCount() && fetched < fit; ++row) {
    if (view->isRowHidden(row)) continue;
    ++fetched;
    const QModelIndex index = view->model()->index(row, 0);
    if (!index.data(Qt::DecorationRole).value<QPixmap>().isNull()) continue;  // its own cover
    const QStringList title = index.data(TitleCoverRole).toStringList();
    artwork->PrefetchCover(
        title.size() == 2 ? title[0] + "-" + title[1] : index.data(IdRole).toString(),
        CoverSize(tile), dpr);
  }
}

QSize GameTileDelegate::CoverSize(QSize tile) {
  const int inset = theme::Current().tile_spacing;
  return tile.shrunkBy(QMargins(inset, inset, inset, inset));
}

int GameTileDelegate::CoverWidth(int tile_width) {
  return tile_width - 2 * theme::Current().tile_spacing;
}

QRect GameTileDelegate::ActionRect(const QRect& cell, const QModelIndex& index) {
  if (index.data(ActionRole).toString().isEmpty()) return {};
  const int inset = theme::Current().tile_spacing;
  return QRect(cell.right() - inset - 6 - kActionHeight + 1, cell.top() + inset + 6, kActionHeight,
               kActionHeight);
}

void GameTileDelegate::SetTileProgress(
    QStandardItem& item, const std::optional<DownloadTracker::TileProgress>& installing,
    const QString& idle_action) {
  item.setData(installing ? QString() : idle_action, ActionRole);
  item.setData(!installing, ActionEnabledRole);
  item.setData(installing ? QVariant(installing->fraction) : QVariant(), ProgressRole);
  item.setData(installing ? QVariant(installing->status) : QVariant(), StatusTextRole);
  item.setData(installing ? QVariant(installing->detail) : QVariant(), ProgressDetailRole);
}

GameTileDelegate::GameTileDelegate(QObject* parent, QSize tile, ArtworkStore* artwork)
    : QStyledItemDelegate(parent), tile_(tile), artwork_(artwork) {}

void GameTileDelegate::SetTileSize(QSize tile) {
  tile_ = tile;
}

void GameTileDelegate::ShowNote(QAbstractItemView* view, const QString& id, const QString& text) {
  auto* delegate = dynamic_cast<GameTileDelegate*>(view->itemDelegate());
  if (delegate == nullptr) return;
  delegate->note_id_ = id;
  delegate->note_ = text;
  view->viewport()->update();
  QTimer::singleShot(3000, view, [view, delegate, id, text] {
    if (delegate->note_id_ != id || delegate->note_ != text) return;  // a newer note replaced it
    delegate->note_.clear();
    delegate->note_id_.clear();
    view->viewport()->update();
  });
}

QSize GameTileDelegate::sizeHint(const QStyleOptionViewItem&, const QModelIndex&) const {
  return tile_;
}

void GameTileDelegate::paint(QPainter* painter, const QStyleOptionViewItem& option,
                             const QModelIndex& index) const {
  PaintUnder(painter, option, index);
  DrawArt(painter, option, index, /*shaded=*/true);
  DrawOverlay(painter, option, index, /*scrim=*/false);
}

void GameTileDelegate::PaintArt(QPainter* painter, const QStyleOptionViewItem& option,
                                const QModelIndex& index) const {
  DrawArt(painter, option, index, /*shaded=*/false);
}

void GameTileDelegate::PaintOverlay(QPainter* painter, const QStyleOptionViewItem& option,
                                    const QModelIndex& index) const {
  DrawOverlay(painter, option, index, /*scrim=*/true);
}

QRect GameTileDelegate::ArtRect(const QStyleOptionViewItem& option) const {
  const int inset = theme::Current().tile_spacing;
  const int grow = option.state & QStyle::State_MouseOver ? qMin(inset, 2) : 0;
  return option.rect.adjusted(inset - grow, inset - grow, -(inset - grow), -(inset - grow));
}

void GameTileDelegate::PaintUnder(QPainter* painter, const QStyleOptionViewItem& option,
                                  const QModelIndex& index) const {
  const TileLook look(painter, option, index);
  if (look.rect.isEmpty()) return;
  const auto& [tokens, selected, hovered, inset, grow, rect, name, status, running, progress,
               not_set_up, art, path] = look;
  if (hovered) {
    painter->save();
    painter->setRenderHint(QPainter::Antialiasing);
    painter->setPen(Qt::NoPen);
    // Concentric, decreasingly transparent fills: each smaller one paints
    // over the middle of the last, leaving only its own outer ring visible
    // -- the usual cheap stand-in for a real blur. Capped to what's left of
    // the gap after grow above claimed its share, so it can't reach the
    // neighbor either.
    const int shadow_budget = qMax(1, inset - grow);
    for (int i = shadow_budget; i >= 1; --i) {
      painter->setBrush(QColor(0, 0, 0, 8 + (shadow_budget - i) * 6));
      const QRectF ring = art.adjusted(-i, -i, i, i);
      if (tokens.radius_tile > 0) {
        painter->drawRoundedRect(ring, tokens.radius_tile + i, tokens.radius_tile + i);
      } else {
        painter->drawRect(ring);
      }
    }
    painter->restore();
  }
}

void GameTileDelegate::DrawArt(QPainter* painter, const QStyleOptionViewItem& option,
                               const QModelIndex& index, bool shaded) const {
  const TileLook look(painter, option, index);
  if (look.rect.isEmpty()) return;
  const auto& [tokens, selected, hovered, inset, grow, rect, name, status, running, progress,
               not_set_up, art, path] = look;

  painter->save();
  painter->setRenderHint(QPainter::Antialiasing);
  painter->setClipPath(path);

  QPixmap cover = index.data(Qt::DecorationRole).value<QPixmap>();
  if (cover.isNull() && artwork_ != nullptr) {
    const qreal dpr = painter->device() != nullptr ? painter->device()->devicePixelRatioF() : 1.0;
    const QStringList title = index.data(TitleCoverRole).toStringList();
    const QSize size = CoverSize(tile_);
    cover = title.size() == 2 ? artwork_->TitleCover(title[0], title[1], name, size, dpr)
                              : artwork_->CoverById(index.data(IdRole).toString(), name, size, dpr,
                                                    index.data(SourceRole).toString());
  }
  // Not while it installs: its rail and lines are what's worth seeing.
  const bool dimmed = index.data(DimmedRole).toBool() && !hovered && !selected &&
                      !index.data(ProgressRole).isValid();
  const int scrim_height = ScrimHeight(rect.height(), progress.isValid());
  if (shaded && !cover.isNull() && !dimmed) {
    // One draw with the cover's own rounded edge, so nothing stacks on it.
    painter->restore();
    const QPixmap shaded_cover = Shaded(cover, scrim_height, not_set_up);
    painter->drawPixmap(art, shaded_cover, shaded_cover.rect());
    return;
  }
  if (cover.isNull()) {
    painter->fillRect(art, tokens.tile_placeholder);
  } else {
    if (dimmed) {
      painter->fillRect(art, theme::Page(tokens));
      painter->setOpacity(0.75);
      // Mid-zoom each frame's cover is a new copy: only see-through until it settles.
      const bool zooming = artwork_ != nullptr && artwork_->QuickScaling();
      const QPixmap shown = zooming ? cover : Faded(cover);
      painter->drawPixmap(art, shown, shown.rect());
      painter->setOpacity(1.0);
    } else {
      painter->drawPixmap(art, cover, cover.rect());
    }
  }

  if (not_set_up) painter->fillRect(art, QColor(0, 0, 0, 110));
  if (shaded) {
    const QRect scrim(rect.left(), rect.bottom() - scrim_height + 1, rect.width(), scrim_height);
    painter->fillRect(scrim, ScrimGradient(scrim));
  }
  painter->restore();
}

void GameTileDelegate::DrawOverlay(QPainter* painter, const QStyleOptionViewItem& option,
                                   const QModelIndex& index, bool scrim) const {
  const TileLook look(painter, option, index);
  if (look.rect.isEmpty()) return;
  const auto& [tokens, selected, hovered, inset, grow, rect, name, status, running, progress,
               not_set_up, art, path] = look;

  painter->save();
  painter->setRenderHint(QPainter::Antialiasing);

  // The scrim keeps a light cover from swallowing the title, at its own height so a zoom doesn't
  // stretch it. Clipped to the tile's path as the cover is (see Shaded for drawing it at rest).
  if (scrim) {
    const int height = ScrimHeight(rect.height(), progress.isValid());
    const QRect shade(rect.left(), rect.bottom() - height + 1, rect.width(), height);
    painter->save();
    painter->setClipPath(path);
    painter->fillRect(shade, ScrimGradient(shade));
    painter->restore();
  }

  // Between the title and the status line, which says how far along it is.
  if (progress.isValid()) {
    paint::Rail(*painter,
                OnPixel(painter, QRectF(rect.left() + 8, rect.bottom() - 40, rect.width() - 16, 4)),
                progress.toDouble(), tokens.accent, QColor(255, 255, 255, 40));
    if (progress.toDouble() < 0) {
      if (auto* view = dynamic_cast<TileView*>(const_cast<QWidget*>(option.widget)))
        view->KeepAnimating(rect);
    }
  }

  QFont title_font = theme::DesktopFont();  // not the text size: its slot is a fixed 18 px
  title_font.setWeight(QFont::DemiBold);
  painter->setFont(title_font);
  painter->setPen(QColor(255, 255, 255, 235));
  const QRect title_rect(rect.left() + 8,
                         rect.bottom() - (progress.isValid() ? 60
                                          : not_set_up       ? 25
                                                             : 36),
                         rect.width() - 16, 18);
  painter->drawText(OnPixel(painter, title_rect), Qt::AlignLeft | Qt::AlignVCenter,
                    QFontMetrics(title_font).elidedText(name, Qt::ElideRight, title_rect.width()));

  QFont small_font = option.font;
  small_font.setPixelSize(qMax(9, small_font.pixelSize() > 0 ? small_font.pixelSize() - 2 : 10));
  // An install: how far along under the rail, and its speed or size under that.
  if (progress.isValid()) {
    painter->setFont(small_font);
    const QFontMetrics metrics(small_font);
    const QRect status_rect(rect.left() + 8, rect.bottom() - 34, rect.width() - 16, 15);
    painter->setPen(QColor(255, 255, 255, 235));
    painter->drawText(OnPixel(painter, status_rect), Qt::AlignLeft | Qt::AlignVCenter,
                      metrics.elidedText(index.data(StatusTextRole).toString(), Qt::ElideRight,
                                         status_rect.width()));
    const QRect detail_rect(rect.left() + 8, rect.bottom() - 19, rect.width() - 16, 15);
    painter->setPen(QColor(255, 255, 255, 160));
    painter->drawText(OnPixel(painter, detail_rect), Qt::AlignLeft | Qt::AlignVCenter,
                      metrics.elidedText(index.data(ProgressDetailRole).toString(), Qt::ElideRight,
                                         detail_rect.width()));
  }

  // "Ready" says nothing worth a line on every tile, only a state that
  // needs attention (or Playing) earns one.
  const QString status_text = index.data(StatusTextRole).toString();
  // Only when nothing more pressing is on the line.
  const QString tools = index.data(ToolsRole).toString();
  // The source shares the status line: after the status, or alone and quieter without one.
  const SourceInfo* source =
      show_source_ ? FindSourceInfo(index.data(SourceRole).toString()) : nullptr;
  const QString host = index.data(HostRole).toString();  // the site a store's build comes from
  const QRect status_rect(rect.left() + 8, rect.bottom() - 19, rect.width() - 16, 15);
  const QFontMetrics small_metrics(small_font);
  if (not_set_up) {
    // Above the title, in place of the status line, whether or not that's shown.
    QFont badge_font = option.font;
    badge_font.setPixelSize(11);
    badge_font.setWeight(QFont::DemiBold);
    painter->setFont(badge_font);
    const QString label = StatusLabel(status);
    const int width =
        qMin(QFontMetrics(badge_font).horizontalAdvance(label) + 16, rect.width() - 16);
    const QRectF badge(rect.left() + 8, rect.bottom() - 49, width, 20);
    const QColor color = tokens.status_not_set_up;
    // Opaque, so it reads on any cover.
    const auto over_black = [&](qreal part) {
      return QColor::fromRgbF(color.redF() * part, color.greenF() * part, color.blueF() * part);
    };
    paint::Pill(*painter, OnPixel(painter, badge), 10, over_black(0.24), over_black(0.45));
    painter->setPen(color.lighter(115));
    painter->drawText(OnPixel(painter, badge), Qt::AlignCenter,
                      QFontMetrics(badge_font).elidedText(label, Qt::ElideRight, width - 8));
  } else if (!progress.isValid() && show_status_ &&
             (running || !tools.isEmpty() || status != "ready" || !status_text.isEmpty())) {
    painter->setFont(small_font);
    QColor dot = status_text.isEmpty() ? StatusColor(status) : tokens.status_setting_up;
    if (status_text.isEmpty() && !tools.isEmpty()) dot = tokens.running;
    painter->setPen(Qt::NoPen);
    painter->setBrush(dot.lighter(160));
    painter->drawEllipse(
        OnPixel(painter, QRectF(status_rect.left(), status_rect.center().y() - 3, 6, 6)));
    painter->setPen(QColor(255, 255, 255, 170));
    QString line = !status_text.isEmpty() ? status_text
                   : running ? QString(index.data(AppRole).toBool() ? "Running" : "Playing")
                   : !tools.isEmpty() ? tools
                                      : StatusLabel(status);
    if (source != nullptr) line += " · " + source->name;
    const QRect text_rect = status_rect.adjusted(12, 0, 0, 0);
    painter->drawText(OnPixel(painter, text_rect), Qt::AlignLeft | Qt::AlignVCenter,
                      small_metrics.elidedText(line, Qt::ElideRight, text_rect.width()));
  } else if (const QVariant review = index.data(ReviewRole);
             !progress.isValid() && (source != nullptr || review.isValid() || !host.isEmpty())) {
    // "Steam", "97% positive", or "Epic Games · 97%" with the share in its review group's color.
    painter->setFont(small_font);
    const QColor muted(255, 255, 255, 128);
    QRect rest = status_rect;
    const auto draw = [&](const QString& text, const QColor& color) {
      if (text.isEmpty() || rest.width() <= 0) return;
      const QString shown = small_metrics.elidedText(text, Qt::ElideRight, rest.width());
      painter->setPen(color);
      painter->drawText(OnPixel(painter, rest), Qt::AlignLeft | Qt::AlignVCenter, shown);
      rest.setLeft(rest.left() + small_metrics.horizontalAdvance(shown));
    };
    QStringList names;
    if (source != nullptr) names << source->name;
    if (!host.isEmpty()) names << host;
    draw(names.join(" · ") + (review.isValid() && !names.isEmpty() ? " · " : ""), muted);
    if (review.isValid()) {
      draw(QString("%1%").arg(review.toInt()),
           ReviewBucketColor(ReviewBucketOfShare(review.toInt())));
      if (source == nullptr) draw(" positive", muted);
    }
  }

  // Unrated titles show no tier: "Not rated yet" says nothing a missing pill doesn't.
  if (const std::string tier = index.data(ProtonDbRole).toString().toStdString();
      !ProtonDbFilterTier(tier).empty()) {
    const QString label = ProtonDbTierName(ProtonDbFilterTier(tier));
    const QRect badge(rect.topLeft() + QPoint(6, 6), FilledBadgeSize(option.font, label));
    PaintFilledBadge(*painter, OnPixel(painter, badge), option.font, label,
                     ProtonDbTierColor(tier));
  }

  if (const QRect pill = ActionRect(option.rect, index); !pill.isNull()) {
    const bool enabled = index.data(ActionEnabledRole).toBool();
    const QColor ink = enabled ? tokens.on_accent : QColor(255, 255, 255, 200);
    painter->setPen(Qt::NoPen);
    painter->setBrush(enabled ? tokens.accent : QColor(0, 0, 0, 150));
    painter->drawEllipse(OnPixel(painter, pill));
    constexpr int kGlyph = 14;
    const qreal dpr = painter->device() != nullptr ? painter->device()->devicePixelRatioF() : 1.0;
    QRect glyph(0, 0, kGlyph, kGlyph);
    glyph.moveCenter(pill.center());
    const QPixmap icon =
        icons::For(index.data(ActionGlyphRole).isValid()
                       ? static_cast<icons::Glyph>(index.data(ActionGlyphRole).toInt())
                       : icons::Glyph::Download,
                   ink)
            .pixmap(QSize(kGlyph, kGlyph), dpr);
    // 1:1, on a screen pixel.
    painter->drawPixmap(QRectF(OnPixel(painter, glyph).topLeft(), icon.deviceIndependentSize()),
                        icon, icon.rect());
  }

  if (!note_.isEmpty() && index.data(IdRole).toString() == note_id_) {
    QFont note_font = option.font;
    note_font.setWeight(QFont::DemiBold);
    painter->setFont(note_font);
    const QFontMetrics metrics(note_font);
    // Wraps on a narrow tile rather than cutting the words off.
    const QRect text = metrics.boundingRect(QRect(0, 0, rect.width() - 32, rect.height()),
                                            Qt::AlignCenter | Qt::TextWordWrap, note_);
    const QRect pill(rect.center().x() - (text.width() + 20) / 2,
                     rect.center().y() - (text.height() + 12) / 2, text.width() + 20,
                     text.height() + 12);
    painter->setPen(Qt::NoPen);
    painter->setBrush(QColor(0, 0, 0, 200));
    painter->drawRoundedRect(OnPixel(painter, pill), 12, 12);
    painter->setPen(QColor(255, 255, 255, 240));
    painter->drawText(OnPixel(painter, pill), Qt::AlignCenter | Qt::TextWordWrap, note_);
  }

  // Border last, so selection reads on top of the artwork.
  painter->setBrush(Qt::NoBrush);
  if (running) {
    painter->setPen(QPen(tokens.running, 2));
    painter->drawPath(path);
  }
  if (selected) {
    painter->setPen(QPen(tokens.accent, 3));
    painter->drawPath(path);
  } else if (hovered) {
    painter->setPen(QPen(QColor(255, 255, 255, 80), 2));
    painter->drawPath(path);
  }
  painter->restore();
}

}  // namespace mira_gui
