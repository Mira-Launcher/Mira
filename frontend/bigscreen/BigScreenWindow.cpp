#include "BigScreenWindow.h"

#include <linux/input-event-codes.h>

#include <QApplication>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QKeyEvent>
#include <QPainter>
#include <QProcess>
#include <QRegularExpression>
#include <QStackedWidget>
#include <QStandardPaths>
#include <QWindow>
#include <algorithm>

#include "../app/Notify.h"
#include "../client/EventHub.h"
#include "../client/Events.h"
#include "../client/Jobs.h"
#include "../client/api/Config.h"
#include "../client/api/Games.h"
#include "../client/api/Library.h"
#include "../client/api/Stores.h"
#include "../components/FocusRing.h"
#include "../components/Format.h"
#include "../components/Motion.h"
#include "../components/paint/Pill.h"
#include "../components/paint/Rail.h"
#include "../game/RemoveGamesCard.h"
#include "../game/SavesText.h"
#include "../library/ArtworkStore.h"
#include "../library/CoverArt.h"
#include "../library/GameActions.h"
#include "../library/GameLibraryModel.h"
#include "../library/GameMenus.h"
#include "../library/GamePresentation.h"
#include "../library/OwnedTitles.h"
#include "../theme/Theme.h"
#include "ErrorCodes.h"
#include "GameKeyboard.h"
#include "GamePage.h"
#include "GameWindow.h"
#include "GamepadInput.h"
#include "HeroBackground.h"
#include "HomePage.h"
#include "Notice.h"
#include "QuickSettings.h"
#include "Screenshots.h"
#include "SearchPage.h"
#include "Session.h"
#include "SettingsPage.h"
#include "Sounds.h"
#include "TagsPage.h"

namespace mira_gui::bigscreen {

namespace {
// How long the launch screen stays for a game that doesn't open a window: Steam may need a while
// to start, update or sync first. It runs from when the game's saves work, if any, is done.
constexpr int kLaunchTimeoutMs = 120'000;
}  // namespace

Page::Page(BigScreenWindow* window) : QWidget(window), window_(window) {
  setAttribute(Qt::WA_TranslucentBackground);
}

// The top strip (tabs, downloads, clock), the button hints, the toast and a
// confirm dialog, painted over every page.
class Chrome : public QWidget {
 public:
  explicit Chrome(BigScreenWindow* window) : QWidget(window), window_(window) {
    setAttribute(Qt::WA_TransparentForMouseEvents);
  }

 protected:
  void paintEvent(QPaintEvent*) override {
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setRenderHint(QPainter::TextAntialiasing);
    PaintTop(painter);
    PaintHints(painter);
    PaintToast(painter);
    PaintDialog(painter);
    PaintLaunch(painter);
    PaintMenu(painter);
  }

 private:
  void PaintTop(QPainter& painter) {
    const theme::Tokens& tokens = theme::Current();
    const double u = window_->unit();
    const QString kind = window_->GlyphKind();
    // The theme's own background, so its text reads on it in light themes too.
    QColor heavy = tokens.window, clear = tokens.window;
    heavy.setAlpha(150);
    clear.setAlpha(0);
    QLinearGradient shade(0, 0, 0, u * 4.2);
    shade.setColorAt(0, heavy);
    shade.setColorAt(1, clear);
    painter.fillRect(QRectF(0, 0, width(), u * 4.2), shade);
    const double mid = u * 2.1;
    double x = u * 2.6;
    painter.setFont(Font(u, 0.9, QFont::ExtraBold));
    painter.setPen(tokens.text);
    const QString brand = "MIRA";
    painter.drawText(QPointF(x, mid + u * 0.32), brand);
    x += painter.fontMetrics().horizontalAdvance(brand) + u * 1.2;
    x += DrawGlyph(painter, {x, mid}, u, Nav::PrevTab, kind) + u * 0.5;
    const int active = window_->tab_;
    for (int i = 0; i < window_->tab_names_.size(); ++i) {
      painter.setFont(Font(u, 1.05, QFont::DemiBold));
      const QString& name = window_->tab_names_[i];
      const double w = painter.fontMetrics().horizontalAdvance(name) + u * 2;
      const QRectF pill(x, mid - u * 1.05, w, u * 2.1);
      if (i == active) paint::Pill(painter, pill, pill.height() / 2, QColor(255, 255, 255, 22));
      painter.setPen(i == active ? tokens.text : tokens.text_muted);
      painter.drawText(pill, Qt::AlignCenter, name);
      x += w + u * 0.3;
    }
    x += u * 0.2;
    DrawGlyph(painter, {x, mid}, u, Nav::NextTab, kind);

    // Right side: downloads, controller, clock.
    double right = width() - u * 2.6;
    painter.setFont(Font(u, 0.95, QFont::DemiBold));
    painter.setPen(tokens.text);
    const QString clock = QDateTime::currentDateTime().toString("HH:mm");
    const double clock_w = painter.fontMetrics().horizontalAdvance(clock);
    painter.drawText(QPointF(right - clock_w, mid + u * 0.35), clock);
    right -= clock_w + u * 1.4;
    painter.setFont(Font(u, 0.85));
    painter.setPen(tokens.text_muted);
    const GamepadInput& input = window_->input();
    QString pad = !input.available()           ? "Keyboard · controllers need SDL3"
                  : input.pad_name().isEmpty() ? "No controller"
                                               : input.pad_name();
    if (!input.pads().empty()) {
      const GamepadInput::Pad& first = input.pads().front();
      if (first.battery >= 0) {
        pad += QString(" · %1%2%").arg(first.charging ? "⚡" : "").arg(first.battery);
      } else if (!first.wireless) {
        pad += " · wired";
      }
      if (input.pads().size() > 1) pad += QString("  +%1").arg(input.pads().size() - 1);
    }
    const double pad_w = painter.fontMetrics().horizontalAdvance(pad);
    painter.drawText(QPointF(right - pad_w, mid + u * 0.3), pad);
    right -= pad_w + u * 1.4;
    double total = 0;
    int running = 0;
    for (const DownloadTracker::Entry& entry : window_->services().downloads->Entries()) {
      if (entry.state != DownloadTracker::State::Running || entry.progress < 0) continue;
      total += entry.progress;
      ++running;
    }
    if (running > 0) {
      const double progress = total / running;
      const QRectF bar(right - u * 4, mid - u * 0.15, u * 4, u * 0.3);
      paint::Rail(painter, bar, progress, Accent(), QColor(255, 255, 255, 34));
      painter.setPen(tokens.text);
      const QString percent = QString("%1%").arg(qRound(progress * 100));
      const double w = painter.fontMetrics().horizontalAdvance(percent);
      painter.drawText(QPointF(bar.left() - u * 0.5 - w, mid + u * 0.3), percent);
    }
  }

  void PaintHints(QPainter& painter) {
    const double u = window_->unit();
    QList<Hint> hints;
    if (!window_->launching_.key.isEmpty()) {
      hints = {{Nav::Back, "Cancel"}};
    } else if (window_->menu_) {
      hints = {{Nav::Accept, "Select"}, {Nav::Back, "Close"}};
    } else if (window_->dialog_) {
      hints = {{Nav::Accept, "Select"}, {Nav::Back, "Cancel"}};
    } else if (auto* page = qobject_cast<Page*>(window_->stack_->currentWidget())) {
      hints = page->Hints();
    }
    // Faded on Home while it showcases a game; menus and dialogs always show theirs.
    const bool overlay = !window_->launching_.key.isEmpty() || window_->menu_ || window_->dialog_;
    const double hidden = !overlay && window_->stack_->currentWidget() == window_->tabs_[0]
                              ? window_->hints_fade_.currentValue().toDouble()
                              : 0.0;
    if (hidden >= 1.0) return;
    painter.setOpacity(1.0 - hidden);
    QColor heavy = theme::Current().window, clear = heavy;
    heavy.setAlpha(170);
    clear.setAlpha(0);
    QLinearGradient shade(0, height(), 0, height() - u * 3.4);
    shade.setColorAt(0, heavy);
    shade.setColorAt(1, clear);
    painter.fillRect(QRectF(0, height() - u * 3.4, width(), u * 3.4), shade);
    painter.setFont(Font(u, 0.95));
    double x = width() - u * 2.6;
    const double mid = height() - u * 1.7;
    for (auto it = hints.crbegin(); it != hints.crend(); ++it) {
      const double text_w = painter.fontMetrics().horizontalAdvance(it->label);
      x -= text_w;
      painter.setPen(theme::Current().text);
      painter.drawText(QPointF(x, mid + u * 0.33), it->label);
      const double glyph_w = GlyphWidth(u, it->nav, window_->GlyphKind());
      x -= glyph_w + u * 0.45;
      DrawGlyph(painter, {x, mid}, u, it->nav, window_->GlyphKind());
      x -= u * 1.6;
    }
    painter.setOpacity(1.0);
  }

