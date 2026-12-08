#pragma once

#include <QWidget>
#include <map>
#include <string>
#include <vector>

#include "../client/Async.h"
#include "../client/Types.h"

class QBoxLayout;
class QComboBox;
class QLineEdit;
class QLabel;
class QPushButton;

namespace mira_gui {

class RunnerUpdater;

class DownloadTracker;
class Segmented;
class Card;

// The library window's Runners page: the Proton or Wine builds installed,
// which one Windows games default to, updates for them, the builds available
// to download from each source, and the tools runners need.
// Rebuilt on every open, so it starts from mirad's current state.
class RunnersPage : public QWidget {
  Q_OBJECT

 public:
  RunnersPage(DownloadTracker* downloads, RunnerUpdater* updater, QWidget* parent = nullptr);

  // The whole library, to say how many games use each build.
  void SetGames(const std::vector<GameSummary>& games);

 protected:
  void resizeEvent(QResizeEvent* event) override;

 private:
  std::string CurrentKind() const;
  void Refresh();
  void RefreshInstalled();
  void RefreshCatalog();
  void RefreshSources();
  void RefreshUpdates();
  void RefreshTools();
  void RebuildInstalled();
  void RebuildCatalog();
  void RebuildTools();
  void Update(const RunnerInfo& runner, const RunnerUpdate& update);
  void SetupTool(const RunnerTool& tool);
  QString SourceLabel(const std::string& id) const;
  void SetDefault(const std::string& reference);
  void Remove(const RunnerInfo& runner);
  // `button` is enabled again if the download doesn't start.
  void Download(const std::string& tag, QPushButton* button);
  void DownloadChanged(const QString& key);
  void SetStatus(const QString& text, bool error = false);

  DownloadTracker* downloads_ = nullptr;
  RunnerUpdater* updater_ = nullptr;
  Segmented* kinds_ = nullptr;     // proton or wine
  QBoxLayout* columns_ = nullptr;  // side by side, or stacked on a narrow window
  Card* installed_ = nullptr;
  bool installed_error_ = false;  // the status shows a failed runner list
  async::Latest updates_reply_, tools_reply_, default_reply_, runners_reply_;
  QLabel* default_note_ = nullptr;
  Card* catalog_ = nullptr;
  QComboBox* source_ = nullptr;
  QLineEdit* search_ = nullptr;  // filters releases_; empty shows the newest few
  Card* tools_card_ = nullptr;   // shown only while a tool is missing
  QLabel* status_ = nullptr;

  std::vector<GameSummary> games_;
  std::vector<RunnerInfo> runners_;                               // every kind, as last listed
  std::vector<RunnerRelease> releases_;                           // the chosen source's
  std::map<std::string, std::vector<RunnerSourceInfo>> sources_;  // by kind
  std::vector<RunnerUpdate> updates_;
  std::vector<RunnerTool> tools_;
  // Each downloading catalog row's progress, by download key, so a new percent
  // doesn't rebuild the list. Reset by RebuildCatalog.
  std::map<QString, QWidget*> progress_rows_;
  bool catalog_loaded_ = false;
  bool runners_loaded_ = false;  // the installed list has come at least once
  std::string default_windows_;  // default_runner.windows
};

}  // namespace mira_gui
