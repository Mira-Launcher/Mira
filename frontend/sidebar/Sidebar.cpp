#include "Sidebar.h"

#include <QApplication>
#include <QDateTime>
#include <QDrag>
#include <QDropEvent>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QIcon>
#include <QLabel>
#include <QMenu>
#include <QMimeData>
#include <QMouseEvent>
#include <QPainter>
#include <QPointer>
#include <QPushButton>
#include <QScrollArea>
#include <QStyle>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>
#include <algorithm>
#include <json.hpp>
#include <map>

#include "../app/Notify.h"
#include "../client/EventHub.h"
#include "../client/JsonMapping.h"
#include "../client/api/Config.h"
#include "../client/api/Emulators.h"
#include "../client/api/Games.h"
#include "../client/api/Library.h"
#include "../client/api/Stores.h"
#include "../components/Dot.h"
#include "../components/Format.h"
#include "../components/HoverDwell.h"
#include "../components/Labels.h"
#include "../components/MenuPlacement.h"
#include "../components/NavRow.h"
#include "../components/Scrolling.h"
#include "../components/SpatialNav.h"
#include "../components/TabRow.h"
#include "../components/WindowCards.h"
#include "../library/AddGamesCard.h"
#include "../library/ArtworkStore.h"
#include "../library/GameLibraryModel.h"
#include "../library/GamePresentation.h"
#include "../library/OwnedTitles.h"
#include "../library/RemovedGames.h"
#include "../settings/SettingsPanel.h"
#include "../sources/SourceRemoval.h"
#include "../sources/SourceText.h"
#include "../sources/Sources.h"
#include "../theme/Icons.h"
#include "../theme/Theme.h"
#include "../updates/UpdateChecker.h"

