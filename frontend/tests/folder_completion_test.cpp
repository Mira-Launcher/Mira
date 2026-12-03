#include <doctest.h>

#include <QDir>
#include <QFile>
#include <QTemporaryDir>

#include "components/FolderCompletion.h"

namespace {
void Touch(const QString& path) {
  QDir().mkpath(QFileInfo(path).path());
  QFile file(path);
  REQUIRE(file.open(QIODevice::WriteOnly));
}
}  // namespace

TEST_CASE("Folder completion offers the typed folder's entries and never leaves the root") {
  QTemporaryDir base;
  REQUIRE(base.isValid());
  const QDir root(base.filePath("Celeste"));
  Touch(root.filePath("Celeste.exe"));
  Touch(root.filePath("_CommonRedist/vcredist_x64.exe"));
  Touch(root.filePath("_CommonRedist/DirectX/DXSETUP.exe"));
  Touch(base.filePath("outside.exe"));

  // Folders first, marked with '/', then files.
  CHECK(mira_gui::FolderEntries(root.path(), "") == QStringList{"_CommonRedist/", "Celeste.exe"});
  CHECK(mira_gui::FolderEntries(root.path(), "Cel") ==
        QStringList{"_CommonRedist/", "Celeste.exe"});
  // Typing a folder lists inside it, as paths from the root.
  CHECK(mira_gui::FolderEntries(root.path(), "_CommonRedist/vc") ==
        QStringList{"_CommonRedist/DirectX/", "_CommonRedist/vcredist_x64.exe"});
  CHECK(mira_gui::FolderEntries(root.path(), "../").isEmpty());
  CHECK(mira_gui::FolderEntries(root.path(), "_CommonRedist/../../").isEmpty());
  CHECK(mira_gui::FolderEntries(root.path(), "/usr/").isEmpty());
  CHECK(mira_gui::FolderEntries(QString(), "").isEmpty());
}
