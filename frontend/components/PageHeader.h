#pragma once

#include <QString>
#include <QWidget>
#include <functional>

class QHBoxLayout;
class QLabel;
class QToolButton;

namespace mira_gui {

// The top of a page of the window (Runners, Downloads, Tags, a game picker): an optional back
// arrow, its title, an optional line under it, and its own controls on the right, on the page's
// canvas with the page's margins.
class PageHeader : public QWidget {
  Q_OBJECT

 public:
  explicit PageHeader(const QString& title, QWidget* parent = nullptr);

  void SetTitle(const QString& title);
  // A back arrow before the title, with `tip`, which runs `back`.
  QToolButton* SetBack(const QString& tip, const std::function<void()>& back);
  // The line under the title ("2 waiting"); once set, it keeps its room while empty.
  void SetSubtitle(const QString& text);
  // A field or label right after the title, on its line (a new tag's name).
  void AddBesideTitle(QWidget* widget);
  // A control at the right end, after the ones added before it, kept to the top.
  void AddControl(QWidget* control);

 private:
  QHBoxLayout* layout_ = nullptr;
  QHBoxLayout* title_row_ = nullptr;
  QHBoxLayout* controls_ = nullptr;
  QLabel* title_ = nullptr;
  QLabel* subtitle_ = nullptr;
};

}  // namespace mira_gui
