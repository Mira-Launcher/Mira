#pragma once

#include <QLabel>
#include <QWidget>

namespace mira_gui {

class Card;
class ColumnGrid;

// One settings page, a section of the settings scroll (SettingsNavWidget): a title over its cards
// in as many columns as fit, up to three, starting where a full page's first column does
// (ColumnGrid).
class SettingsPage : public QWidget {
  Q_OBJECT

 public:
  explicit SettingsPage(const QString& title, QWidget* parent = nullptr);

  Card* AddCard(const QString& title);
  void AddWidget(QWidget* widget);
  // With `columns` columns, `widget` goes in column `column`, in the order placed; a page that
  // places nothing flows its cards down one column and on into the next.
  void Place(QWidget* widget, int columns, int column);
  QString Title() const;
  // A small heading above the title, for the first page of a nav group.
  void SetGroupHeading(const QString& text);
  QString Group() const { return group_; }
  // Splits the cards into columns again from their current heights.
  void Rearrange();
  // For pages sharing rows (PageRows): the columns it would fill, the frame a width holds, its
  // height in at most `cap` columns, and the cap it's laid out with.
  int WantedColumns() const;
  int FrameColumns(int width) const;
  int FrameColumnWidth(int width) const;
  int HeightFor(int width, int cap) const;
  void SetColumnsCap(int columns);

 private:
  ColumnGrid* grid_ = nullptr;
  QLabel* title_ = nullptr;
  QString group_;
};

}  // namespace mira_gui
