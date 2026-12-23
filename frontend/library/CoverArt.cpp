#include "CoverArt.h"

#include <QFont>
#include <QLinearGradient>
#include <QPainter>
#include <QRegularExpression>
#include <QStringList>
#include <algorithm>
#include <cmath>
#include <vector>

#include "../theme/Theme.h"

namespace mira_gui {

QColor PlaceholderBase(const QString& seed) {
  const int hue = static_cast<int>(qHash(seed) % 360u);
  const theme::Tokens& tokens = theme::Current();
  return QColor::fromHsv(hue, tokens.placeholder_saturation, tokens.placeholder_value);
}

QString CoverInitials(const QString& name) {
  QString initials;
  const QStringList words = name.split(QRegularExpression("[\\s_\\-:]+"), Qt::SkipEmptyParts);
  for (const QString& word : words) {
    if (word.isEmpty() || !word.at(0).isLetterOrNumber()) continue;
    initials.append(word.at(0).toUpper());
    if (initials.size() == 2) break;
  }
  if (initials.isEmpty() && !name.isEmpty()) initials = name.left(1).toUpper();
  return initials;
}

void DrawFitted(QPainter* painter, const QPointF& centre, qreal side, const QPixmap& pixmap) {
  const QSizeF fit = pixmap.deviceIndependentSize().scaled(side, side, Qt::KeepAspectRatio);
  painter->drawPixmap(QRectF(centre - QPointF(fit.width() / 2, fit.height() / 2), fit), pixmap,
                      pixmap.rect());
}

QPixmap PlaceholderCover(const QString& name, const QString& seed, QSize size, qreal dpr,
                         const QPixmap& logo) {
  if (size.isEmpty()) return QPixmap();

  QPixmap pixmap(size * dpr);
  pixmap.setDevicePixelRatio(dpr);
  pixmap.fill(Qt::transparent);

  const QColor base = PlaceholderBase(seed);
  QLinearGradient gradient(0, 0, size.width(), size.height());
  gradient.setColorAt(0.0, base.lighter(135));
  gradient.setColorAt(1.0, base.darker(150));

  QPainter painter(&pixmap);
  painter.setRenderHint(QPainter::Antialiasing);
  painter.fillRect(QRect(QPoint(0, 0), size), gradient);

  // A single off-centre band, angled, so two covers with neighbouring hues
  // still read as different tiles at a glance.
  painter.save();
  painter.setPen(Qt::NoPen);
  painter.setBrush(QColor(255, 255, 255, 16));
  painter.translate(size.width() * 0.5, size.height() * 0.5);
  painter.rotate(-28.0 + static_cast<int>(qHash(seed) % 56u));
  painter.drawRect(QRect(-size.width(), -size.height() / 12, size.width() * 2, size.height() / 6));
  painter.restore();

  // Biased upward: the bottom of a tile is where the title scrim goes.
  const QRect face(0, 0, size.width(), size.height() - size.height() / 6);
  if (!logo.isNull()) {
    DrawFitted(&painter, QRectF(face).center(), size.width() * 0.45, logo);
    return pixmap;
  }
  QFont font = painter.font();
  font.setPixelSize(qMax(16, size.height() / 4));
  font.setWeight(QFont::DemiBold);
  painter.setFont(font);
  painter.setPen(QColor(255, 255, 255, 190));
  painter.drawText(face, Qt::AlignCenter, CoverInitials(name));

  return pixmap;
}

QPixmap BlurredCover(const QPixmap& cover, QSize size, Qt::Alignment part, int shrink) {
  QPixmap few = cover.scaled(size / 64, Qt::KeepAspectRatioByExpanding, Qt::SmoothTransformation);
  few.setDevicePixelRatio(1);
  QPixmap out(size / shrink);
  // Drawn at its place in the whole wash, so what's cropped off is never held.
  const QSizeF whole = QSizeF(few.size()).scaled(out.size(), Qt::KeepAspectRatioByExpanding);
  const QPointF at = part.testFlag(Qt::AlignTop) ? QPointF(0, 0)
                                                 : QPointF((out.width() - whole.width()) / 2,
                                                           (out.height() - whole.height()) / 2);
  out.fill(Qt::transparent);
  QPainter painter(&out);
  painter.setRenderHint(QPainter::SmoothPixmapTransform);
  painter.drawPixmap(QRectF(at, whole), few, QRectF(few.rect()));
  return out;
}

QColor MainColor(const QImage& art, bool* grey_art) {
  const QImage small = art.scaled(24, 36, Qt::IgnoreAspectRatio, Qt::FastTransformation)
                           .convertToFormat(QImage::Format_RGB32);
  struct Bucket {
    double vivid = 0, r = 0, g = 0, b = 0;
    int count = 0;
  };
  constexpr int kHues = 12;
  Bucket buckets[kHues];
  Bucket grey;
  const int total = small.width() * small.height();
  for (int y = 0; y < small.height(); ++y) {
    for (int x = 0; x < small.width(); ++x) {
      const QColor pixel = QColor::fromRgb(small.pixel(x, y));
      const double vivid = pixel.hsvSaturationF() * pixel.valueF();
      Bucket& bucket = vivid < 0.12 ? grey : buckets[std::max(0, pixel.hsvHue()) * kHues / 360];
      bucket.vivid += vivid;
      bucket.r += pixel.red();
      bucket.g += pixel.green();
      bucket.b += pixel.blue();
      ++bucket.count;
    }
  }
  const Bucket* best = nullptr;
  double best_score = 0;
  for (const Bucket& bucket : buckets) {
    if (bucket.count == 0) continue;
    const double score =
        bucket.vivid / std::sqrt(double(bucket.count) * total);  // mean vividness x sqrt(share)
    if (score > best_score) best_score = score, best = &bucket;
  }
  if (best == nullptr || best->count * 25 < total)
    best = grey.count > 0 ? &grey : best;  // under 4%: grey art
  if (best == nullptr) return QColor();
  if (grey_art != nullptr) *grey_art = best == &grey;
  return QColor(qRound(best->r / best->count), qRound(best->g / best->count),
                qRound(best->b / best->count));
}

QColor BackdropColor(const QImage& art) {
  if (art.isNull()) return QColor();
  const QImage small = art.scaled(kBackdropSample, Qt::IgnoreAspectRatio, Qt::SmoothTransformation)
                           .convertToFormat(QImage::Format_RGB32);
  const int band = 6;  // about a tenth of the art on each side
  struct Group {
    double r = 0, g = 0, b = 0;
    int count = 0;
    QRgb Mean() const { return qRgb(qRound(r / count), qRound(g / count), qRound(b / count)); }
  };
  // 4 bits a channel, then each bin joins the biggest group within reach, so a gradient or a
  // texture's shades of one backdrop count as one color.
  std::vector<Group> bins(4096);
  int total = 0;
  for (int y = 0; y < small.height(); ++y) {
    for (int x = 0; x < small.width(); ++x) {
      if (x >= band && x < small.width() - band && y >= band && y < small.height() - band) continue;
      const QRgb pixel = small.pixel(x, y);
      Group& bin = bins[(qRed(pixel) >> 4) << 8 | (qGreen(pixel) >> 4) << 4 | qBlue(pixel) >> 4];
      bin.r += qRed(pixel), bin.g += qGreen(pixel), bin.b += qBlue(pixel), ++bin.count;
      ++total;
    }
  }
  std::erase_if(bins, [](const Group& bin) { return bin.count == 0; });
  std::sort(bins.begin(), bins.end(),
            [](const Group& a, const Group& b) { return a.count > b.count; });
  const auto distance = [](QRgb a, QRgb b) {
    const int dr = qRed(a) - qRed(b), dg = qGreen(a) - qGreen(b), db = qBlue(a) - qBlue(b);
    return dr * dr + dg * dg + db * db;
  };
  std::vector<Group> groups;
  for (const Group& bin : bins) {
    auto near = std::find_if(groups.begin(), groups.end(), [&](const Group& group) {
      return distance(group.Mean(), bin.Mean()) < 48 * 48;
    });
    if (near == groups.end()) {
      groups.push_back(bin);
    } else {
      near->r += bin.r, near->g += bin.g, near->b += bin.b, near->count += bin.count;
    }
  }
  const Group& top =
      *std::max_element(groups.begin(), groups.end(),
                        [](const Group& a, const Group& b) { return a.count < b.count; });
  const QColor color = QColor::fromRgb(top.Mean());
  if (top.count * 10 >= total * 4) return color;
  return QColor::fromHsvF(color.hsvHueF(), color.hsvSaturationF() * 0.7, color.valueF() * 0.85);
}

namespace {
struct Line {
  double mean[3] = {};
  double spread = 0;  // the largest channel's standard deviation
};

// Row `at` of `image`, or its column when `column`.
Line ReadLine(const QImage& image, int at, bool column) {
  const int length = column ? image.height() : image.width();
  double sum[3] = {}, squares[3] = {};
  for (int i = 0; i < length; ++i) {
    const QRgb pixel = column ? image.pixel(at, i) : image.pixel(i, at);
    const int channels[3] = {qRed(pixel), qGreen(pixel), qBlue(pixel)};
    for (int c = 0; c < 3; ++c) {
      sum[c] += channels[c];
      squares[c] += channels[c] * channels[c];
    }
  }
  Line line;
  for (int c = 0; c < 3; ++c) {
    line.mean[c] = sum[c] / length;
    line.spread = std::max(
        line.spread, std::sqrt(std::max(0.0, squares[c] / length - line.mean[c] * line.mean[c])));
  }
  return line;
}

// How many flat lines from one edge make a frame: flat, at most `limit`, and set apart from the
// picture inside by a clear change of color.
int FrameDepth(const QImage& image, bool column, bool from_end) {
  const int count = column ? image.width() : image.height();
  const int limit = count * 3 / 100;
  const auto line = [&](int i) { return ReadLine(image, from_end ? count - 1 - i : i, column); };
  int depth = 0;
  while (depth <= limit && line(depth).spread < 10) ++depth;
  if (depth == 0 || depth > limit) return 0;
  double band[3] = {}, inside[3] = {};
  for (int i = 0; i < depth; ++i)
    for (int c = 0; c < 3; ++c) band[c] += line(i).mean[c] / depth;
  const int beyond = std::min(3, count - depth);
  for (int i = depth; i < depth + beyond; ++i)
    for (int c = 0; c < 3; ++c) inside[c] += line(i).mean[c] / beyond;
  for (int c = 0; c < 3; ++c)
    if (std::abs(band[c] - inside[c]) > 40) return depth;
  return 0;
}
}  // namespace

QImage TrimFrame(const QImage& art) {
  if (art.width() < 8 || art.height() < 8) return art;
  const QImage plain = art.convertToFormat(QImage::Format_RGB32);
  const int top = FrameDepth(plain, false, false);
  const int bottom = FrameDepth(plain, false, true);
  const int left = FrameDepth(plain, true, false);
  const int right = FrameDepth(plain, true, true);
  if (top + bottom + left + right == 0) return art;
  return art.copy(left, top, art.width() - left - right, art.height() - top - bottom);
}

QColor DominantColor(const QPixmap& art) {
  bool grey = false;
  const QColor mean = MainColor(art.toImage(), &grey);
  if (!mean.isValid()) return mean;
  const int saturation =
      grey ? std::min(mean.hsvSaturation(), 40) : std::max(mean.hsvSaturation(), 115);
  return QColor::fromHsv(mean.hsvHue(), saturation, std::clamp(mean.value(), 158, 216));
}

}  // namespace mira_gui
