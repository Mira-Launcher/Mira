#include "RunnerUpdater.h"

#include <QWidget>

#include "../activity/DownloadTracker.h"
#include "../app/Notify.h"
#include "../client/api/Runners.h"
#include "../components/PopupDialog.h"
#include "../components/Switch.h"

namespace mira_gui {

RunnerUpdater::RunnerUpdater(DownloadTracker* downloads, QWidget* window)
    : QObject(window), downloads_(downloads), window_(window) {
  connect(downloads_, &DownloadTracker::Changed, this, &RunnerUpdater::DownloadChanged);
}

void RunnerUpdater::Update(const Build& old, const std::string& release,
                           std::function<void(const Started&)> started) {
  api::ListRunnerGamesAsync(
      this, old.reference,
      [this, old, release, started = std::move(started)](RunnerGamesResult result) {
        if (!result.ok) return started({.error = result.error});
        std::vector<RunnerGame> pinned;
        for (const RunnerGame& game : result.games) {
          if (game.picked_by_user) pinned.push_back(game);
        }
        if (pinned.empty()) return Start(old, release, {}, false, started);

        const QString from = QString::fromStdString(old.label);
        auto* dialog = new PopupDialog(window_, Tone::Info, "Update " + from);
        dialog->SetMessage(pinned.size() == 1
                               ? QString("This game was set to %1 by hand, so it stays on it. "
                                         "Switch it on to move it to the new build.")
                                     .arg(from)
                               : QString("These games were set to %1 by hand, so they stay on it. "
                                         "Switch on the ones to move to the new build.")
                                     .arg(from));
        std::vector<std::pair<std::string, Switch*>> picks;
        for (const RunnerGame& game : pinned) {
          picks.emplace_back(game.id, dialog->AddSwitch(QString::fromStdString(game.name)));
        }
        dialog->AddButton("Cancel", /*accept=*/false);
        dialog->AddButton("Update", /*accept=*/true, /*default_button=*/true);
        emit Asking();
        dialog->Ask([this, old, release, started, picks, count = pinned.size()](int answer) {
          if (answer != QDialog::Accepted) return started({.cancelled = true});
          std::vector<std::string> also_move;
          for (const auto& [id, pick] : picks) {
            if (pick->isChecked()) also_move.push_back(id);
          }
          Start(old, release, also_move, also_move.size() < count, started);
        });
      });
}

void RunnerUpdater::Start(const Build& old, const std::string& release,
                          std::vector<std::string> also_move, bool stays_used,
                          std::function<void(const Started&)> started) {
  replacing_[release] = {old, stays_used};
  api::UpdateRunnerAsync(
      this, old.reference, also_move,
      [this, release, started = std::move(started)](RunnerDownloadResult result) {
        if (!result.ok) replacing_.erase(release);
        started({.ok = result.ok, .error = result.error});
      });
}

void RunnerUpdater::DownloadChanged(const QString& key) {
  if (!key.startsWith("runner:")) return;
  const DownloadTracker::Entry* entry = downloads_->Find(key);
  if (entry == nullptr) return;
  if (entry->state == DownloadTracker::State::Failed) replacing_.erase(entry->ref.toStdString());
  if (entry->state != DownloadTracker::State::Finished) return;
  const auto it = replacing_.find(entry->ref.toStdString());
  if (it == replacing_.end()) return;
  const Replacing done = it->second;
  replacing_.erase(it);
  // Removing a build still in use would move its games off it.
  if (done.stays_used) return;
  const Build old = done.old;
  emit Asking();
  notify::Confirm(
      window_, "Update finished",
      QString("Everything that used %1 now uses %2. Remove %1?")
          .arg(QString::fromStdString(old.label), downloads_->NameFor(*entry)),
      "Remove",
      [this, old] {
        api::DeleteRunnerAsync(this, old.kind, old.name, [this](RunnerRemoveResult result) {
          if (!result.ok)
            notify::FailedRequest(window_, "Could not remove the old build", result.error);
        });
      },
      /*destructive=*/true);
}

}  // namespace mira_gui
