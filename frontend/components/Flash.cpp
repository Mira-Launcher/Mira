#include "Flash.h"

#include <QEvent>
#include <QLabel>
#include <QPainter>
#include <QTimer>
#include <QVariantAnimation>
#include <QWidget>

#include "../theme/Theme.h"
#include "Motion.h"

namespace mira_gui {
namespace {

constexpr char kName[] = "mira_flash";

// An accent band behind the heading's row, never taking a click or focus, following the heading.
class FlashBand : public QWidget {
 public:
  explicit FlashBand(QLabel* heading)
      : QWidget(heading->parentWidget()),
        heading_(heading),
        animation_(new QVariantAnimation(this)) {
    setObjectName(kName);
    setAttribute(Qt::WA_TransparentForMouseEvents);
    setAttribute(Qt::WA_NoSystemBackground);
    setFocusPolicy(Qt::NoFocus);
    heading->installEventFilter(this);
    // In quickly once the glide ends, then out over most of a second.
    animation_->setKeyValueAt(0.0, 0.0);
    animation_->setKeyValueAt(0.08, 1.0);
    animation_->setKeyValueAt(0.3, 1.0);
    animation_->setKeyValueAt(1.0, 0.0);
    animation_->setEasingCurve(QEasingCurve::InOutQuad);
    connect(animation_, &QVariantAnimation::valueChanged, this, [this](const QVariant& value) {
      strength_ = value.toReal();
      update();
    });
    connect(animation_, &QVariantAnimation::finished, this, &QObject::deleteLater);
  }

  void Start() {
    Place();
    stackUnder(heading_);
    show();
    animation_->stop();
    if (ReduceAnimations()) {
      // Shown whole for as long, with no fade in or out.
      strength_ = 1;
      update();
      QTimer::singleShot(1300, this, &QObject::deleteLater);
      return;
    }
    StartAnimation(animation_, 1300);
  }

 protected:
  bool eventFilter(QObject* watched, QEvent* event) override {
    if (watched == heading_ && (event->type() == QEvent::Resize || event->type() == QEvent::Move))
      Place();
    return false;
  }

  void paintEvent(QPaintEvent*) override {
    if (strength_ <= 0) return;
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    QColor fill = theme::Current().accent;
    fill.setAlphaF(0.42 * strength_);
    painter.setPen(Qt::NoPen);
    painter.setBrush(fill);
    const qreal radius = theme::Current().radius_control;
    painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), radius, radius);
  }

 private:
  // The heading's whole row, across its card or page, so it's plain where the jump landed.
  void Place() {
    constexpr int kInsetX = 6;
    constexpr int kReach = 12;
    constexpr int kPadY = 6;
    const QRect label = heading_->geometry();
    const int line = heading_->fontMetrics().height();
    const QRect parent = parentWidget()->rect();
    // A page's band runs a little past its title, which starts on its cards' left edge, and past
    // their right edge; a card's heading row is inset a little from the card's own edges.
    const int inset = heading_->property(kFlashHeading).toString() == kFlashPage
                          ? label.left() - parent.left() - kReach
                          : kInsetX;
    const QRect row(parent.left() + inset, label.center().y() - line / 2 - kPadY,
                    parent.width() - 2 * inset, line + 2 * kPadY);
    setGeometry(row.intersected(parent));
  }

  QLabel* heading_;
  QVariantAnimation* animation_;
  qreal strength_ = 0;
};

}  // namespace

void Flash(QWidget* target) {
  if (target == nullptr) return;
  QLabel* heading = nullptr;
  for (QLabel* label : target->findChildren<QLabel*>()) {
    if (label->property(kFlashHeading).toBool() && label->isVisible()) {
      heading = label;
      break;
    }
  }
  if (heading == nullptr || heading->parentWidget() == nullptr) return;
  auto* band = static_cast<FlashBand*>(
      heading->parentWidget()->findChild<QWidget*>(kName, Qt::FindDirectChildrenOnly));
  if (band == nullptr) band = new FlashBand(heading);
  band->Start();
}

}  // namespace mira_gui
