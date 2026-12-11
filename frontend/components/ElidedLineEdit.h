#pragma once

#include <QLineEdit>

namespace mira_gui {

// A text field that, while it isn't being edited and its text doesn't fit, shows the text with
// its middle cut ("https://raw.github…/list.json"), the whole of it in the tooltip.
class ElidedLineEdit : public QLineEdit {
  Q_OBJECT

 public:
  explicit ElidedLineEdit(QWidget* parent = nullptr);

 protected:
  void paintEvent(QPaintEvent* event) override;
};

}  // namespace mira_gui
