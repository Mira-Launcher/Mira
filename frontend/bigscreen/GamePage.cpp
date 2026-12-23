#include "GamePage.h"

#include <QHideEvent>
#include <QImageReader>
#include <QPainter>
#include <QPainterPath>
#include <QTextDocumentFragment>
#include <QTextLayout>
#include <algorithm>

#include "../client/Async.h"
#include "../client/api/Artwork.h"
#include "../client/api/Games.h"
#include "../client/api/Runners.h"
#include "../components/paint/Rail.h"
#include "../game/StoreInfoPage.h"
#include "../library/ArtworkStore.h"
#include "../library/GameLibraryModel.h"
#include "../library/GamePresentation.h"
#include "../library/OwnedTitles.h"
#include "../library/PlayChoices.h"
#include "../library/TitleRatings.h"
#include "../library/WebImage.h"
#include "../theme/Theme.h"
#include "BigScreenWindow.h"
#include "Screenshots.h"

namespace mira_gui::bigscreen {
namespace {

constexpr double kMargin = 2.6, kTop = 6.4, kCoverW = 17, kCoverH = 25.5, kLogoH = 6;
constexpr double kShotW = 14, kShotGap = 0.8;
constexpr qsizetype kMaxOwnShots = 6;
constexpr int kOwnShotPx = 640;

// Word-wraps `text` to at most `max_lines`, eliding the last one. Returns its height.
double DrawParagraph(QPainter& painter, QPointF top_left, double width, const QString& text,
                     int max_lines) {
  const QFontMetricsF metrics(painter.font());
  QTextLayout layout(text, painter.font());
  layout.beginLayout();
  QList<int> starts;
  for (QTextLine line = layout.createLine(); line.isValid() && int(starts.size()) <= max_lines;
       line = layout.createLine()) {
    line.setLineWidth(width);
    starts.append(line.textStart());
  }
  layout.endLayout();
  const bool more = int(starts.size()) > max_lines;
  const int count = more ? max_lines : int(starts.size());
  for (int i = 0; i < count; ++i) {
    const int end = i + 1 < int(starts.size()) ? starts[i + 1] : text.size();
    QString line = text.mid(starts[i], end - starts[i]).trimmed();
    if (more && i == count - 1)
      line = metrics.elidedText(text.mid(starts[i]), Qt::ElideRight, width);
    painter.drawText(QPointF(top_left.x(), top_left.y() + i * metrics.height() + metrics.ascent()),
                     line);
  }
  return count * metrics.height();
}

void DrawShot(QPainter& painter, const QRectF& rect, const QPixmap& shot, double unit) {
  painter.save();
  painter.setRenderHint(QPainter::SmoothPixmapTransform);
  QPainterPath clip;
  clip.addRoundedRect(rect, unit * 0.4, unit * 0.4);
  painter.setClipPath(clip);
  QRectF target(QPointF(0, 0),
                QSizeF(shot.size()).scaled(rect.size(), Qt::KeepAspectRatioByExpanding));
  target.moveCenter(rect.center());
  painter.drawPixmap(target, shot, QRectF(shot.rect()));
  painter.restore();
}

}  // namespace

GamePage::GamePage(BigScreenWindow* window) : Page(window) {
  const LibraryServices& services = window->services();
  connect(services.library, &GameLibraryModel::Changed, this, &GamePage::Refresh);
  // Saves work starting and ending changes a row only.
  connect(services.library, &QAbstractItemModel::dataChanged, this, qOverload<>(&QWidget::update));
  connect(services.owned_titles, &OwnedTitles::Changed, this, &GamePage::Refresh);
  connect(services.downloads, &DownloadTracker::Changed, this, &GamePage::Refresh);
  connect(services.downloads, &DownloadTracker::Progressed, this, qOverload<>(&QWidget::update));
  connect(services.artwork, &ArtworkStore::CoverChanged, this, qOverload<>(&QWidget::update));
  connect(services.artwork, &ArtworkStore::RequestsDropped, this, qOverload<>(&QWidget::update));
}

void GamePage::Open(const Item& item, Page* from) {
  item_ = item;
  if (from != this) from_ = from;
  focus_ = 0;
  description_.clear();
  proton_tier_.clear();
  controller_.clear();
  metadata_loaded_ = false;
  runner_name_.clear();
  last_session_.reset();
  for (QPixmap& shot : shots_) shot = QPixmap();
  own_shots_.clear();
  if (item.game) {
    api::PrepareSavesAsync(this, item.game->id);
    LoadDetails(item.key);
    const QString key = item.key;
    const std::string ref = item.game->runner_ref;
    if (!ref.empty()) {
      api::ListRunnersAsync(this, [this, key, ref](RunnersResult result) {
        if (key != item_.key || !result.ok) return;
        for (const RunnerInfo& runner : result.runners) {
          if (runner.reference != ref) continue;
          runner_name_ = QString::fromStdString(RunnerChoiceLabel(runner));
          update();
          return;
        }
      });
    }
  }
}

void GamePage::LoadDetails(const QString& key) {
  api::GetMetadataAsync(this, key.toStdString(), [this, key](GameMetadataResult result) {
    if (key != item_.key || !result.ok) return;
    const GameMetadata& meta = result.metadata;
    metadata_loaded_ = true;
    controller_ = meta.controller_support;
    description_ = QTextDocumentFragment::fromHtml(QString::fromStdString(meta.description))
                       .toPlainText()
                       .simplified();
    proton_tier_ = QString::fromStdString(meta.protondb_tier).toLower();
    FetchShots(key, meta);
    update();
  });
  api::GetGameSessionsAsync(this, key.toStdString(), 1, [this, key](GameSessionsResult result) {
    if (key != item_.key || !result.ok || result.sessions.empty()) return;
    last_session_ = result.sessions.front();
    update();
  });
}

void GamePage::FetchShots(const QString& key, const GameMetadata& meta) {
  // The tiles are small: thumbnails, never the full image.
  for (size_t i = 0; i < std::min(shots_.size(), meta.screenshots.size()); ++i) {
    FetchWebImage(StoreInfoPage::ImageNetwork(), QString::fromStdString(meta.ScreenshotThumb(i)),
                  this, [this, key, i](const QPixmap& pixmap, const QByteArray&) {
                    if (key != item_.key) return;
                    shots_[i] = pixmap;
                    update();
                  });
  }
}

void GamePage::LoadOwnShots() {
  own_shots_.clear();
  // Read and shrunk off the GUI thread: each is a full-size capture.
  async::Run(
      this,
      [name = item_.name] {
        QList<QImage> shots;
        for (const QString& path : ScreenshotsFor(name)) {
          if (shots.size() == kMaxOwnShots) break;
          QImageReader reader(path);
          if (const QSize size = reader.size(); size.isValid() && size.width() > kOwnShotPx)
            reader.setScaledSize(size.scaled(kOwnShotPx, size.height(), Qt::KeepAspectRatio));
          if (QImage shot = reader.read(); !shot.isNull()) shots.push_back(std::move(shot));
        }
        return shots;
      },
      std::function<void(QList<QImage>)>([this, key = item_.key](const QList<QImage>& shots) {
        if (key != item_.key) return;
        own_shots_.clear();
        for (const QImage& shot : shots) own_shots_.push_back(QPixmap::fromImage(shot));
        update();
      }),
      async::Lane::Slow);
}

void GamePage::hideEvent(QHideEvent* event) {
  Page::hideEvent(event);
  if (event->spontaneous()) return;  // minimized, not left
  // Open fetches them again, and nothing else shows this page.
  for (QPixmap& shot : shots_) shot = QPixmap();
  own_shots_.clear();
}

void GamePage::Shown() {
  window_->ShowHero(item_, this);
  if (item_.game) LoadOwnShots();
  Refresh();
}

void GamePage::Refresh() {
  // A title installed becomes the game "<source>-<ref>", the key it already has.
  if (Item fresh = window_->Find(item_.key); !fresh.key.isEmpty()) {
    item_ = std::move(fresh);
  } else if (item_.game) {
    return window_->CloseGamePage();  // removed
  }
  focus_ = std::clamp(focus_, 0, int(Buttons().size()) - 1);
  update();
  emit HintsChanged();
}

std::vector<GamePage::Button> GamePage::Buttons() const {
  std::vector<Button> buttons;
  const DownloadTracker::Entry* download = window_->Download(item_);
  if (download != nullptr && download->state == DownloadTracker::State::Paused) {
    buttons = {{Action::Resume, "Resume"}, {Action::Cancel, "Cancel install"}};
  } else if (download != nullptr) {
    if (DownloadTracker::CanPause(*download)) buttons.push_back({Action::Pause, "Pause"});
    buttons.push_back({Action::Cancel, "Cancel install"});
  } else if (!item_.game) {
    buttons = {{Action::Install, "Install"}};
  } else if (item_.game->running) {
    buttons = {{Action::Stop, "Stop"}};
  } else if (NeedsSetup(item_)) {
    buttons = {{Action::Install, SetupLabel(item_)}};
  } else {
    const std::vector<PlayChoice> choices = PlayChoices(*item_.game, /*all=*/false);
    for (const PlayChoice& choice : choices) {
      buttons.push_back(
          {Action::Play, buttons.empty() ? QString("Play") : choice.label, choice.option});
    }
  }
  if (item_.game) {
    buttons.push_back({Action::Pin, IsPinned(*item_.game) ? "Unpin" : "Pin"});
    if (download == nullptr && !item_.game->running && !NeedsSetup(item_))
      buttons.push_back({Action::Saves, "Saves"});
    if (download == nullptr && !item_.game->running)
      buttons.push_back({Action::Uninstall, "Uninstall"});
  }
  return buttons;
}

bool GamePage::Navigate(Nav nav) {
  const std::vector<Button> buttons = Buttons();
  switch (nav) {
    case Nav::Left:
    case Nav::Right:
      focus_ = std::clamp(focus_ + (nav == Nav::Right ? 1 : -1), 0, int(buttons.size()) - 1);
      update();
      return true;
    case Nav::Up:
    case Nav::Down:
      return true;
    case Nav::Action:
      window_->QuickAction(item_);
      return true;
    case Nav::Accept:
      break;
    default:
      return false;
  }
  switch (buttons[size_t(focus_)].action) {
    case Action::Play:
      window_->Play(item_, buttons[size_t(focus_)].option);
      break;
    case Action::Stop:
      window_->Stop(item_);
      break;
    case Action::Install:
      window_->Install(item_);
      break;
    case Action::Pause:
      window_->Pause(item_);
      break;
    case Action::Resume:
      window_->Resume(item_);
      break;
    case Action::Cancel:
      window_->CancelInstall(item_);
      break;
    case Action::Pin:
      window_->TogglePin(item_);
      break;
    case Action::Saves:
      window_->ManageSaves(item_);
      break;
    case Action::Uninstall:
      window_->Uninstall(item_);
      break;
  }
  return true;
}

QList<Hint> GamePage::Hints() const {
  return {{Nav::Accept, "Select"}, {Nav::Back, "Back"}};
}

void GamePage::paintEvent(QPaintEvent*) {
  QPainter painter(this);
  painter.setRenderHint(QPainter::Antialiasing);
  painter.setRenderHint(QPainter::TextAntialiasing);
  const theme::Tokens& tokens = theme::Current();
  const double u = window_->unit();
  const QSize cover_size(qRound(kCoverW * u), qRound(kCoverH * u));
  const double progress = window_->Progress(item_);
  DrawCover(painter, QRectF(QPointF(kMargin * u, kTop * u), cover_size),
            window_->Cover(item_, cover_size), u, false, false, -1);

  const double left = (kMargin + kCoverW + kMargin) * u;
  const double w = width() - left - kMargin * u;
  painter.setPen(tokens.text);
  const QRectF title_box(left, kTop * u, w, 7 * u);
  QRectF title_used = title_box;
  const QPixmap logo = window_->Logo(item_);
  if (logo.isNull()) {
    title_used = DrawTitle(painter, title_box, u, 3.0, item_.name);
  } else {
    const QSizeF logo_size = QSizeF(logo.size()).scaled(QSizeF(w, kLogoH * u), Qt::KeepAspectRatio);
    const QRectF logo_rect(QPointF(left, kTop * u + (kLogoH * u - logo_size.height()) / 2),
                           logo_size);
    painter.save();
    painter.setRenderHint(QPainter::SmoothPixmapTransform);
    painter.drawPixmap(logo_rect, logo, QRectF(logo.rect()));
    painter.restore();
  }
  double y = title_used.bottom() + u * 0.9;

  const DownloadTracker::Entry* download = window_->Download(item_);
  const bool paused = download && download->state == DownloadTracker::State::Paused;
  double x = left;
  const std::string doing = item_.game && download == nullptr
                                ? window_->services().library->SavesDoing(item_.game->id)
                                : std::string();
  x += DrawPill(painter, {x, y}, u,
                !doing.empty() ? SavesDoingLabel(doing) : StatusText(item_, progress, paused),
                !doing.empty() ? tokens.info : StatusColor(item_, progress)) +
       u * 0.5;
  x += DrawPill(painter, {x, y}, u, GameSourceName(item_.source)) + u * 0.5;
  if (!proton_tier_.isEmpty()) {
    const std::string tier = proton_tier_.toStdString();
    DrawPill(painter, {x, y}, u, "ProtonDB " + ProtonDbTierName(ProtonDbFilterTier(tier)),
             ProtonDbTierChipColor(tier));
  }
  y += u * 3.2;

  // Buttons.
  painter.setFont(Font(u, 1.05, QFont::Bold));
  x = left;
  const std::vector<Button> buttons = Buttons();
  for (size_t i = 0; i < buttons.size(); ++i) {
    const bool primary = i == 0, focused = int(i) == focus_;
    const bool danger =
        buttons[i].action == Action::Uninstall || buttons[i].action == Action::Cancel;
    const double bw = painter.fontMetrics().horizontalAdvance(buttons[i].label) + u * 2.8;
    QRectF box(x, y, bw, u * 2.8);
    if (focused) box = QRectF(box.center() - QPointF(bw, box.height()) * 0.525, box.size() * 1.05);
    painter.setPen(focused ? QPen(tokens.text, u * 0.12) : Qt::NoPen);
    painter.setBrush(focused && danger ? tokens.error
                     : primary         ? Accent()
                                       : QColor(255, 255, 255, 26));
    painter.drawRoundedRect(box, u * 0.45, u * 0.45);
    painter.setPen(primary              ? tokens.on_accent
                   : danger && !focused ? tokens.error.lighter(140)
                                        : tokens.text);
    painter.drawText(box, Qt::AlignCenter, buttons[i].label);
    x += bw + u * 0.8;
  }
  y += u * 4.2;

  if (download != nullptr) {
    painter.setFont(Font(u, 0.9));
    painter.setPen(tokens.text_muted);
    const QString text =
        paused ? StatusText(item_, progress, true) : DownloadTracker::ProgressText(*download);
    painter.drawText(QPointF(left, y), text);
    const QRectF bar(left, y + u * 0.7, std::min(w, 34 * u), u * 0.45);
    paint::Rail(painter, bar, std::max(0.0, progress), paused ? tokens.status_missing : Accent(),
                QColor(255, 255, 255, 28));
    y += u * 3;
  }

  // Facts, as label over value.
  QList<std::pair<QString, QString>> facts;
  if (item_.game) {
    const GameSummary& game = *item_.game;
    facts.append(
        {"Played", game.play_seconds > 0 ? FormatPlaytime(game.play_seconds) : QString("Never")});
    facts.append({"Last played", FormatLastPlayed(game.last_played_at)});
    facts.append({"Runs with",
                  game.platform == "native"                           ? QString("Linux build")
                  : game.platform == "web" && game.runner_ref.empty() ? QString("Default browser")
                  : game.runner_ref.empty()                           ? QString("Default runner")
                  : !runner_name_.isEmpty() ? runner_name_
                                            : QString::fromStdString(game.runner_ref)});
    if (last_session_)
      facts.append({"Last session", FormatPlaytime(last_session_->duration_seconds)});
    if (!controller_.empty()) {
      facts.append({"Controller",
                    controller_ == "full" ? QString("Full support") : QString("Partial support")});
    } else if (metadata_loaded_ && item_.source == "steam") {
      facts.append({"Controller", QString("Keyboard and mouse")});
    }
  } else {
    facts.append({"Store", GameSourceName(item_.source)});
  }
  x = left;
  for (const auto& [label, value] : facts) {
    painter.setFont(Font(u, 0.8, QFont::DemiBold));
    painter.setPen(tokens.text_muted);
    painter.drawText(QPointF(x, y), label.toUpper());
    painter.setFont(Font(u, 1.05, QFont::DemiBold));
    painter.setPen(tokens.text);
    painter.drawText(QPointF(x, y + u * 1.6), value);
    x += std::max(painter.fontMetrics().horizontalAdvance(value), int(u * 8)) + u * 2.4;
  }

  // Description, then up to three screenshots, as far as the page has room.
  y += u * 4.0;
  if (!description_.isEmpty()) {
    painter.setFont(Font(u, 0.95));
    painter.setPen(tokens.text_muted);
    y += DrawParagraph(painter, {left, y}, w, description_, 5) + u * 1.2;
  }
  const QSizeF shot_size(kShotW * u, kShotW * u * 9 / 16);
  if (!own_shots_.empty() && y + u * 1.6 + shot_size.height() <= height()) {
    painter.setFont(Font(u, 0.8, QFont::DemiBold));
    painter.setPen(tokens.text_muted);
    painter.drawText(QPointF(left, y + u * 1.2), "Your screenshots");
    y += u * 1.6;
    double own_x = left;
    for (const QPixmap& shot : own_shots_) {
      DrawShot(painter, QRectF(QPointF(own_x, y), shot_size), shot, u);
      own_x += shot_size.width() + kShotGap * u;
    }
    y += shot_size.height() + u * 1.2;
  }
  double shot_x = left;
  for (const QPixmap& shot : shots_) {
    if (shot.isNull()) continue;
    if (y + shot_size.height() > height()) break;
    DrawShot(painter, QRectF(QPointF(shot_x, y), shot_size), shot, u);
    shot_x += shot_size.width() + kShotGap * u;
  }
}

}  // namespace mira_gui::bigscreen
