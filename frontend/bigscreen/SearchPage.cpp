#include "SearchPage.h"

#include <QPainter>
#include <QTime>
#include <QTimer>
#include <algorithm>
#include <cmath>
#include <utility>

#include "../client/EventHub.h"
#include "../client/Events.h"
#include "../client/api/Runners.h"
#include "../client/api/Voice.h"
#include "../components/Format.h"
#include "../library/ArtworkStore.h"
#include "../library/GameLibraryModel.h"
#include "../library/OwnedTitles.h"
#include "../theme/Icons.h"
#include "../theme/Theme.h"
#include "BigScreenWindow.h"
#include "Choices.h"
#include "VoiceInput.h"

namespace mira_gui::bigscreen {
namespace {

const QString kKeys = "abcdefghijklmnopqrstuvwxyz0123456789";
constexpr int kKeyColumns = 6;
constexpr int kResultColumns = 5;
constexpr double kMargin = 2.6, kTop = 6.4, kKeysW = 24;
constexpr int kRecentSearches = 5;

// Whether one of the game's tags, not a meaning tag, contains `query`.
bool TagMatches(const Item& item, const QString& query) {
  if (!item.game) return false;
  return std::ranges::any_of(item.game->tags, [&](const std::string& tag) {
    return !IsMeaningTag(tag) && QString::fromStdString(tag).contains(query, Qt::CaseInsensitive);
  });
}

}  // namespace

SearchPage::SearchPage(BigScreenWindow* window) : Page(window) {
  const LibraryServices& services = window->services();
  connect(services.library, &GameLibraryModel::Changed, this, [this] {
    if (isVisible())
      Search();
    else
      library_stale_ = true;
  });
  connect(services.owned_titles, &OwnedTitles::Changed, this, &SearchPage::Search);
  connect(services.artwork, &ArtworkStore::CoverChanged, this, qOverload<>(&QWidget::update));
  connect(services.artwork, &ArtworkStore::RequestsDropped, this, qOverload<>(&QWidget::update));

  voice_input_ = new VoiceInput(this);
  listening_pulse_ = new QTimer(this);
  listening_pulse_->setInterval(50);
  connect(listening_pulse_, &QTimer::timeout, this, qOverload<>(&QWidget::update));
  connect(voice_input_, &VoiceInput::StateChanged, this, [this] {
    voice_input_->state() == VoiceInput::State::Listening ? listening_pulse_->start()
                                                          : listening_pulse_->stop();
    update();
    emit HintsChanged();
  });
  connect(voice_input_, &VoiceInput::Heard, this, [this](const QString& text) {
    // Servers write a sentence: "Hollow Knight." searches as "hollow knight".
    QString heard = text.simplified().toLower();
    while (!heard.isEmpty() && QString(".,!?").contains(heard.back())) heard.chop(1);
    if (heard.isEmpty()) return window_->Toast("Didn't hear anything");
    query_ = heard;
    result_ = 0;
    Search();
  });
  connect(voice_input_, &VoiceInput::Failed, window_, &BigScreenWindow::Toast);
  LoadVoice();
  connect(EventHub::Instance(), &EventHub::Received, this,
          [this](const std::string& type, const std::string& data, bool live) {
            if (!live) return;
            if ((type == "config.changed" &&
                 events::ChangedAmong(
                     data, [](const std::string& key) { return key.starts_with("voice."); })) ||
                type == "stream.gap")
              LoadVoice();
            if (type == "whisper.setup.finished" || type == "whisper.setup.failed") {
              voice_setting_up_ = false;
              window_->Toast(type == "whisper.setup.finished" ? "Voice typing is ready"
                                                              : "Couldn't set up voice typing");
              LoadVoice();
            }
          });
}

void SearchPage::LoadVoice() {
  api::GetVoiceAsync(this, voice_reply_.Wrap([this](api::VoiceStatus status) {
    if (!status.ok) return;
    voice_mode_ = status.mode;
    voice_ready_ = status.ready;
    if (!voice_ready_) voice_input_->Cancel();
    update();
  }));
}

void SearchPage::Speak() {
  if (voice_ready_) {
    voice_input_->Start();
  } else if (voice_setting_up_) {
    window_->Toast("Voice typing is still downloading");
  } else if (voice_mode_ != "managed") {
    window_->OpenSettings("Voice typing");
  } else {
    ConfirmSetUp();
  }
}

void SearchPage::ConfirmSetUp() {
  const std::string model = window_->Setting("voice.local_model", "base").toStdString();
  const auto chosen =
      std::ranges::find(kVoiceModels, model, &std::pair<std::string, QString>::first);
  // "Tiny (32 MB)" reads as "the Tiny speech model (32 MB)".
  const QString label = chosen == kVoiceModels.end() ? QString() : chosen->second;
  const QString name = label.section(" (", 0, 0), size = label.section(" (", 1);
  window_->Confirm("Set up voice typing?",
                   "Mira downloads whisper.cpp and the " + name + " speech model" +
                       (size.isEmpty() ? "" : " (" + size) +
                       ". What you say stays on this computer.",
                   "Download", [this] {
                     voice_setting_up_ = true;
                     update();
                     api::SetupRunnerToolAsync(this, "whisper", [this](RunnerDownloadResult r) {
                       if (r.ok) return;
                       voice_setting_up_ = false;
                       update();
                       window_->Toast(QString::fromStdString(r.error.message));
                     });
                   });
}

void SearchPage::hideEvent(QHideEvent* event) {
  voice_input_->Cancel();
  Page::hideEvent(event);
}

void SearchPage::Shown() {
  // Arrive on the search box, not typing, so Q/E still switch tabs.
  zone_ = Zone::Field;
  Search();
}

void SearchPage::Search() {
  const LibraryServices& services = window_->services();
  std::vector<Item> all;
  QStringList sources;
  for (const GameSummary& game : services.library->Games()) {
    if (!window_->Browsable(game)) continue;
    all.push_back(window_->ItemFor(game));
  }
  for (const StoreTitle& title : services.owned_titles->Titles()) {
    if (title.owned && !title.installed && window_->Browsable(title))
      all.push_back(window_->ItemFor(title));
  }
  // By name: scanned and manual games are both "Local".
  for (const Item& item : all) {
    if (!sources.contains(GameSourceName(item.source))) sources << GameSourceName(item.source);
  }
  std::ranges::sort(sources);
  const QString chosen = filters_.value(filter_, "All");
  filters_ = QStringList{"All", "Installed", "Not installed"} + sources;
  filter_ = std::max(0, int(filters_.indexOf(chosen)));
  // A source with nothing left falls back to All.
  const QString filter = filters_[filter_];

  // A refresh keeps focus on the same game, not the same place in the list.
  const QString focused = zone_ == Zone::Results && !ShowRecents() && result_ < int(results_.size())
                              ? results_[size_t(result_)].key
                              : QString();
  results_.clear();
  const QString query = query_.simplified();
  for (Item& item : all) {
    if (!query.isEmpty() && !item.name.contains(query, Qt::CaseInsensitive) &&
        !TagMatches(item, query))
      continue;
    if (filter == "Installed" && !item.installed()) continue;
    if (filter == "Not installed" && item.installed()) continue;
    if (filters_.indexOf(filter) > 2 && GameSourceName(item.source) != filter) continue;
    results_.push_back(std::move(item));
  }
  std::ranges::sort(results_, [](const Item& a, const Item& b) {
    if (a.installed() != b.installed()) return a.installed();
    return a.name.compare(b.name, Qt::CaseInsensitive) < 0;
  });
  if (const auto at = std::ranges::find(results_, focused, &Item::key);
      !focused.isEmpty() && at != results_.end())
    result_ = int(at - results_.begin());
  result_ = std::clamp(result_, 0, std::max(0, Entries() - 1));
  if (zone_ == Zone::Results && Entries() == 0) zone_ = Zone::Keys;
  if (zone_ == Zone::Results && !ShowRecents()) window_->ShowHero(results_[size_t(result_)], this);
  update();
  emit HintsChanged();
}

QStringList SearchPage::Recents() const {
  const std::vector<std::string> saved =
      window_->prefs().big_screen_recent_searches.value_or(std::vector<std::string>{});
  QStringList recents;
  for (const std::string& text : saved) {
    if (recents.size() < kRecentSearches) recents << QString::fromStdString(text);
  }
  return recents;
}

bool SearchPage::ShowRecents() const {
  return query_.simplified().isEmpty() && !Recents().isEmpty();
}

int SearchPage::Entries() const {
  return ShowRecents() ? int(Recents().size()) : int(results_.size());
}

void SearchPage::SaveRecent() {
  const QString query = query_.simplified();
  if (query.isEmpty()) return;
  FrontendPrefs prefs = window_->prefs();
  std::vector<std::string> recent =
      prefs.big_screen_recent_searches.value_or(std::vector<std::string>{});
  std::erase_if(recent, [&](const std::string& text) {
    return QString::fromStdString(text).compare(query, Qt::CaseInsensitive) == 0;
  });
  recent.insert(recent.begin(), query.toStdString());
  if (int(recent.size()) > kRecentSearches) recent.resize(size_t(kRecentSearches));
  prefs.big_screen_recent_searches = recent;
  window_->SetPrefs(prefs);
}

bool SearchPage::Typed(const QString& text) {
  // Only the keyboard zone takes typing; elsewhere letters are buttons (Q/E switch tabs).
  if (zone_ != Zone::Keys) return false;
  if (text.isEmpty()) {
    if (query_.isEmpty()) return false;
    query_.chop(1);
  } else {
    query_ += text.toLower();
  }
  result_ = 0;
  Search();
  return true;
}

bool SearchPage::Navigate(Nav nav) {
  // While listening, X stops and sends what was said, and Back drops it.
  if (voice_input_->state() == VoiceInput::State::Listening) {
    if (nav == Nav::Action) voice_input_->Finish();
    if (nav == Nav::Back) voice_input_->Cancel();
    return true;
  }
  if (nav == Nav::Action && zone_ == Zone::Field) {
    Speak();
    return true;
  }
  const int results = Entries();
  if (nav == Nav::Action && zone_ == Zone::Keys) {
    query_.chop(1);
    Search();
    return true;
  }
  if (nav == Nav::Search && zone_ == Zone::Keys) {
    if (!query_.isEmpty() && !query_.endsWith(' ')) query_ += ' ';
    Search();
    return true;
  }
  switch (zone_) {
    case Zone::Field:
      if (nav == Nav::Down || nav == Nav::Accept) zone_ = Zone::Keys;
      if (nav == Nav::Right) zone_ = Zone::Filters;
      break;
    case Zone::Keys: {
      const int row = key_ / kKeyColumns, col = key_ % kKeyColumns;
      if (nav == Nav::Accept) {
        query_ += kKeys[key_];
        result_ = 0;
        Search();
        return true;
      }
      if (nav == Nav::Left && col > 0) --key_;
      if (nav == Nav::Right && col < kKeyColumns - 1) ++key_;
      if (nav == Nav::Right && col == kKeyColumns - 1 && results > 0)
        zone_ = Zone::Results, result_ = 0;
      if (nav == Nav::Up) row > 0 ? void(key_ -= kKeyColumns) : void(zone_ = Zone::Field);
      if (nav == Nav::Down && key_ + kKeyColumns < int(kKeys.size())) key_ += kKeyColumns;
      break;
    }
    case Zone::Filters:
      if (nav == Nav::Left && filter_ == 0) {
        zone_ = Zone::Field;
        break;
      }
      if (nav == Nav::Left) filter_ = std::max(0, filter_ - 1);
      if (nav == Nav::Right) filter_ = std::min(int(filters_.size()) - 1, filter_ + 1);
      if (nav == Nav::Down) zone_ = results > 0 ? Zone::Results : Zone::Keys;
      if (nav == Nav::Left || nav == Nav::Right || nav == Nav::Accept) {
        result_ = 0;
        Search();
        return true;
      }
      break;
    case Zone::Results: {
      if (ShowRecents()) {
        if (nav == Nav::Accept) {
          query_ = Recents()[result_];
          result_ = 0;
          Search();
          return true;
        }
        if (nav == Nav::Left)
          result_ > 0 ? void(--result_) : void((zone_ = Zone::Keys, key_ = kKeyColumns - 1));
        if (nav == Nav::Right && result_ + 1 < results) ++result_;
        if (nav == Nav::Up) zone_ = Zone::Filters;
        break;
      }
      const int col = result_ % kResultColumns;
      if (nav == Nav::Accept) {
        SaveRecent();
        window_->OpenGame(results_[size_t(result_)]);
        return true;
      }
      if (nav == Nav::Action) {
        SaveRecent();
        window_->QuickAction(results_[size_t(result_)]);
        return true;
      }
      if (nav == Nav::Left)
        col > 0 ? void(--result_) : void((zone_ = Zone::Keys, key_ = kKeyColumns - 1));
      if (nav == Nav::Right && col < kResultColumns - 1 && result_ + 1 < results) ++result_;
      if (nav == Nav::Up)
        result_ >= kResultColumns ? void(result_ -= kResultColumns) : void(zone_ = Zone::Filters);
      if (nav == Nav::Down && result_ + kResultColumns < results) result_ += kResultColumns;
      break;
    }
  }
  if (nav == Nav::Back || nav == Nav::PrevTab || nav == Nav::NextTab) return false;
  if (zone_ == Zone::Results && !ShowRecents()) window_->ShowHero(results_[size_t(result_)], this);
  update();
  emit HintsChanged();
  return true;
}

QList<Hint> SearchPage::Hints() const {
  switch (zone_) {
    case Zone::Field:
      if (voice_input_->state() == VoiceInput::State::Listening)
        return {{Nav::Action, "Done"}, {Nav::Back, "Cancel"}};
      return {{Nav::Accept, "Type"}, {Nav::Action, "Speak"}, {Nav::Back, "Back"}};
    case Zone::Keys:
      return {{Nav::Accept, "Type"},
              {Nav::Action, "Delete"},
              {Nav::Search, "Space"},
              {Nav::Back, "Back"}};
    case Zone::Filters:
      return {{Nav::Accept, "Filter"}, {Nav::Back, "Back"}};
    case Zone::Results:
      if (ShowRecents()) return {{Nav::Accept, "Search"}, {Nav::Back, "Back"}};
      return {{Nav::Accept, "Details"}, {Nav::Back, "Back"}};
  }
  return {};
}

void SearchPage::paintEvent(QPaintEvent*) {
  QPainter painter(this);
  painter.setRenderHint(QPainter::Antialiasing);
  painter.setRenderHint(QPainter::TextAntialiasing);
  const theme::Tokens& tokens = theme::Current();
  const double u = window_->unit();
  painter.fillRect(rect(),
                   QColor(tokens.window.red(), tokens.window.green(), tokens.window.blue(), 150));

  // Query field and keyboard.
  const QRectF field(kMargin * u, kTop * u, kKeysW * u, 3.4 * u);
  painter.setPen(zone_ == Zone::Field ? QPen(Accent(), u * 0.12) : QPen(tokens.border, 1));
  painter.setBrush(tokens.surface);
  painter.drawRoundedRect(field, u * 0.5, u * 0.5);
  // The mic, lit and pulsing while listening.
  const VoiceInput::State voice = voice_input_->state();
  const double mic_size = u * 1.6;
  {
    QColor color = voice == VoiceInput::State::Listening ? Accent() : tokens.text_muted;
    if (voice == VoiceInput::State::Listening)
      color.setAlphaF(
          0.55 + 0.45 * std::abs(std::sin(QTime::currentTime().msecsSinceStartOfDay() / 400.0)));
    const QRectF mic(field.right() - u * 1.1 - mic_size, field.center().y() - mic_size / 2,
                     mic_size, mic_size);
    icons::For(icons::Glyph::Mic, color).paint(&painter, mic.toAlignedRect());
  }
  painter.setFont(Font(u, 1.25));
  const bool listening = voice == VoiceInput::State::Listening;
  painter.setPen(query_.isEmpty() || listening ? tokens.text_muted : tokens.text);
  const QRectF text_box = field.adjusted(u * 1.1, 0, -(u * 1.1 + mic_size + u * 0.6), 0);
  painter.drawText(text_box, Qt::AlignVCenter | Qt::AlignLeft,
                   listening                                  ? QString("Listening…")
                   : voice == VoiceInput::State::Transcribing ? QString("…")
                   : voice_setting_up_ && query_.isEmpty()    ? QString("Downloading voice typing…")
                   : query_.isEmpty()                         ? QString("Search your games")
                                                              : query_);
  const double caret_x =
      text_box.left() +
      (query_.isEmpty() ? 0 : painter.fontMetrics().horizontalAdvance(query_) + u * 0.1);
  if (zone_ == Zone::Keys && voice == VoiceInput::State::Idle)
    painter.fillRect(QRectF(caret_x, field.center().y() - u * 0.7, u * 0.1, u * 1.4), Accent());

  const double gap = u * 0.45;
  const double key_w = (kKeysW * u - gap * (kKeyColumns - 1)) / kKeyColumns;
  painter.setFont(Font(u, 1.1, QFont::Bold));
  for (int i = 0; i < int(kKeys.size()); ++i) {
    const QRectF key(kMargin * u + (i % kKeyColumns) * (key_w + gap),
                     field.bottom() + u * 1.1 + (i / kKeyColumns) * (u * 3.1 + gap), key_w,
                     u * 3.1);
    const bool focused = zone_ == Zone::Keys && i == key_;
    painter.setPen(Qt::NoPen);
    painter.setBrush(focused ? Accent() : tokens.surface);
    painter.drawRoundedRect(key, u * 0.4, u * 0.4);
    painter.setPen(focused ? tokens.on_accent : tokens.text);
    painter.drawText(key, Qt::AlignCenter, kKeys[i].toUpper());
  }

  // Filters.
  const double right = (kMargin * 2 + kKeysW) * u;
  double x = right;
  painter.setFont(Font(u, 0.95, QFont::DemiBold));
  for (int i = 0; i < filters_.size(); ++i) {
    const QString& name = filters_[i];
    const double w = painter.fontMetrics().horizontalAdvance(name) + u * 2;
    const QRectF chip(x, kTop * u, w, u * 2.3);
    const bool focused = zone_ == Zone::Filters && i == filter_;
    painter.setPen(focused ? QPen(Accent(), u * 0.12) : Qt::NoPen);
    painter.setBrush(i == filter_ ? tokens.surface_alt : tokens.surface);
    painter.drawRoundedRect(chip, chip.height() / 2, chip.height() / 2);
    painter.setPen(i == filter_ || focused ? tokens.text : tokens.text_muted);
    painter.drawText(chip, Qt::AlignCenter, name);
    x += w + u * 0.5;
  }

  // Results, scrolled so the focused row stays in view.
  const double results_top = (kTop + 3.6) * u;
  painter.setFont(Font(u, 0.9));
  painter.setPen(tokens.text_muted);
  if (ShowRecents()) {
    painter.drawText(QPointF(right, results_top + u), "Recent searches");
    painter.setFont(Font(u, 0.95, QFont::DemiBold));
    double chip_x = right;
    const QStringList recents = Recents();
    for (int i = 0; i < recents.size() && chip_x < width(); ++i) {
      const double w = painter.fontMetrics().horizontalAdvance(recents[i]) + u * 2;
      const QRectF chip(chip_x, results_top + u * 2.4, w, u * 2.3);
      const bool focused = zone_ == Zone::Results && i == result_;
      painter.setPen(focused ? QPen(Accent(), u * 0.12) : Qt::NoPen);
      painter.setBrush(tokens.surface);
      painter.drawRoundedRect(chip, chip.height() / 2, chip.height() / 2);
      painter.setPen(focused ? tokens.text : tokens.text_muted);
      painter.drawText(chip, Qt::AlignCenter, recents[i]);
      chip_x += w + u * 0.5;
    }
    return;
  }
  if (results_.empty()) {
    painter.drawText(QPointF(right, results_top + u),
                     query_.isEmpty() ? "No games here" : "No games match “" + query_ + "”");
    return;
  }
  painter.drawText(QPointF(right, results_top + u), Counted(results_.size(), "game"));
  const QRectF area(right, results_top + u * 2.4, width() - right - kMargin * u,
                    height() - results_top - u * (2.4 + 4.5));
  const CoverGrid grid(area, kResultColumns, u * 1.3,
                       zone_ == Zone::Results ? result_ / kResultColumns : 0);
  painter.setClipRect(QRectF(right - u, results_top + u * 1.6, width(),
                             area.bottom() + u - (results_top + u * 1.6)));
  for (int i = 0; i < int(results_.size()); ++i) {
    const QRectF box = grid.Box(i);
    if (box.bottom() < area.top()) continue;
    if (box.top() > height()) break;
    const bool focused = zone_ == Zone::Results && i == result_;
    DrawCover(painter, box, window_->Cover(results_[size_t(i)], grid.Tile()), u, focused,
              !results_[size_t(i)].installed(), window_->Progress(results_[size_t(i)]));
  }
}

void SearchPage::showEvent(QShowEvent* event) {
  Page::showEvent(event);
  if (std::exchange(library_stale_, false)) Search();
}

}  // namespace mira_gui::bigscreen
