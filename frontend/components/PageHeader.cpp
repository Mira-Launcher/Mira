#include "PageHeader.h"

#include <QHBoxLayout>
#include <QLabel>
#include <QVBoxLayout>

#include "../theme/Icons.h"
#include "IconButton.h"
#include "Labels.h"
#include "Metrics.h"

namespace mira_gui {

PageHeader::PageHeader(const QString& title, QWidget* parent) : QWidget(parent) {
  setObjectName("settings_canvas");
  layout_ = new QHBoxLayout(this);
  layout_->setContentsMargins(kPageStart, kPageTop, kTopBarEnd, 6);
  layout_->setSpacing(10);
  auto* titles = new QVBoxLayout();
  titles->setSpacing(2);
  title_row_ = new QHBoxLayout();
  title_row_->setSpacing(12);
  title_ = new QLabel(title, this);
  title_->setObjectName("page_title");
  title_->setMinimumHeight(kTopRowHeight);  // centered on the top row, as the library's tabs are
  title_row_->addWidget(title_);
  title_row_->addStretch(1);
  titles->addLayout(title_row_);
  subtitle_ = MakeLabel(this, QString(), text::kSubtle);
  subtitle_->hide();
  titles->addWidget(subtitle_);
  titles->addStretch(1);  // the title stays at the top beside a taller control
  layout_->addLayout(titles, /*stretch=*/1);
}

void PageHeader::SetTitle(const QString& title) {
  title_->setText(title);
}

QToolButton* PageHeader::SetBack(const QString& tip, const std::function<void()>& back) {
  auto* button = new IconButton(icons::Glyph::ArrowLeft, tip, this);
  connect(button, &QToolButton::clicked, this, back);
  layout_->insertWidget(0, button, 0, Qt::AlignTop);
  return button;
}

void PageHeader::SetSubtitle(const QString& text) {
  subtitle_->setText(text);
  subtitle_->show();  // its line stays while empty, so the page under it never moves
}

void PageHeader::AddBesideTitle(QWidget* widget) {
  widget->setParent(this);
  title_row_->insertWidget(title_row_->count() - 1, widget, 0, Qt::AlignVCenter);
}

void PageHeader::AddControl(QWidget* control) {
  if (controls_ == nullptr) {
    // A row of the title's height, so a smaller control is centered beside it.
    auto* row = new QWidget(this);
    row->setMinimumHeight(kTopRowHeight);
    controls_ = new QHBoxLayout(row);
    controls_->setContentsMargins(0, 0, 0, 0);
    controls_->setSpacing(layout_->spacing());
    layout_->addWidget(row, 0, Qt::AlignTop);
  }
  controls_->addWidget(control, 0, Qt::AlignVCenter);
}

}  // namespace mira_gui
