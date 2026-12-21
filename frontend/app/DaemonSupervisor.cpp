#include "DaemonSupervisor.h"

#include <QCoreApplication>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QThread>
#include <QTimer>
#include <algorithm>
#include <csignal>
#include <utility>

#include "../client/EventHub.h"
#include "../client/api/Config.h"
#include "../client/api/Library.h"

#ifndef MIRA_VERSION
#define MIRA_VERSION "dev"
#endif
#ifndef MIRA_COMMIT
#define MIRA_COMMIT ""
#endif

namespace mira_gui {

namespace {
constexpr int kPollIntervalMs = 150;
constexpr int kPollAttempts = 200;  // ~30s: an older mirad may still be stopping, and the first
                                    // start after an update migrates
constexpr int kMaxRestarts = 3;
constexpr int kRestartWindowS = 5 * 60;
DaemonSupervisor* instance = nullptr;
constexpr const char* kHandOffVariable = "MIRA_DAEMON_PID";  // set by display::Restart

// Nothing watches a detached mirad, so its pid may have gone to another process since.
bool IsMirad(qint64 pid) {
  QFile comm(QString("/proc/%1/comm").arg(pid));
  return comm.open(QIODevice::ReadOnly) && comm.readAll().trimmed() == "mirad";
}
}  // namespace

QString ResolveMiradPath(const QString& own_binary_dir) {
  const QString candidate = own_binary_dir + "/mirad";
  return QFileInfo::exists(candidate) ? candidate : QString("mirad");
}

bool SameBuild(const HealthStatus& health, const std::string& version, const std::string& commit) {
  return health.version == version && health.commit == commit;
}

bool MayRestart(const std::vector<QDateTime>& restarts, const QDateTime& now) {
  return std::ranges::count_if(restarts, [&now](const QDateTime& at) {
           return at.secsTo(now) < kRestartWindowS;
         }) < kMaxRestarts;
}

DaemonSupervisor* DaemonSupervisor::Instance() {
  return instance;
}

DaemonSupervisor::DaemonSupervisor(QObject* parent) : QObject(parent) {
  instance = this;
  // The event stream is open for as long as mirad runs, so its drop is the first sign of a crash.
  connect(EventHub::Instance(), &EventHub::Unreachable, this, &DaemonSupervisor::Restart);
  connect(EventHub::Instance(), &EventHub::ConnectionChanged, this, [this](bool connected) {
    if (connected) lost_ = false;  // started by someone else
  });
  connect(qApp, &QCoreApplication::aboutToQuit, this, &DaemonSupervisor::StopIfSelfStarted);
}

DaemonSupervisor::~DaemonSupervisor() {
  if (instance == this) instance = nullptr;
  StopIfSelfStarted();
}

void DaemonSupervisor::Restart() {
  if (!was_ready_ || starting_ || expect_stop_ || lost_) return;
  starting_ = true;
  api::CheckHealthAsync(this, [this](HealthStatus status) {
    if (status.reachable && status.api != kExpectedApiVersion)
      return Fail("Another version of it is running now. Close Mira and open it again.");
    // Only the stream dropped, or something else started it again.
    if (status.reachable || expect_stop_) {
      starting_ = false;
      return;
    }
    const QDateTime now = QDateTime::currentDateTimeUtc();
    if (!MayRestart(restarts_, now))
      return Fail("It stopped several times in a few minutes, so it wasn't started again");
    restarts_.push_back(now);
    qWarning("mirad went away; starting it again");
    Start();
  });
}

void DaemonSupervisor::SetReady() {
  starting_ = false;
  lost_ = false;
  if (std::exchange(was_ready_, true)) {
    emit Restarted();
  } else {
    emit Ready();
  }
}

void DaemonSupervisor::Fail(const QString& error) {
  starting_ = false;
  if (was_ready_) {
    lost_ = true;
    emit Lost(error);
  } else {
    emit Failed(error);
  }
}

void DaemonSupervisor::EnsureRunning() {
  if (starting_) return;  // a second request would spawn a second mirad
  starting_ = true;
  // Handed over by the frontend this one replaced.
  const qint64 handed = qEnvironmentVariable(kHandOffVariable).toLongLong();
  qunsetenv(kHandOffVariable);
  api::CheckHealthAsync(this, [this, handed](HealthStatus status) {
    if (status.reachable) {
      if (handed > 0) pid_ = handed;
      if (status.api == kExpectedApiVersion && SameBuild(status, MIRA_VERSION, MIRA_COMMIT)) {
        SetReady();
        return;
      }
      // Games keep running and are adopted by the new one.
      qInfo("replacing mirad %s (%s), API %d, with this build's", status.version.c_str(),
            status.commit.c_str(), status.api);
      const int api = status.api;
      api::ShutdownDaemonAsync(this, [this, api] { AwaitStopped(kPollAttempts, api); });
      return;
    }
    Start();
  });
}

void DaemonSupervisor::AwaitStopped(int attempts_left, int api) {
  api::CheckHealthAsync(this, [this, attempts_left, api](HealthStatus status) {
    if (!status.reachable) {
      pid_ = 0;  // a handed-over pid named the mirad that just stopped
      return Start();
    }
    if (attempts_left > 0) {
      QTimer::singleShot(kPollIntervalMs, this,
                         [this, attempts_left, api] { AwaitStopped(attempts_left - 1, api); });
      return;
    }
    // Another build of the same API still works; another API doesn't.
    if (api == kExpectedApiVersion) return SetReady();
    starting_ = false;
    emit Outdated(api);
  });
}

void DaemonSupervisor::Start() {
  const QString mirad_path = ResolveMiradPath(QCoreApplication::applicationDirPath());
  // Detached, so a restart of this frontend (display::Restart) can hand it to the next one.
  // The socket this frontend talks to: mirad ignores $MIRA_SOCKET, which can move it.
  QProcess process;
  process.setProgram(mirad_path);
  process.setArguments({"--socket", QString::fromStdString(api::ResolveSocketPath())});
  qint64 pid = 0;
  if (!process.startDetached(&pid)) {
    Fail(QString("could not start %1 (%2)").arg(mirad_path, process.errorString()));
    return;
  }
  pid_ = pid;
  PollHealth(kPollAttempts);
}

void DaemonSupervisor::PollHealth(int attempts_left) {
  api::CheckHealthAsync(this, [this, attempts_left](HealthStatus status) {
    if (status.reachable) {
      SetReady();
      return;
    }
    if (was_ready_ && !IsMirad(pid_)) {  // went down again already
      starting_ = false;
      Restart();
      return;
    }
    if (attempts_left <= 0) {
      Fail("mirad did not become reachable after starting it");
      return;
    }
    QTimer::singleShot(kPollIntervalMs, this,
                       [this, attempts_left] { PollHealth(attempts_left - 1); });
  });
}

void DaemonSupervisor::HandOff() {
  pid_ = 0;
}

void DaemonSupervisor::StopIfSelfStarted() {
  const qint64 pid = std::exchange(pid_, 0);
  if (pid <= 0 || !IsMirad(pid) || ::kill(pid_t(pid), SIGTERM) != 0) return;
  for (int i = 0; i < 20 && IsMirad(pid); ++i) QThread::msleep(100);
  if (IsMirad(pid)) ::kill(pid_t(pid), SIGKILL);
}

}  // namespace mira_gui
