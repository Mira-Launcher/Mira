#include <doctest.h>

#include <QTest>

#include "NavWindow.h"
#include "components/ShortcutEdit.h"

using namespace mira_gui;

TEST_CASE("Keys another action has aren't taken, and the next ones pressed are") {
  nav_test::App();
  const QKeySequence own(Qt::CTRL | Qt::Key_K), taken(Qt::CTRL | Qt::Key_F),
      open(Qt::CTRL | Qt::Key_J);
  ShortcutEdit edit(own);
  edit.taken_by = [&](const QKeySequence& keys) {
    return keys == taken ? "Focus the search box" : QString();
  };
  int changes = 0;
  QObject::connect(&edit, &ShortcutEdit::Changed, &edit, [&] { ++changes; });
  edit.show();

  QTest::keyClick(&edit, Qt::Key_Return);
  QTest::keyClick(&edit, Qt::Key_F, Qt::ControlModifier);
  CHECK(edit.Keys() == own);
  CHECK(changes == 0);
  CHECK(edit.toolTip() == "Focus the search box");

  QTest::keyClick(&edit, Qt::Key_J, Qt::ControlModifier);
  CHECK(edit.Keys() == open);
  CHECK(changes == 1);
  CHECK(edit.toolTip() != "Focus the search box");
}
