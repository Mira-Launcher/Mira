#include <doctest.h>

#include <QDir>
#include <QFile>
#include <QTemporaryDir>

#include "app/DaemonSupervisor.h"

using namespace mira_gui;

TEST_CASE("ResolveMiradPath prefers a mirad next to the binary, else looks it up on PATH") {
  QTemporaryDir dir;
  REQUIRE(dir.isValid());
  CHECK(ResolveMiradPath(dir.path()).toStdString() == "mirad");

  QFile mirad(dir.filePath("mirad"));
  REQUIRE(mirad.open(QIODevice::WriteOnly));
  mirad.close();

  CHECK(ResolveMiradPath(dir.path()).toStdString() == (dir.path() + "/mirad").toStdString());
}

TEST_CASE("Only a mirad of this very build is kept; an older one or another commit is replaced") {
  HealthStatus health{.reachable = true, .api = kExpectedApiVersion};
  CHECK_FALSE(SameBuild(health, "0.22.0", "abc"));  // from before mirad named its build
  health.version = "0.22.0";
  health.commit = "abc";
  CHECK(SameBuild(health, "0.22.0", "abc"));
  CHECK_FALSE(SameBuild(health, "0.22.0", "def"));  // a dev build of a later commit
  CHECK_FALSE(SameBuild(health, "0.23.0", "abc"));
}

TEST_CASE("A mirad that went down is started again, unless it keeps going down") {
  const QDateTime now = QDateTime::currentDateTimeUtc();
  CHECK(MayRestart({}, now));
  CHECK(MayRestart({now.addSecs(-60), now.addSecs(-10)}, now));
  CHECK_FALSE(MayRestart({now.addSecs(-60), now.addSecs(-30), now.addSecs(-10)}, now));
  CHECK(MayRestart({now.addSecs(-3600), now.addSecs(-30), now.addSecs(-10)}, now));
}
