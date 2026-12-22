#pragma once

#include <QDateTime>
#include <QObject>
#include <QString>
#include <string>
#include <vector>

#include "../client/Types.h"

namespace mira_gui {

// Same resolution `mira` uses (src/cli/main.cpp): mirad next to
// own_binary_dir if present there (true inside an AppImage, where mirad and
// mira-gui sit in the same usr/bin/), else a bare name for QProcess/PATH
// lookup. A free function so it's testable without spawning anything.
QString ResolveMiradPath(const QString& own_binary_dir);

// Whether the mirad that answered `health` is the build `version` and `commit` name. A different
// one (an update or reinstall leaves the old one running) is replaced.
bool SameBuild(const HealthStatus& health, const std::string& version, const std::string& commit);

// Whether a mirad that just went down is started again, `restarts` being when it was before. Not
// one that keeps going down: three times in five minutes.
bool MayRestart(const std::vector<QDateTime>& restarts, const QDateTime& now);

// Implements docs/backend.md's "frontend-managed" daemon path: if
// mirad is already reachable and the same build, use it. If not, spawn it next to this
// binary (after stopping a different build) and supervise it, but only tear down a daemon *we*
// started; one found already running (systemd or otherwise) is left alone however this
// frontend exits.
class DaemonSupervisor : public QObject {
  Q_OBJECT
 public:
  explicit DaemonSupervisor(QObject* parent = nullptr);
  ~DaemonSupervisor() override;

  // The app's one, made by main(); null in tests.
  static DaemonSupervisor* Instance();

  void EnsureRunning();
  // While set, mirad is being stopped on purpose, so it isn't started again.
  void ExpectStop(bool expect) { expect_stop_ = expect; }
  // A mirad this frontend started, or 0.
  qint64 Pid() const { return pid_; }
  // Leaves that mirad running, for the mira-gui that replaces this one to stop.
  void HandOff();

 signals:
  // The first one ends start-up; Restarted and Lost are for a mirad that went down after it.
  void Ready();
  void Restarted();
  void Lost(QString error);  // it couldn't be started again, or keeps going down
  void Failed(QString error);
  void Outdated(int api);  // a running mirad of another API version wouldn't stop

 private:
  void Restart();
  void SetReady();
  void Fail(const QString& error);
  void Start();
  void PollHealth(int attempts_left);
  void AwaitStopped(int attempts_left, int api);
  void StopIfSelfStarted();

  bool starting_ = false;  // EnsureRunning has not answered yet
  bool was_ready_ = false;
  bool expect_stop_ = false;
  bool lost_ = false;  // Lost was said: not started again until the user asks, or it's back
  std::vector<QDateTime> restarts_;
  qint64 pid_ = 0;  // a mirad this frontend started, or was handed
};

}  // namespace mira_gui
