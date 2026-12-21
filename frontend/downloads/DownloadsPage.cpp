#include "DownloadsPage.h"

#include <QFileDialog>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QPointer>
#include <QPushButton>
#include <QScrollArea>
#include <QToolButton>
#include <QVBoxLayout>
#include <algorithm>

#include "../activity/DownloadList.h"
#include "../activity/DownloadTracker.h"
#include "../app/Notify.h"
#include "../client/api/Downloads.h"
#include "../components/Button.h"
#include "../components/Card.h"
#include "../components/Format.h"
#include "../components/IconButton.h"
#include "../components/Labels.h"
#include "../components/ListEdit.h"
#include "../components/MenuPlacement.h"
#include "../components/Metrics.h"
#include "../components/PageHeader.h"
#include "../components/PathField.h"
#include "../components/PopupDialog.h"
#include "../components/Scrolling.h"
#include "../theme/Icons.h"
#include "../theme/Theme.h"
#include "LinkDownloads.h"

namespace mira_gui {
namespace {

using Entry = DownloadTracker::Entry;
using State = DownloadTracker::State;

bool NeedsUser(const Entry& entry) {
  return entry.state == State::Failed || entry.link_state == "password";
}

bool Waiting(const Entry& entry) {
  return !NeedsUser(entry) && (entry.state == State::Paused || entry.link_state == "queued" ||
                               entry.link_state == "retrying");
}

bool InProgress(const Entry& entry) {
  return entry.state == State::Running && !Waiting(entry);
}

bool IsRunningLink(const DownloadInfo& download) {
  return download.state == "downloading" || download.state == "service" ||
         download.state == "queued" || download.state == "retrying";
}

}  // namespace

DownloadsPage::DownloadsPage(LinkDownloads* links, DownloadTracker* tracker, ArtworkStore* artwork,
                             QWidget* parent)
    : QWidget(parent), links_(links), tracker_(tracker) {
  setObjectName("downloads_page");
  auto* outer = new QVBoxLayout(this);
  outer->setContentsMargins(0, 0, 0, 0);
  outer->setSpacing(0);

  header_ = new PageHeader("Downloads", this);

  pause_all_ = new QPushButton("Pause all", this);
  connect(pause_all_, &QPushButton::clicked, this, [this] {
    const auto& list = links_->Downloads();
    const bool running = std::ranges::any_of(list, IsRunningLink);
    for (const DownloadInfo& download : list) {
      if (running && IsRunningLink(download)) links_->Act(download.id, "pause");
      if (!running && download.state == "paused") links_->Act(download.id, "resume");
    }
  });
  header_->AddControl(pause_all_);
  auto* passwords = new QPushButton("Passwords", this);
  passwords->setToolTip("The archive passwords Mira tries on what it downloads");
  connect(passwords, &QPushButton::clicked, this, &DownloadsPage::EditPasswords);
  header_->AddControl(passwords);
  auto* settings = new IconButton(icons::Glyph::Settings,
                                  "Download settings: speed limit, how many at once", this);
  connect(settings, &QToolButton::clicked, this, &DownloadsPage::SettingsRequested);
  header_->AddControl(settings);
  outer->addWidget(header_);

  auto* scroll = new QScrollArea(this);
  scroll->setObjectName("settings_page");
  scroll->setWidgetResizable(true);
  scroll->setFrameShape(QFrame::NoFrame);
  scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
  SetUpScrolling(scroll, this);
  auto* body = new QWidget();
  body->setObjectName("settings_canvas");
  auto* body_layout = new QVBoxLayout(body);
  body_layout->setContentsMargins(kPageStart, 12, kTopBarEnd, 22);
  body_layout->setSpacing(16);
  empty_ = MakeLabel(body, "Nothing downloading or installing", text::kSubtle);
  empty_->setWordWrap(true);
  body_layout->addWidget(empty_);

  const auto add_section = [&](const QString& heading,
                               std::function<bool(const Entry&)> filter) -> Section& {
    Section section;
    section.card = new Card(heading, body);
    section.list = new DownloadList(tracker_, artwork, DownloadList::Style::Full, section.card);
    section.list->SetFilter(std::move(filter));
    section.card->AddRow(section.list);
    body_layout->addWidget(section.card);
    connect(section.list, &DownloadList::Rebuilt, this, &DownloadsPage::Refresh);
    connect(section.list, &DownloadList::ShowGameRequested, this,
            &DownloadsPage::ShowGameRequested);
    connect(section.list, &DownloadList::LogRequested, this, &DownloadsPage::LogRequested);
    // A row's fix opens something else (Settings, a runner): the page makes way for it.
    connect(section.list, &DownloadList::Leaving, this, &DownloadsPage::CloseRequested);
    connect(section.list, &DownloadList::LinkAction, this,
            [this](const QString& id, const QString& action) {
              links_->Act(id.toStdString(), action.toStdString());
            });
    connect(section.list, &DownloadList::LinkPasswordEntered, this,
            [this](const QString& id, const QString& password) {
              links_->Unskip(id.toStdString());
              links_->SubmitPassword(id.toStdString(), password.toStdString());
            });
    connect(section.list, &DownloadList::LinkMenuRequested, this, &DownloadsPage::ShowLinkMenu);
    connect(section.list, &DownloadList::LinkRemoveRequested, this, [this](const QString& id) {
      const DownloadInfo* download = links_->Find(id.toStdString());
      if (download == nullptr || download->state == "done") return links_->Remove(id.toStdString());
      notify::Confirm(
          this, "Cancel this download?", "What it downloaded so far is deleted", "Cancel download",
          [this, id] { links_->Remove(id.toStdString()); }, /*destructive=*/true);
    });
    sections_.push_back(section);
    return sections_.back();
  };
  add_section("Needs you", NeedsUser);
  add_section("Downloading and installing", InProgress);
  // In the order they'll start, so Move ahead shows.
  DownloadList* waiting = add_section("Waiting", Waiting).list;
  waiting->SetOrder([this](const Entry& entry) {
    const auto& list = links_->Downloads();
    const auto found = std::ranges::find(list, entry.ref.toStdString(), &DownloadInfo::id);
    return entry.kind == DownloadTracker::Kind::Link && found != list.end()
               ? static_cast<int>(found - list.begin())
               : static_cast<int>(list.size());
  });
  Section& finished =
      add_section("Finished", [](const Entry& entry) { return entry.state == State::Finished; });
  auto* clear = new Button("Clear", ButtonKind::Link, finished.card);
  connect(clear, &QPushButton::clicked, this, [this] {
    tracker_->ClearFinished();
    links_->ClearFinished();
  });
  finished.card->AddHeaderWidget(clear);
  body_layout->addStretch(1);
  scroll->setWidget(body);
  outer->addWidget(scroll, /*stretch=*/1);

  connect(tracker_, &DownloadTracker::Changed, this, &DownloadsPage::UpdateHeader);
  connect(tracker_, &DownloadTracker::Progressed, this, &DownloadsPage::UpdateHeader);  // speed
  // The whole list read again: Waiting's order may have changed. Only it, so a password being
  // typed in Needs you keeps its box.
  connect(links_, &LinkDownloads::Changed, waiting, [waiting](const QString& id) {
    if (id.isEmpty()) waiting->Rebuild();
  });
  links_->SeenFailures();
  for (Section& section : sections_) section.list->Rebuild();
}

void DownloadsPage::Refresh() {
  bool any = false;
  for (const Section& section : sections_) {
    section.card->setVisible(section.list->Count() > 0);
    any = any || section.list->Count() > 0;
  }
  empty_->setVisible(!any);
  UpdateHeader();
}

void DownloadsPage::UpdateHeader() {
  double speed = 0;
  int running = 0, waiting = 0, needs_you = 0;
  for (const Entry& entry : tracker_->Entries()) {
    if (NeedsUser(entry)) ++needs_you;
    if (Waiting(entry)) ++waiting;
    if (!InProgress(entry)) continue;
    ++running;
    speed += std::max(0.0, entry.bytes_per_second);
  }
  QStringList parts;
  if (needs_you > 0)
    parts << (needs_you == 1 ? QString("1 needs you") : QString("%1 need you").arg(needs_you));
  if (running > 0) parts << QString("%1 running").arg(running);
  if (waiting > 0) parts << QString("%1 waiting").arg(waiting);
  if (speed > 0) parts << "↓ " + SizeText(static_cast<qint64>(speed)) + "/s";
  header_->SetSubtitle(parts.join("  ·  "));  // when empty, the page's own line says so
  const auto& list = links_->Downloads();
  const bool links_running = std::ranges::any_of(list, IsRunningLink);
  const bool links_paused = std::ranges::any_of(
      list, [](const DownloadInfo& download) { return download.state == "paused"; });
  pause_all_->setText(links_running || !links_paused ? "Pause all" : "Resume all");
  pause_all_->setVisible(links_running || links_paused);
}

void DownloadsPage::EditPasswords() {
  api::GetDownloadPasswordsAsync(this, [this](DownloadPasswordsResult result) {
    if (!result.ok)
      return notify::FailedRequest(this, "Could not read the saved passwords", result.error);
    // On the heap: closing the page during exec() deletes the dialog with it.
    const QPointer<PopupDialog> dialog = new PopupDialog(this, Tone::Info, "Saved passwords");
    dialog->SetMessage("Tried on every encrypted archive, most recently working first.");
    dialog->SetWidth(CardWidth::Narrow);
    auto* list = new ListEdit(ListEdit::Kind::Text, "Add password", dialog);
    QStringList items;
    for (const std::string& password : result.passwords) items << QString::fromStdString(password);
    list->SetItems(items);
    dialog->AddWidget(list);
    dialog->AddButton("Cancel", /*accept=*/false);
    dialog->AddButton("Save", /*accept=*/true, /*default_button=*/true);
    const int answer = dialog->exec();
    if (dialog == nullptr) return;
    std::vector<std::string> edited;
    for (const QString& item : list->Items()) edited.push_back(item.toStdString());
    delete dialog;
    if (answer != QDialog::Accepted) return;
    api::SetDownloadPasswordsAsync(this, edited, [this](StoreActionResult saved) {
      if (!saved.ok) notify::FailedRequest(this, "Could not save the passwords", saved.error);
    });
  });
}

void DownloadsPage::ShowLinkMenu(const QString& id, const QPoint& at) {
  const DownloadInfo* found = links_->Find(id.toStdString());
  if (found == nullptr) return;
  const DownloadInfo download = *found;
  auto* menu = new QMenu(this);
  menu->addAction("Rename…", this, [this, download] {
    const auto name = AskText("Rename download", "The name it gets in your library.",
                              QString::fromStdString(download.name), "Name", "Rename");
    if (name && !name->trimmed().isEmpty())
      links_->Edit(download.id, {{"name", name->trimmed().toStdString()}});
  });
  menu->addAction(
      download.password.empty() ? "Add password…" : "Change password…", this, [this, download] {
        const auto password = AskText(
            "Archive password", "Tried first once it's downloaded, then the saved passwords.",
            QString::fromStdString(download.password), "Archive password", "Save");
        if (password && !password->isEmpty())
          links_->SubmitPassword(download.id, password->toStdString());
      });
  if (!download.store) {
    menu->addAction("Change extraction location…", this, [this, download] {
      const std::string& now =
          download.destination.empty() ? download.folder : download.destination;
      const auto folder =
          AskText("Extraction location",
                  "Where it goes once it's extracted: a library folder, or a folder in one.",
                  QString::fromStdString(now), "Folder", "Save", /*path=*/true);
      if (folder && !folder->isEmpty())
        links_->Edit(download.id, {{"destination", folder->toStdString()}});
    });
  }
  PopupInWindow(menu, at);
}

std::optional<QString> DownloadsPage::AskText(const QString& title, const QString& message,
                                              const QString& value, const QString& placeholder,
                                              const QString& button, bool path) {
  // On the heap: closing the page during exec() deletes the dialog with it.
  const QPointer<PopupDialog> dialog = new PopupDialog(this, Tone::Info, title);
  dialog->SetMessage(message);
  dialog->SetWidth(CardWidth::Narrow);
  auto* edit = new QLineEdit(value, dialog);
  edit->setPlaceholderText(placeholder);
  if (path) {
    dialog->AddWidget(PathRow(edit, [this, edit] {
      return QFileDialog::getExistingDirectory(this, "Extraction location", edit->text());
    }));
  } else {
    dialog->AddWidget(edit);
  }
  dialog->AddButton("Cancel", /*accept=*/false);
  dialog->AddButton(button, /*accept=*/true, /*default_button=*/true);
  const int answer = dialog->exec();
  if (dialog == nullptr) return std::nullopt;
  const QString text = edit->text();
  delete dialog;
  if (answer != QDialog::Accepted) return std::nullopt;
  return text;
}

}  // namespace mira_gui
