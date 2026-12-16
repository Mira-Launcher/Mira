#include "ChangeBar.h"

#include <QBoxLayout>
#include <QEvent>
#include <QFrame>
#include <QGraphicsDropShadowEffect>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QWidget>

#include "Button.h"

namespace mira_gui {

ChangeBar::ChangeBar(QWidget* over, bool docked) : QFrame(over), docked_(docked) {
  setObjectName("change_bar");
  layout_ = new QBoxLayout(QBoxLayout::LeftToRight, this);
  layout_->setContentsMargins(docked ? 12 : 16, 8, 8, 8);
  layout_->setSpacing(10);
  text_ = new QLabel(this);
  text_->setWordWrap(docked);
  layout_->addWidget(text_, docked ? 1 : 0);
  buttons_ = new QHBoxLayout();
  buttons_->setSpacing(10);
  buttons_->addStretch(1);
  discard_ = new QPushButton("Discard", this);
  connect(discard_, &QPushButton::clicked, this, &ChangeBar::DiscardClicked);
  buttons_->addWidget(discard_);
  save_ = new Button("Save", ButtonKind::Primary, this);
  save_->setDefault(true);
  connect(save_, &QPushButton::clicked, this, &ChangeBar::SaveClicked);
  buttons_->addWidget(save_);
  if (!docked) layout_->addSpacing(6);
  layout_->addLayout(buttons_);

  if (!docked) {
    auto* shadow = new QGraphicsDropShadowEffect(this);
    shadow->setBlurRadius(28);
    shadow->setOffset(0, 8);
    shadow->setColor(QColor(0, 0, 0, 90));
    setGraphicsEffect(shadow);
    over->installEventFilter(this);
  }
  hide();
}

void ChangeBar::SetCount(int count) {
  SetText(count <= 0   ? QString()
          : count == 1 ? QString("1 unsaved change")
                       : QString("%1 unsaved changes").arg(count));
}

void ChangeBar::SetText(const QString& text, const QString& save, const QString& discard,
                        bool destructive) {
  text_->setText(text);
  save_->setText(save);
  save_->SetKind(destructive ? ButtonKind::Danger : ButtonKind::Primary);
  discard_->setText(discard);
  setVisible(!text.isEmpty());
  if (docked_) {
    Arrange();
  } else if (!text.isEmpty()) {
    adjustSize();
    Place();
    raise();
  }
  emit RoomChanged(text.isEmpty() ? 0 : RoomNeeded());
}

int ChangeBar::RoomNeeded() const {
  return height() + 18;
}

void ChangeBar::SetBusy(bool busy) {
  discard_->setEnabled(!busy);
  save_->setEnabled(!busy);
}

bool ChangeBar::eventFilter(QObject* watched, QEvent* event) {
  if (!docked_ && watched == parentWidget() && event->type() == QEvent::Resize) Place();
  return QFrame::eventFilter(watched, event);
}

void ChangeBar::resizeEvent(QResizeEvent* event) {
  QFrame::resizeEvent(event);
  if (docked_) Arrange();
}

void ChangeBar::Arrange() {
  // The text's one-line width: a word-wrapped label's size hint is already narrowed.
  const int beside = 12 + 8 + text_->fontMetrics().horizontalAdvance(text_->text()) +
                     layout_->spacing() + discard_->sizeHint().width() + buttons_->spacing() +
                     save_->sizeHint().width();
  const bool stacked = beside > width();
  layout_->setDirection(stacked ? QBoxLayout::TopToBottom : QBoxLayout::LeftToRight);
  // Stacked, the text is centered over the two buttons, which share the bar's width.
  layout_->setContentsMargins(stacked ? 8 : 12, 8, 8, 8);
  text_->setAlignment(stacked ? Qt::AlignCenter : Qt::AlignLeft | Qt::AlignVCenter);
  buttons_->setStretch(0, stacked ? 0 : 1);
  buttons_->setStretch(1, stacked ? 1 : 0);
  buttons_->setStretch(2, stacked ? 1 : 0);
}

void ChangeBar::Place() {
  const QWidget* over = parentWidget();
  move((over->width() - width()) / 2, over->height() - height() - 18);
}

}  // namespace mira_gui
