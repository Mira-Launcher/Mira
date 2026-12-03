#include "StateLine.h"

#include <QLabel>
#include <QTimer>
#include <QVBoxLayout>

#include "ProgressRail.h"
#include "Text.h"

namespace mira_gui {

namespace {
constexpr int kLoadingDelayMs = 150;
}  // namespace

StateLine::StateLine(QWidget* parent) : QWidget(parent) {
  auto* layout = new QVBoxLayout(this);
  layout->setContentsMargins(0, 0, 0, 0);
  layout->setSpacing(6);
  label_ = new QLabel(this);
  label_->setWordWrap(true);
  layout->addWidget(label_);
  rail_ = new ProgressRail(this);
  rail_->SetProgress(-1);
  rail_->setMaximumWidth(240);
  layout->addWidget(rail_);
  delay_ = new QTimer(this);
  delay_->setSingleShot(true);
  delay_->setInterval(kLoadingDelayMs);
  connect(delay_, &QTimer::timeout, this, &QWidget::show);
  hide();
}

void StateLine::SetLoading(const QString& text) {
  const bool showing = isVisibleTo(parentWidget()) && rail_->isVisibleTo(this);
  Show(text, /*error=*/false, /*busy=*/true);
  if (!showing) {
    hide();
    delay_->start();
  }
}

void StateLine::SetFailed(const QString& text) {
  Show(text, /*error=*/true, /*busy=*/false);
}

void StateLine::SetEmpty(const QString& text) {
  Show(text, /*error=*/false, /*busy=*/false);
}

void StateLine::Clear() {
  delay_->stop();
  hide();
}

void StateLine::Show(const QString& text, bool error, bool busy) {
  delay_->stop();
  label_->setText(text);
  SetTextStyle(label_, error ? text::kError : text::kSubtle);
  rail_->setVisible(busy);
  show();
}

}  // namespace mira_gui