  void PaintToast(QPainter& painter) {
    if (window_->toast_.isEmpty()) return;
    const theme::Tokens& tokens = theme::Current();
    const double u = window_->unit();
    painter.setFont(Font(u, 1.0, QFont::DemiBold));
    const double w = painter.fontMetrics().horizontalAdvance(window_->toast_) + u * 2.6;
    const QRectF box((width() - w) / 2, height() - u * 7, w, u * 2.6);
    painter.setPen(QPen(tokens.border, 1));
    painter.setBrush(tokens.surface_alt);
    painter.drawRoundedRect(box, u * 0.5, u * 0.5);
    painter.setPen(tokens.text);
    painter.drawText(box, Qt::AlignCenter, window_->toast_);
  }

  void PaintMenu(QPainter& painter) {
    if (!window_->menu_) return;
    const BigScreenWindow::Menu& menu = *window_->menu_;
    const theme::Tokens& tokens = theme::Current();
    const double u = window_->unit();
    painter.fillRect(rect(), QColor(0, 0, 0, 170));
    const double row_h = u * 3.4;
    // A list taller than the screen shows a window of it that follows the focus.
    const int count = int(menu.entries.size());
    const int shown = std::clamp(int((height() - u * 14) / row_h), 1, count);
    const int first = std::clamp(menu.focus - shown / 2, 0, count - shown);
    const QRectF box((width() - u * 30) / 2, (height() - row_h * shown - u * 6) / 2, u * 30,
                     row_h * shown + u * 6);
    painter.setPen(QPen(tokens.border, 1));
    painter.setBrush(tokens.surface);
    painter.drawRoundedRect(box, u * 0.7, u * 0.7);
    painter.setPen(tokens.text_muted);
    painter.setFont(Font(u, 1.0, QFont::DemiBold));
    painter.drawText(box.adjusted(u * 2, u * 1.4, -u * 2, 0), Qt::AlignTop | Qt::AlignLeft,
                     menu.title);
    painter.setFont(Font(u, 1.2, QFont::Bold));
    for (int i = first; i < first + shown; ++i) {
      const QRectF row(box.left() + u * 1.2, box.top() + u * 4 + double(i - first) * row_h,
                       box.width() - u * 2.4, row_h - u * 0.4);
      const bool focused = i == menu.focus;
      painter.setPen(focused ? QPen(Accent(), u * 0.12) : Qt::NoPen);
      painter.setBrush(focused ? tokens.surface_alt : Qt::transparent);
      painter.drawRoundedRect(row, u * 0.45, u * 0.45);
      painter.setPen(tokens.text);
      painter.drawText(row.adjusted(u * 1.2, 0, 0, 0), Qt::AlignVCenter | Qt::AlignLeft,
                       menu.entries[size_t(i)].first);
    }
  }

  void PaintDialog(QPainter& painter) {
    if (!window_->dialog_) return;
    const BigScreenWindow::Dialog& dialog = *window_->dialog_;
    const theme::Tokens& tokens = theme::Current();
    const double u = window_->unit();
    painter.fillRect(rect(), QColor(0, 0, 0, 180));
    // As tall as its title and body wrap to, over the buttons' row.
    const double inner_w = u * 30;
    const int wrap = Qt::AlignLeft | Qt::AlignTop | Qt::TextWordWrap;
    const QFont title_font = Font(u, 1.6, QFont::Bold), body_font = Font(u, 1.0);
    const double title_h = QFontMetricsF(title_font)
                               .boundingRect(QRectF(0, 0, inner_w, 0), wrap, dialog.title)
                               .height();
    const double body_h =
        QFontMetricsF(body_font).boundingRect(QRectF(0, 0, inner_w, 0), wrap, dialog.body).height();
    const double box_h = std::max(u * 14, title_h + u * 0.8 + body_h + u * 3.8 + u * 3.6);
    const QRectF box((width() - u * 34) / 2, (height() - box_h) / 2, u * 34, box_h);
    painter.setPen(QPen(tokens.border, 1));
    painter.setBrush(tokens.surface);
    painter.drawRoundedRect(box, u * 0.7, u * 0.7);
    const QRectF inner = box.adjusted(u * 2, u * 1.8, -u * 2, -u * 1.8);
    painter.setPen(tokens.text);
    painter.setFont(title_font);
    painter.drawText(inner, wrap, dialog.title);
    painter.setFont(body_font);
    painter.setPen(tokens.text_muted);
    painter.drawText(inner.adjusted(0, title_h + u * 0.8, 0, 0), wrap, dialog.body);
    // Buttons, right-aligned: confirm then cancel.
    painter.setFont(Font(u, 1.05, QFont::Bold));
    const QStringList labels = {dialog.confirm_label, "Cancel"};
    double x = inner.right();
    for (int i = int(labels.size()) - 1; i >= 0; --i) {
      const double w = painter.fontMetrics().horizontalAdvance(labels[i]) + u * 2.8;
      x -= w;
      const QRectF button(x, inner.bottom() - u * 2.6, w, u * 2.6);
      const bool focused = dialog.focus == i;
      painter.setPen(focused ? QPen(tokens.text, u * 0.12) : Qt::NoPen);
      painter.setBrush(focused && i == 0 ? tokens.error : QColor(255, 255, 255, 26));
      painter.drawRoundedRect(button, u * 0.45, u * 0.45);
      painter.setPen(i == 0 && !focused ? tokens.error.lighter(140) : tokens.text);
      painter.drawText(button, Qt::AlignCenter, labels[i]);
      x -= u * 0.8;
    }
  }

  // While a game starts: its cover and name over a dimmed screen, so a slow
  // Steam start doesn't look like nothing happened.
  void PaintLaunch(QPainter& painter) {
    const Item& item = window_->launching_;
    if (item.key.isEmpty()) return;
    const theme::Tokens& tokens = theme::Current();
    const double u = window_->unit();
    painter.fillRect(QRectF(0, u * 4.2, width(), height() - u * 7.6), QColor(0, 0, 0, 200));
    const QSize cover(qRound(12 * u), qRound(18 * u));
    const QRectF box((width() - cover.width()) / 2.0, height() / 2.0 - u * 14, cover.width(),
                     cover.height());
    DrawCover(painter, box, window_->Cover(item, cover), u, false, false, -1);
    painter.setPen(tokens.text);
    painter.setFont(Font(u, 2.0, QFont::Bold));
    const QRectF title(0, box.bottom() + u * 1.4, width(), u * 3);
    painter.drawText(title, Qt::AlignHCenter | Qt::AlignTop, "Starting " + item.name);
    painter.setPen(tokens.text_muted);
    painter.setFont(Font(u, 1.05));
    // Nothing reports a prefix being set up, but a Windows game's first start is when it happens.
    const bool first_run = item.game && !item.game->last_played_at && item.game->play_seconds == 0;
    const QString saves =
        SavesDoingLabel(window_->services().library->SavesDoing(item.key.toStdString()));
    const QString detail = !saves.isEmpty() ? saves + " It starts once they're done."
                           : item.game && item.game->source == "steam"
                               ? "Steam is starting it. This can take a moment."
                           : first_run
                               ? "Its first start sets things up, which can take a minute or two."
                               : "This can take a moment";
    painter.drawText(title.translated(0, u * 3), Qt::AlignHCenter | Qt::AlignTop, detail);
    painter.drawText(title.translated(0, u * 4.6), Qt::AlignHCenter | Qt::AlignTop,
                     "This screen closes once the game's window opens");
    // How to get back to Mira once the game is up. Steam games get Steam's own overlay instead.
    if (item.game && item.game->source != "steam") {
      const QString kind = window_->GlyphKind();
      const QString button = kind == "ps"     ? "PS button"
                             : kind == "nin"  ? "Home button"
                             : kind == "xbox" ? "Xbox button"
                                              : "controller's Guide button";
      painter.setPen(tokens.text);
      painter.setFont(Font(u, 0.95));
      painter.drawText(title.translated(0, u * 7.2), Qt::AlignHCenter | Qt::AlignTop,
                       "Tip: in the game, press the " + button + " to open Mira's menu.");
    }
  }

