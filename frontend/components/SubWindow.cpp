#include "SubWindow.h"

#include <QEvent>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QPushButton>
#include <QScrollArea>
#include <QTimer>

#include "SheetCard.h"

namespace mira_gui {

namespace {
constexpr int kMargin = 24;
}  // namespace

SubWindow::SubWindow(QWidget* from, const QString& title, const QString& subtitle, CardWidth width)
    : ModalOverlay(from->window()) {
  CoverWindow(from->window());
  auto* outer = new QGridLayout(this);
  outer->setContentsMargins(kMargin, kMargin, kMargin, kMargin);
  card_ = new SheetCard(QString(), this);
  card_->SetWidth(width);
  card_->SetHeading(title, subtitle);
  card_->SetClose("Close", [this] { Close(); });
  card_->SetScrollable();
  outer->addWidget(card_, 0, 0, Qt::AlignCenter);
  auto* done = new QPushButton("Done", card_);
  done->setDefault(true);
  connect(done, &QPushButton::clicked, this, &SubWindow::Close);
  card_->ButtonRow()->addWidget(done);
  on_backdrop_clicked = [this] { Close(); };
  on_escape = [this] { Close(); };
  // The keyboard's Esc, even while a field in it has the focus.
  installEventFilter(this);
}

void SubWindow::AddHeaderWidget(QWidget* widget) {
  card_->AddHeaderWidget(widget);
}

QHBoxLayout* SubWindow::ButtonRow() {
  return card_->ButtonRow();
}

void SubWindow::Open() {
  card_->layout()->activate();
  FitHeight();
  show();
  // Again once shown, when every row knows its real height.
  QTimer::singleShot(0, this, &SubWindow::FitHeight);
  raise();
  card_->setFocus();
}

void SubWindow::Close() {
  if (closing_) return;
  closing_ = true;
  emit Closing();
  hide();
  deleteLater();
}

void SubWindow::FitHeight() {
  QScrollArea* scroll = card_->Scroll();
  QWidget* rows = scroll->widget();
  rows->adjustSize();
  // The card less its scroll, plus the rows at their own height: no empty space under them.
  const int chrome = card_->sizeHint().height() - scroll->sizeHint().height();
  const int natural = chrome + rows->sizeHint().height();
  const int room = std::max(200, height() - 2 * kMargin);
  card_->setFixedHeight(std::min(natural, room));
}

bool SubWindow::eventFilter(QObject* watched, QEvent* event) {
  if (event->type() == QEvent::ShortcutOverride || event->type() == QEvent::KeyPress) {
    auto* key = static_cast<QKeyEvent*>(event);
    if (key->key() == Qt::Key_Escape && key->modifiers() == Qt::NoModifier) {
      if (event->type() == QEvent::KeyPress) Close();
      event->accept();
      return true;
    }
  }
  const bool handled = ModalOverlay::eventFilter(watched, event);
  if (watched == parentWidget() && event->type() == QEvent::Resize) FitHeight();
  return handled;
}

}  // namespace mira_gui
