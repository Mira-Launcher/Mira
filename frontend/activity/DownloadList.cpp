#include "DownloadList.h"

#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPointer>
#include <QPushButton>
#include <QVBoxLayout>

#include "../app/ErrorHelp.h"
#include "../app/Notify.h"
#include "../client/api/Stores.h"
#include "../components/Button.h"
#include "../components/Format.h"
#include "../components/IconButton.h"
#include "../components/Labels.h"
#include "../components/ListRow.h"
#include "../components/Metrics.h"
#include "../components/ProgressRail.h"
#include "../library/ArtworkStore.h"
#include "../theme/Icons.h"
#include "../theme/Theme.h"
#include "InstallActions.h"

namespace mira_gui {
namespace {

using Kind = DownloadTracker::Kind;
using State = DownloadTracker::State;

const QSize kCover(40, 60);

QString RunningText(const DownloadTracker::Entry& entry) {
  switch (entry.kind) {
    case Kind::Game:
      return entry.bytes > 0 ? "Installing… " + SizeText(entry.bytes) + " written"
                             : QString("Installing…");
    case Kind::Title: {
      // Followed while Steam downloads it, once Mira handed it over without Steam's dialog.
      if (entry.source == "steam" && !entry.update) {
        const QString progress = DownloadTracker::ProgressText(entry);
        return entry.progress < 0 ? QString("Handing to Steam…")
                                  : "Downloading in Steam… " + progress;
      }
      const QString verb = entry.update ? "Updating…" : "Installing…";
      const QString progress = DownloadTracker::ProgressText(entry);
      return progress.isEmpty() ? verb : verb + " " + progress;
    }
    case Kind::Launcher:
      return "Installing…";
    case Kind::Job:
      return entry.message.isEmpty() ? QString("Working…") : entry.message;
    case Kind::Archive:
      return entry.message;
    case Kind::Link:
      if (!entry.message.isEmpty()) return entry.message;
      return entry.progress >= 0 ? DownloadTracker::ProgressText(entry) : QString("Downloading…");
    default: {
      const QString progress = DownloadTracker::ProgressText(entry);
      return progress.isEmpty() ? QString("Downloading…") : "Downloading… " + progress;
    }
  }
}

QString FinishedText(const DownloadTracker::Entry& entry) {
  switch (entry.kind) {
    case Kind::Game:
    case Kind::Launcher:
      return "Installed";
    case Kind::Title:
      if (entry.update) return "Updated";
      // Steam's dialog took one over without Mira seeing its download.
      return entry.source == "steam" && entry.progress < 0 ? "Sent to Steam" : "Installed";
    case Kind::Job:
      return "Done";
    default:
      return "Downloaded";
  }
}

// What it's from, before the state: "GOG", "Proton", or nothing for a
// game's own installer.
QString Origin(const DownloadTracker& tracker, const DownloadTracker::Entry& entry) {
  switch (entry.kind) {
    case Kind::Game:
    case Kind::Job:
    case Kind::Link:
    case Kind::Archive:
    case Kind::Notice:
      return QString();
    case Kind::Runner:
      return entry.source.isEmpty() ? QString()
                                    : entry.source.left(1).toUpper() + entry.source.mid(1);
    case Kind::Tool:
      return tracker.source_name ? tracker.source_name(entry.source) + " helper" : QString();
    default:
      return tracker.source_name ? tracker.source_name(entry.source) : entry.source;
  }
}

}  // namespace

namespace {

// A game's or store title's row cover.
QPixmap EntryCover(const DownloadTracker& tracker, ArtworkStore* artwork,
                   const DownloadTracker::Entry& entry, qreal dpr) {
  const QString name = tracker.NameFor(entry);
  if (entry.kind == Kind::Title)
    return artwork->TitleCover(entry.source, entry.ref, name, kCover, dpr);
  GameSummary game;
  game.id = entry.ref.toStdString();
  game.name = name.toStdString();
  return artwork->Cover(game, kCover, dpr);
}

// A line of a row's text that wraps within the row.
QLabel* RowLine(const QString& text, const char* name, TextStyle style, QWidget* row) {
  auto* label = new QLabel(text, row);
  label->setObjectName(name);
  SetTextStyle(label, style);
  label->setWordWrap(true);
  label->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
  return label;
}

}  // namespace

DownloadList::DownloadList(DownloadTracker* tracker, ArtworkStore* artwork, Style style,
                           QWidget* parent)
    : QWidget(parent), tracker_(tracker), artwork_(artwork), style_(style) {
  rows_ = new QVBoxLayout(this);
  rows_->setContentsMargins(0, 0, 0, 0);
  rows_->setSpacing(0);
  // The page's lists live only while it's open. An empty list is hidden, so its window (the
  // popover) is what says it's showing.
  const auto follow = [this](const QString& key) {
    if ((window()->isVisible() || style_ == Style::Full) && !UpdateRow(key)) Rebuild();
  };
  connect(tracker_, &DownloadTracker::Changed, this, follow);
  connect(tracker_, &DownloadTracker::Progressed, this, follow);
  // Only the rows showing that cover: a library-wide cover load would otherwise rebuild every row
  // per cover.
  connect(artwork_, &ArtworkStore::CoverChanged, this, [this](const QString& id) {
    if (isVisible()) UpdateCover(id);
  });
  // A store title's cover asked for here and dropped as scrolled past.
  connect(artwork_, &ArtworkStore::RequestsDropped, this, [this] {
    if (isVisible()) Rebuild();
  });
}

void DownloadList::SetFilter(std::function<bool(const DownloadTracker::Entry&)> filter) {
  filter_ = std::move(filter);
}

void DownloadList::SetOrder(std::function<int(const DownloadTracker::Entry&)> rank) {
  rank_ = std::move(rank);
}

void DownloadList::Rebuild() {
  while (QLayoutItem* item = rows_->takeAt(0)) {
    // Deferred: a row's own button click may be what led here.
    if (item->widget() != nullptr) {
      item->widget()->hide();
      item->widget()->deleteLater();
    }
    delete item;
  }
  count_ = 0;
  std::vector<const DownloadTracker::Entry*> shown;
  for (const DownloadTracker::Entry& entry : tracker_->Entries()) {
    if (!filter_ || filter_(entry)) shown.push_back(&entry);
  }
  // A password typed for a download that's gone goes with it.
  std::erase_if(typed_, [this](const auto& typed) {
    return std::ranges::none_of(tracker_->Entries(),
                                [&](const auto& entry) { return entry.ref == typed.first; });
  });
  if (rank_)
    std::ranges::stable_sort(shown, {}, [this](const auto* entry) { return rank_(*entry); });
  for (const DownloadTracker::Entry* entry : shown) {
    rows_->addWidget(BuildRow(*entry, count_ == 0));
    ++count_;
  }
  emit Rebuilt();
}

int DownloadList::HeightFor(int width, int rows) const {
  int height = 0;
  for (int i = 0; i < std::min(rows_->count(), rows); ++i) {
    if (QWidget* row = rows_->itemAt(i)->widget()) {
      height += row->hasHeightForWidth() ? row->heightForWidth(width) : row->sizeHint().height();
    }
  }
  return height;
}

bool DownloadList::UpdateRow(const QString& key) {
  if (key.isEmpty()) return false;  // anything may have changed
  const DownloadTracker::Entry* entry = tracker_->Find(key);
  const auto shown = [this, &key] {
    for (int i = 0; i < rows_->count(); ++i) {
      QWidget* row = rows_->itemAt(i)->widget();
      if (row != nullptr && row->property("download_key").toString() == key) return true;
    }
    return false;
  };
  // Neither here nor coming here: another section's.
  if (filter_ && (entry == nullptr || !filter_(*entry)) && !shown()) return true;
  if (entry == nullptr || entry->state != State::Running) return false;
  for (int i = 0; i < rows_->count(); ++i) {
    QWidget* row = rows_->itemAt(i)->widget();
    if (row == nullptr || row->property("download_key").toString() != key) continue;
    if (!row->property("download_running").toBool()) return false;
    // A link's buttons follow its state.
    if (row->property("link_state").toString() != entry->link_state ||
        row->property("link_password").toString() != entry->link_password)
      return false;
    // Its job became known after the row was built: rebuilt with Cancel.
    if ((row->findChild<QPushButton*>("download_cancel") == nullptr) !=
        tracker_->JobFor(*entry).isEmpty())
      return false;
    const QString origin = Origin(*tracker_, *entry);
    const QString state = RunningText(*entry);
    row->findChild<QLabel*>("download_title")->setText(tracker_->NameFor(*entry));
    row->findChild<QLabel*>("download_status")
        ->setText(origin.isEmpty() ? state : origin + "  ·  " + state);
    if (auto* rail = row->findChild<ProgressRail*>()) rail->SetProgress(entry->progress);
    return true;
  }
  return false;
}

void DownloadList::UpdateCover(const QString& id) {
  for (QLabel* cover : findChildren<QLabel*>("download_cover")) {
    if (cover->property("cover_id").toString() != id) continue;
    const QString key = cover->parentWidget()->property("download_key").toString();
    if (const DownloadTracker::Entry* entry = tracker_->Find(key)) {
      cover->setPixmap(EntryCover(*tracker_, artwork_, *entry, devicePixelRatioF()));
    }
  }
}

QWidget* DownloadList::BuildRow(const DownloadTracker::Entry& entry, bool first) {
  const theme::Tokens& tokens = theme::Current();
  const QString name = tracker_->NameFor(entry);

  auto* row = new ListRow(first);
  row->setProperty("download_key", entry.key);
  row->setProperty("download_running", entry.state == State::Running);
  row->setProperty("link_state", entry.link_state);
  row->setProperty("link_password", entry.link_password);
  auto* layout = new QHBoxLayout(row);
  layout->setContentsMargins(kRowPaddingX, 10, kRowPaddingX, 10);
  layout->setSpacing(12);

  auto* cover = new QLabel(row);
  cover->setFixedSize(kCover);
  cover->setAlignment(Qt::AlignCenter);
  if (entry.kind == Kind::Game || entry.kind == Kind::Title) {
    cover->setObjectName("download_cover");
    cover->setProperty("cover_id",
                       entry.kind == Kind::Game ? entry.ref : entry.source + "-" + entry.ref);
    cover->setPixmap(EntryCover(*tracker_, artwork_, entry, devicePixelRatioF()));
  } else {
    icons::Glyph glyph = icons::Glyph::Download;
    if (entry.kind == Kind::Runner) glyph = icons::Glyph::Runner;
    if (entry.kind == Kind::Tool) glyph = icons::Glyph::Wrench;
    if (entry.kind == Kind::Job) {
      if (entry.source == "extract_archive") glyph = icons::Glyph::Layers;
      if (entry.source == "scan") glyph = icons::Glyph::Search;
      if (entry.source == "relocate") glyph = icons::Glyph::Refresh;
      if (entry.source == "metadata") glyph = icons::Glyph::Image;
      if (entry.source == "saves") glyph = icons::Glyph::Layers;  // as the game card's saves line
      if (entry.source == "delete" || entry.source == "remove_source") glyph = icons::Glyph::Trash;
    }
    if (entry.kind == Kind::Archive) glyph = icons::Glyph::Layers;
    if (entry.kind == Kind::Notice)
      glyph = entry.source == "error" ? icons::Glyph::CircleX : icons::Glyph::Warning;
    icons::Follow(cover, glyph, 22);
  }
  layout->addWidget(cover);

  auto* text = new QVBoxLayout();
  text->setSpacing(3);
  text->addStretch(1);
  // Elided, and the status below free to shrink: the panel is a fixed width, and a long name or
  // an unbreakable path would otherwise push the buttons past its right edge. A notice's name is
  // the whole message, so it wraps instead.
  QLabel* title = nullptr;
  if (entry.kind == Kind::Notice) {
    title = new QLabel(name, row);
    title->setWordWrap(true);
    title->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
  } else {
    title = new ElidedLabel(name, row);
  }
  title->setObjectName("download_title");
  SetTextStyle(title, text::kSection);
  title->setToolTip(name);
  text->addWidget(title);

  QString state;
  TextStyle style = text::kDetail;
  if (entry.state == State::Running) {
    state = RunningText(entry);
  } else if (entry.state == State::Paused && !entry.message.isEmpty()) {
    state = entry.message;
  } else if (entry.state == State::Paused) {
    state = entry.progress >= 0 ? QString("Paused at %1%").arg(qRound(entry.progress * 100))
                                : QString("Paused");
  } else if (entry.state == State::Finished) {
    state = FinishedText(entry);
  } else if (entry.kind == Kind::Notice) {
    state =
        entry.message.isEmpty() ? QString("Not shown as a desktop notification") : entry.message;
    if (entry.source == "error") style = text::kError;
  } else {
    state = "Failed";
    if (!entry.error.empty()) state += ": " + error_help::Describe(entry.error);
    style = text::kError;
  }
  const QString origin = Origin(*tracker_, entry);
  text->addWidget(
      RowLine(origin.isEmpty() ? state : origin + "  ·  " + state, "download_status", style, row));

  // Waiting with nothing on disk yet, or paused not knowing how far: no rail, as a busy one would
  // look like it's downloading.
  const bool idle =
      entry.progress < 0 && (entry.state == State::Paused || entry.link_state == "queued" ||
                             entry.link_state == "retrying");
  if ((entry.state == State::Running || entry.state == State::Paused) && !idle &&
      entry.kind != Kind::Archive) {
    // Busy unless the source reports how far along it is.
    auto* rail = new ProgressRail(row);
    rail->SetProgress(entry.progress);
    text->addWidget(rail);
  }
  // What will slow it down, under the rail; its fix is one of the row's buttons.
  if (!entry.note.empty())
    text->addWidget(
        RowLine(error_help::Describe(entry.note), "download_note", text::kWarning, row));
  text->addStretch(1);
  layout->addLayout(text, /*stretch=*/1);

  // A failure's message can run long, so its buttons go on their own line under it.
  const bool stacked = entry.state == State::Failed;
  auto* button_line = stacked ? new QHBoxLayout() : nullptr;
  if (stacked) button_line->setSpacing(8);

  // Every row, whatever its state: what it did, or is doing. A link's goes to the daemon's log, so
  // its row keeps to its progress and one button. A notice is no work of its own.
  if (entry.kind != Kind::Link && entry.kind != Kind::Archive && entry.kind != Kind::Notice) {
    auto* log = new Button("Log", ButtonKind::Link, row);
    log->setToolTip("Open its live log in a window");
    connect(log, &QPushButton::clicked, this,
            [this, channel = DownloadTracker::LogChannelFor(entry), name] {
              emit LogRequested(channel, name);
            });
    if (stacked)
      button_line->addWidget(log);
    else
      layout->addWidget(log, 0, Qt::AlignVCenter);
  }

  // Side by side on the page; stacked in the narrow popover, Pause over Cancel at the same width.
  const bool side_by_side = style_ == Style::Full || stacked;
  QBoxLayout* actions =
      side_by_side ? static_cast<QBoxLayout*>(new QHBoxLayout()) : new QVBoxLayout();
  actions->setSpacing(side_by_side ? 8 : 6);
  if (!side_by_side) actions->addStretch(1);
  const QString game_id = DownloadTracker::GameIdFor(entry);
  const bool tracked = tracker_->game_name && !tracker_->game_name(game_id.toStdString()).isEmpty();
  if (entry.kind == Kind::Link) {
    AddLinkActions(entry, row, actions, text);
  } else if (entry.kind == Kind::Archive) {
    if (entry.state == State::Paused) {
      auto* setup = new QPushButton("Set up…", row);
      connect(setup, &QPushButton::clicked, this, [this, path = entry.ref] {
        emit Leaving();
        emit ArchiveSetupRequested(path);
      });
      actions->addWidget(setup);
    }
  } else if (const QString job = tracker_->JobFor(entry); !job.isEmpty()) {
    if (DownloadTracker::CanPause(entry)) {
      auto* pause = new IconButton(icons::Glyph::Pause, "Pause", row);
      pause->setObjectName("download_pause");
      connect(pause, &QPushButton::clicked, this,
              [this, pause, source = entry.source.toStdString(), ref = entry.ref.toStdString()] {
                pause->setEnabled(false);
                api::PauseStoreInstallAsync(
                    this, source, ref, [this, pause = QPointer(pause)](StoreActionResult result) {
                      if (result.ok) return;
                      if (pause) pause->setEnabled(true);
                      notify::FailedRequest(this, "Could not pause it", result.error);
                    });
              });
      actions->addWidget(pause);
    }
    auto* cancel = new IconButton(icons::Glyph::Close, "Cancel", row);
    cancel->setObjectName("download_cancel");
    connect(cancel, &QPushButton::clicked, this, [this, cancel, key = entry.key] {
      const DownloadTracker::Entry* now = tracker_->Find(key);
      if (now == nullptr) return;
      CancelInstall(this, *tracker_, *now, [this, cancel = QPointer(cancel)](ApiError error) {
        if (cancel) cancel->setEnabled(true);
        notify::FailedRequest(this, "Could not cancel it", error);
      });
    });
    actions->addWidget(cancel);
  } else if (entry.state == State::Paused) {
    const std::string source = entry.source.toStdString();
    const std::string ref = entry.ref.toStdString();
    auto* resume = new IconButton(icons::Glyph::Play, "Resume", row);
    resume->setObjectName("download_resume");
    connect(resume, &QPushButton::clicked, this,
            [this, resume, source, ref, update = entry.update] {
              resume->setEnabled(false);
              api::InstallStoreTitleAsync(
                  this, source, ref, update,
                  [this, resume = QPointer(resume)](StoreActionResult result) {
                    if (result.ok) return;
                    if (resume) resume->setEnabled(true);
                    notify::FailedRequest(this, "Could not resume it", result.error);
                  });
            });
    actions->addWidget(resume);
    auto* discard = new IconButton(icons::Glyph::Close, "Cancel", row);
    discard->setObjectName("download_cancel");
    connect(discard, &QPushButton::clicked, this, [this, discard, source, ref] {
      discard->setEnabled(false);
      api::DiscardPausedInstallAsync(
          this, source, ref, [this, discard = QPointer(discard)](StoreActionResult result) {
            if (result.ok) return;
            if (discard) discard->setEnabled(true);
            notify::FailedRequest(this, "Could not cancel it", result.error);
          });
    });
    actions->addWidget(discard);
  } else if (entry.state == State::Finished && !game_id.isEmpty() && tracked) {
    auto* show = new QPushButton("Show", row);
    connect(show, &QPushButton::clicked, this, [this, game_id] {
      emit Leaving();
      emit ShowGameRequested(game_id);
    });
    actions->addWidget(show);
  } else if (entry.state == State::Failed) {
    AddFixButton(entry.error, row, actions);
  }
  if (stacked) {
    button_line->addLayout(actions);
    button_line->addStretch(1);
    text->insertLayout(text->count() - 1, button_line);
  } else {
    if (!side_by_side) actions->addStretch(1);
    layout->addLayout(actions);
    layout->setAlignment(actions, Qt::AlignVCenter);
  }
  return row;
}

void DownloadList::AddFixButton(const ApiError& error, QWidget* row, QBoxLayout* actions) {
  const auto help = error_help::ActionFor(error);
  if (!help) return;
  auto* button = new QPushButton(help->label, row);
  connect(button, &QPushButton::clicked, this, [this, run = help->run] {
    emit Leaving();
    run();
  });
  actions->addWidget(button);
}

void DownloadList::AddLinkActions(const DownloadTracker::Entry& entry, QWidget* row,
                                  QBoxLayout* actions, QVBoxLayout* text) {
  const QString id = entry.ref;
  const QString& state = entry.link_state;
  const bool full = style_ == Style::Full;
  const auto action = [this, row, actions, id](const QString& label, const QString& name) {
    auto* button = new QPushButton(label, row);
    connect(button, &QPushButton::clicked, this, [this, id, name] { emit LinkAction(id, name); });
    actions->addWidget(button);
  };
  const auto icon_action = [this, row, actions, id](icons::Glyph glyph, const QString& tip,
                                                    const QString& name) {
    auto* button = new IconButton(glyph, tip, row);
    connect(button, &QToolButton::clicked, this, [this, id, name] { emit LinkAction(id, name); });
    actions->addWidget(button);
  };
  // The way forward first, Pause after it, Cancel last.
  if (state == "failed") AddFixButton(entry.error, row, actions);
  AddFixButton(entry.note, row, actions);
  if (state == "paused") icon_action(icons::Glyph::Play, "Resume", "resume");
  if (state == "failed") action("Retry", "retry");
  if (state == "retrying") action("Try now", "retry");
  if (full && state == "queued") action("Move ahead", "front");
  if (state == "downloading" || state == "queued" || state == "service" || state == "retrying")
    icon_action(icons::Glyph::Pause, "Pause", "pause");
  if (state == "password" && !full) {
    auto* enter = new QPushButton("Enter password", row);
    connect(enter, &QPushButton::clicked, this, [this, id] {
      emit Leaving();
      emit LinkPasswordRequested(id);
    });
    actions->addWidget(enter);
  }
  if (full && state == "password") {
    const auto typed = typed_.find(id);
    auto* box = new QWidget(row);
    auto* line = new QHBoxLayout(box);
    line->setContentsMargins(0, 0, 0, 0);
    line->setSpacing(8);
    auto* password =
        new QLineEdit(typed != typed_.end() ? typed->second : entry.link_password, row);
    password->setPlaceholderText("Archive password");
    connect(password, &QLineEdit::textChanged, this,
            [this, id](const QString& typed) { typed_[id] = typed; });
    line->addWidget(password, 1);
    auto* extract = new QPushButton("Extract", row);
    const auto submit = [this, id, box, password] {
      if (password->text().isEmpty()) return;
      const QString typed = password->text();
      typed_.erase(id);
      box->hide();
      emit LinkPasswordEntered(id, typed);
    };
    connect(extract, &QPushButton::clicked, this, submit);
    connect(password, &QLineEdit::returnPressed, this, submit);
    line->addWidget(extract);
    text->insertWidget(text->count() - 1, box);
  }
  if (full && state != "extracting" && state != "done") {
    auto* more = new IconButton(icons::Glyph::More, "More", row);
    connect(more, &QToolButton::clicked, this, [this, id, more] {
      emit LinkMenuRequested(id, more->mapToGlobal(QPoint(0, more->height())));
    });
    actions->addWidget(more);
  }
  if (full && state != "extracting") {
    auto* remove =
        new IconButton(icons::Glyph::Close, state == "done" ? "Clear" : "Cancel download", row);
    connect(remove, &QToolButton::clicked, this, [this, id] {
      typed_.erase(id);  // a password typed for it isn't kept
      emit LinkRemoveRequested(id);
    });
    actions->addWidget(remove);
  }
}

}  // namespace mira_gui