namespace mira_gui {
namespace {

constexpr const char* kSourceMime = "application/x-mira-source";

// The heading's spacing sits on its row, so a button beside it centers on the text.
constexpr QMargins kHeadingMargins(0, 14, 0, 2);

QLabel* Heading(QWidget* parent, const QString& text) {
  QLabel* label = MakeGroupHeading(parent, text);
  label->setContentsMargins(kHeadingMargins);
  return label;
}

QLabel* RowHeading(QWidget* parent, const QString& text) {
  return MakeGroupHeading(parent, text);
}

// Saves only the fields set in `prefs`; a failure says what didn't stick.
void SavePrefs(QWidget* parent, const FrontendPrefs& prefs, const QString& failure) {
  api::SaveFrontendPrefsAsync(parent, prefs, [parent, failure](PatchConfigResult result) {
    if (!result.ok) notify::FailedRequest(parent, failure, result.error);
  });
}

}  // namespace

Sidebar::Sidebar(GameLibraryModel* library, ArtworkStore* artwork, UpdateChecker* updates,
                 const FrontendPrefs& prefs, QWidget* parent)
    : QWidget(parent), library_(library), artwork_(artwork), updates_(updates) {
  setObjectName("left_sidebar");
  spatial_nav::TabLast(this);  // after the page it opens
  connect(EventHub::Instance(), &EventHub::Received, this,
          [this](const std::string& type, const std::string& data, bool live) {
            // Replayed history is already in the first answer; a gap may hide anything.
            if (!live) return;
            if (type == "stream.gap") return RefreshSources();
            if (type != "sources.changed") return;
            // A store's account, a launcher or an emulator is asked again only when one may have
            // been signed in or out, installed or removed; an import or a sidebar change isn't.
            const nlohmann::json event = nlohmann::json::parse(data, nullptr, false);
            const bool ready = !event.is_object() || !event.contains("source") ||
                               mapping::Bool(event, "ready", false);
            LoadSources(ready ? Recheck::All : Recheck::None);
          });
  connect(updates_, &UpdateChecker::Changed, this, &Sidebar::RefreshUpdates);

  // Rows with their own menu handle it first; the rest fall through to here.
  setContextMenuPolicy(Qt::CustomContextMenu);
  connect(this, &QWidget::customContextMenuRequested, this,
          [this](const QPoint& pos) { ShowMenu(mapToGlobal(pos)); });
  auto* layout = new QVBoxLayout(this);
  layout->setContentsMargins(10, 10, 10, 10);
  layout->setSpacing(2);

  // Always visible (not just a "back" affordance): checked exactly when the
  // grid is the current content.
  library_nav_ = new NavRow({}, this);
  library_nav_->setObjectName("library_nav");
  library_nav_->setAccessibleName("Library");
  library_nav_->setCheckable(true);
  library_nav_->setChecked(true);
  // Laid out like a source row: a tile in place of the deck, the name, and a line under it.
  auto* library_row = new QHBoxLayout(library_nav_);
  library_tile_ = new QLabel(library_nav_);
  library_tile_->setFixedSize(36, 36);
  library_tile_->setAlignment(Qt::AlignCenter);
  library_row->addWidget(library_tile_);
  auto* library_lines = new QVBoxLayout();
  library_lines->setSpacing(1);
  library_lines->addStretch(1);
  library_name_ = new ElidedLabel("Library", library_nav_);
  library_name_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
  library_lines->addWidget(library_name_);
  library_detail_ = new QLabel(library_nav_);
  library_lines->addWidget(library_detail_);
  library_lines->addStretch(1);
  library_row->addLayout(library_lines, /*stretch=*/1);
  // A button holding a layout doesn't size from it by itself.
  library_nav_->setMinimumHeight(library_row->sizeHint().height());
  for (QLabel* label : library_nav_->findChildren<QLabel*>())
    label->setAttribute(Qt::WA_TransparentForMouseEvents);
  connect(library_nav_, &QPushButton::clicked, this, &Sidebar::LibraryClicked);
  layout->addWidget(library_nav_);

  // The PINNED, SOURCES and RECENTLY PLAYED rows scroll, so they never set
  // the window's minimum height.
  auto* nav_scroll = new QScrollArea(this);
  nav_scroll->setWidgetResizable(true);
  nav_scroll->setFrameShape(QFrame::NoFrame);
  nav_scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
  nav_scroll->viewport()->setAutoFillBackground(false);
  SetUpScrolling(nav_scroll);
  auto* nav_content = new QWidget();
  nav_content->setAutoFillBackground(false);
  auto* nav_layout = new QVBoxLayout(nav_content);
  nav_layout->setContentsMargins(0, 0, 0, 0);
  nav_layout->setSpacing(2);

  pinned_heading_ = BuildGameHeading(nav_content, "PINNED", pinned_customize_);
  nav_layout->addWidget(pinned_heading_);
  pinned_layout_ = new QVBoxLayout();
  pinned_layout_->setSpacing(2);
  nav_layout->addLayout(pinned_layout_);

  sources_heading_ = new QWidget(nav_content);
  auto* sources_heading_layout = new QHBoxLayout(sources_heading_);
  sources_heading_layout->setContentsMargins(kHeadingMargins);
  sources_heading_layout->addWidget(RowHeading(sources_heading_, "SOURCES"), /*stretch=*/1);
  manage_sources_button_ = new QToolButton(sources_heading_);
  manage_sources_button_->setAutoRaise(true);
  manage_sources_button_->setToolTip("Add or manage sources");
  connect(manage_sources_button_, &QToolButton::clicked, this, &Sidebar::ManageSourcesRequested);
  sources_heading_layout->addWidget(manage_sources_button_, 0, Qt::AlignVCenter);
  nav_layout->addWidget(sources_heading_);
  add_source_button_ = new NavRow("Add source", nav_content);
  add_source_button_->setObjectName("add_source");
  connect(add_source_button_, &QPushButton::clicked, this, &Sidebar::ManageSourcesRequested);
  nav_layout->addWidget(add_source_button_);

  source_nav_layout_ = new QVBoxLayout();
  source_nav_layout_->setSpacing(4);
  // Rows drag to reorder; see eventFilter.
  source_nav_container_ = nav_content;
  nav_content->setAcceptDrops(true);
  nav_content->installEventFilter(this);
  source_drop_line_ = new QWidget(nav_content);
  source_drop_line_->setObjectName("drop_line");
  source_drop_line_->setAttribute(Qt::WA_StyledBackground);
  source_drop_line_->setFixedHeight(2);
  source_drop_line_->hide();
  source_rows_.resize(AllSources().size());
  nav_layout->addLayout(source_nav_layout_);
  sources_empty_ = MakeLabel(nav_content, "No sources currently enabled", text::kDetail);
  sources_empty_->setContentsMargins(8, 2, 8, 2);
  nav_layout->addWidget(sources_empty_);

  recent_heading_ = BuildGameHeading(nav_content, "RECENTLY PLAYED", recent_customize_);
  nav_layout->addWidget(recent_heading_);
  recent_layout_ = new QVBoxLayout();
  recent_layout_->setSpacing(2);
  nav_layout->addLayout(recent_layout_);

  nav_layout->addStretch(1);
  nav_scroll->setWidget(nav_content);
  layout->addWidget(nav_scroll, /*stretch=*/1);

  add_games_ = new QPushButton("Add games", this);
  add_games_->setObjectName("add_games");
  add_games_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
  connect(add_games_, &QPushButton::clicked, this,
          [this] { cards::Show(this, new AddGamesCard()); });

  downloads_ = new QToolButton(this);
  downloads_->setObjectName("sidebar_square");
  downloads_->setCheckable(true);
  downloads_->setToolTip("Downloads");
  connect(downloads_, &QToolButton::clicked, this, &Sidebar::DownloadsClicked);

  // Runners and Settings sit with Downloads and Tags.
  runners_nav_ = new QToolButton(this);
  runners_nav_->setObjectName("sidebar_square");
  runners_nav_->setCheckable(true);
  runners_nav_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
  runners_nav_->setToolTip("Runners");
  connect(runners_nav_, &QToolButton::clicked, this, &Sidebar::RunnersClicked);
  settings_button_ = new QPushButton("Settings", this);
  settings_button_->setObjectName("sidebar_square");
  settings_button_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
  connect(settings_button_, &QPushButton::clicked, this,
          [this] { emit SettingsRequested(QString()); });

  offline_ = new StatusLine(this);
  SetTextStyle(offline_->Label(), text::kDetail);
  offline_->setContentsMargins(6, 0, 6, 0);
  offline_->Set(Tone::Danger, "mirad isn't running");
  offline_->hide();
  tags_ = new QToolButton(this);
  tags_->setObjectName("sidebar_square");
  tags_->setCheckable(true);
  tags_->setToolTip("Tags");
  connect(tags_, &QToolButton::clicked, this, &Sidebar::TagsClicked);
  // Add games with Downloads and Tags beside it; under them Settings, as wide as Add games, and
  // Runners across both tiles' columns.
  auto* buttons = new QGridLayout();
  buttons->setSpacing(6);
  buttons->setColumnStretch(0, 1);
  buttons->addWidget(add_games_, 0, 0);
  buttons->addWidget(downloads_, 0, 1);
  buttons->addWidget(tags_, 0, 2);
  buttons->addWidget(settings_button_, 1, 0);
  buttons->addWidget(runners_nav_, 1, 1, 1, 2);
  add_games_->installEventFilter(this);
  layout->addSpacing(6);
  layout->addLayout(buttons);
  layout->addWidget(offline_);

  ApplyIcons();
  UpdateLibraryCount();
  connect(library_, &GameLibraryModel::Changed, this, [this] {
    UpdateLibraryCount();
    UpdateSources();
    RefreshGames();
  });
  connect(library_, &GameLibraryModel::ShowingHiddenChanged, this, [this] {
    owned_counts_.reset();
    UpdateLibraryCount();
    UpdateSources();
    RefreshGames();
    emit SourcesChanged();  // each mode has its own sources in the sidebar
  });
  // Game rows draw their cover, icon or hero, or take their color from it.
  const auto art_changed = [this](const QString& id) {
    const bool pending = art_games_ || art_sources_;
    art_games_ = art_games_ || ShowsArtOf(id);
    art_sources_ = art_sources_ || source_cover_ids_.contains(id);
    if (pending || !(art_games_ || art_sources_)) return;
    QTimer::singleShot(100, this, [this] {
      if (std::exchange(art_games_, false)) RefreshGames();
      if (std::exchange(art_sources_, false)) UpdateSources();
    });
  };
  connect(artwork_, &ArtworkStore::CoverChanged, this, art_changed);
  connect(artwork_, &ArtworkStore::SlotArtChanged, this, art_changed);
  // The rows and their icons are drawn in theme colors.
  connect(theme::Notifier::Instance(), &theme::Notifier::Changed, this, [this] {
    ApplyIcons();
    RefreshGames();
    ShowActive();
  });
}

// PINNED and RECENTLY PLAYED headings carry a button for the customize card.
QWidget* Sidebar::BuildGameHeading(QWidget* parent, const QString& text, QToolButton*& button) {
  auto* heading = new QWidget(parent);
  auto* heading_layout = new QHBoxLayout(heading);
  heading_layout->setContentsMargins(kHeadingMargins);
  heading_layout->addWidget(RowHeading(heading, text), /*stretch=*/1);
  button = new QToolButton(heading);
  button->setAutoRaise(true);
  button->setToolTip("Customize how these look");
  connect(button, &QToolButton::clicked, this, &Sidebar::StyleRequested);
  heading_layout->addWidget(button, 0, Qt::AlignVCenter);
  heading->setVisible(false);
  return heading;
}

void Sidebar::ApplyPrefs(const FrontendPrefs& prefs) {
  show_source_counts_ = prefs.sidebar_source_counts.value_or(true);
  show_source_covers_ = prefs.sidebar_source_covers.value_or(true);
  style_.pinned = sidebar::ParseStyle(prefs.sidebar_pinned_style.value_or("covers"));
  style_.recent = sidebar::ParseStyle(prefs.sidebar_recent_style.value_or("covers"));
  style_.recent_count = prefs.sidebar_recent_count.value_or(0);
  style_.recent_when = prefs.sidebar_recent_when.value_or(true);
  ApplyIcons();
  UpdateSources();
  RefreshGames();
}

void Sidebar::SetActive(bool library, bool runners, bool tags, bool downloads,
                        const QString& source_id) {
  library_active_ = library;
  runners_active_ = runners;
  tags_->setChecked(tags);
  downloads_->setChecked(downloads);
  active_source_ = source_id;
  ShowActive();
}

Sidebar::SourceRow& Sidebar::BuildSourceRow(int index) {
  SourceRow& built = source_rows_[index];
  if (built.nav != nullptr) return built;
  const SourceInfo& source = AllSources()[index];
  // Its parts are labels, so the name can elide and carry a second line.
  auto* nav = new NavRow({}, source_nav_container_);
  nav->setCheckable(true);
  nav->setObjectName("source_nav");
  nav->setAccessibleName(source.name);
  auto* row = new QHBoxLayout(nav);
  auto* deck = new QLabel(nav);
  deck->setAlignment(Qt::AlignCenter);
  row->addWidget(deck);
  auto* lines = new QVBoxLayout();
  lines->setSpacing(1);
  lines->addStretch(1);
  auto* name = new ElidedLabel(source.name, nav);
  name->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
  lines->addWidget(name);
  auto* detail = new QLabel(nav);
  lines->addWidget(detail);
  lines->addStretch(1);
  row->addLayout(lines, /*stretch=*/1);
  auto* count = new QLabel(nav);
  SetTextStyle(count, text::kDetail);
  auto* signed_out = new Dot(Tone::Warning, nav, count);
  signed_out->hide();
  row->addWidget(signed_out);
  row->addWidget(count);
  for (QLabel* label : nav->findChildren<QLabel*>())
    label->setAttribute(Qt::WA_TransparentForMouseEvents);
  connect(nav, &QPushButton::clicked, this, [this, source] { emit SourceClicked(source); });
  nav->setContextMenuPolicy(Qt::CustomContextMenu);
  connect(nav, &QWidget::customContextMenuRequested, this, [this, nav, source](const QPoint& pos) {
    ShowSourceMenu(source, nav->mapToGlobal(pos));
  });
  nav->installEventFilter(this);
  source_nav_layout_->addWidget(nav);
  built = {.nav = nav,
           .deck = deck,
           .name = name,
           .detail = detail,
           .count = count,
           .signed_out = signed_out};
  return built;
}

int Sidebar::SourceIndexOf(const QObject* nav) const {
  if (nav == nullptr) return -1;
  const auto found = std::ranges::find(source_rows_, nav, &SourceRow::nav);
  return found == source_rows_.end() ? -1 : static_cast<int>(found - source_rows_.begin());
}

void Sidebar::SetDeck(SourceRow& row, const QString& key, const std::function<QPixmap()>& draw) {
  if (row.deck_key == key) return;
  row.deck_key = key;
  row.deck->setPixmap(draw());
}

void Sidebar::ShowActive() {
  using icons::Glyph;
  const theme::Tokens& tokens = theme::Current();
  library_nav_->setChecked(library_active_);
  {
    QColor tile = library_active_ ? tokens.on_accent : tokens.accent;
    tile.setAlpha(library_active_ ? 56 : 40);
    theme::SetStyleSheet(
        library_tile_, QString("background: %1; border-radius: 8px;").arg(theme::ColorToQss(tile)));
    library_tile_->setPixmap(
        icons::For(Glyph::Home, library_active_ ? tokens.on_accent : tokens.accent)
            .pixmap(QSize(20, 20), devicePixelRatioF()));
    const QString on_accent = QString("color: %1;").arg(tokens.on_accent.name());
    theme::SetStyleSheet(library_name_,
                         library_active_ ? on_accent + " font-weight: 600;" : "font-weight: 600;");
    QColor detail = library_active_ ? tokens.on_accent : tokens.text_muted;
    if (library_active_) detail.setAlpha(200);
    theme::SetStyleSheet(library_detail_, QString("color: %1; font-size: %2px;")
                                              .arg(theme::ColorToQss(detail))
                                              .arg(tokens.font_size_small));
  }
  runners_nav_->setChecked(runners_active_);
  const std::vector<SourceInfo>& sources = AllSources();
  for (int i = 0; i < static_cast<int>(source_rows_.size()); ++i) {
    SourceRow& row = source_rows_[i];
    if (row.nav == nullptr) continue;
    const bool active = sources[i].id == active_source_;
    row.nav->setChecked(active);
    const QColor color = active ? tokens.on_accent : sources[i].color;
    const qreal dpr = devicePixelRatioF();
    // Without covers, a dot in the source's color leads the row.
    if (!show_source_covers_) {
      SetDeck(row, QString("dot %1 %2").arg(color.rgba()).arg(dpr),
              [&] { return icons::For(Glyph::Dot, color).pixmap(QSize(18, 18), dpr); });
    } else if (empty_decks_.contains(sources[i].id)) {
      const QPixmap logo = SourceLogo(sources[i], 30, dpr);
      SetDeck(row, sidebar::CoverDeckKey({}, artwork_, dpr, color, logo),
              [&] { return sidebar::CoverDeck({}, artwork_, dpr, color, logo); });
    }
    const QString on_accent = QString("color: %1;").arg(tokens.on_accent.name());
    theme::SetStyleSheet(row.name, active ? on_accent + " font-weight: 600;" : "font-weight: 600;");
    theme::SetStyleSheet(row.count, active ? on_accent : QString());
    QColor detail = active ? tokens.on_accent : tokens.text_muted;
    if (active) detail.setAlpha(200);
    theme::SetStyleSheet(row.detail, QString("color: %1; font-size: %2px;")
                                         .arg(theme::ColorToQss(detail))
                                         .arg(tokens.font_size_small));
  }
}

void Sidebar::SetMiradReachable(bool reachable) {
  // The connection only earns a line when it's gone.
  offline_->setVisible(!reachable);
}

void Sidebar::SetActionsEnabled(bool enabled) {
  for (QWidget* control :
       std::initializer_list<QWidget*>{add_games_, downloads_, tags_, settings_button_}) {
    control->setEnabled(enabled);
  }
}

void Sidebar::ApplyIcons() {
  using icons::Glyph;
  const theme::Tokens& tokens = theme::Current();
  settings_button_->setIcon(icons::For(Glyph::Settings));
  runners_nav_->setIcon(icons::For(Glyph::Runner));
  add_source_button_->setIcon(icons::For(Glyph::Plus));
  add_games_->setIcon(icons::For(Glyph::Plus, tokens.on_accent));
  tags_->setIcon(icons::For(Glyph::Tag));
  downloads_->setIcon(icons::For(Glyph::Download));
  manage_sources_button_->setIcon(icons::For(Glyph::Plus, tokens.text_muted));
  // Each section's customize button is a small picture of the look it has now.
  const auto look = [](sidebar::Style style) {
    return style == sidebar::Style::Hero    ? Glyph::Banners
           : style == sidebar::Style::Shelf ? Glyph::Shelf
                                            : Glyph::CoverRows;
  };
  pinned_customize_->setIcon(icons::For(look(style_.pinned), tokens.text_muted));
  recent_customize_->setIcon(icons::For(look(style_.recent), tokens.text_muted));
}

bool Sidebar::eventFilter(QObject* watched, QEvent* event) {
  // The tiles are squares as tall as Add games, whatever the theme's padding makes it.
  if (watched == add_games_ && event->type() == QEvent::Resize) {
    const int side = add_games_->height();
    for (QToolButton* tile : {downloads_, tags_}) tile->setFixedSize(side, side);
    runners_nav_->setFixedHeight(side);
    settings_button_->setFixedHeight(side);
    return false;
  }
  if (auto* nav = qobject_cast<QPushButton*>(watched); SourceIndexOf(nav) >= 0) {
    auto* mouse = static_cast<QMouseEvent*>(event);
    if (event->type() == QEvent::MouseButtonPress && mouse->button() == Qt::LeftButton) {
      source_drag_row_ = nav;
      source_drag_start_ = mouse->position().toPoint();
    } else if (event->type() == QEvent::MouseMove && source_drag_row_ == nav &&
               (mouse->buttons() & Qt::LeftButton) &&
               (mouse->position().toPoint() - source_drag_start_).manhattanLength() >=
                   QApplication::startDragDistance()) {
      const int index = SourceIndexOf(nav);
      auto* mime = new QMimeData();
      mime->setData(kSourceMime, AllSources()[index].id.toUtf8());
      auto* drag = new QDrag(nav);
      drag->setMimeData(mime);
      drag->setPixmap(nav->grab());
      drag->setHotSpot(source_drag_start_);
      source_drag_row_ = nullptr;
      nav->setDown(false);
      drag->exec(Qt::MoveAction);
      return true;
    }
  }
  if (watched == source_nav_container_) {
    const auto* drop = static_cast<QDropEvent*>(event);
    switch (event->type()) {
      case QEvent::DragEnter:
      case QEvent::DragMove: {
        if (!drop->mimeData()->hasFormat(kSourceMime)) return false;
        event->accept();
        const int row = SourceDropRow(drop->position().toPoint().y());
        QWidget* anchor = nullptr;
        for (const SourceRow& source : source_rows_) {
          QPushButton* nav = source.nav;
          if (nav != nullptr && nav->isVisible() && source_nav_layout_->indexOf(nav) == row)
            anchor = nav;
        }
        int y = 0;
        if (anchor != nullptr) {
          y = anchor->geometry().top() - 2;
        } else {
          for (const SourceRow& source : source_rows_) {
            if (source.nav != nullptr && source.nav->isVisible())
              y = std::max(y, source.nav->geometry().bottom());
          }
        }
        source_drop_line_->setGeometry(0, y, source_nav_container_->width(), 2);
        source_drop_line_->show();
        source_drop_line_->raise();
        return true;
      }
      case QEvent::DragLeave:
        source_drop_line_->hide();
        return true;
      case QEvent::Drop: {
        source_drop_line_->hide();
        if (!drop->mimeData()->hasFormat(kSourceMime)) return false;
        const QString id = QString::fromUtf8(drop->mimeData()->data(kSourceMime));
        MoveSource(id, SourceDropRow(drop->position().toPoint().y()));
        event->accept();
        return true;
      }
      default:
        break;
    }
  }
  // A game row shows its game's hover card, after a tile's dwell.
  if (watched->property("hover_game").isValid()) {
    if (event->type() == QEvent::Enter) {
      if (hover_timer_ == nullptr) {
        hover_timer_ = new QTimer(this);
        hover_timer_->setSingleShot(true);
        hover_timer_->setInterval(kHoverDwellMs);
        connect(hover_timer_, &QTimer::timeout, this, [this] {
          if (hover_row_ == nullptr) return;
          const GameSummary* game =
              library_->Find(hover_row_->property("hover_game").toString().toStdString());
          if (game == nullptr) return;
          const QString hint = game->running             ? "Right-click to stop it"
                               : game->status == "ready" ? "Click to play"
                                                         : QString();
          emit HoverRequested(
              game->id, QRect(hover_row_->mapToGlobal(QPoint(0, 0)), hover_row_->size()), hint);
        });
      }
      hover_row_ = qobject_cast<QWidget*>(watched);
      hover_timer_->start();
    } else if (event->type() == QEvent::Leave || event->type() == QEvent::MouseButtonPress) {
      if (hover_timer_ != nullptr) hover_timer_->stop();
      emit HoverEnded();
    }
  }
  return QWidget::eventFilter(watched, event);
}

void Sidebar::RefreshSources() {
  LoadSources(Recheck::All);
}

void Sidebar::LoadSources(Recheck recheck) {
  // Only the newest answer: an older one could bring back a source just removed.
  const auto request = sources_request_.Next();
  api::ListSourcesAsync(this, [this, request](SourcesResult result) {
    if (!request.Current() || !result.ok) return;
    added_sources_.clear();
    hidden_sources_.clear();
    hidden_mode_hidden_.clear();
    hidden_sidebar_mirrors_ = result.hidden_sidebar_mirrors;
    source_order_.clear();
    std::set<std::string> off_library;
    for (const SourceState& source : result.sources) {
      const QString id = QString::fromStdString(source.id);
      source_order_.push_back(id);
      if (source.added) added_sources_.insert(id);
      if (!source.in_library) off_library.insert(source.id);
      if (!source.in_sidebar) hidden_sources_.insert(id);
      if (!source.in_hidden_sidebar) hidden_mode_hidden_.insert(id);
      source_imported_at_[id] = source.imported_at;
    }
    library_->SetSourcesOffLibrary(std::move(off_library));
    UpdateSources();
    emit SourcesChanged();
  });
  if (recheck == Recheck::None) return;
  // A store counts as set up once signed in, a launcher once installed.
  for (const SourceInfo& source : AllSources()) {
    if (source.kind != SourceInfo::Kind::Store) continue;
    const QString id = source.id;
    // A store's status asks its account over the network; sign-ins and outs arrive as events.
    if (recheck != Recheck::All && source_ready_.contains(id)) continue;
    api::GetStoreStatusAsync(
        this, id.toStdString(),
        [this, id, request = store_status_[id].Next()](StoreStatusResult status) {
          // A failed request says nothing about the account; an older one may be from before a
          // sign-out.
          if (!status.ok || !request.Current()) return;
          source_ready_[id] = status.authenticated;
          source_account_[id] = QString::fromStdString(status.account);
          UpdateSourcesSoon();
        });
  }
  api::GetLaunchersAsync(this, launchers_reply_.Wrap([this](LaunchersResult result) {
    if (!result.ok) return;
    for (const LauncherInfo& launcher : result.launchers) {
      source_ready_[QString::fromStdString(launcher.id)] = launcher.installed;
    }
    UpdateSourcesSoon();
  }));
  // An emulator once it's there to run.
  api::GetEmulatorsAsync(this, emulators_reply_.Wrap([this](EmulatorsResult result) {
    if (!result.ok) return;
    for (const EmulatorInfo& emulator : result.emulators) {
      source_ready_[QString::fromStdString(emulator.id)] = emulator.installed;
    }
    UpdateSourcesSoon();
  }));
}

void Sidebar::SetRemovedGames(RemovedGames* removed) {
  removed_games_ = removed;
  connect(removed_games_, &RemovedGames::Changed, this, &Sidebar::UpdateSources);
  UpdateSources();
}

void Sidebar::SetOwnedTitles(OwnedTitles* titles) {
  owned_titles_ = titles;
  connect(owned_titles_, &OwnedTitles::Changed, this, [this] {
    owned_counts_.reset();
    UpdateSources();
  });
  UpdateSources();
}

void Sidebar::UpdateSourcesSoon() {
  // One rebuild for the replies that land together (a store's status each, launchers, emulators).
  if (std::exchange(sources_soon_, true)) return;
  QTimer::singleShot(0, this, [this] {
    sources_soon_ = false;
    UpdateSources();
  });
}

void Sidebar::UpdateSources() {
  const std::map<std::string, int>& owned = OwnedCounts();
  // Each source's games under the hidden mode, for its count and its row's covers.
  std::map<std::string, int> counts;
  std::map<std::string, std::vector<const GameSummary*>> shown;
  for (const GameSummary& game : library_->Games()) {
    if (!library_->Shown(game)) continue;
    for (const std::string& source : SourcesOf(game)) {
      ++counts[source];
      shown[source].push_back(&game);
    }
  }
  constexpr size_t kCovers = 3;
  source_cover_ids_.clear();

  // Until another source is added the sidebar shows only Add source, in place of the heading's +.
  const bool sources_shown =
      source_order_.empty() ||
      std::ranges::any_of(added_sources_, [](const QString& id) { return id != "local"; });
  sources_heading_->setVisible(sources_shown);
  add_source_button_->setVisible(!sources_shown);
  const std::vector<SourceInfo>& sources = AllSources();
  for (int i = 0; i < static_cast<int>(source_rows_.size()); ++i) {
    const QString& id = sources[i].id;
    // Listed once set up; the Sources page adds the rest.
    const bool listed =
        sources_shown && (id == "local" || added_sources_.contains(id)) && InSidebar(id);
    if (!listed) {
      if (source_rows_[i].nav != nullptr) source_rows_[i].nav->hide();
      continue;
    }
    SourceRow& source_row = BuildSourceRow(i);
    source_row.nav->show();
    const auto count = counts.find(id.toStdString());
    const int games = count == counts.end() ? 0 : count->second;
    // Out of what the store owns, once listed; games it doesn't list still count as owned.
    const auto owns = owned.find(id.toStdString());
    const int of = owns == owned.end() ? 0 : std::max(owns->second, games);
    const QString counted = of > 0 ? QString("%1/%2").arg(games).arg(of) : QString::number(games);
    // A store with games whose account is signed out wants a look.
    const bool signed_out = sources[i].kind == SourceInfo::Kind::Store && games > 0 &&
                            source_ready_.contains(id) && !source_ready_.value(id);
    auto* row = qobject_cast<QHBoxLayout*>(source_row.nav->layout());
    if (show_source_covers_) {
      std::vector<const GameSummary*> covers = std::move(shown[id.toStdString()]);
      const auto order = [](const GameSummary* a, const GameSummary* b) {
        if (a->last_played_at.value_or(0) != b->last_played_at.value_or(0))
          return a->last_played_at.value_or(0) > b->last_played_at.value_or(0);
        return a->name < b->name;
      };
      std::ranges::partial_sort(covers, covers.begin() + std::min(kCovers, covers.size()), order);
      covers.resize(std::min(kCovers, covers.size()));
      for (const GameSummary* game : covers)
        source_cover_ids_.insert(QString::fromStdString(game->id));
      source_row.nav->setFixedHeight(52);
      row->setContentsMargins(6, 3, 10, 3);
      row->setSpacing(10);
      source_row.deck->setFixedSize(sidebar::kDeckSize);
      if (covers.empty())
        empty_decks_.insert(id);
      else
        empty_decks_.remove(id);
      const bool active = id == active_source_;
      const qreal dpr = source_row.nav->devicePixelRatioF();
      const QColor color = active ? theme::Current().on_accent : sources[i].color;
      const QPixmap logo = SourceLogo(sources[i], 30, dpr);
      SetDeck(source_row, sidebar::CoverDeckKey(covers, artwork_, dpr, color, logo),
              [&] { return sidebar::CoverDeck(covers, artwork_, dpr, color, logo); });
      const QString item =
          CopyFor(id.toStdString()).item;  // "game", or "app" for Microsoft 365 and Creative Cloud
      QString detail = games == 0 && of == 0  ? Counted(0, item)
                       : !show_source_counts_ ? QString()
                                              : CountedOf(games, of, item);
      if (id == "local" && show_source_counts_ && removed_games_ != nullptr) {
        const auto removed =
            std::ranges::count_if(removed_games_->Result().games, [this](const RemovedGame& game) {
              return ShownOnLocal(game, library_->ShowingHidden());
            });
        if (removed > 0) detail += QString(" · %1 removed").arg(removed);
      }
      if (signed_out) {
        detail = QString("<span style=\"color: %1;\">Signed out</span>")
                     .arg(theme::Current().warning.name()) +
                 (detail.isEmpty() ? QString() : " · " + detail);
      }
      source_row.detail->setText(detail);
      source_row.detail->setVisible(!detail.isEmpty());
      source_row.count->hide();
      source_row.signed_out->hide();
    } else {
      source_row.nav->setFixedHeight(38);
      row->setContentsMargins(10, 0, 10, 0);
      row->setSpacing(10);
      source_row.deck->setFixedSize(18, 18);  // ShowActive draws the dot
      source_row.detail->hide();
      QString label = show_source_counts_ ? counted : QString();
      source_row.signed_out->setVisible(signed_out);
      source_row.count->setText(label);
      source_row.count->show();
    }
    source_row.nav->setToolTip(signed_out ? QString("Signed out of %1").arg(sources[i].name)
                                          : QString());
  }
  // isHidden, not isVisible: this also runs while the sidebar itself is off screen.
  sources_empty_->setVisible(sources_shown &&
                             std::ranges::all_of(source_rows_, [](const SourceRow& row) {
                               return row.nav == nullptr || row.nav->isHidden();
                             }));
  int row = 0;
  for (const QString& id : SourceOrder()) {
    for (int i = 0; i < static_cast<int>(sources.size()); ++i) {
      if (sources[i].id != id || source_rows_[i].nav == nullptr) continue;
      source_nav_layout_->removeWidget(source_rows_[i].nav);
      source_nav_layout_->insertWidget(row++, source_rows_[i].nav);
    }
  }
  ShowActive();
  emit SourcesChanged();
}

const std::map<std::string, int>& Sidebar::OwnedCounts() const {
  if (owned_counts_) return *owned_counts_;
  std::map<std::string, int>& owned = owned_counts_.emplace();
  if (owned_titles_ != nullptr) {
    for (const StoreTitle& title : owned_titles_->Titles()) {
      if (title.owned && title.hidden == library_->ShowingHidden()) ++owned[title.source];
    }
  }
  return owned;
}

std::vector<SourceEntry> Sidebar::SourceEntries() const {
  const std::map<std::string, int>& owned = OwnedCounts();
  std::map<std::string, int> counts;
  for (const GameSummary& game : library_->Games()) {
    if (!library_->Shown(game)) continue;
    for (const std::string& source : SourcesOf(game)) ++counts[source];
  }
  std::vector<SourceEntry> entries;
  for (const QString& id : SourceOrder()) {
    const SourceInfo* source = FindSourceInfo(id);
    const auto count = counts.find(id.toStdString());
    const int games = count == counts.end() ? 0 : count->second;
    const auto owns = owned.find(id.toStdString());
    entries.push_back({.source = *source,
                       .ready = id == "local" || added_sources_.contains(id),
                       .in_library = InLibrary(id),
                       .games = games,
                       .owned = owns == owned.end() ? 0 : std::max(owns->second, games),
                       .in_sidebar = InSidebar(id),
                       .account = source_account_.value(id).toStdString(),
                       .imported_at = source_imported_at_.value(id, 0)});
  }
  return entries;
}

void Sidebar::NoteImported(const QString&) {
  LoadSources(Recheck::None);  // when it was imported
}

bool Sidebar::InLibrary(const QString& id) const {
  return !library_->SourcesOffLibrary().contains(id.toStdString());
}

void Sidebar::SetSourceInLibrary(const QString& id, bool in_library) {
  std::set<std::string> off = library_->SourcesOffLibrary();
  if (in_library) {
    off.erase(id.toStdString());
  } else {
    off.insert(id.toStdString());
  }
  library_->SetSourcesOffLibrary(std::move(off));
  api::PatchSourceAsync(
      this, id.toStdString(), in_library, std::nullopt, [this](PatchConfigResult result) {
        if (!result.ok) {
          notify::FailedRequest(this, "Could not change that source", result.error);
        }
        LoadSources(Recheck::Tools);
      });
}

void Sidebar::ForgetSource(const QString& id) {
  added_sources_.remove(id);
  source_ready_[id] = false;
  // mirad's game.removed events say the same; this just doesn't wait for them.
  library_->RemoveSource(id.toStdString());
  RefreshSources();
}

std::vector<QString> Sidebar::SourceOrder() const {
  return OrderSources(source_order_);
}

int Sidebar::SourceDropRow(int y) const {
  // The layout row of the first visible source whose middle is below `y`.
  int best = -1;
  int best_top = 0;
  for (const SourceRow& row : source_rows_) {
    QPushButton* nav = row.nav;
    if (nav == nullptr || !nav->isVisible() || y >= nav->geometry().center().y()) continue;
    if (best == -1 || nav->geometry().top() < best_top) {
      best = source_nav_layout_->indexOf(nav);
      best_top = nav->geometry().top();
    }
  }
  return best;
}

void Sidebar::MoveSource(const QString& id, int before) {
  // Placed right after the visible row that ends up above it (or right before
  // the first one), not next to rows the sidebar hides, so Settings and
  // the Sources page, which list every source, show it where it was put.
  QString above;
  QString first;
  const int end = before >= 0 ? before : source_nav_layout_->count();
  for (int row = 0; row < source_nav_layout_->count(); ++row) {
    QWidget* nav = source_nav_layout_->itemAt(row)->widget();
    const int index = SourceIndexOf(nav);
    if (index < 0 || !nav->isVisible()) continue;
    const QString nav_id = AllSources()[index].id;
    if (row == before && nav_id == id) return;  // dropped onto itself
    if (nav_id == id) continue;
    if (first.isEmpty()) first = nav_id;
    if (row < end) above = nav_id;
  }
  std::vector<QString> order = SourceOrder();
  std::erase(order, id);
  auto at = order.begin();
  if (!above.isEmpty()) {
    at = std::ranges::find(order, above) + 1;
  } else if (!first.isEmpty()) {
    at = std::ranges::find(order, first);
  }
  order.insert(at, id);
  if (order == SourceOrder()) return;
  SetSourceOrder(std::move(order));
}

void Sidebar::SetSourceOrder(std::vector<QString> order) {
  source_order_ = order;
  UpdateSources();
  std::vector<std::string> ids;
  for (const QString& source : order) ids.push_back(source.toStdString());
  api::SetSourceOrderAsync(this, ids, [this](PatchConfigResult result) {
    if (!result.ok) notify::FailedRequest(this, "Could not save the sources' order", result.error);
  });
}

bool Sidebar::InSidebar(const QString& id) const {
  if (library_->ShowingHidden() && !hidden_sidebar_mirrors_)
    return !hidden_mode_hidden_.contains(id);
  return !hidden_sources_.contains(id);
}

void Sidebar::SetHiddenSidebarMirrors(bool mirrors) {
  if (mirrors == hidden_sidebar_mirrors_) return;
  hidden_sidebar_mirrors_ = mirrors;
  // Leaving the mirror starts from the list it showed.
  if (!mirrors) hidden_mode_hidden_ = hidden_sources_;
  UpdateSources();
  emit SourcesChanged();
  api::SetHiddenSidebarMirrorsAsync(this, mirrors, [this](PatchConfigResult result) {
    if (!result.ok)
      notify::FailedRequest(this, "Could not save which sources the sidebar shows", result.error);
    LoadSources(Recheck::Tools);
  });
}

void Sidebar::SetSourceHidden(const QString& id, bool hidden) {
  // Hidden mode keeps its own list from its first change: what it hides or shows doesn't change
  // the other, nor the other it.
  if (library_->ShowingHidden()) {
    if (hidden_sidebar_mirrors_) {
      hidden_sidebar_mirrors_ = false;
      hidden_mode_hidden_ = hidden_sources_;
    }
    if (hidden) {
      hidden_mode_hidden_.insert(id);
    } else {
      hidden_mode_hidden_.remove(id);
    }
    UpdateSources();
    emit SourcesChanged();
    api::SetSourceInHiddenSidebarAsync(
        this, id.toStdString(), !hidden, [this](PatchConfigResult result) {
          if (!result.ok) {
            notify::FailedRequest(this, "Could not save which sources the sidebar shows",
                                  result.error);
          }
          LoadSources(Recheck::Tools);
        });
    return;
  }
  if (hidden) {
    hidden_sources_.insert(id);
  } else {
    hidden_sources_.remove(id);
  }
  UpdateSources();
  api::PatchSourceAsync(
      this, id.toStdString(), std::nullopt, !hidden, [this](PatchConfigResult result) {
        if (!result.ok) {
          notify::FailedRequest(this, "Could not save which sources the sidebar shows",
                                result.error);
        }
        LoadSources(Recheck::Tools);
      });
}

void Sidebar::ShowSourceMenu(const SourceInfo& shown_source, const QPoint& global_pos) {
  const SourceInfo source = shown_source;
  auto* menu = new QMenu(this);
  QAction* open = menu->addAction("Open " + source.name);
  QAction* update = nullptr;
  if (const QString what = source_updates_.value(source.id); !what.isEmpty())
    update = menu->addAction(icons::For(icons::Glyph::Download), "Update " + what);
  // Neighbours among the visible rows, in their shown order.
  std::vector<QPushButton*> shown;
  for (int row = 0; row < source_nav_layout_->count(); ++row) {
    auto* nav = qobject_cast<QPushButton*>(source_nav_layout_->itemAt(row)->widget());
    if (nav != nullptr && nav->isVisible()) shown.push_back(nav);
  }
  QPushButton* self = source_rows_[std::ranges::find(AllSources(), source.id, &SourceInfo::id) -
                                   AllSources().begin()]
                          .nav;
  const auto position = std::ranges::find(shown, self);
  QAction* up = menu->addAction("Move up");
  up->setEnabled(position != shown.end() && position != shown.begin());
  QAction* down = menu->addAction("Move down");
  down->setEnabled(position != shown.end() && position + 1 != shown.end());
  QAction* hide = menu->addAction("Hide from sidebar");
  // Worded as on the source's own page.
  QAction* remove = nullptr;
  if (source.kind != SourceInfo::Kind::Local) {
    menu->addSeparator();
    remove = menu->addAction(
        icons::For(icons::Glyph::Trash, theme::Current().error),
        (source.kind == SourceInfo::Kind::Launcher ? "Uninstall " : "Remove ") + source.name + "…");
  }
  menu->addSeparator();
  QAction* manage = menu->addAction("Manage sources…");
  QAction* settings = menu->addAction("Sidebar settings…");
  // The rows may be rebuilt while the menu is open: the neighbours are held by pointers that
  // clear when they go, and found in the layout again on the answer.
  const QPointer<QPushButton> before =
      position != shown.end() && position != shown.begin() ? *(position - 1) : nullptr;
  const bool down_to_end = position != shown.end() && position + 2 == shown.end();
  const QPointer<QPushButton> after =
      position != shown.end() && position + 1 != shown.end() && !down_to_end ? *(position + 2)
                                                                             : nullptr;
  connect(menu, &QMenu::triggered, this, [=, this](QAction* chosen) {
    if (chosen == open) {
      emit SourceClicked(source);
    } else if (chosen != nullptr && chosen == update) {
      UpdateSourceTool(source);
    } else if (chosen == up) {
      if (before != nullptr) MoveSource(source.id, source_nav_layout_->indexOf(before));
    } else if (chosen == down) {
      if (down_to_end || after != nullptr)
        MoveSource(source.id, down_to_end ? -1 : source_nav_layout_->indexOf(after));
    } else if (chosen == hide) {
      SetSourceHidden(source.id, true);
    } else if (chosen != nullptr && chosen == remove) {
      RemoveSource(window(), source, [this, id = source.id] {
        ForgetSource(id);
        emit SourceRemoved(id);
      });
    } else if (chosen == manage) {
      emit ManageSourcesRequested();
    } else if (chosen == settings) {
      emit SettingsRequested(SettingsPanel::kSidebarSourcesKey);
    }
  });
  PopupInWindow(menu, global_pos);
}

void Sidebar::RefreshUpdates() {
  source_updates_.clear();
  // Runner builds and umu belong to the Runners page, Mira's own release to no source.
  for (const UpdateInfo& update : updates_->Updates()) {
    const QString id = QString::fromStdString(update.id);
    if ((update.kind != "tool" && update.kind != "emulator") || FindSourceInfo(id) == nullptr)
      continue;
    QString& what = source_updates_[id];
    if (!what.isEmpty()) what += " and ";
    what += QString::fromStdString(update.name);
    if (!update.latest.empty()) what += " (" + QString::fromStdString(update.latest) + ")";
  }
  UpdateSources();
}

void Sidebar::UpdateSourceTool(const SourceInfo& source) {
  // The job runs on, and its job.finished asks again, which takes the marker away.
  const auto done = [this,
                     failure = "Could not update " + source.name + "."](StoreActionResult result) {
    if (!result.ok) notify::FailedRequest(this, failure, result.error);
  };
  if (source.kind == SourceInfo::Kind::Emulator) {
    api::InstallEmulatorAsync(this, source.id.toStdString(), done);
  } else {
    api::SetupStoreToolAsync(this, source.id.toStdString(), done);
  }
}

void Sidebar::ShowMenu(const QPoint& global_pos) {
  auto* menu = new QMenu(this);
  QAction* manage = menu->addAction("Manage sources…");
  QAction* customize = menu->addAction("Customize pinned and recent…");
  QAction* settings = menu->addAction("Sidebar settings…");
  connect(menu, &QMenu::triggered, this, [=, this](QAction* chosen) {
    if (chosen == manage) {
      emit ManageSourcesRequested();
    } else if (chosen == customize) {
      emit StyleRequested();
    } else if (chosen == settings) {
      emit SettingsRequested(SettingsPanel::kSidebarKey);
    }
  });
  PopupInWindow(menu, global_pos);
}

void Sidebar::UpdateLibraryCount() {
  qsizetype games = 0;
  qsizetype apps = 0;
  for (const GameSummary& game : library_->Games()) {
    if (library_->Shown(game) && library_->InLibrary(game)) ++(IsApp(game) ? apps : games);
  }
  QStringList parts;
  if (games > 0 || apps == 0) parts << Counted(games, "game");
  if (apps > 0) parts << Counted(apps, "app");
  library_detail_->setText(parts.join(" · "));
}

std::vector<const GameSummary*> Sidebar::PinnedGames() const {
  // By name, matching the grid: hidden pins only in hidden mode, and only they.
  std::vector<const GameSummary*> pinned;
  for (const GameSummary& game : library_->Games()) {
    if (IsPinned(game) && library_->Shown(game)) pinned.push_back(&game);
  }
  std::ranges::sort(pinned, [](const GameSummary* a, const GameSummary* b) {
    return QString::compare(QString::fromStdString(a->name), QString::fromStdString(b->name),
                            Qt::CaseInsensitive) < 0;
  });
  return pinned;
}

SidebarStyleCard::Choices Sidebar::StyleChoices() const {
  return style_;
}

void Sidebar::SetStyleChoices(const SidebarStyleCard::Choices& choices) {
  style_ = choices;
  ApplyIcons();
  RefreshGames();
  FrontendPrefs prefs;
  prefs.sidebar_pinned_style = sidebar::StyleKey(style_.pinned);
  prefs.sidebar_recent_style = sidebar::StyleKey(style_.recent);
  prefs.sidebar_recent_count = style_.recent_count;
  prefs.sidebar_recent_when = style_.recent_when;
  // Shown already, so a failed write would otherwise only surface as the old look after a restart.
  SavePrefs(this, prefs, "Could not save the sidebar's look");
}

bool Sidebar::ShowsArtOf(const QString& id) const {
  return pinned_signature_.contains(id) || recent_signature_.contains(id);
}

void Sidebar::RefreshGames() {
  const std::vector<const GameSummary*> pinned = PinnedGames();
  const std::vector<const GameSummary*> recent =
      library_->RecentlyPlayed(style_.recent_count, library_->ShowingHidden());
  // Shown all the time, so their full images stay.
  QSet<QString> kept;
  for (const auto* games : {&pinned, &recent}) {
    for (const GameSummary* game : *games) kept.insert(QString::fromStdString(game->id));
  }
  artwork_->Keep(kept);
  FillSection(pinned_heading_, pinned_layout_, pinned, style_.pinned, /*recent=*/false, QString(),
              pinned_signature_);
  FillSection(recent_heading_, recent_layout_, recent, style_.recent, /*recent=*/true,
              style_.recent_count > 0 ? QString("Nothing played recently") : QString(),
              recent_signature_);
}

void Sidebar::FillSection(QWidget* heading, QVBoxLayout* layout,
                          const std::vector<const GameSummary*>& games, sidebar::Style style,
                          bool recent, const QString& empty_text, QString& signature) {
  // Most refreshes (every game.updated) change nothing shown here; rebuilding
  // anyway makes the rows flicker.
  // A shelf cover is too narrow for "Yesterday": it gets "1d ago".
  const bool shelf = style == sidebar::Style::Shelf;
  const auto trailing = [recent, shelf, this](const GameSummary& game) {
    if (game.running) return QString(RunningLabel(game));
    if (!game.tools.empty()) return QString::fromStdString(OpenToolsLabel(game));
    if (!recent || !style_.recent_when) return QString();
    return shelf ? FormatPlayedAgoShort(game.last_played_at) : FormatPlayedAgo(game.last_played_at);
  };
  QString wanted = theme::Current().running.name() + sidebar::StyleKey(style);
  for (const GameSummary* game : games) {
    wanted += QString("\n%1\t%2\t%3\t%4\t%5\t%6")
                  .arg(QString::fromStdString(game->id), QString::fromStdString(game->name),
                       QString::fromStdString(game->status), game->running ? "1" : "0",
                       trailing(*game), sidebar::ArtSignature(*game, style, artwork_));
  }
  if (wanted == signature) return;
  signature = wanted;

  QWidget* parent = heading->parentWidget();
  parent->setUpdatesEnabled(false);
  // deleteLater: a row's own click or menu may be what got us here. Hidden
  // first: a popup's nested event loop would otherwise keep it painted.
  while (QLayoutItem* item = layout->takeAt(0)) {
    if (QWidget* row = item->widget()) {
      // The hovered row is going away without a Leave, so its card would stay up.
      if (hover_row_ != nullptr && (row == hover_row_ || row->isAncestorOf(hover_row_))) {
        if (hover_timer_ != nullptr) hover_timer_->stop();
        hover_row_ = nullptr;
        emit HoverEnded();
      }
      row->hide();
      row->deleteLater();
    }
    delete item;
  }
  heading->setVisible(!games.empty() || !empty_text.isEmpty());
  if (games.empty() && !empty_text.isEmpty()) {
    QLabel* empty = MakeLabel(parent, empty_text, text::kDetail);
    empty->setContentsMargins(8, 2, 8, 2);
    layout->addWidget(empty);
  } else if (shelf) {
    auto* shelf_widget = new sidebar::Shelf(parent);
    for (const GameSummary* game : games) {
      auto* cover = new sidebar::ShelfCover(*game, artwork_, trailing(*game), shelf_widget);
      WireGame(cover, *game);
      shelf_widget->Add(cover);
    }
    if (!games.empty()) {
      layout->addWidget(shelf_widget);
    } else {
      shelf_widget->deleteLater();
    }
  } else {
    for (const GameSummary* game : games) {
      QPushButton* row = style == sidebar::Style::Hero
                             ? new sidebar::HeroRow(*game, artwork_, trailing(*game), parent)
                             : sidebar::MakeCoverRow(*game, artwork_, trailing(*game), parent);
      WireGame(row, *game);
      layout->addWidget(row);
    }
  }
  // Rows added to a shown parent only show on a later event, so one frame would lay out the
  // sections below without them (Recently played drawn higher, then dropping into place).
  for (int i = 0; i < layout->count(); ++i) {
    if (QWidget* row = layout->itemAt(i)->widget()) row->show();
  }
  // The scroll area grows the content only on a posted request, so until then the sections are
  // squeezed into the old height and a frame paints them out of place.
  SettleLayout(parent);
  parent->setUpdatesEnabled(true);
}

void Sidebar::WireGame(QPushButton* row, const GameSummary& game) {
  const std::string id = game.id;
  if (!game.running && (game.status == "ready" || game.status == "updating")) {
    connect(row, &QPushButton::clicked, this, [this, id] { emit PlayRequested(id); });
  }
  row->setProperty("hover_game", QString::fromStdString(id));
  row->installEventFilter(this);
  row->setContextMenuPolicy(Qt::CustomContextMenu);
  connect(row, &QWidget::customContextMenuRequested, this, [this, row, id](const QPoint& pos) {
    emit GameMenuRequested(id, row->mapToGlobal(pos));
  });
}

}  // namespace mira_gui
