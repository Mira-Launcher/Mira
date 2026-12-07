#include "WindowCards.h"

#include <QEvent>
#include <QGridLayout>
#include <QPointer>
#include <QShortcut>

#include "ModalOverlay.h"

namespace mira_gui::cards {
namespace {

constexpr char kOverlayProperty[] = "mira_card_overlay";

}  // namespace

void Show(QWidget* from, QWidget* card) {
  QWidget* window = from != nullptr ? from->window() : nullptr;
  if (window == nullptr) {
    card->deleteLater();
    return;
  }
  if (auto* host = dynamic_cast<CardHost*>(window)) {
    if (!host->ShowCard(card)) card->deleteLater();
    return;
  }
  auto* overlay = new ModalOverlay(window);
  overlay->CoverWindow(window);
  QPointer<QWidget> guarded(card);
  overlay->on_backdrop_clicked = [guarded] {
    if (guarded != nullptr) Close(guarded);
  };
  auto* layout = new QGridLayout(overlay);
  layout->setContentsMargins(24, 24, 24, 24);
  layout->addWidget(card, 0, 0, Qt::AlignCenter);
  card->setProperty(kOverlayProperty, QVariant::fromValue<QObject*>(overlay));
  auto* escape = new QShortcut(QKeySequence(Qt::Key_Escape), overlay);
  escape->setContext(Qt::WidgetWithChildrenShortcut);
  QObject::connect(escape, &QShortcut::activated, overlay, [guarded] {
    if (guarded != nullptr) Close(guarded);
  });
  overlay->show();
  overlay->raise();
  card->setFocus();
}

void Close(QWidget* card) {
  if (card == nullptr) return;
  if (auto* overlay = qobject_cast<QWidget*>(card->property(kOverlayProperty).value<QObject*>())) {
    overlay->deleteLater();  // the card with it
    overlay->hide();
    return;
  }
  if (auto* host = dynamic_cast<CardHost*>(card->window())) host->CloseCard(card);
}

}  // namespace mira_gui::cards
