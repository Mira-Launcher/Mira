#pragma once

#include <QKeySequence>
#include <QWidget>
#include <functional>

namespace mira_gui {

// A shortcut drawn as keycaps. Click it (or press Enter or Space on it) and
// press the new keys to rebind it; Esc cancels, Backspace leaves it with none.
class ShortcutEdit : public QWidget {
  Q_OBJECT

 public:
  explicit ShortcutEdit(const QKeySequence& keys, QWidget* parent = nullptr);

  QKeySequence Keys() const { return keys_; }
  void SetKeys(const QKeySequence& keys);
  QSize sizeHint() const override;

  // Asked before keys pressed are taken: what has them already, or empty. The field then says
  // they're taken, with what has them as its tooltip, until other keys are pressed.
  std::function<QString(const QKeySequence&)> taken_by;

 signals:
  void Changed(const QKeySequence& keys);

 protected:
  void paintEvent(QPaintEvent* event) override;
  void mousePressEvent(QMouseEvent* event) override;
  void keyPressEvent(QKeyEvent* event) override;
  void focusOutEvent(QFocusEvent* event) override;
  bool event(QEvent* event) override;

 private:
  void SetRecording(bool recording);
  QStringList Caps() const;
  QString Prompt() const;

  QKeySequence keys_;
  bool recording_ = false;
  QString refused_;  // the last keys pressed, when something else has them
};

}  // namespace mira_gui
