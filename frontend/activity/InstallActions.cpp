#include "InstallActions.h"

#include <QMenu>

#include "../app/Notify.h"
#include "../client/Jobs.h"
#include "../client/api/Stores.h"

namespace mira_gui {

bool AddInstallActions(QMenu& menu, QWidget* parent, const DownloadTracker& tracker,
                       const DownloadTracker::Entry* entry) {
  if (entry == nullptr) return false;
  const QString what = entry->update ? "update" : "install";
  const std::string source = entry->source.toStdString();
  const std::string ref = entry->ref.toStdString();
  if (entry->state == DownloadTracker::State::Paused) {
    menu.addAction("Resume " + what, parent, [parent, source, ref, update = entry->update] {
      api::InstallStoreTitleAsync(parent, source, ref, update, [parent](StoreActionResult result) {
        if (!result.ok) notify::FailedRequest(parent, "Could not resume it", result.error);
      });
    });
    menu.addAction("Cancel " + what, parent, [parent, source, ref] {
      api::DiscardPausedInstallAsync(parent, source, ref, [parent](StoreActionResult result) {
        if (!result.ok) notify::FailedRequest(parent, "Could not cancel it", result.error);
      });
    });
    return true;
  }
  const QString job = tracker.JobFor(*entry);
  if (job.isEmpty()) return false;
  if (DownloadTracker::CanPause(*entry)) {
    menu.addAction("Pause " + what, parent, [parent, source, ref] {
      api::PauseStoreInstallAsync(parent, source, ref, [parent](StoreActionResult result) {
        if (!result.ok) notify::FailedRequest(parent, "Could not pause it", result.error);
      });
    });
  }
  menu.addAction("Cancel " + what, parent, [parent, &tracker, key = entry->key] {
    const DownloadTracker::Entry* now = tracker.Find(key);
    if (now == nullptr) return;  // finished meanwhile
    CancelInstall(parent, tracker, *now, [parent](ApiError error) {
      notify::FailedRequest(parent, "Could not cancel it", error);
    });
  });
  return true;
}

void CancelInstall(QWidget* parent, const DownloadTracker& tracker,
                   const DownloadTracker::Entry& entry, std::function<void(ApiError)> failed) {
  const std::string job = tracker.JobFor(entry).toStdString();
  if (job.empty()) return;
  const auto cancel = [parent, job, failed] {
    jobs::Cancel(parent, job, [failed](ApiError error) {
      if (!error.message.empty() && failed) failed(error);
    });
  };
  const QString loses = tracker.CancelLoses(entry);
  if (loses.isEmpty()) return cancel();
  notify::Confirm(parent, QString("Cancel this %1?").arg(entry.update ? "update" : "install"),
                  loses, entry.update ? "Cancel update" : "Cancel install", cancel,
                  /*destructive=*/true);
}

}  // namespace mira_gui
