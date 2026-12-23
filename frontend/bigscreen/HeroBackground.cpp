#include "HeroBackground.h"

#include <QGuiApplication>
#include <QLinearGradient>
#include <QPaintEvent>
#include <QPainter>
#include <QScreen>
#include <QUrl>
#include <QVideoFrame>
#include <algorithm>
#include <utility>

#include "../client/api/Artwork.h"
#include "../components/Motion.h"
#include "../library/CoverArt.h"
#include "../theme/Theme.h"
#include "BigScreenWindow.h"
#include "Paint.h"

namespace mira_gui::bigscreen {

namespace {

constexpr int kTrailerFadeMs = 900;  // in from the first frame's blur, and back out

}  // namespace

HeroBackground::HeroBackground(BigScreenWindow* window) : QWidget(window), window_(window) {
  setAttribute(Qt::WA_TransparentForMouseEvents);
  fade_.setEasingCurve(QEasingCurve::OutCubic);
  fade_.setStartValue(0.0);
  fade_.setEndValue(1.0);
  connect(&fade_, &QVariantAnimation::valueChanged, this, [this] { update(); });
  // Fetched once focus rests, not for every game scrolled past.
  load_.setSingleShot(true);
  load_.setInterval(150);
  connect(&load_, &QTimer::timeout, this, &HeroBackground::LoadHero);

  trailer_fade_.setStartValue(0.0);
  trailer_fade_.setEndValue(1.0);
  connect(&trailer_fade_, &QVariantAnimation::valueChanged, this, [this] { update(); });
  connect(&trailer_fade_, &QVariantAnimation::finished, this, [this] {
    if (trailer_fade_.direction() != QAbstractAnimation::Backward) return;
    frame_ = {};
    frame_blur_ = {};
    update();
  });
  volume_fade_.setDuration(300);
  volume_fade_.setEndValue(0.0);
  connect(&volume_fade_, &QVariantAnimation::valueChanged, this, [this](const QVariant& value) {
    if (audio_ != nullptr) audio_->setVolume(float(value.toDouble()));
  });
  connect(&volume_fade_, &QVariantAnimation::finished, this, [this] {
    if (player_ != nullptr && (playing_key_ != key_ || key_.isEmpty())) player_->stop();
  });

  // Loaded soon after focus lands, then held unseen until the start delay has passed.
  trailer_delay_.setSingleShot(true);
  connect(&trailer_delay_, &QTimer::timeout, this, [this] {
    if (trailer_key_.isEmpty() || !window_->isActiveWindow()) return;
    const QString key = trailer_key_;
    api::GetMetadataAsync(this, key.toStdString(), [this, key](GameMetadataResult result) {
      if (key != trailer_key_ || !result.ok || result.metadata.trailers.empty() || held_ ||
          !window_->isActiveWindow())
        return;
      CreatePlayer();
      const FrontendPrefs& prefs = window_->prefs();
      skip_us_ = std::max(0, prefs.big_screen_trailer_skip_ms.value_or(3000)) * qint64{1000};
      volume_fade_.stop();
      playing_key_ = key;
      audio_->setMuted(true);  // until it shows
      audio_->setVolume(std::clamp(prefs.big_screen_trailer_volume.value_or(50), 0, 100) / 100.0);
      player_->setSource(QUrl(QString::fromStdString(result.metadata.trailers[0])));
      // The opening plays through fast and unseen: seeking a stream takes seconds.
      player_->setPlaybackRate(skip_us_ > 0 ? 4.0 : 1.0);
      player_->play();
    });
  });
  // A trailer that couldn't load while big screen was in the background loads once it's back.
  connect(qApp, &QGuiApplication::focusWindowChanged, this, [this] {
    if (window_->isActiveWindow() && !held_ && !trailer_key_.isEmpty() && trailer_key_ == key_ &&
        playing_key_ != key_ && !trailer_delay_.isActive()) {
      trailer_delay_.start(kLoadAfterMs);
    }
  });
  trailer_reveal_.setSingleShot(true);
  connect(&trailer_reveal_, &QTimer::timeout, this, [this] {
    due_ = true;
    if (ready_.isValid()) Reveal();
  });
}

void HeroBackground::Reveal() {
  reveal_ = true;
  emit ShowcaseChanged();
  ShowFrame(std::exchange(ready_, {}));
  if (player_->playbackState() == QMediaPlayer::PausedState && window_->isActiveWindow())
    player_->play();
}

void HeroBackground::ShowFrame(const QVideoFrame& frame) {
  QImage image = frame.toImage();
  if (image.isNull()) return;
  const bool first = frame_.isNull();
  if (first) {
    audio_->setMuted(!window_->prefs().big_screen_trailer_sound.value_or(false));
    // Blurred from a small copy, so it costs next to nothing.
    frame_blur_ = BlurredCover(
        QPixmap::fromImage(image.scaled(320, 180, Qt::KeepAspectRatio, Qt::FastTransformation)),
        QSize(480, 270));
  }
  frame_ = std::move(image);
  if (first) {
    trailer_fade_.setDirection(QAbstractAnimation::Forward);
    StartAnimation(&trailer_fade_, kTrailerFadeMs);
  }
  update();
}

void HeroBackground::StartWaiting() {
  const bool was_showcasing = reveal_;
  reveal_ = false;
  due_ = false;
  ready_ = {};
  trailer_reveal_.stop();
  trailer_delay_.stop();
  if (!held_) {
    const int delay = std::max(0, window_->prefs().big_screen_trailer_delay_ms.value_or(3000));
    if (!trailer_key_.isEmpty()) trailer_reveal_.start(delay);
    if (!trailer_key_.isEmpty()) trailer_delay_.start(std::min(delay, kLoadAfterMs));
  }
  if (was_showcasing) emit ShowcaseChanged();
}

void HeroBackground::Hold(bool on) {
  if (std::exchange(held_, on) == on) return;
  if (on) StopTrailer();
  StartWaiting();
  update();
}

void HeroBackground::Leave() {
  if (key_.isEmpty()) return;
  key_.clear();
  trailer_key_.clear();
  StopTrailer();
  trailer_reveal_.stop();
  if (std::exchange(reveal_, false)) emit ShowcaseChanged();
  update();
}

void HeroBackground::StopTrailer() {
  trailer_delay_.stop();
  playing_key_.clear();  // its frames are dropped from here on
  ready_ = {};
  // A trailer with sound fades out; a silent one just stops.
  if (player_ != nullptr && player_->playbackState() == QMediaPlayer::PlayingState &&
      !audio_->isMuted()) {
    volume_fade_.stop();
    volume_fade_.setStartValue(double(audio_->volume()));
    volume_fade_.start();
  } else if (player_ != nullptr) {
    player_->stop();
  }
  frame_ = {};
  frame_blur_ = {};
  trailer_fade_.stop();
}

void HeroBackground::Show(const Item& item) {
  if (item.key == key_) return;
  key_ = item.key;
  StopTrailer();
  trailer_fade_.setDirection(QAbstractAnimation::Forward);
  trailer_fade_.setCurrentTime(0);
  const bool trailers = window_->prefs().big_screen_trailers.value_or(true);
  trailer_key_ = item.game && trailers ? key_ : QString();
  StartWaiting();
  // Picked once per game, from its cover: the art behind changes as the full hero arrives, and the
  // focus color mustn't change with it.
  SetAccent(window_->Accent(item));

  const auto hero = heroes_.constFind(key_);
  if (hero != heroes_.constEnd() && !logos_.contains(key_)) LoadLogo(key_);
  if (hero != heroes_.constEnd() && !hero->isNull()) return Fade(*hero);
  Fade(Blurred(item));
  if (hero == heroes_.constEnd()) load_.start();
}

void HeroBackground::Fade(const QPixmap& art) {
  previous_ = current_;
  current_ = art;
  emit ArtChanged();
  fade_.stop();
  StartAnimation(&fade_, 500);
}

void HeroBackground::LoadHero() {
  const QString key = key_;
  LoadLogo(key);
  // ArtworkStore keeps only a small copy of most heroes, too coarse for a whole screen.
  // Decoded at the screen's size: a 4K hero is 33 MB unpacked.
  api::GetArtworkImageAsync(
      this, key.toStdString(), "hero",
      [this, key](QImage image) {
        if (heroes_.size() >= kKeepHeroes) heroes_.clear();
        const QPixmap hero = image.isNull() ? QPixmap() : QPixmap::fromImage(std::move(image));
        if (hero.isNull() && Listed(key, "hero")) return;  // failed: asked again next time
        heroes_.insert(key, hero);
        if (key == key_ && !hero.isNull()) Fade(hero);
      },
      ScreenSize());
}

bool HeroBackground::Listed(const QString& key, const std::string& slot) const {
  const Item item = window_->Find(key);
  return item.game && item.game->art && item.game->art->contains(slot);
}

void HeroBackground::LoadLogo(const QString& key) {
  if (logos_.contains(key)) return;
  // Drawn at most a few rows tall.
  api::GetArtworkImageAsync(
      this, key.toStdString(), "logo",
      [this, key](QImage image) {
        if (image.isNull() && Listed(key, "logo")) return;
        if (logos_.size() >= kKeepLogos) logos_.clear();
        logos_.insert(key, image.isNull() ? QPixmap() : QPixmap::fromImage(std::move(image)));
        emit ArtChanged();
      },
      QSize(ScreenSize().width(), ScreenSize().height() / 4));
}

// Made on the first trailer: loading Qt's media backend pulls in FFmpeg, which big screen
// shouldn't depend on just to open.
void HeroBackground::CreatePlayer() {
  if (player_ != nullptr) return;
  player_ = new QMediaPlayer(this);
  sink_ = new QVideoSink(this);
  audio_ = new QAudioOutput(this);
  player_->setAudioOutput(audio_);
  player_->setVideoSink(sink_);
  connect(sink_, &QVideoSink::videoFrameChanged, this, [this](const QVideoFrame& frame) {
    if (trailer_key_ != key_ || playing_key_ != key_) return;
    // Skips the rating card and logos most trailers open with.
    if (frame.startTime() >= 0 && frame.startTime() < skip_us_) return;
    if (player_->playbackRate() != 1.0) player_->setPlaybackRate(1.0);
    if (reveal_) return ShowFrame(frame);
    // The first frame past the skip: the trailer is ready, so nothing on screen moves for it
    // before it can play. It waits here, paused, until the start delay has passed.
    if (ready_.isValid()) return;
    if (window_->prefs().big_screen_trailer_hd_only.value_or(false) && frame.height() < 720) {
      player_->stop();
      trailer_key_.clear();
      return;
    }
    if (player_->playbackState() == QMediaPlayer::PlayingState) player_->pause();
    ready_ = frame;
    if (due_) Reveal();
  });
  connect(player_, &QMediaPlayer::mediaStatusChanged, this,
          [this](QMediaPlayer::MediaStatus status) {
            if (status == QMediaPlayer::LoadedMedia && player_->duration() <= kSkipFromMs) {
              skip_us_ = 0;
              player_->setPlaybackRate(1.0);
            }
            if (status == QMediaPlayer::EndOfMedia || status == QMediaPlayer::InvalidMedia)
              EndTrailer();
          });
  connect(player_, &QMediaPlayer::errorOccurred, this, [this] { EndTrailer(); });
  // Trailers play only while the window has focus.
  connect(qApp, &QGuiApplication::focusWindowChanged, this, [this] {
    const bool active = window_->isActiveWindow();
    if (!active && player_->playbackState() == QMediaPlayer::PlayingState) player_->pause();
    if (active && reveal_ && player_->playbackState() == QMediaPlayer::PausedState) player_->play();
  });
}

void HeroBackground::EndTrailer() {
  if (player_ != nullptr) player_->stop();
  ready_ = {};
  // The rows come back up with the hero once the trailer is over.
  if (std::exchange(reveal_, false)) emit ShowcaseChanged();
  trailer_fade_.setDirection(QAbstractAnimation::Backward);
  StartAnimation(&trailer_fade_, kTrailerFadeMs);
}

// The screen's size in pixels: the widget's own size is still the default until big screen
// goes full screen, which can be after the first hero is fetched.
QSize HeroBackground::ScreenSize() const {
  const QScreen* shown = window_->screen();
  return shown == nullptr ? QSize() : shown->size() * shown->devicePixelRatio();
}

void HeroBackground::Release() {
  heroes_.clear();
  logos_.removeIf([this](const auto& logo) { return logo.key() != key_; });
  previous_ = QPixmap();
  scene_ = QPixmap();
  if (player_ == nullptr) return;
  // Stopping keeps the trailer's file open and its frames buffered.
  volume_fade_.stop();
  player_->stop();
  player_->setSource(QUrl());
}

void HeroBackground::SetRowsDrop(double drop) {
  if (drop == rows_drop_) return;
  rows_drop_ = drop;
  update();
}

QPixmap HeroBackground::Logo(const QString& key) const {
  return logos_.value(key);
}

QPixmap HeroBackground::Blurred(const Item& item) const {
  if (item.key.isEmpty()) return {};
  // A slice of a portrait cover reads as noise; a wash of its colors doesn't.
  const QPixmap cover = window_->Cover(item, QSize(200, 300));
  return cover.isNull() ? QPixmap() : BlurredCover(cover, QSize(1600, 900), Qt::AlignCenter, 2);
}

void HeroBackground::paintEvent(QPaintEvent* event) {
  QPainter painter(this);
  // Settled (no fade, no trailer), the scene is drawn once and copied from: the clock or the mic
  // pulse repainting a corner otherwise redraws the whole screen's art and both gradients.
  const bool settled = fade_.state() != QAbstractAnimation::Running && frame_.isNull();
  if (!settled) {
    scene_ = QPixmap();
    return PaintScene(painter);
  }
  const qreal dpr = devicePixelRatioF();
  const auto key =
      std::tuple(current_.cacheKey(), size(), dpr, rows_drop_, theme::Current().window.rgba());
  if (scene_.isNull() || scene_key_ != key) {
    scene_ = QPixmap(size() * dpr);
    scene_.setDevicePixelRatio(dpr);
    QPainter cached(&scene_);
    PaintScene(cached);
    scene_key_ = key;
  }
  const QRect exposed = event->rect();
  painter.drawPixmap(exposed, scene_,
                     QRectF(QPointF(exposed.topLeft()) * dpr, QSizeF(exposed.size()) * dpr));
}

void HeroBackground::PaintScene(QPainter& painter) {
  const QColor base = theme::Current().window;
  painter.fillRect(rect(), base);
  // Fill the screen, cropping the longer side around the center.
  const auto fill = [&](QSizeF source) {
    const QSizeF scaled = source.scaled(size(), Qt::KeepAspectRatioByExpanding);
    return QRectF((width() - scaled.width()) / 2, (height() - scaled.height()) / 2, scaled.width(),
                  scaled.height());
  };
  const auto draw = [&](const QPixmap& art, double opacity, double scale = 1.0) {
    if (art.isNull() || opacity <= 0) return;
    painter.setOpacity(opacity);
    painter.setRenderHint(QPainter::SmoothPixmapTransform);
    const QRectF to = fill(art.size());
    const QSizeF scaled = to.size() * scale;
    painter.drawPixmap(QRectF(to.center() - QPointF(scaled.width(), scaled.height()) / 2, scaled),
                       art, QRectF(art.rect()));
  };
  const double t =
      fade_.state() == QAbstractAnimation::Running ? fade_.currentValue().toDouble() : 1.0;
  draw(previous_, 1.0 - t);
  // The new hero settles in from slightly closer as it fades up.
  draw(current_, t, 1.0 + 0.035 * (1.0 - t) * (1.0 - t));
  painter.setOpacity(1.0);

  if (!frame_.isNull()) {
    // In through a blur of its first frame, then the picture sharpens over it.
    const double v = trailer_fade_.currentValue().toDouble();
    draw(frame_blur_, std::min(1.0, v * 2));
    painter.setOpacity(std::clamp(v * 2 - 1, 0.0, 1.0));
    painter.drawImage(fill(frame_.size()), frame_);
    painter.setOpacity(1.0);
  }

  // Lighter and narrower while a trailer shows, so it's seen rather than shaded: just enough
  // behind the game's name at the top left.
  const double k =
      frame_.isNull() ? 0.0 : std::clamp(trailer_fade_.currentValue().toDouble(), 0.0, 1.0);
  const auto ease = [](double t, double from, double to) { return from + (to - from) * t; };
  QColor solid = base, clear = base;
  clear.setAlpha(0);
  QLinearGradient left(0, 0, width(), 0);
  QColor heavy = base, mid = base;
  heavy.setAlpha(int(ease(k, 242, 160)));
  mid.setAlpha(int(ease(k, 190, 70)));
  left.setColorAt(0, heavy);
  left.setColorAt(ease(k, 0.38, 0.3), mid);
  left.setColorAt(ease(k, 0.75, 0.55), clear);
  painter.fillRect(rect(), left);
  // Behind Home's rows, sinking as they do.
  const double d = rows_drop_;
  QLinearGradient bottom(0, height(), 0, 0);
  QColor dense = base;
  dense.setAlpha(int(ease(d, 230, 200)));
  bottom.setColorAt(0, solid);
  bottom.setColorAt(ease(d, 0.42, 0.18), dense);
  bottom.setColorAt(ease(d, 0.75, 0.36), clear);
  painter.fillRect(rect(), bottom);
}

}  // namespace mira_gui::bigscreen
