#pragma once

#include <vector>

#include "Page.h"

namespace mira_gui::bigscreen {

// The library's tags in a list on the left, in the desktop Tags page's order, and the focused
// tag's games as a cover grid beside it. Right moves into the games, Left or Back out again.
class TagsPage : public Page {
  Q_OBJECT

 public:
  explicit TagsPage(BigScreenWindow* window);

  bool Navigate(Nav nav) override;
  QList<Hint> Hints() const override;
  void Shown() override;

 protected:
  // A library change while out of sight (another page, big screen hidden for a game) waits for it.
  void showEvent(QShowEvent* event) override;
  void paintEvent(QPaintEvent* event) override;

 private:
  bool library_stale_ = false;
  struct Tag {
    QString name;
    bool folder = false;
    std::vector<Item> items;
  };
  void Rebuild();
  void FocusChanged();
  const Tag& Current() const { return tags_[size_t(tag_)]; }
  // The grid's area and columns, its tiles about as wide as Home's.
  QRectF GridArea() const;
  int Columns() const;
  void PaintList(QPainter& painter) const;

  std::vector<Tag> tags_;
  int tag_ = 0;
  int game_ = 0;
  bool in_games_ = false;
};

}  // namespace mira_gui::bigscreen
