#pragma once

#include <QElapsedTimer>
#include <QTimer>
#include <functional>
#include <vector>

#include "Page.h"

namespace mira_gui::bigscreen {

// Settings for the couch: a short list of sub pages (controller, screen and sound,
// apps, system, power) and Exit.
class SettingsPage : public Page {
  Q_OBJECT

 public:
  explicit SettingsPage(BigScreenWindow* window);

  bool Navigate(Nav nav) override;
  QList<Hint> Hints() const override;
  void Shown() override;
  void PrefsChanged() override { update(); }
  // Opens the sub page with this title, as if picked from the main list.
  void OpenTitled(const QString& title);

 protected:
  void paintEvent(QPaintEvent* event) override;
  void hideEvent(QHideEvent* event) override;

 private:
  struct Row {
    QString section;
    QString label;
    QString help;
    // A setting's value, and how Left/Right (-1/+1) change it; empty for an action.
    std::function<QString()> value;
    std::function<void(int)> change;
    // What A does on an action row.
    std::function<void()> act;
    // The sub page A opens, or -1.
    int page = -1;
    // Whether the row applies now; empty for always.
    std::function<bool()> shown;
  };
  struct SubPage {
    QString title;
    std::vector<Row> rows;
  };

  void Build();
  void PaintTest(QPainter& painter, double u);

  void Open(int page);
  void Close();
  // The rows of the page shown that apply now.
  std::vector<Row> rows() const;
  // focus_ within `rows`: a setting changed elsewhere can leave the page with fewer.
  int FocusIn(const std::vector<Row>& rows) const;

  std::vector<Row> main_rows_;
  std::vector<SubPage> pages_;
  // The sub page shown, or -1 for the main list.
  int page_ = -1;
  int focus_ = 0;
  // Where the main list was, to return to.
  int main_focus_ = 0;
  // The button test: every button lit while it's held.
  bool testing_ = false;
  QTimer test_refresh_;
  QElapsedTimer test_back_;
};

}  // namespace mira_gui::bigscreen
