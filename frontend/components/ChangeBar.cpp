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
  auto* buttons = new QHBoxLayout();
  buttons->setSpacing(10);
  buttons->addStretch(1);
  discard_ = new QPushButton("Discard", this);
  connect(discard_, &QPushButton::clicked, this, &ChangeBar::DiscardClicked);
  buttons->addWidget(discard_);
  save_ = new Button("Save", ButtonKind::Primary, this);
  save_->setDefault(true);
  connect(save_, &QPushButton::clicked, this, &ChangeBar::SaveClicked);
  buttons->addWidget(save_);
  if (!docked) layout_->addSpacing(6);
  layout_->addLayout(buttons);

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
  const QMargins margins = layout_->contentsMargins();
  const int beside = margins.left() + margins.right() + text_->sizeHint().width() +
                     layout_->spacing() + discard_->sizeHint().width() + 10 +
                     save_->sizeHint().width();
  const auto direction = beside <= width() ? QBoxLayout::LeftToRight : QBoxLayout::TopToBottom;
  if (layout_->direction() != direction) layout_->setDirection(direction);
}

void ChangeBar::Place() {
  const QWidget* over = parentWidget();
  move((over->width() - width()) / 2, over->height() - height() - 18);
}

}  // namespace mira_gui
