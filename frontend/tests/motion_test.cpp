#include "components/Motion.h"

#include <doctest.h>

#include <QVariantAnimation>
#include <vector>

using namespace mira_gui;

TEST_CASE("Reduced animations land on their end at once, telling what follows them") {
  for (const auto direction : {QAbstractAnimation::Forward, QAbstractAnimation::Backward}) {
    CAPTURE(direction == QAbstractAnimation::Forward);
    QVariantAnimation animation;
    animation.setStartValue(0.0);
    animation.setEndValue(10.0);
    animation.setDirection(direction);
    std::vector<double> running;  // values sent while running, as zoom and the glides read them
    bool finished = false;
    QObject::connect(&animation, &QVariantAnimation::valueChanged, [&](const QVariant& value) {
      if (animation.state() == QAbstractAnimation::Running) running.push_back(value.toReal());
    });
    QObject::connect(&animation, &QAbstractAnimation::finished, [&] { finished = true; });

    SetReduceAnimations(true);
    StartAnimation(&animation, 500);
    SetReduceAnimations(false);
    const double end = direction == QAbstractAnimation::Forward ? 10.0 : 0.0;
    CHECK(animation.state() == QAbstractAnimation::Stopped);
    CHECK(finished);
    REQUIRE(!running.empty());
    CHECK(running.back() == end);

    // Back on, the same animation runs over its time again.
    StartAnimation(&animation, 500);
    CHECK(animation.state() == QAbstractAnimation::Running);
    CHECK(animation.duration() == 500);
    animation.stop();
  }
}
