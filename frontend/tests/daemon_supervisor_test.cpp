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