  BigScreenWindow* window_;
};

BigScreenWindow::BigScreenWindow(LibraryServices services, QWidget* parent)
    : QWidget(parent, Qt::Window | Qt::FramelessWindowHint), services_(services) {
  setWindowTitle("Mira");
  setFocusPolicy(Qt::StrongFocus);
  FocusRing::LeaveOut(this);
  // Driven by a controller or keys; a pointer would only sit over the art.
  setCursor(Qt::BlankCursor);
  input_ = new GamepadInput(this);
  hero_ = new HeroBackground(this);
  stack_ = new QStackedWidget(this);
  stack_->setAttribute(Qt::WA_TranslucentBackground);
  tabs_ = {new HomePage(this), new TagsPage(this), new SearchPage(this), new SettingsPage(this)};
  tab_names_ = {"Home", "Tags", "Search", "Settings"};
  for (Page* page : tabs_) stack_->addWidget(page);
  game_page_ = new GamePage(this);
  stack_->addWidget(game_page_);
  for (Page* page : tabs_ + QList<Page*>{game_page_}) {
    connect(page, &Page::HintsChanged, this, [this] { chrome_->update(); });
  }
  chrome_ = new Chrome(this);

  sounds_ = new Sounds(this);
  keyboard_ = new GameKeyboard(this);
  notice_ = new Notice(this);
  connect(input_, &GamepadInput::Pressed, this, [this](Nav nav) {
    UseKeys(false);
    // The keyboard over a game takes every button while it's up.
    if (keyboard_->isVisible()) return keyboard_->Navigate(nav);
    if (nav == Nav::Guide) {
      guide_chord_ = false;
      guide_hold_.start();
      return;
    }
    if (guide_hold_.isActive() && nav == Nav::Accept) {
      guide_chord_ = true;
      if (const GameSummary* game = RunningGame()) Screenshot(QString::fromStdString(game->name));
      return;
    }
    if (!isActiveWindow()) {
      // A game in front has the controller; an app gets it as keys.
      if (AppInFront()) AppControl(nav);
      return;
    }
    Navigate(nav);
  });
  guide_hold_.setInterval(20);
  connect(&guide_hold_, &QTimer::timeout, this, [this] {
    if (input_->down()[size_t(Nav::Guide)]) return;
    guide_hold_.stop();
    if (!guide_chord_) Guide();
  });
  connect(input_, &GamepadInput::Activity, this, &BigScreenWindow::RestartIdle);
  connect(input_, &GamepadInput::BatteryLow, this, [this](const QString& name, int percent) {
    Tell(QString("%1 is at %2%").arg(name).arg(percent), "Charge it soon");
  });
  idle_.setSingleShot(true);
  connect(&idle_, &QTimer::timeout, this, [this] {
    // Only with a time chosen in settings; "Never" must never suspend.
    if (prefs_.big_screen_idle_suspend.value_or(0) <= 0) return;
    // Only from a quiet Home: nothing playing, nothing installing.
    const bool busy = RunningGame() != nullptr || !installing_.isEmpty() || update_ != nullptr ||
                      !launching_.key.isEmpty() || !isActiveWindow();
    if (!busy) PowerAction("Suspend");
  });
  auto* sleep = new SleepWatcher(this);
  connect(sleep, &SleepWatcher::Woke, this, [this] {
    if (RunningGame() == nullptr) RaiseFromGame();
    RestartIdle();
  });
  connect(hero_, &HeroBackground::ShowcaseChanged, static_cast<HomePage*>(tabs_[0]),
          &HomePage::ShowcaseChanged);
  // Home's button hints fade away while it showcases a game, and come back when focus moves.
  hints_fade_.setStartValue(0.0);
  hints_fade_.setEndValue(1.0);
  connect(&hints_fade_, &QVariantAnimation::valueChanged, chrome_, qOverload<>(&QWidget::update));
  connect(hero_, &HeroBackground::ShowcaseChanged, this, [this] {
    hints_fade_.setDirection(hero_->Showcasing() ? QAbstractAnimation::Forward
                                                 : QAbstractAnimation::Backward);
    if (hints_fade_.state() != QAbstractAnimation::Running) StartAnimation(&hints_fade_, 500);
  });
  connect(hero_, &HeroBackground::ArtChanged, this, [this] {
    stack_->currentWidget()->update();
    chrome_->update();
  });
  connect(services_.downloads, &DownloadTracker::Changed, this, &BigScreenWindow::FollowDownloads);
  InhibitScreenBlanking(this, [this](unsigned cookie) { blanking_cookie_ = cookie; });
  connect(input_, &GamepadInput::PadChanged, chrome_, qOverload<>(&QWidget::update));
  connect(services_.downloads, &DownloadTracker::Changed, chrome_, qOverload<>(&QWidget::update));
  connect(services_.downloads, &DownloadTracker::Progressed, chrome_,
          qOverload<>(&QWidget::update));
  toast_timer_.setSingleShot(true);
  toast_timer_.setInterval(2600);
  connect(&toast_timer_, &QTimer::timeout, this, [this] {
    toast_.clear();
    chrome_->update();
  });
  launch_timeout_.setSingleShot(true);
  connect(&launch_timeout_, &QTimer::timeout, this, &BigScreenWindow::EndLaunch);
  connect(services_.library, &GameLibraryModel::Changed, this, &BigScreenWindow::FollowLaunch);
  // The launch waits for mirad's saves work, which the screen says, and which doesn't count
  // against the wait for the game to start.
  connect(services_.library, &QAbstractItemModel::dataChanged, this, [this] {
    if (launching_.key.isEmpty() || handed_off_) return;
    const bool saving = !services_.library->SavesDoing(launching_.key.toStdString()).empty();
    if (saving) {
      launch_timeout_.stop();
    } else if (!launch_timeout_.isActive()) {
      launch_timeout_.start(kLaunchTimeoutMs);
    }
    chrome_->update();
  });
  // Games often open behind big screen: their window is brought forward once it's up.
  window_poll_.setInterval(500);
  connect(&window_poll_, &QTimer::timeout, this, [this] {
    if (launching_.key.isEmpty() || playing_ != launching_.key) return window_poll_.stop();
    if (FocusGameWindow(launching_.key.toStdString(),
                        prefs_.big_screen_fullscreen_games.value_or(true)))
      EndLaunch();
  });
  clock_timer_.setInterval(10'000);
  connect(&clock_timer_, &QTimer::timeout, chrome_, qOverload<>(&QWidget::update));
  clock_timer_.start();

  LoadPrefs();
  // Settings changed in the desktop window (or anywhere else) show here too.
  connect(EventHub::Instance(), &EventHub::Received, this,
          [this](const std::string& type, const std::string& data, bool live) {
            if (!live) return;
            if (type == "stream.gap") return LoadPrefs();
            if (type != "config.changed") return;
            if (events::SettingsChanged(data)) LoadSettings();
            // The GUI's own table comes with the event; a window's layout saved changes none of
            // what big screen shows.
            if (const auto changed = api::ParseChangedPrefs(data);
                changed && changed->fingerprint != prefs_fingerprint_) {
              prefs_fingerprint_ = changed->fingerprint;
              prefs_applied_ = ++prefs_request_;  // an older reply in flight is stale now
              ShowPrefs(changed->prefs);
            }
          });
  services_.owned_titles->RefreshIfStale();
  SelectTab(0);
  if (!input_->available()) Toast("Controllers need SDL3 (the sdl3 package). The keyboard works.");
}

BigScreenWindow::~BigScreenWindow() {
  ReleaseScreenBlanking(blanking_cookie_);
  delete keyboard_;
  delete notice_;
}

void BigScreenWindow::LoadPrefs() {
  LoadSettings();
  const int request = ++prefs_request_;  // an older reply never replaces a newer one
  api::GetFrontendPrefsAsync(this, [this, request](FrontendPrefsResult result) {
    if (!result.ok || request < prefs_applied_) return;
    prefs_applied_ = request;
    ShowPrefs(result.prefs);
  });
}

void BigScreenWindow::LoadSettings() {
  if (settings_saving_ > 0) return;  // asked once they're saved, or the old value would flash back
  api::GetConfigAsync(this, settings_reply_.Wrap([this](ConfigResult result) {
    if (!result.ok) return;
    settings_ = std::move(result.values);
    RefreshPages();
  }));
}

void BigScreenWindow::ShowPrefs(const FrontendPrefs& prefs) {
  prefs_ = prefs;
  SetReduceAnimations(prefs.reduce_animations.value_or(false));
  prefs_loaded_ = true;
  ApplyInputOptions();
  RefreshPages();
  hero_->update();
  chrome_->update();
}

QString BigScreenWindow::Setting(const std::string& key, const QString& fallback) const {
  const auto it = settings_.find(key);
  return it == settings_.end() ? fallback : QString::fromStdString(it->second);
}

void BigScreenWindow::SetSetting(const std::string& key, const std::string& value) {
  settings_[key] = value;  // shown at once; the saved value is read back after
  settings_reply_.Skip();
  ++settings_saving_;
  RefreshPages();
  api::PatchConfigAsync(this, {ConfigEdit{key, "a string", value}}, [this](PatchConfigResult r) {
    if (!r.ok) Toast("Couldn't save the setting: " + QString::fromStdString(r.error.message));
    --settings_saving_;
    LoadSettings();
  });
}

void BigScreenWindow::OpenSettings(const QString& page) {
  SelectTab(kSettingsTab);
  static_cast<SettingsPage*>(tabs_[kSettingsTab])->OpenTitled(page);
}

void BigScreenWindow::SetPrefs(const FrontendPrefs& prefs) {
  // Saving before they loaded would write every big screen setting as unset; a failed first load
  // is tried again.
  if (!prefs_loaded_) {
    LoadPrefs();
    return Toast("Settings are still loading");
  }
  // Only what changed here is saved, so a change made in the desktop window meanwhile stays.
  const FrontendPrefs before = prefs_;
  prefs_ = prefs;
  FrontendPrefs saved;
  bool changed = false;
  const auto take = [&](auto FrontendPrefs::* member) {
    if (prefs.*member == before.*member) return;
    saved.*member = prefs.*member;
    changed = true;
  };
  take(&FrontendPrefs::big_screen_buttons);
  take(&FrontendPrefs::big_screen_large_text);
  take(&FrontendPrefs::big_screen_at_start);
  take(&FrontendPrefs::start_on_login);
  take(&FrontendPrefs::big_screen_sounds);
  take(&FrontendPrefs::big_screen_rumble);
  take(&FrontendPrefs::big_screen_show_apps);
  take(&FrontendPrefs::big_screen_swap_confirm);
  take(&FrontendPrefs::big_screen_stick);
  take(&FrontendPrefs::big_screen_repeat);
  take(&FrontendPrefs::big_screen_trailers);
  take(&FrontendPrefs::big_screen_fullscreen_games);
  take(&FrontendPrefs::big_screen_trailer_delay_ms);
  take(&FrontendPrefs::big_screen_trailer_skip_ms);
  take(&FrontendPrefs::big_screen_trailer_hd_only);
  take(&FrontendPrefs::big_screen_trailer_sound);
  take(&FrontendPrefs::big_screen_trailer_volume);
  take(&FrontendPrefs::big_screen_idle_suspend);
  take(&FrontendPrefs::big_screen_recent_searches);
  ApplyInputOptions();
  if (prefs.start_on_login != before.start_on_login &&
      !ApplyStartOnLogin(prefs.start_on_login.value_or(kStartOnLogin)))
    Toast("Could not change start on login");
  if (changed) api::SaveFrontendPrefsAsync(this, saved, [](PatchConfigResult) {});
  RefreshPages();
  update();
  stack_->currentWidget()->update();
  chrome_->update();
}

double BigScreenWindow::unit() const {
  return Unit(height(), prefs_.big_screen_large_text.value_or(false));
}

QString BigScreenWindow::GlyphKind() const {
  // Keys while the keyboard was used last, or no controller is connected.
  if (keys_ || input_->pad_kind().isEmpty()) return "keys";
  const std::string chosen = prefs_.big_screen_buttons.value_or("auto");
  if (chosen != "auto") return QString::fromStdString(chosen);
  return input_->pad_kind();
}

void BigScreenWindow::UseKeys(bool keys) {
  if (keys == keys_) return;
  keys_ = keys;
  chrome_->update();
  if (QWidget* page = stack_->currentWidget()) page->update();
}

Item BigScreenWindow::ItemFor(const GameSummary& game) const {
  return {QString::fromStdString(game.id),
          QString::fromStdString(game.name),
          QString::fromStdString(game.source),
          {},
          game};
}

Item BigScreenWindow::ItemFor(const StoreTitle& title) const {
  const QString source = QString::fromStdString(title.source);
  const QString ref = QString::fromStdString(title.ref);
  return {source + "-" + ref, QString::fromStdString(title.title), source, ref, std::nullopt};
}

const StoreTitle* BigScreenWindow::FindTitle(const QString& key) const {
  for (const StoreTitle& title : services_.owned_titles->Titles()) {
    if (QString::fromStdString(title.source + "-" + title.ref) == key) return &title;
  }
  return nullptr;
}

Item BigScreenWindow::Find(const QString& key) const {
  if (const GameSummary* game = services_.library->Find(key.toStdString())) return ItemFor(*game);
  if (const StoreTitle* title = FindTitle(key)) return ItemFor(*title);
  return {};
}

bool BigScreenWindow::Browsable(const GameSummary& game) const {
  // Media apps (tagged media) stay, so Netflix or Stremio are there with apps hidden.
  return !IsHidden(game) &&
         (!IsApp(game) || prefs_.big_screen_show_apps.value_or(false) || HasTag(game, "media"));
}

bool BigScreenWindow::Browsable(const StoreTitle& title) const {
  // Microsoft 365 is the one store whose titles are applications.
  return !title.hidden && (title.source != "office" || prefs_.big_screen_show_apps.value_or(false));
}

bool BigScreenWindow::IsHiddenKey(const QString& key) const {
  if (const GameSummary* game = services_.library->Find(key.toStdString())) return IsHidden(*game);
  const StoreTitle* title = FindTitle(key);
  return title != nullptr && title->hidden;
}

QPixmap BigScreenWindow::Logo(const Item& item) const {
  return hero_->Logo(item.key);
}

QPixmap BigScreenWindow::Cover(const Item& item, QSize size) const {
  const qreal dpr = devicePixelRatioF();
  QPixmap cover;
  if (item.game) cover = services_.artwork->Cover(*item.game, size, dpr);
  if (!item.game && !item.ref.isEmpty())
    cover = services_.artwork->TitleCover(item.source, item.ref, item.name, size, dpr);
  return cover;
}

QColor BigScreenWindow::Accent(const Item& item) const {
  if (item.game) return services_.artwork->CoverColor(QString::fromStdString(item.game->id));
  return DominantColor(Cover(item, QSize(200, 300)));  // a store title, not in the library
}

const DownloadTracker::Entry* BigScreenWindow::Download(const Item& item) const {
  return services_.downloads->LiveInstall(item.source, item.ref, item.key);
}

double BigScreenWindow::Progress(const Item& item) const {
  const DownloadTracker::Entry* entry = Download(item);
  if (entry == nullptr) return -1;
  return std::max(0.0, entry->progress);
}

void BigScreenWindow::ShowHero(const Item& item, const Page* from) {
  if (from == stack_->currentWidget()) hero_->Show(item);
}

bool BigScreenWindow::Showcasing() const {
  return hero_->Showcasing();
}

void BigScreenWindow::SetRowsDrop(double drop) {
  hero_->SetRowsDrop(drop);
}

void BigScreenWindow::OpenGame(const Item& item) {
  game_page_->Open(item, qobject_cast<Page*>(stack_->currentWidget()));
  ShowPage(game_page_);
}

void BigScreenWindow::Toast(const QString& text) {
  toast_ = text;
  toast_timer_.start();
  chrome_->update();
}

void BigScreenWindow::Confirm(const QString& title, const QString& body,
                              const QString& confirm_label, std::function<void()> on_confirm) {
  dialog_ = Dialog{title, body, confirm_label, std::move(on_confirm)};
  chrome_->update();
}

void BigScreenWindow::Play(const Item& item, const std::string& option) {
  if (!item.game) return;
  // One game at a time: big screen follows only one, and comes back when it ends.
  if (!playing_.isEmpty() && playing_ != item.key) {
    const GameSummary* running = services_.library->Find(playing_.toStdString());
    if (running != nullptr && running->running)
      return Toast(QString("%1 is still running. Quit it first.")
                       .arg(QString::fromStdString(running->name)));
  }
  launching_ = item;
  const auto serial = launch_serial_.Next();
  cancelled_.clear();
  hero_->Hold(true);  // no trailer behind the launch screen
  if (services_.library->SavesDoing(item.game->id).empty()) launch_timeout_.start(kLaunchTimeoutMs);
  chrome_->update();
  actions::Launch(
      this, item.game->id, option,
      [this](bool tracked) {
        // Nothing will say an untracked game started: the overlay just goes after a moment.
        if (!tracked) {
          handed_off_ = true;
          launch_timeout_.start(8000);
        }
      },
      [this, serial, key = item.key] {
        if (!serial.Current()) return;
        if (cancelled_ == key) cancelled_.clear();
        if (launching_.key == key) EndLaunch();
      });
}

void BigScreenWindow::FollowLaunch() {
  // A launch cancelled before its game was running is stopped once it is.
  if (!cancelled_.isEmpty()) {
    const GameSummary* game = services_.library->Find(cancelled_.toStdString());
    if (game != nullptr && game->running) {
      actions::Stop(this, game->id);
      cancelled_.clear();
    }
  }
  if (!launching_.key.isEmpty()) {
    const GameSummary* game = services_.library->Find(launching_.key.toStdString());
    // Running isn't up yet: the launch screen stays until the game's window takes focus.
    const bool running = game != nullptr && game->running;
    if (game == nullptr) {  // removed while launching: nothing is left to wait for
      if (playing_ == launching_.key) playing_.clear();
      return EndLaunch();
    }
    if (running && playing_ != launching_.key) {
      playing_ = launching_.key;
      if (!isActiveWindow()) return EndLaunch();
      launch_timeout_.start(60'000);  // a window that never takes focus
      window_poll_.start();
    } else if (!running && playing_ == launching_.key) {
      playing_.clear();  // quit before its window showed
      if (update_ == nullptr) keyboard_->hide();
      EndLaunch();
    }
  } else if (!playing_.isEmpty()) {
    const GameSummary* game = services_.library->Find(playing_.toStdString());
    if (game == nullptr || !game->running) {
      playing_.clear();
      if (update_ == nullptr) keyboard_->hide();  // it typed into that game, not a password
      hero_->Hold(false);
      RaiseFromGame();
    }
  }
}

void BigScreenWindow::EndLaunch() {
  launching_ = {};
  launch_timeout_.stop();
  window_poll_.stop();
  chrome_->update();
  if (playing_.isEmpty()) return hero_->Hold(false);  // else once the game ends
  LetArtGo();
}

void BigScreenWindow::LetArtGo() {
  // What's on screen stays, so the page is as it was left when the game ends. It's drawn again
  // first, which marks its covers as still shown.
  const qint64 mark = services_.artwork->Clock();
  stack_->currentWidget()->update();
  QTimer::singleShot(1500, this, [this, mark] {
    if (playing_.isEmpty()) return;
    hero_->Release();
    if (services_.artwork->DrawnSince(mark)) services_.artwork->ForgetDrawnBefore(mark);
    services_.artwork->ReturnMemory();
  });
}

void BigScreenWindow::Stop(const Item& item) {
  if (item.game) actions::Stop(this, item.game->id);
}

void BigScreenWindow::Install(const Item& item) {
  const auto done = [this, name = item.name](const ApiError& error) {
    Toast(error.message.empty() ? "Installing " + name : "Could not install " + name);
  };
  if (!item.ref.isEmpty()) {
    const auto install = [this, done, source = item.source.toStdString(),
                          ref = item.ref.toStdString()](const std::string& library) {
      api::InstallStoreTitleAsync(
          this, source, ref, false, [done](StoreActionResult result) { done(result.error); },
          library);
    };
    if (item.source != "steam") return install({});
    // Steam with several libraries: ask which, leaving out those without room.
    api::GetSteamLibrariesAsync(
        this, [this, install, ref = item.ref.toStdString()](SteamLibrariesResult libraries) {
          if (!libraries.ok || libraries.libraries.size() < 2) return install({});
          api::GetInstallSizeAsync(
              this, "steam", ref,
              [this, install, libraries = std::move(libraries.libraries)](InstallSizeResult size) {
                const std::int64_t needed = size.ok ? size.install_bytes : -1;
                std::vector<std::pair<QString, std::function<void()>>> entries;
                for (const SteamLibrary& library : libraries) {
                  if (needed > 0 && library.free_bytes >= 0 && library.free_bytes < needed)
                    continue;
                  QString label = HomeRelative(QString::fromStdString(library.path));
                  if (library.free_bytes >= 0)
                    label += QString(" (%1 free)").arg(SizeText(library.free_bytes));
                  entries.emplace_back(label, [install, path = library.path] { install(path); });
                }
                if (entries.empty()) return Toast("No Steam library has room for it");
                ShowMenu("Install into which Steam library?", std::move(entries));
              });
        });
  } else if (item.game && item.game->setup == "install") {
    api::InstallGameAsync(this, item.game->id, false, {}, {},
                          [done](GameActionResult result) { done(result.error); });
  } else if (item.game && item.game->setup == "confirm") {
    // With what Mira picked; anything else is chosen on the desktop's card.
    api::ConfirmGameAsync(this, item.game->id, {}, [this, name = item.name](GameDetailResult set) {
      if (!set.ok) notify::FailedRequest(this, "Could not set up " + name, set.error);
    });
  } else if (NeedsSetup(item)) {
    notify::Notice(this, "Set up " + item.name + " on its card in the library.");
  }
}

void BigScreenWindow::Pause(const Item& item) {
  const DownloadTracker::Entry* entry = Download(item);
  if (entry == nullptr) return;
  api::PauseStoreInstallAsync(this, entry->source.toStdString(), entry->ref.toStdString(),
                              [this, name = item.name](StoreActionResult result) {
                                Toast(result.ok ? "Paused " + name : "Could not pause " + name);
                              });
}

void BigScreenWindow::Resume(const Item& item) {
  const DownloadTracker::Entry* entry = Download(item);
  if (entry == nullptr) return;
  api::InstallStoreTitleAsync(this, entry->source.toStdString(), entry->ref.toStdString(),
                              entry->update, [this, name = item.name](StoreActionResult result) {
                                if (!result.ok) Toast("Could not resume " + name);
                              });
}

void BigScreenWindow::CancelInstall(const Item& item) {
  // `item` may belong to a page whose list the cancel rebuilds.
  const QString name = item.name;
  const DownloadTracker::Entry* entry = Download(item);
  if (entry == nullptr) return;
  if (entry->state == DownloadTracker::State::Paused) {
    api::DiscardPausedInstallAsync(this, entry->source.toStdString(), entry->ref.toStdString(),
                                   [](StoreActionResult) {});
    Toast("Canceled " + name);
  } else if (const QString job = services_.downloads->JobFor(*entry); !job.isEmpty()) {
    const auto cancel = [this, name, job = job.toStdString()] {
      jobs::Cancel(this, job, [](ApiError) {});
      Toast("Canceled " + name);
    };
    // As the desktop asks: mirad says when a cancel deletes what was downloaded.
    if (const QString loses = services_.downloads->CancelLoses(*entry); !loses.isEmpty())
      return Confirm("Cancel " + name + "?", loses, "Cancel", cancel);
    cancel();
  }
}

void BigScreenWindow::Uninstall(const Item& item) {
  if (!item.game) return;
  // What it loses depends on whose files they are, which mirad's plan says.
  api::GetRemovalPlansAsync(
      this, {item.game->id}, WhileHere([this, item](RemovalPlansResult plans) {
        if (!plans.ok || plans.plans.empty()) {
          Toast("Could not uninstall " + item.name);
          return;
        }
        const RemovalPlan plan = plans.plans.front();
        // The desktop card's save backups switch, as a choice before the question.
        if (plan.saves.empty()) return ConfirmUninstall(item, plan, false);
        std::vector<std::pair<QString, std::function<void()>>> entries;
        const auto add = [&](const QString& label, bool delete_saves) {
          entries.push_back({label, [this, item, plan, delete_saves] {
                               ConfirmUninstall(item, plan, delete_saves);
                             }});
        };
        add("Keep its save backups", false);
        add("Delete its save backups too", true);
        ShowMenu(RemoveGamesCard::ActionText({plan}).section(' ', 0, 0) + " " + item.name + "?",
                 std::move(entries));
      }));
}

void BigScreenWindow::ConfirmUninstall(const Item& item, const RemovalPlan& plan,
                                       bool delete_saves) {
  const QString action = RemoveGamesCard::ActionText({plan});
  QString text =
      plan.kind == "steam"
          ? QString("Its files and prefix are deleted from Steam, which restarts if it's open")
      : !DeletesFiles(plan)      ? QString("Its files stay where they are")
      : plan.folder_is_prefix    ? QString("This deletes its folder, which is also its prefix")
      : !HasPrefixToDelete(plan) ? QString("This deletes the game's files")
      : delete_saves             ? QString("This deletes the game's files and its prefix.")
                                 : QString(
                                       "This deletes the game's files and its prefix, after "
                                       "backing up its saves.");
  if (delete_saves) text += " Mira's backups of its saves are deleted too.";
  Confirm(action.section(' ', 0, 0) + " " + item.name + "?", text, action,
          [this, item, plan, delete_saves] {
            api::DeleteGamesAsync(
                this, {plan.id}, DeletesFiles(plan), /*delete_prefix=*/false, delete_saves,
                [this, item](DeleteGamesResult result) {
                  if (!result.ok || !result.failed.empty()) {
                    Toast("Could not uninstall " + item.name);
                    return;
                  }
                  if (result.removed.empty()) return;  // Steam's own uninstall takes it from here
                  Toast(item.name + " removed");
                  // Its page would offer Play for a game that's gone.
                  if (stack_->currentWidget() == game_page_ && game_page_->key() == item.key)
                    Back();
                });
          });
}

void BigScreenWindow::TogglePin(const Item& item) {
  if (item.game) services_.menus->ToggleTag(item.game->id, tags::kPinned);
}

void BigScreenWindow::ManageSaves(const Item& item) {
  if (!item.game) return;
  if (const std::string doing = services_.library->SavesDoing(item.game->id); !doing.empty())
    return Toast(SavesDoingLabel(doing));
  ShowSaves(item);
}

void BigScreenWindow::ShowSaves(const Item& item) {
  api::GetSavesAsync(
      this, item.game->id, WhileHere([this, item](SavesResult saves) {
        if (!saves.ok) return Toast("Could not read " + item.name + "'s saves");
        std::vector<std::pair<QString, std::function<void()>>> entries;
        if (saves.cloud && saves.cloud->state == "conflict") {
          entries.push_back({"Keep this computer's", [this, item] { SyncSaves(item, "upload"); }});
          entries.push_back(
              {saves_text::UseTheirs(*saves.cloud), [this, item] { SyncSaves(item, "download"); }});
        } else if (saves.cloud && saves.cloud->state != "unsupported" &&
                   saves.cloud->state != "off") {
          entries.push_back({"Sync now", [this, item] { SyncSaves(item, "sync"); }});
        }
        if (saves.status != "registry_only" && saves.status != "no_entry")
          entries.push_back({"Back up now", [this, item] { BackUpSaves(item); }});
        if (!saves.snapshots.empty()) {
          entries.push_back(
              {QString("Backups (%1)").arg(saves.snapshots.size()),
               [this, item, snapshots = saves.snapshots] { ShowBackups(item, snapshots); }});
        }
        if (entries.empty() || (saves.status == "off" && !saves.cloud)) {
          return Toast(saves.status == "steam_cloud" ? "Steam keeps " + item.name + "'s saves"
                       : saves.status == "registry_only"
                           ? item.name + " saves in the Windows registry"
                       : saves.status == "off" ? "Backing up " + item.name + "'s saves is off"
                                               : "Mira doesn't know where " + item.name + " saves");
        }
        const QDateTime now = QDateTime::currentDateTime();
        ShowMenu(
            saves.cloud ? saves_text::CloudState(*saves.cloud) : saves_text::Summary(saves, now),
            std::move(entries));
      }));
}

void BigScreenWindow::ShowBackups(const Item& item, const std::vector<SaveSnapshot>& snapshots) {
  const QDateTime now = QDateTime::currentDateTime();
  std::vector<std::pair<QString, std::function<void()>>> entries;
  for (const SaveSnapshot& snapshot : snapshots) {
    QString label =
        saves_text::When(snapshot.taken_at, now) + " · " + saves_text::Reason(snapshot.reason);
    if (snapshot.pinned) label += " · Pinned";
    entries.push_back({label, [this, item, snapshot] { ShowBackup(item, snapshot); }});
  }
  ShowMenu(item.name + "'s backups", std::move(entries));
}

void BigScreenWindow::ShowBackup(const Item& item, const SaveSnapshot& snapshot) {
  const QString when = saves_text::When(snapshot.taken_at, QDateTime::currentDateTime(), true);
  const std::string id = item.game->id;
  const auto restore = [this, item, snapshot, when, id] {
    Confirm("Restore the backup from " + when + "?",
            "What " + item.name + " has saved now is backed up first, so this can be undone.",
            "Restore", [this, item, snapshot, when, id] {
              Toast(SavesDoingLabel("restoring"));
              api::RestoreSavesAsync(this, id, snapshot.id, [this, item, when](SavesJobResult r) {
                Toast(r.ok ? "Restored " + item.name + "'s saves from " + when
                           : "Could not restore " + item.name + "'s saves");
              });
            });
  };
  const auto pin = [this, item, snapshot, id, when] {
    api::PinSaveBackupAsync(this, id, snapshot.id, !snapshot.pinned,
                            [this, item, snapshot, when](GameActionResult r) {
                              if (!r.ok) return Toast("Could not change the backup's pin");
                              // Backed out of meanwhile: leave the menu closed.
                              if (!menu_ || !menu_->title.startsWith("Backup from " + when)) return;
                              SaveSnapshot changed = snapshot;
                              changed.pinned = !snapshot.pinned;
                              ShowBackup(item, changed);
                              menu_->focus = 1;  // still on Pin, now Unpin
                            });
  };
  const auto remove = [this, item, snapshot, when, id] {
    Confirm("Delete the backup from " + when + "?", "Its saves can't be restored once it's gone",
            "Delete", [this, id, snapshot] {
              api::DeleteSaveBackupAsync(this, id, snapshot.id, [this](GameActionResult r) {
                Toast(r.ok ? "Deleted the backup" : "Could not delete the backup");
              });
            });
  };
  ShowMenu("Backup from " + when + (snapshot.pinned ? " · Pinned" : ""),
           {{"Restore", restore}, {snapshot.pinned ? "Unpin" : "Pin", pin}, {"Delete", remove}});
}

void BigScreenWindow::SyncSaves(const Item& item, const std::string& action) {
  Toast(SavesDoingLabel("syncing"));
  api::SyncCloudSavesAsync(this, item.game->id, action, [this, item](SavesJobResult result) {
    // Both sides changed: the menu comes back with the two choices.
    if (!result.ok && result.error.code == mira::codes::kSavesConflict) return ShowSaves(item);
    Toast(result.ok ? item.name + "'s saves are in sync"
                    : "Could not sync " + item.name + "'s saves");
  });
}

void BigScreenWindow::BackUpSaves(const Item& item) {
  Toast(SavesDoingLabel("backing_up"));
  api::BackUpSavesAsync(this, item.game->id, [this, item](SavesJobResult result) {
    Toast(!result.ok     ? "Could not back up " + item.name + "'s saves"
          : result.taken ? "Backed up " + item.name + "'s saves"
                         : QString("Nothing changed since the last backup"));
  });
}

QString BigScreenWindow::QuickActionLabel(const Item& item) const {
  if (Download(item) != nullptr) return {};
  if (!item.game) return "Install";
  if (item.game->running) return "Stop";
  return NeedsSetup(item) ? SetupLabel(item) : "Play";
}

void BigScreenWindow::QuickAction(const Item& item) {
  const QString label = QuickActionLabel(item);
  if (label == "Play") Play(item);
  if (label == "Stop") Stop(item);
  if (label == "Install" || label == "Set up") Install(item);
}

void BigScreenWindow::Exit() {
  close();
}

void BigScreenWindow::ShowMenu(const QString& title,
                               std::vector<std::pair<QString, std::function<void()>>> entries) {
  DismissMenu();  // a question it replaces is answered as cancelled
  menu_ = Menu{title, std::move(entries)};
  chrome_->update();
}

void BigScreenWindow::DismissMenu() {
  if (!menu_) return;
  std::function<void()> dismissed = std::move(menu_->on_dismiss);
  menu_.reset();
  if (dismissed) dismissed();
}

void BigScreenWindow::ChooseSaves(const std::string& id,
                                  std::function<void(std::string choice)> chosen) {
  const GameSummary* game = services_.library->Find(id);
  const QString name = game != nullptr ? QString::fromStdString(game->name) : QString("the game");
  ShowMenu(QString("Which saves should %1 start with?").arg(name),
           {{"Use the other saves", [chosen] { chosen("use_cloud"); }},
            {"Keep this computer's", [chosen] { chosen("keep_local"); }},
            {"Play without syncing", [chosen] { chosen("skip"); }}});
  menu_->on_dismiss = [chosen] { chosen({}); };
}

void BigScreenWindow::OpenSteamBigPicture() {
  Toast("Opening Steam Big Picture");
  // Steam takes the screen; staying behind it until the player comes back.
  handed_off_ = true;
  api::OpenSteamBigPictureAsync(this, [this](StoreActionResult result) {
    if (result.ok) return;
    handed_off_ = false;
    Toast("Could not open Steam: " + QString::fromStdString(result.error.message));
  });
}

bool BigScreenWindow::event(QEvent* event) {
  if (event->type() == QEvent::WindowActivate) handed_off_ = false;
  if (event->type() == QEvent::WindowDeactivate) {
    if (!launching_.key.isEmpty() && playing_ == launching_.key) EndLaunch();
    // Something like Steam's own window came over big screen while no game
    // runs: come back on top.
    QTimer::singleShot(300, this, [this] {
      if (isActiveWindow() || QApplication::activeWindow() != nullptr || handed_off_ ||
          !launching_.key.isEmpty())
        return;
      const auto& games = services_.library->Games();
      if (std::ranges::any_of(games, &GameSummary::running)) return;
      RaiseFromGame();
    });
  }
  return QWidget::event(event);
}

void BigScreenWindow::closeEvent(QCloseEvent* event) {
  emit Closed();
  QWidget::closeEvent(event);
}

void BigScreenWindow::Navigate(Nav nav) {
  Feedback(nav);
  if (nav == Nav::Home) {
    DismissMenu();
    dialog_.reset();
    return SelectTab(kHomeTab);
  }
  if (menu_) {
    const int count = int(menu_->entries.size());
    if (nav == Nav::Up || nav == Nav::Down)
      menu_->focus = (menu_->focus + (nav == Nav::Down ? 1 : count - 1)) % count;
    if (nav == Nav::Back) DismissMenu();
    if (nav == Nav::Accept) {
      auto action = std::move(menu_->entries[size_t(menu_->focus)].second);
      const QString title = menu_->title;
      const int focus = menu_->focus;
      menu_.reset();
      action();
      // An entry that reopens its own menu (a toggle) keeps focus on itself.
      if (menu_ && menu_->title == title)
        menu_->focus = std::min(focus, int(menu_->entries.size()) - 1);
    }
    chrome_->update();
    return;
  }
  if (!launching_.key.isEmpty()) {
    if (nav == Nav::Back) {
      const GameSummary* game = services_.library->Find(launching_.key.toStdString());
      if (game != nullptr && game->running) {
        actions::Stop(this, game->id);
      } else if (!handed_off_) {
        // Only while its launch can still come up, so a later start from elsewhere isn't stopped.
        cancelled_ = launching_.key;
        QTimer::singleShot(120'000, this, [this, serial = launch_serial_.Now()] {
          if (serial.Current()) cancelled_.clear();
        });
      }
      EndLaunch();
    }
    return;
  }
  if (dialog_) {
    if (nav == Nav::Left || nav == Nav::Right) dialog_->focus = nav == Nav::Left ? 0 : 1;
    if (nav == Nav::Back) dialog_.reset();
    if (nav == Nav::Accept) {
      auto on_confirm = dialog_->focus == 0 ? std::move(dialog_->on_confirm) : nullptr;
      dialog_.reset();
      if (on_confirm) on_confirm();
    }
    chrome_->update();
    return;
  }
  auto* page = qobject_cast<Page*>(stack_->currentWidget());
  if (page != nullptr && page->Navigate(nav)) return;
  switch (nav) {
    case Nav::PrevTab:
      return SelectTab((tab_ + int(tabs_.size()) - 1) % int(tabs_.size()));
    case Nav::NextTab:
      return SelectTab((tab_ + 1) % int(tabs_.size()));
    case Nav::Search:
      return SelectTab(kSearchTab);
    case Nav::Back:
      return Back();
    default:
      return;
  }
}

void BigScreenWindow::SelectTab(int index) {
  tab_ = index;
  ShowPage(tabs_[index]);
}

void BigScreenWindow::RefreshPages() {
  // The others pick the change up as they're shown (ShowPage calls Shown).
  if (auto* front = qobject_cast<Page*>(stack_->currentWidget())) front->PrefsChanged();
}

void BigScreenWindow::ShowPage(Page* page) {
  escape_armed_.invalidate();  // the second Esc has to follow the first on Home
  ++moves_;
  // The page's own Shown() picks the hero again, starting its trailer over.
  if (page != stack_->currentWidget()) hero_->Leave();
  stack_->setCurrentWidget(page);
  page->Shown();
  chrome_->update();
}

void BigScreenWindow::CloseGamePage() {
  QTimer::singleShot(0, this, [this] {
    if (stack_->currentWidget() == game_page_) Back();
  });
}

void BigScreenWindow::Back() {
  if (stack_->currentWidget() == game_page_)
    return ShowPage(game_page_->from() ? game_page_->from() : tabs_[tab_]);
  if (tab_ != 0) SelectTab(0);
}

void BigScreenWindow::Feedback(Nav nav) {
  const bool directions =
      nav == Nav::Up || nav == Nav::Down || nav == Nav::Left || nav == Nav::Right;
  if (prefs_.big_screen_sounds.value_or(true)) {
    const bool tabs = nav == Nav::PrevTab || nav == Nav::NextTab;
    sounds_->Play(directions         ? Sounds::Cue::Move
                  : tabs             ? Sounds::Cue::Tab
                  : nav == Nav::Back ? Sounds::Cue::Back
                                     : Sounds::Cue::Accept);
  }
  const std::string rumble = prefs_.big_screen_rumble.value_or("light");
  if (rumble != "off" && nav == Nav::Accept)
    input_->Rumble(rumble == "strong" ? 0.4 : 0.15, rumble == "strong" ? 0.8 : 0.35, 45);
}

void BigScreenWindow::Bump() {
  if (prefs_.big_screen_sounds.value_or(true)) sounds_->Play(Sounds::Cue::Bump);
  const std::string rumble = prefs_.big_screen_rumble.value_or("light");
  if (rumble != "off") input_->Rumble(rumble == "strong" ? 0.9 : 0.45, 0.1, 70);
}

const GameSummary* BigScreenWindow::RunningGame() const {
  for (const GameSummary& game : services_.library->Games()) {
    if (game.running) return &game;
  }
  return nullptr;
}

void BigScreenWindow::Guide() {
  if (menu_ && isActiveWindow()) {
    DismissMenu();
    return ReturnToGame();
  }
  RaiseFromGame();
  const GameSummary* game = RunningGame();
  // Nothing to go back to: Guide just brings big screen up.
  if (game == nullptr && !handed_off_) return;
  Menu menu{game != nullptr ? QString::fromStdString(game->name) : "Game"};
  menu.entries.emplace_back("Return to game", [this] { ReturnToGame(); });
  menu.entries.emplace_back("Keyboard", [this] { OpenGameKeyboard(); });
  const QString shot_name = game != nullptr ? QString::fromStdString(game->name) : "Game";
  menu.entries.emplace_back("Take a screenshot", [this, shot_name] {
    ReturnToGame();
    // Once the game is back on screen.
    QTimer::singleShot(700, this, [this, shot_name] { Screenshot(shot_name); });
  });
  if (game != nullptr) {
    const std::string id = game->id;
    const QString name = QString::fromStdString(game->name);
    menu.entries.emplace_back("Performance overlay", [this, id] { TogglePerformanceOverlay(id); });
    menu.entries.emplace_back("Game settings", [this, id, name] { OpenQuickSettings(id, name); });
    menu.entries.emplace_back("Stop " + name, [this, id, name] {
      Confirm("Stop " + name + "?", "Anything not saved in the game is lost", "Stop",
              [this, id] { actions::Stop(this, id); });
    });
  }
  if (std::ranges::any_of(services_.downloads->Entries(), [](const DownloadTracker::Entry& entry) {
        return entry.state == DownloadTracker::State::Running;
      })) {
    menu.entries.emplace_back("Downloads", [this] {
      SelectTab(kHomeTab);
      static_cast<HomePage*>(tabs_[kHomeTab])->FocusRow(HomePage::kDownloadingRow);
    });
  }
  DismissMenu();  // a question it replaces is answered as cancelled
  menu_ = std::move(menu);
  chrome_->update();
}

void BigScreenWindow::ReturnToGame() {
  // Out of the way, so the window manager hands focus back to the game.
  ++moves_;
  handed_off_ = true;
  showMinimized();
}

void BigScreenWindow::OpenGameKeyboard() {
  ReturnToGame();
  // After the game has the screen again, so the keyboard lands over it.
  QTimer::singleShot(400, this, [this] {
    QString error;
    if (!keyboard_->Open(&error)) {
      RaiseFromGame();
      Toast(error);
    }
  });
}

void BigScreenWindow::Tell(const QString& title, const QString& detail) {
  if (isActiveWindow()) return Toast(detail.isEmpty() ? title : title + ". " + detail);
  notice_->Show(title, detail);
}

void BigScreenWindow::FollowDownloads() {
  QSet<QString> now;
  for (const DownloadTracker::Entry& entry : services_.downloads->Entries()) {
    if (entry.state == DownloadTracker::State::Running) now.insert(entry.key);
    if (entry.state == DownloadTracker::State::Finished && installing_.contains(entry.key)) {
      Tell(services_.downloads->NameFor(entry) + " is installed");
    }
  }
  installing_ = now;
}

void BigScreenWindow::Screenshot(const QString& game_name) {
  TakeScreenshot(this, game_name, [this, game_name](const QString& path, const QString& error) {
    if (path.isEmpty()) return Tell("Could not take a screenshot", error);
    Tell("Screenshot saved", "Pictures/Mira/" + QFileInfo(path).dir().dirName());
  });
}

void BigScreenWindow::TogglePerformanceOverlay(const std::string& id) {
  LoadQuickSettings(this, id, WhileHere([this, id](bool ok, QuickSettings settings) {
                      if (!ok) return Toast("Could not read the game's settings");
                      if (settings.overlay || settings.fps_limit > 0) {
                        // MangoHud is loaded: its own toggle, right Shift + F12.
                        ReturnToGame();
                        QTimer::singleShot(400, this, [this] {
                          QString error;
                          if (!keyboard_->Press(KEY_F12, &error, KEY_RIGHTSHIFT))
                            Tell("Could not toggle the overlay", error);
                        });
                        return;
                      }
                      settings.overlay = true;
                      SaveQuick(id, settings);
                      Toast("The overlay shows from the next start");
                    }));
}

void BigScreenWindow::OpenQuickSettings(const std::string& id, const QString& name) {
  LoadQuickSettings(this, id, WhileHere([this, id, name](bool ok, QuickSettings settings) {
                      if (!ok) return Toast("Could not read the game's settings");
                      ShowQuickSettings(id, name, settings);
                    }));
}

// One save at a time, each reading what the last wrote; picks made meanwhile save the newest after.
void BigScreenWindow::SaveQuick(const std::string& id, const QuickSettings& settings) {
  if (quick_saving_) {
    quick_next_[id] = settings;
    return;
  }
  quick_saving_ = true;
  SaveQuickSettings(this, id, settings, [this](const QString& error) {
    quick_saving_ = false;
    if (!error.isEmpty()) Toast(error);
    if (quick_next_.empty()) return;
    auto next = quick_next_.extract(quick_next_.begin());
    SaveQuick(next.key(), next.mapped());
  });
}

void BigScreenWindow::ShowQuickSettings(const std::string& id, const QString& name,
                                        const QuickSettings& settings) {
  Menu menu{name + " · from its next start"};
  const auto change = [this, id, name](QuickSettings next) {
    ShowQuickSettings(id, name, next);
    SaveQuick(id, next);
  };
  static const int kLimits[] = {0, 30, 40, 60, 90, 120};
  menu.entries.emplace_back(
      "Frame limit: " +
          (settings.fps_limit > 0 ? QString::number(settings.fps_limit) + " fps" : QString("Off")),
      [settings, change] {
        QuickSettings next = settings;
        const auto at = std::ranges::find(kLimits, settings.fps_limit);
        next.fps_limit = at == std::end(kLimits) || at + 1 == std::end(kLimits) ? 0 : *(at + 1);
        change(next);
      });
  menu.entries.emplace_back(QString("Performance overlay: ") + (settings.overlay ? "On" : "Off"),
                            [settings, change] {
                              QuickSettings next = settings;
                              next.overlay = !next.overlay;
                              change(next);
                            });
  menu.entries.emplace_back(QString("GameMode: ") + (settings.gamemode ? "On" : "Off"),
                            [settings, change] {
                              QuickSettings next = settings;
                              next.gamemode = !next.gamemode;
                              change(next);
                            });
  menu.entries.emplace_back("Done", [] {});
  DismissMenu();  // a question it replaces is answered as cancelled
  menu_ = std::move(menu);
  chrome_->update();
}

bool BigScreenWindow::AppInFront() const {
  const GameSummary* game = RunningGame();
  return game != nullptr ? IsApp(*game) : launching_.game && IsApp(*launching_.game);
}

void BigScreenWindow::AppControl(Nav nav) {
  // TV-style apps (Stremio, a streaming site) take arrows, Enter, Escape and Space.
  static const std::map<Nav, int> kKeys = {
      {Nav::Up, KEY_UP},        {Nav::Down, KEY_DOWN},    {Nav::Left, KEY_LEFT},
      {Nav::Right, KEY_RIGHT},  {Nav::Accept, KEY_ENTER}, {Nav::Back, KEY_ESC},
      {Nav::Action, KEY_SPACE},
  };
  if (nav == Nav::Search) return OpenGameKeyboard();
  const auto found = kKeys.find(nav);
  if (found == kKeys.end()) return;
  QString error;
  if (!keyboard_->Press(found->second, &error)) Tell("Could not control the app", error);
}

void BigScreenWindow::ApplyInputOptions() {
  const GamepadInput::Options options = GamepadInput::OptionsFrom(prefs_);
  SetSwapConfirm(options.swap_confirm);
  input_->SetOptions(options);
  RestartIdle();
}

void BigScreenWindow::RestartIdle() {
  const int minutes = prefs_.big_screen_idle_suspend.value_or(0);
  if (minutes <= 0) return idle_.stop();
  idle_.start(minutes * 60'000);
}

void BigScreenWindow::PowerAction(const char* action) {
  if (update_ != nullptr) return Toast("Wait for the system update to finish");
  Power(this, action, [this](bool allowed) {
    if (!allowed) Toast("The system didn't allow that");
  });
}

void BigScreenWindow::UpdateSystem() {
  if (update_ != nullptr) return Toast("The system is already updating");
  const system::Distro distro = system::DetectDistro();
  const QStringList command = system::UpgradeCommand(distro);
  const QString name = distro.name.isEmpty() ? QString("this system") : distro.name;
  if (command.isEmpty()) return Toast("Mira doesn't know how to update " + name + ".");
  if (QStandardPaths::findExecutable("pkexec").isEmpty())
    return Toast("Updating needs pkexec (polkit), which isn't installed");
  Confirm("Update " + name + "?",
          "Your password is asked for next, with the on-screen keyboard to type it.", "Update",
          [this, distro, command] { StartUpdate(distro, command); });
}

void BigScreenWindow::StartUpdate(const system::Distro& distro, const QStringList& command) {
  // Test sandboxes share the real system.
  if (qEnvironmentVariableIsSet("MIRA_NO_POWER"))
    return Toast("Updating is off here (MIRA_NO_POWER)");
  update_ = new QProcess(this);
  update_->setProcessChannelMode(QProcess::MergedChannels);
  update_output_.clear();
  update_accepted_ = false;
  SetUpdateStatus("Waiting for your password");
  // The password prompt is the desktop's: step aside and bring up the keyboard to type into it.
  ReturnToGame();
  QTimer::singleShot(400, this, [this] {
    QString error;
    if (update_ != nullptr && !update_accepted_ && !keyboard_->Open(&error))
      Tell("Type your password", error);
  });
  connect(update_, &QProcess::readyRead, this, [this] {
    if (update_ == nullptr) return;
    const QString text = QString::fromUtf8(update_->readAll());
    // The command's own output means the password was accepted: back to big screen to show
    // progress. pkexec's own errors ("...: Request dismissed") don't count.
    if (!update_accepted_ && !text.contains("Error executing command as another user")) {
      update_accepted_ = true;
      keyboard_->hide();
      RaiseFromGame();
    }
    update_output_ = (update_output_ + text).right(100'000);
    const QStringList lines = text.split(QRegularExpression("[\\r\\n]"), Qt::SkipEmptyParts);
    if (update_accepted_ && !lines.isEmpty()) SetUpdateStatus(lines.last().trimmed().left(48));
  });
  const auto end = [this] {
    update_->deleteLater();
    update_ = nullptr;
    SetUpdateStatus({});
    keyboard_->hide();
    if (!isActiveWindow()) RaiseFromGame();
  };
  // No finished follows a failed start.
  connect(update_, &QProcess::errorOccurred, this, [this, end](QProcess::ProcessError error) {
    if (error != QProcess::FailedToStart || update_ == nullptr) return;
    end();
    Tell("The update failed", "pkexec couldn't be started.");
  });
  connect(
      update_, &QProcess::finished, this,
      [this, distro, end](int code, QProcess::ExitStatus status) {
        end();
        // pkexec's own codes: the prompt was dismissed or the password refused.
        if (status == QProcess::NormalExit && (code == 126 || code == 127) && !update_accepted_) {
          return Toast("Update canceled");
        }
        // steamos-update exits 7 when there's nothing new.
        const bool steamos_current = distro.family == system::Distro::Family::SteamOS && code == 7;
        if (status != QProcess::NormalExit || (code != 0 && !steamos_current)) {
          const QStringList lines =
              update_output_.split(QRegularExpression("[\\r\\n]"), Qt::SkipEmptyParts);
          return Tell("The update failed", lines.isEmpty() ? QString() : lines.last().trimmed());
        }
        if (!steamos_current && system::NeedsRestart(distro, update_output_)) {
          return Confirm("Restart to finish updating?",
                         "Some of the update only takes effect after a restart", "Restart",
                         [this] { PowerAction("Reboot"); });
        }
        Toast("The system is up to date");
      });
  update_->start("pkexec", command);
}

void BigScreenWindow::SetUpdateStatus(const QString& status) {
  update_status_ = status;
  if (QWidget* page = stack_->currentWidget()) page->update();
}

void BigScreenWindow::RaiseFromGame() {
  showFullScreen();
  raise();
  activateWindow();
  if (QWindow* handle = windowHandle()) handle->requestActivate();
}

void BigScreenWindow::changeEvent(QEvent* event) {
  QWidget::changeEvent(event);
  if (event->type() != QEvent::WindowStateChange) return;
  // Minimized for a game: its RAM is worth more than art nobody sees; back, covers are fetched
  // again.
  if (isMinimized()) {
    services_.artwork->Release();
    hero_->Release();
  } else {
    services_.artwork->Restore();
  }
}

void BigScreenWindow::keyPressEvent(QKeyEvent* event) {
  static const std::map<int, Nav> kKeys = {
      {Qt::Key_Up, Nav::Up},
      {Qt::Key_Down, Nav::Down},
      {Qt::Key_Left, Nav::Left},
      {Qt::Key_Right, Nav::Right},
      {Qt::Key_Return, Nav::Accept},
      {Qt::Key_Enter, Nav::Accept},
      {Qt::Key_Space, Nav::Accept},
      {Qt::Key_Escape, Nav::Back},
      {Qt::Key_Backspace, Nav::Back},
      {Qt::Key_X, Nav::Action},
      {Qt::Key_Y, Nav::Search},
      {Qt::Key_Q, Nav::PrevTab},
      {Qt::Key_E, Nav::NextTab},
      {Qt::Key_PageUp, Nav::PrevTab},
      {Qt::Key_PageDown, Nav::NextTab},
      {Qt::Key_S, Nav::Sort},
      {Qt::Key_Home, Nav::Guide},
      {Qt::Key_BracketLeft, Nav::PrevLetter},
      {Qt::Key_BracketRight, Nav::NextLetter},
  };
  const bool plain =
      !(event->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier));
  UseKeys(true);
  if (event->key() == Qt::Key_F5 ||
      (event->key() == Qt::Key_R && event->modifiers() == Qt::ControlModifier)) {
    Toast("Refreshing your library");
    emit RefreshRequested();
    return;
  }
  // Letters go to a page that takes typing (Search) before they count as buttons.
  if (auto* page = qobject_cast<Page*>(stack_->currentWidget());
      page != nullptr && plain && !dialog_ && !menu_ && launching_.key.isEmpty()) {
    const QString text = event->text();
    const bool typed = event->key() == Qt::Key_Backspace      ? page->Typed({})
                       : !text.isEmpty() && text[0].isPrint() ? page->Typed(text)
                                                              : false;
    if (typed) {
      RestartIdle();
      return;
    }
  }
  const auto found = kKeys.find(event->key());
  if (found == kKeys.end() || !plain) {
    return QWidget::keyPressEvent(event);
  }
  // A held key repeats only directions; held Esc or Enter is one press.
  const bool direction = found->second == Nav::Up || found->second == Nav::Down ||
                         found->second == Nav::Left || found->second == Nav::Right;
  if (event->isAutoRepeat() && !direction) return;
  RestartIdle();
  if (found->second == Nav::Guide) return Guide();
  // Escape twice on Home leaves big screen; anywhere else it goes back.
  if (event->key() == Qt::Key_Escape && !dialog_ && !menu_ && launching_.key.isEmpty() &&
      tab_ == 0 && stack_->currentWidget() == tabs_[0]) {
    if (escape_armed_.isValid() && escape_armed_.elapsed() < 2000) return Exit();
    escape_armed_.start();
    return Toast("Press Esc again to exit big screen");
  }
  Navigate(found->second);
}

void BigScreenWindow::resizeEvent(QResizeEvent*) {
  for (QWidget* child : {static_cast<QWidget*>(hero_), static_cast<QWidget*>(stack_),
                         static_cast<QWidget*>(chrome_)}) {
    child->setGeometry(rect());
  }
}

}  // namespace mira_gui::bigscreen
