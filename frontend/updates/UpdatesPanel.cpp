#include "UpdatesPanel.h"

#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QScrollArea>
#include <QVBoxLayout>
#include <algorithm>
#include <json.hpp>

#include "../activity/DownloadTracker.h"
#include "../app/ErrorHelp.h"
#include "../app/Notify.h"
#include "../client/EventHub.h"
#include "../client/JsonMapping.h"
#include "../client/api/Emulators.h"
#include "../client/api/ModManagers.h"
#include "../client/api/Runners.h"
#include "../client/api/Stores.h"
#include "../components/Button.h"
#include "../components/Labels.h"
#include "../components/ListRow.h"
#include "../components/Metrics.h"
#include "../components/ProgressRail.h"
#include "../components/Scrolling.h"
#include "../components/StateLine.h"
#include "../components/Text.h"
#include "../runners/RunnerUpdater.h"
#include "../system/Distro.h"
#include "../theme/Icons.h"
#include "../theme/Theme.h"
#include "MiraUpdater.h"
#include "UpdateChecker.h"
#include "UpdateRows.h"

namespace mira_gui {
namespace {

constexpr int kMaxListHeight = 460;

std::string StartedKey(const UpdateRow& update) {
  return update.kind + ":" + update.id;
}

// "proton:GE-Proton10-25" -> {"proton", "GE-Proton10-25"}.
std::pair<std::string, std::string> SplitReference(const std::string& reference) {
  const auto colon = reference.find(':');
  if (colon == std::string::npos) return {std::string(), reference};
  return {reference.substr(0, colon), reference.substr(colon + 1)};
}

QLabel* ReleaseLink(QWidget* parent, const UpdateInfo& mira) {
  auto* label = new QLabel(QString("%1 → %2  ·  %3")
                               .arg(QString::fromStdString(mira.installed).toHtmlEscaped(),
                                    QString::fromStdString(mira.latest).toHtmlEscaped(),
                                    Anchor(QString::fromStdString(mira.url), "What's new")),
                           parent);
  SetTextStyle(label, text::kDetail);
  label->setTextFormat(Qt::RichText);
  label->setOpenExternalLinks(true);
  return label;
}

}  // namespace

UpdatesPanel::UpdatesPanel(UpdateChecker* checker, MiraUpdater* mira, RunnerUpdater* runners,
                           DownloadTracker* downloads, QWidget* parent)
    : Popover(parent), checker_(checker), mira_(mira), runners_(runners), downloads_(downloads) {
  // A runner update's question takes over from the list.
  connect(runners_, &RunnerUpdater::Asking, this, &QWidget::hide);
  setFixedWidth(380);
  auto* layout = new QVBoxLayout(this);
  layout->setContentsMargins(0, 0, 0, 6);
  layout->setSpacing(0);

  auto* header = new QHBoxLayout();
  header->setContentsMargins(kRowPaddingX, 12, 10, 6);
  auto* title = new QLabel("Updates", this);
  SetTextStyle(title, text::kSection);
  header->addWidget(title);
  header->addStretch(1);
  check_ = new Button("Check again", ButtonKind::Text, this);
  connect(check_, &QPushButton::clicked, this, [this] { checker_->Check(/*refresh=*/true); });
  header->addWidget(check_);
  update_all_ = new Button("Update all", ButtonKind::Link, this);
  connect(update_all_, &QPushButton::clicked, this, &UpdatesPanel::UpdateAll);
  header->addWidget(update_all_);
  layout->addLayout(header);

  state_ = new StateLine(this);
  state_->setContentsMargins(kRowPaddingX, 6, kRowPaddingX, 10);
  layout->addWidget(state_);

  auto* scroll = new QScrollArea(this);
  scroll->setObjectName("updates_scroll");
  scroll->setFrameShape(QFrame::NoFrame);
  scroll->setWidgetResizable(true);
  scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
  SetUpScrolling(scroll, this);
  auto* list = new QWidget(scroll);
  rows_ = new QVBoxLayout(list);
  rows_->setContentsMargins(0, 0, 0, 0);
  rows_->setSpacing(0);
  scroll->setWidget(list);
  layout->addWidget(scroll);

  const auto rebuild = [this] {
    if (isVisible()) Rebuild();
  };
  connect(checker_, &UpdateChecker::Changed, this, rebuild);
  connect(mira_, &MiraUpdater::Changed, this, rebuild);
  connect(downloads_, &DownloadTracker::Changed, this, [this, rebuild](const QString& key) {
    if (key.startsWith("runner:")) rebuild();
  });
  connect(EventHub::Instance(), &EventHub::Received, this,
          [this, rebuild](const std::string& type, const std::string& data, bool) {
            if (type == "stream.gap") {  // an update's end may be among what was missed
              running_.clear();
              return rebuild();
            }
            if (type != "job.started" && type != "job.progress" && type != "job.finished" &&
                type != "job.failed")
              return;
            const auto job = nlohmann::json::parse(data, nullptr, false);
            if (!job.is_object()) return;
            const std::string kind = mapping::Str(job, "kind");
            if (kind != "install" && kind != "setup") return;
            const std::string target = mapping::Str(job, "target");
            // Progress names its job, so one started before a reconnect shows as running.
            if (type == "job.started" || type == "job.progress") {
              if (!running_.insert(target).second) return;
            } else {
              running_.erase(target);
            }
            rebuild();
          });
  connect(mira_, &MiraUpdater::Progress, this, [this] {
    if (mira_status_ != nullptr && !mira_->Message().isEmpty())
      mira_status_->setText("Downloading  ·  " + mira_->Message());
    if (mira_rail_ != nullptr) mira_rail_->SetProgress(mira_->Percent() / 100.0);
  });
}

void UpdatesPanel::ShowBelow(QWidget* anchor) {
  anchor_ = anchor;
  Rebuild();
  PopUpBelow(anchor, popup::Align::End);
}

void UpdatesPanel::StartMira(QWidget* anchor) {
  const auto entry = MiraEntry(checker_->Updates());
  const bool can_update =
      entry && (entry->install == "appimage" || entry->install == "deb" || entry->install == "rpm");
  anchor_ = anchor;
  if (can_update) {
    StartMiraUpdate(*entry);
  } else {
    ShowBelow(anchor);
  }
}

void UpdatesPanel::StartMiraUpdate(const UpdateInfo& entry) {
  // A popup would take the confirm prompt's clicks.
  hide();
  mira_->Start(QString::fromStdString(entry.latest), QString::fromStdString(entry.newest));
  if (mira_->Busy() && anchor_ != nullptr) ShowBelow(anchor_);
}

int UpdatesPanel::Pending() const {
  int count = MiraEntry(checker_->Updates()) ? 1 : 0;
  for (const UpdateGroup& group : GroupUpdates(checker_->Updates()))
    count += static_cast<int>(group.rows.size());
  return count;
}

void UpdatesPanel::Rebuild() {
  mira_status_ = nullptr;
  mira_rail_ = nullptr;
  while (QLayoutItem* item = rows_->takeAt(0)) {
    // Deferred: a row's own button click may be what led here.
    if (item->widget() != nullptr) {
      item->widget()->hide();
      item->widget()->deleteLater();
    }
    delete item;
  }
  bool first = true;
  if (MiraEntry(checker_->Updates())) {
    rows_->addWidget(BuildMiraRow());
    first = false;
  }
  bool idle_row = false;
  for (const UpdateGroup& group : GroupUpdates(checker_->Updates())) {
    auto* heading = new ListRow(first);
    auto* heading_layout = new QVBoxLayout(heading);
    heading_layout->setContentsMargins(kRowPaddingX, 10, kRowPaddingX, 2);
    heading_layout->addWidget(MakeGroupHeading(heading, group.heading));
    rows_->addWidget(heading);
    first = false;
    bool first_in_group = true;
    for (const UpdateRow& row : group.rows) {
      rows_->addWidget(BuildRow(row, first_in_group));
      first_in_group = false;
      idle_row = idle_row || !Updating(row);
    }
  }
  rows_->addStretch(1);
  update_all_->setVisible(idle_row);
  // A row added to a visible list stays hidden until later, and would count for no height below.
  for (int i = 0; i < rows_->count(); ++i) {
    if (QWidget* row = rows_->itemAt(i)->widget()) row->show();
  }

  const bool any = rows_->count() > 1;
  // Nothing listed only says it's up to date when a check ran and worked.
  check_->setText(checker_->Off() ? "Check now" : "Check again");
  check_->setEnabled(!checker_->Checking());
  if (any) {
    state_->Clear();
  } else if (checker_->Checking()) {
    state_->SetLoading("Checking for updates…");
  } else if (!checker_->Error().isEmpty()) {
    state_->SetFailed("Could not check for updates: " + checker_->Error());
  } else if (checker_->Off()) {
    state_->SetEmpty("Checking for updates is off");
  } else if (!checker_->Unchecked().isEmpty()) {
    state_->SetFailed("Could not check " + checker_->Unchecked().join(", ") + " for updates");
  } else {
    state_->SetEmpty("Mira and everything it downloaded are up to date");
  }
  auto* scroll = findChild<QScrollArea*>("updates_scroll");
  scroll->setVisible(any);
  const int height = rows_->hasHeightForWidth() ? rows_->totalHeightForWidth(width())
                                                : rows_->totalSizeHint().height();
  scroll->setFixedHeight(std::min(height, kMaxListHeight));
  // Measured at the popover's own width: its size hint's is narrower, and the wrapping state line
  // would take two lines there and keep that height.
  state_->setFixedHeight(state_->layout()->totalHeightForWidth(width()));
  adjustSize();
}

QWidget* UpdatesPanel::BuildMiraRow() {
  const UpdateInfo entry = *MiraEntry(checker_->Updates());
  auto* row = new ListRow(/*first=*/true);
  auto* layout = new QHBoxLayout(row);
  layout->setContentsMargins(kRowPaddingX, 10, kRowPaddingX, 10);
  layout->setSpacing(12);

  auto* badge = new QLabel("M", row);
  badge->setObjectName("brand_badge");
  badge->setFixedSize(24, 24);
  badge->setAlignment(Qt::AlignCenter);
  auto* badge_box = new QVBoxLayout();
  badge_box->setContentsMargins(8, 0, 8, 0);
  badge_box->addWidget(badge);
  layout->addLayout(badge_box);

  auto* text = new QVBoxLayout();
  text->setSpacing(3);
  auto* title = new QLabel("Mira", row);
  SetTextStyle(title, text::kSection);
  text->addWidget(title);

  const auto line = [row, text](const QString& message, TextStyle style = text::kDetail) {
    auto* label = MakeLabel(row, message, style);
    text->addWidget(label);
    return label;
  };
  QPushButton* action = nullptr;
  switch (mira_->Current()) {
    case MiraUpdater::State::Downloading:
      mira_status_ = line(mira_->Message().isEmpty() ? QString("Downloading")
                                                     : "Downloading  ·  " + mira_->Message());
      mira_rail_ = new ProgressRail(row);
      mira_rail_->SetProgress(mira_->Message().isEmpty() ? -1 : mira_->Percent() / 100.0);
      text->addWidget(mira_rail_);
      action = new QPushButton("Cancel", row);
      connect(action, &QPushButton::clicked, mira_, &MiraUpdater::Cancel);
      break;
    case MiraUpdater::State::Installing:
      line("Waiting for your password");
      break;
    case MiraUpdater::State::Closing:
      line("Installed  ·  Closing your games…");
      break;
    case MiraUpdater::State::Restarting:
      line("Restarting Mira…");
      break;
    case MiraUpdater::State::Failed:
      line("Failed: " + mira_->Error(), text::kError);
      [[fallthrough]];
    case MiraUpdater::State::Idle: {
      if (mira_->Current() == MiraUpdater::State::Idle) text->addWidget(ReleaseLink(row, entry));
      if (entry.install == "manual") {
        line(system::DetectDistro().family == system::Distro::Family::Arch
                 ? QString("Built from the PKGBUILD, so rebuild it to update")
                 : QString("Mira can't replace this install, so get the new version from its "
                           "release page."));
        break;
      }
      const bool failed = mira_->Current() == MiraUpdater::State::Failed;
      if (!failed) {
        line(entry.install == "appimage" ? QString("Restarts Mira when it's done")
                                         : QString("Asks for your password, then restarts Mira"));
      }
      action = new Button(failed ? "Retry" : "Update",
                          failed ? ButtonKind::Secondary : ButtonKind::Primary, row);
      action->setDefault(!failed);
      action->setToolTip("Update Mira to " + QString::fromStdString(entry.latest));
      connect(action, &QPushButton::clicked, this, [this, entry] { StartMiraUpdate(entry); });
      break;
    }
  }
  layout->addLayout(text, /*stretch=*/1);
  if (action != nullptr) layout->addWidget(action, 0, Qt::AlignVCenter);
  return row;
}

bool UpdatesPanel::Updating(const UpdateRow& update) const {
  if (started_.contains(StartedKey(update))) return true;
  // These all run on after their request is answered.
  if (update.kind != "runner") return running_.contains(update.id);
  const auto [kind, name] = SplitReference(update.id);
  const auto* entry = downloads_->Find(
      DownloadTracker::KeyFor(DownloadTracker::Kind::Runner, QString::fromStdString(kind),
                              QString::fromStdString(update.release)));
  return entry != nullptr && entry->state == DownloadTracker::State::Running;
}

QWidget* UpdatesPanel::BuildRow(const UpdateRow& update, bool first) {
  auto* row = new ListRow(first);
  auto* layout = new QHBoxLayout(row);
  layout->setContentsMargins(kRowPaddingX, 8, kRowPaddingX, 8);
  layout->setSpacing(12);

  auto* icon = new QLabel(row);
  icon->setFixedWidth(40);
  icon->setAlignment(Qt::AlignCenter);
  icons::Follow(icon,
                update.kind == "emulator" ? icons::Glyph::Gamepad
                : update.kind == "runner" ? icons::Glyph::Runner
                                          : icons::Glyph::Wrench,
                22);
  layout->addWidget(icon);

  auto* text = new QVBoxLayout();
  text->setSpacing(3);
  auto* title = new ElidedLabel(update.name, row);
  SetTextStyle(title, text::kSection);
  title->setToolTip(update.name);
  text->addWidget(title);
  const bool updating = Updating(update);
  // Wraps, and never widens the row past the panel, so the button stays in view.
  QLabel* detail = MakeLabel(row, updating ? QString("Updating…") : update.detail, text::kDetail);
  detail->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
  text->addWidget(detail);
  layout->addLayout(text, /*stretch=*/1);

  if (!updating) {
    auto* button = new Button("Update", ButtonKind::Primary, row);
    button->setDefault(true);
    button->setToolTip("Update " + update.name);
    connect(button, &QPushButton::clicked, this, [this, update] { Update(update); });
    layout->addWidget(button, 0, Qt::AlignVCenter);
  }
  return row;
}

void UpdatesPanel::Update(const UpdateRow& update) {
  started_.insert(StartedKey(update));
  const auto done = [this, key = StartedKey(update), name = update.name](bool ok,
                                                                         const ApiError& error) {
    started_.erase(key);
    if (!ok)
      notify::FailedRequest(this, "Could not update " + name + ".", error,
                            notify::Lasts::UntilDismissed);
    if (isVisible()) Rebuild();
  };
  if (update.kind == "runner") {
    const auto [kind, name] = SplitReference(update.id);
    runners_->Update(
        {.reference = update.id, .kind = kind, .name = name, .label = update.installed},
        update.release, [done](const RunnerUpdater::Started& started) {
          if (started.cancelled) return done(true, {});
          done(started.ok, started.error);
        });
  } else if (update.kind == "emulator") {
    api::InstallEmulatorAsync(this, update.id,
                              [done](StoreActionResult r) { done(r.ok, r.error); });
  } else if (update.kind == "mod_manager") {
    api::InstallModManagerAsync(this, update.id,
                                [done](StoreActionResult r) { done(r.ok, r.error); });
  } else if (std::ranges::contains(kRunnerTools, std::string_view(update.id))) {
    api::SetupRunnerToolAsync(this, update.id,
                              [done](RunnerDownloadResult r) { done(r.ok, r.error); });
  } else {
    api::SetupStoreToolAsync(this, update.id, [done](StoreActionResult r) { done(r.ok, r.error); });
  }
  if (isVisible()) Rebuild();
}

void UpdatesPanel::UpdateAll() {
  for (const UpdateGroup& group : GroupUpdates(checker_->Updates())) {
    for (const UpdateRow& row : group.rows) {
      if (!Updating(row)) Update(row);
    }
  }
}

}  // namespace mira_gui
