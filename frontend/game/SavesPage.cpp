#include "SavesPage.h"

#include <QApplication>
#include <QDesktopServices>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QScrollArea>
#include <QStyle>
#include <QToolButton>
#include <QUrl>
#include <QVBoxLayout>
#include <algorithm>
#include <array>
#include <utility>

#include "../app/ErrorHelp.h"
#include "../app/Notify.h"
#include "../client/JsonMapping.h"
#include "../client/api/Games.h"
#include "../components/Button.h"
#include "../components/Card.h"
#include "../components/Dot.h"
#include "../components/Format.h"
#include "../components/IconButton.h"
#include "../components/Labels.h"
#include "../components/LaidOutButton.h"
#include "../components/Metrics.h"
#include "../components/Scrolling.h"
#include "../components/SettingRow.h"
#include "../library/GamePresentation.h"
#include "../theme/Icons.h"
#include "../theme/Theme.h"
#include "ErrorCodes.h"
#include "HeroBackdrop.h"
#include "SavesConflictCard.h"
#include "SavesText.h"

namespace mira_gui {

namespace {
constexpr int kColumnWidth = 340;  // the narrowest a column gets before the page goes to one

// A row inside a card, its text from where the card's title and SettingRows' labels start.
QWidget* Row(QWidget* parent, QHBoxLayout** layout) {
  auto* row = new QWidget(parent);
  *layout = new QHBoxLayout(row);
  (*layout)->setContentsMargins(kTextRowMargins);
  (*layout)->setSpacing(10);
  return row;
}

QPushButton* TextButton(QWidget* parent, const QString& text, bool muted = false) {
  auto* button = new Button(text, ButtonKind::Link, parent);
  if (muted) button->SetKind(ButtonKind::Text);
  button->setCursor(Qt::PointingHandCursor);
  return button;
}

// Two lines under each other: `top` as is, `bottom` muted.
QWidget* TwoLines(QWidget* parent, const QString& top, const QString& bottom, bool mono = false) {
  auto* box = new QWidget(parent);
  auto* lines = new QVBoxLayout(box);
  lines->setContentsMargins(0, 0, 0, 0);
  lines->setSpacing(2);
  QLabel* first = MakeLabel(box, top);
  if (mono) {
    first->setFont(MonoFont(first->font()));
    first->setTextInteractionFlags(Qt::TextSelectableByMouse);
  }
  lines->addWidget(first);
  if (!bottom.isEmpty()) lines->addWidget(MakeLabel(box, bottom, text::kDetail));
  return box;
}

}  // namespace

SavesPage::SavesPage(std::string id, QWidget* parent) : QWidget(parent), id_(std::move(id)) {
  auto* layout = new QVBoxLayout(this);
  layout->setContentsMargins(0, 0, 0, 0);
  layout->setSpacing(0);

  controls_ = new QWidget(this);
  auto* controls = new QVBoxLayout(controls_);
  controls->setContentsMargins(0, 0, 0, 0);
  controls->setSpacing(10);
  back_up_ = new QPushButton("Back up now", controls_);
  connect(back_up_, &QPushButton::clicked, this, &SavesPage::BackUp);
  controls->addWidget(back_up_);
  cloud_state_ = new QWidget(controls_);
  new QHBoxLayout(cloud_state_);
  cloud_state_->layout()->setContentsMargins(0, 0, 0, 0);
  cloud_state_->hide();
  controls->addWidget(cloud_state_);
  controls_->hide();  // until the host places it

  scroll_ = new QScrollArea(this);
  scroll_->setWidgetResizable(true);
  scroll_->setFrameShape(QFrame::NoFrame);
  scroll_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
  SeeThrough(scroll_);
  SetUpScrolling(scroll_, this);
  auto* content = new QWidget();
  auto* content_layout = new QVBoxLayout(content);
  content_layout->setContentsMargins(kPageContentMargins);
  grid_ = new QGridLayout();
  grid_->setSpacing(12);
  content_layout->addLayout(grid_);
  content_layout->addStretch(1);
  scroll_->setWidget(content);
  layout->addWidget(scroll_, 1);

  backups_ = new Card("Backups", content);
  where_ = new Card("Where they are", content);
  cloud_ = new Card("Which saves to keep", content);  // only on a conflict with the cloud
  settings_ = new Card("Settings", content);
  cloud_->hide();
  // Rebuilt on a theme change: the newest backup's tint and the state dots are drawn colors.
  connect(theme::Notifier::Instance(), &theme::Notifier::Changed, this, [this] {
    FillBackups();
    FillCloud();
  });
}

void SavesPage::Show(const SavesResult& saves) {
  saves_ = saves;
  doing_ = saves.doing;
  HoldFocus();
  back_up_->setVisible(saves_.status != "registry_only" && saves_.status != "no_entry");
  FillBackups();
  FillWhere();
  FillCloud();
  LoadSettings();
  SetBusy();
  Arrange();
}

void SavesPage::SetDoing(const std::string& doing) {
  if (doing == doing_) return;
  doing_ = doing;
  HoldFocus();
  FillCloud();
  SetBusy();
}

void SavesPage::HoldFocus() {
  // A focused button that's disabled or rebuilt hands focus to the next one, and the scroll area
  // jumps to show it.
  if (QWidget* focus = QApplication::focusWidget(); focus != nullptr && isAncestorOf(focus))
    scroll_->setFocus(Qt::OtherFocusReason);
}

void SavesPage::resizeEvent(QResizeEvent* event) {
  QWidget::resizeEvent(event);
  Arrange();
}

void SavesPage::Arrange() {
  // From the page's own width: the viewport's lags behind until the page has been shown.
  const int room = width() - kPageContentMargins.left() - kPageContentMargins.right();
  const int columns = room >= 2 * kColumnWidth + grid_->spacing() ? 2 : 1;
  if (columns == columns_) return;
  columns_ = columns;
  for (QWidget* card : {static_cast<QWidget*>(backups_), static_cast<QWidget*>(where_),
                        static_cast<QWidget*>(cloud_), static_cast<QWidget*>(settings_)})
    grid_->removeWidget(card);
  // Backups on the left, the rest stacked beside them; one column puts them under each other.
  if (columns == 2) {
    grid_->addWidget(backups_, 0, 0, 3, 1, Qt::AlignTop);
    grid_->addWidget(where_, 0, 1, Qt::AlignTop);
    grid_->addWidget(cloud_, 1, 1, Qt::AlignTop);
    grid_->addWidget(settings_, 2, 1, Qt::AlignTop);
    grid_->setColumnStretch(0, 1);
    grid_->setColumnStretch(1, 1);
    grid_->setRowStretch(2, 1);
  } else {
    grid_->addWidget(backups_, 0, 0);
    grid_->addWidget(where_, 1, 0);
    grid_->addWidget(cloud_, 2, 0);
    grid_->addWidget(settings_, 3, 0);
    grid_->setColumnStretch(0, 1);
    grid_->setColumnStretch(1, 0);
    grid_->setRowStretch(2, 0);
  }
}

void SavesPage::SetRunning(bool running) {
  if (std::exchange(running_, running) != running) FillBackups();
}

void SavesPage::FillBackups() {
  backups_->ClearRows();
  QHBoxLayout* line = nullptr;
  const QDateTime now = QDateTime::currentDateTime();

  if (running_) {
    QWidget* row = Row(backups_, &line);
    line->addWidget(
        MakeLabel(row, "The game is running and may overwrite the restored saves.", text::kDetail),
        1);
    backups_->AddRow(row);
  }

  if (restored_) {
    QWidget* row = Row(backups_, &line);
    line->addWidget(MakeLabel(row, "Restored the backup from " +
                                       saves_text::When(restored_->taken_at, now, true) + "."),
                    1);
    // Undo goes back to just before the restore; once a newer backup exists it would lose that.
    const auto undo_at = std::ranges::find(saves_.snapshots, restored_->undo, &SaveSnapshot::id);
    if (!restored_->undo.empty() && undo_at == saves_.snapshots.begin() &&
        undo_at != saves_.snapshots.end()) {
      QPushButton* undo = TextButton(row, "Undo");
      undo->setEnabled(!Busy());
      connect(undo, &QPushButton::clicked, this, [this, undo_id = restored_->undo] {
        const auto found = std::ranges::find(saves_.snapshots, undo_id, &SaveSnapshot::id);
        if (found != saves_.snapshots.end()) Restore(*found);
      });
      line->addWidget(undo);
    }
    backups_->AddRow(row);
  }
  if (saves_.last_error) {
    QWidget* row = Row(backups_, &line);
    QWidget* text = TwoLines(row,
                             "The last backup after playing failed: " +
                                 QString::fromStdString(saves_.last_error->message),
                             QString::fromStdString(saves_.last_error->hint));
    if (auto* first = text->findChild<QLabel*>()) SetTextStyle(first, text::kWarning);
    line->addWidget(text, 1);
    backups_->AddRow(row);
  }
  if (saves_.snapshots.empty()) {
    QWidget* row = Row(backups_, &line);
    line->addWidget(MakeLabel(row, "No backups yet", text::kDetail), 1);
    backups_->AddRow(row);
    return;
  }
  const theme::Tokens& tokens = theme::Current();
  for (std::size_t index = 0; index < saves_.snapshots.size(); ++index) {
    const SaveSnapshot& snapshot = saves_.snapshots[index];
    QWidget* row = Row(backups_, &line);
    // The newest is what the game plays with now, unless something changed since.
    if (index == 0) {
      row->setAttribute(Qt::WA_StyledBackground);
      row->setStyleSheet(QString("QWidget { background: %1; border-radius: %2px; }")
                             .arg(tokens.surface_alt.name())
                             .arg(tokens.radius_control));
    }
    line->addWidget(
        TwoLines(row, saves_text::When(snapshot.taken_at, now),
                 saves_text::Reason(snapshot.reason) + " · " + SizeText(snapshot.bytes) +
                     (snapshot.pinned ? QString(" · Pinned") : QString())),
        1);
    auto* pin = new QToolButton(row);
    pin->setAutoRaise(true);
    pin->setCheckable(true);
    pin->setChecked(snapshot.pinned);
    pin->setCursor(Qt::PointingHandCursor);
    pin->setToolTip(snapshot.pinned ? "Unpin: let it go once newer backups take its place"
                                    : "Pin: keep it however many newer backups are taken");
    pin->setIcon(
        icons::For(icons::Glyph::Pin, snapshot.pinned ? tokens.accent : tokens.text_muted));
    pin->setEnabled(!Busy());
    connect(pin, &QToolButton::clicked, this, [this, snapshot] { Pin(snapshot); });
    QPushButton* restore = TextButton(row, "Restore");
    restore->setToolTip("Put these saves back. What's there now is backed up first.");
    restore->setEnabled(!Busy());
    connect(restore, &QPushButton::clicked, this, [this, snapshot] { Restore(snapshot); });
    QPushButton* remove = TextButton(row, "Delete", /*muted=*/true);
    remove->setEnabled(!Busy());
    connect(remove, &QPushButton::clicked, this, [this, snapshot] { Delete(snapshot); });
    line->addWidget(pin);
    line->addWidget(restore);
    line->addWidget(remove);
    backups_->AddRow(row);
  }
}

void SavesPage::FillWhere() {
  where_->ClearRows();
  QHBoxLayout* line = nullptr;
  const QString home = QDir::homePath();
  for (const SaveLocation& location : saves_.locations) {
    QWidget* row = Row(where_, &line);
    const QString problem = location.problem == "too_broad"
                                ? QString("Not backed up: it would take a whole folder")
                            : location.problem == "unknown_placeholder"
                                ? QString("Not backed up: this game doesn't have that folder")
                                : QString();
    QWidget* text =
        TwoLines(row, saves_text::Path(location.path, home),
                 problem.isEmpty() ? saves_text::Files(location.files, location.bytes) : problem,
                 /*mono=*/true);
    text->setToolTip(QString::fromStdString(location.path));
    line->addWidget(text, 1);
    if (location.extra) {
      QPushButton* remove = TextButton(row, "Remove", /*muted=*/true);
      remove->setToolTip("Stop backing up these saves. Their files stay where they are.");
      remove->setEnabled(!Busy());
      connect(remove, &QPushButton::clicked, this,
              [this, pattern = location.pattern] { RemoveFolder(pattern); });
      line->addWidget(remove, 0, Qt::AlignTop);
    }
    where_->AddRow(row);
  }
  const std::string& look_in = LookIn();
  if (!look_in.empty() && !picked_.isEmpty()) {
    // Files of one type picked in one folder: just those, or every file of that type there.
    const QFileInfo first(picked_.front());
    QWidget* row = TextButtonRow(&line);
    QPushButton* these = TextButton(
        row, picked_.size() == 1 ? QString("Add this file") : QString("Add these files"));
    these->setToolTip(picked_.join('\n'));
    connect(these, &QPushButton::clicked, this, [this] { AddPicked(/*every_of_type=*/false); });
    QPushButton* every = TextButton(row, QString("Add every .%1 file").arg(first.suffix()));
    every->setToolTip(QString("Back up every .%1 file in %2, also ones made later")
                          .arg(first.suffix(), first.absolutePath()));
    connect(every, &QPushButton::clicked, this, [this] { AddPicked(/*every_of_type=*/true); });
    QPushButton* cancel = TextButton(row, "Cancel", /*muted=*/true);
    connect(cancel, &QPushButton::clicked, this, [this] {
      picked_.clear();
      FillWhere();
    });
    for (QPushButton* button : {these, every, cancel}) {
      button->setEnabled(!Busy());
      line->addWidget(button);
    }
    line->addStretch(1);
    where_->AddRow(row);
  } else if (!look_in.empty()) {
    QWidget* row = TextButtonRow(&line);
    QPushButton* add = TextButton(row, "Add a folder…");
    add->setToolTip("Back up another folder of this game's saves too");
    add->setEnabled(!Busy());
    connect(add, &QPushButton::clicked, this, &SavesPage::AddFolder);
    QPushButton* add_files = TextButton(row, "Add files…");
    add_files->setToolTip("Back up only some files of this game's saves");
    add_files->setEnabled(!Busy());
    connect(add_files, &QPushButton::clicked, this, &SavesPage::AddFiles);
    QPushButton* open =
        TextButton(row, saves_.prefix_folder.empty() ? "Open game folder" : "Open prefix",
                   /*muted=*/true);
    open->setToolTip(QString::fromStdString(look_in));
    open->setProperty("idle_only", false);  // looking doesn't touch the saves
    connect(open, &QPushButton::clicked, this, [look_in] {
      QDesktopServices::openUrl(QUrl::fromLocalFile(QString::fromStdString(look_in)));
    });
    line->addWidget(add);
    line->addWidget(add_files);
    line->addWidget(open);
    line->addStretch(1);
    where_->AddRow(row);
  }
  QStringList notes;
  if (const QString status = saves_text::StatusNote(saves_); !status.isEmpty()) notes << status;
  if (!saves_.entry.empty())
    notes << "From the save manifest: " + QString::fromStdString(saves_.entry);
  for (const QString& note : notes) {
    QWidget* row = Row(where_, &line);
    line->addWidget(MakeLabel(row, note, text::kDetail), 1);
    where_->AddRow(row);
  }
}

void SavesPage::FillCloud() {
  cloud_->ClearRows();
  for (QWidget* old : cloud_state_->findChildren<QWidget*>(Qt::FindDirectChildrenOnly)) {
    old->hide();
    old->deleteLater();
  }
  cloud_state_->setVisible(saves_.cloud.has_value());
  const bool conflict_now = saves_.cloud && doing_.empty() && saves_.cloud->state == "conflict";
  cloud_->setVisible(conflict_now);
  if (!saves_.cloud) return;
  const CloudSaves& cloud = *saves_.cloud;
  const QDateTime now = QDateTime::currentDateTime();
  QHBoxLayout* line = static_cast<QHBoxLayout*>(cloud_state_->layout());

  // While mirad works on the saves (after play, a backup then the sync), the state it last found
  // is about to change, so the work is what the line says.
  const bool working = !doing_.empty();
  const bool conflict = !working && cloud.state == "conflict";
  const Tone tone = working                   ? Tone::Info
                    : conflict                ? Tone::Warning
                    : cloud.state == "synced" ? Tone::Success
                                              : Tone::Muted;
  auto* state = new StatusLine(cloud_state_);
  state->Label()->setWordWrap(true);
  state->Set(tone, working ? SavesDoingLabel(doing_) : saves_text::CloudState(cloud));
  QWidget* text = new QWidget(cloud_state_);
  auto* lines = new QVBoxLayout(text);
  lines->setContentsMargins(0, 0, 0, 0);
  lines->setSpacing(2);
  lines->addWidget(state);
  lines->addWidget(MakeLabel(text,
                             cloud.synced_at > 0
                                 ? "Last synced " + saves_text::When(cloud.synced_at, now, true)
                                 : QString("Never synced"),
                             text::kDetail));
  line->addWidget(text, 1);
  const bool can_sync = cloud.state != "unsupported" && cloud.state != "off";
  if (!conflict && can_sync) {
    QPushButton* sync = TextButton(cloud_state_, "Sync now");
    sync->setEnabled(!Busy());
    connect(sync, &QPushButton::clicked, this, [this] { Sync("sync"); });
    line->addWidget(sync, 0, Qt::AlignTop);
  }
  if (!conflict) return;

  // Each side with what it holds, as the launch's question shows them.
  QWidget* choices = Row(cloud_, &line);
  const auto choice = [&](const QString& title, const QString& detail, const QString& effect,
                          const std::string& action) {
    LaidOutButton* button = MakeSavesChoice(choices, title, detail, effect);
    button->setEnabled(!Busy());
    connect(button, &QPushButton::clicked, this, [this, action] { Sync(action); });
    line->addWidget(button, 1);
  };
  choice("Keep this computer's",
         cloud.local_at > 0 ? "Saved " + saves_text::When(cloud.local_at, now, true) + " · " +
                                  saves_text::Files(cloud.files, cloud.bytes)
                            : QString(),
         saves_text::KeepEffect(cloud), "upload");
  choice(saves_text::UseTheirs(cloud),
         cloud.cloud_at > 0 ? "Uploaded " + saves_text::When(cloud.cloud_at, now, true) : QString(),
         "This computer's are backed up first", "download");
  cloud_->AddRow(choices);
}

void SavesPage::LoadSettings() {
  const auto request = settings_request_.Next();
  api::GetGameConfigAsync(this, id_, [this, request](GameConfigResult result) {
    if (!request.Current()) return;
    settings_->ClearRows();
    if (!result.ok) {
      settings_->AddRow(
          NoteRow("Could not read its save settings: " + error_help::Describe(result.error)));
      return;
    }
    const auto value = [&](const std::string& key) {
      const auto found = std::ranges::find(result.entries, key, &GameConfigEntry::key);
      return found != result.entries.end() ? found->value_display : std::string();
    };
    struct Setting {
      std::string key;
      QString label;
      QString shown;
    };
    const auto on_off = [](const std::string& text) {
      return text == "true" ? QString("On") : QString("Off");
    };
    std::vector<Setting> rows = {
        {"saves.enabled", "Back up saves after playing", on_off(value("saves.enabled"))},
        {"saves.keep", "Backups kept", QString::fromStdString(value("saves.keep"))},
    };
    const std::vector<std::string> extra = mapping::ParseListText(value("saves.extra_paths"));
    rows.push_back({"saves.extra_paths", "More save locations",
                    extra.empty() ? QString("None") : QString::number(extra.size())});
    if (saves_.cloud) {
      rows.push_back(saves_.cloud->remote
                         ? Setting{"saves.remote",
                                   "Sync with " + QString::fromStdString(saves_.cloud->store),
                                   on_off(value("saves.remote"))}
                         : Setting{"saves.cloud",
                                   QString("Sync with %1's cloud")
                                       .arg(QString::fromStdString(saves_.cloud->store)),
                                   on_off(value("saves.cloud"))});
    }
    for (const Setting& setting : rows) {
      QHBoxLayout* line = nullptr;
      QWidget* row = Row(settings_, &line);
      line->addWidget(MakeLabel(row, setting.label), 1);
      QPushButton* shown = TextButton(row, setting.shown);
      shown->setToolTip("Change it in this game's Advanced settings");
      connect(shown, &QPushButton::clicked, this,
              [this, key = setting.key] { emit SettingClicked(key); });
      line->addWidget(shown);
      settings_->AddRow(row);
    }
  });
}

void SavesPage::SetBusy(int change) {
  jobs_ += change;
  if (Busy()) HoldFocus();
  back_up_->setEnabled(!Busy());
  back_up_->setText(!doing_.empty() ? SavesDoingLabel(doing_)
                    : jobs_ > 0     ? QString("Working…")
                                    : QString("Back up now"));
  for (QWidget* part : std::initializer_list<QWidget*>{backups_, where_, cloud_, cloud_state_})
    for (QAbstractButton* button : part->findChildren<QAbstractButton*>())
      if (!button->property("idle_only").isValid() || button->property("idle_only").toBool())
        button->setEnabled(!Busy());
}

void SavesPage::BackUp() {
  restored_.reset();
  SetBusy(+1);
  api::BackUpSavesAsync(this, id_, [this](SavesJobResult result) {
    SetBusy(-1);
    if (!result.ok) {
      notify::FailedRequest(this, "Could not back up the saves", result.error,
                            notify::Lasts::UntilDismissed);
      return;
    }
    // Nothing changed since the newest: the list already shows it, so say so.
    if (!result.taken) notify::Notice(this, "Nothing changed since the last backup");
  });
}

void SavesPage::Restore(const SaveSnapshot& snapshot) {
  SetBusy(+1);
  api::RestoreSavesAsync(this, id_, snapshot.id, [this, snapshot](SavesJobResult result) {
    SetBusy(-1);
    if (!result.ok) {
      notify::FailedRequest(this, "Could not restore the saves", result.error,
                            notify::Lasts::UntilDismissed);
      return;
    }
    restored_ = Restored{snapshot.taken_at, result.undo};
    FillBackups();
  });
}

void SavesPage::Delete(const SaveSnapshot& snapshot) {
  notify::Confirm(
      this, "Delete this backup?",
      "The saves from " + saves_text::When(snapshot.taken_at, QDateTime::currentDateTime(), true) +
          " can't be restored once it's gone.",
      "Delete",
      [this, backup = snapshot.id] {
        if (restored_ && restored_->undo == backup) restored_.reset();
        api::DeleteSaveBackupAsync(this, id_, backup, [this](GameActionResult result) {
          if (!result.ok) notify::FailedRequest(this, "Could not delete the backup", result.error);
        });
      },
      /*destructive=*/true);
}

void SavesPage::Sync(const std::string& action) {
  restored_.reset();
  SetBusy(+1);
  api::SyncCloudSavesAsync(this, id_, action, [this](SavesJobResult result) {
    SetBusy(-1);
    // A conflict is what the cloud card shows next, with its two choices.
    if (!result.ok && result.error.code != mira::codes::kSavesConflict)
      notify::FailedRequest(this, "Could not sync the saves", result.error,
                            notify::Lasts::UntilDismissed);
  });
}

void SavesPage::Pin(const SaveSnapshot& snapshot) {
  api::PinSaveBackupAsync(
      this, id_, snapshot.id, !snapshot.pinned, [this](GameActionResult result) {
        if (result.ok) return;
        notify::FailedRequest(this, "Could not change the backup's pin", result.error);
        FillBackups();  // the toggle back to what's stored
      });
}

// Where to look for what the list doesn't know: the game's prefix or its folder.
const std::string& SavesPage::LookIn() const {
  return !saves_.prefix_folder.empty() ? saves_.prefix_folder : saves_.install_folder;
}

// A row of text buttons, their text on the other rows' edge less their padding (base.qss).
QWidget* SavesPage::TextButtonRow(QHBoxLayout** line) {
  QWidget* row = Row(where_, line);
  (*line)->setContentsMargins(kLabelInset - 10, 6, 12, 6);
  return row;
}

void SavesPage::AddFolder() {
  const std::string& start = LookIn();
  const QString folder = QFileDialog::getExistingDirectory(this, "Folder with this game's saves",
                                                           QString::fromStdString(start));
  if (folder.isEmpty()) return;
  api::ChangeSaveFolderAsync(this, id_, /*add=*/true, QDir::cleanPath(folder).toStdString(),
                             [this](GameActionResult result) {
                               if (!result.ok)
                                 notify::FailedRequest(this, "Could not add the folder",
                                                       result.error);
                             });
}

void SavesPage::AddFiles() {
  const std::string& start = LookIn();
  const QStringList files =
      QFileDialog::getOpenFileNames(this, "This game's save files", QString::fromStdString(start));
  if (files.isEmpty()) return;
  const QFileInfo first(files.front());
  const bool one_type =
      !first.suffix().isEmpty() && std::ranges::all_of(files, [&](const QString& file) {
        const QFileInfo info(file);
        return info.absolutePath() == first.absolutePath() &&
               info.suffix().compare(first.suffix(), Qt::CaseInsensitive) == 0;
      });
  picked_ = files;
  if (one_type)
    FillWhere();
  else
    AddPicked(/*every_of_type=*/false);
}

void SavesPage::AddPicked(bool every_of_type) {
  const QStringList files = std::exchange(picked_, {});
  const auto failed = [this](GameActionResult result) {
    if (!result.ok) notify::FailedRequest(this, "Could not add the files", result.error);
  };
  if (every_of_type && !files.isEmpty()) {
    const QFileInfo first(files.front());
    api::ChangeSaveFolderAsync(this, id_, /*add=*/true,
                               QDir::cleanPath(first.absolutePath()).toStdString(), failed,
                               "*." + first.suffix().toStdString());
  } else {
    for (const QString& file : files)
      api::ChangeSaveFolderAsync(this, id_, /*add=*/true, QDir::cleanPath(file).toStdString(),
                                 failed);
  }
  FillWhere();
}

void SavesPage::RemoveFolder(const std::string& pattern) {
  api::ChangeSaveFolderAsync(this, id_, /*add=*/false, pattern, [this](GameActionResult result) {
    if (!result.ok) notify::FailedRequest(this, "Could not remove the folder", result.error);
  });
}

}  // namespace mira_gui
