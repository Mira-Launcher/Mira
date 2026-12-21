#include <doctest.h>

#include <QImage>
#include <QPainter>
#include <cstdlib>

#include "library/CoverArt.h"

using namespace mira_gui;

TEST_CASE("A wide cover's backdrop is the color around its edges, quietened when they're mixed") {
  // A bright figure in the middle of a blue sky with a slight gradient.
  QImage sky(450, 250, QImage::Format_RGB32);
  {
    QPainter painter(&sky);
    QLinearGradient gradient(0, 0, 0, sky.height());
    gradient.setColorAt(0, QColor(40, 90, 200));
    gradient.setColorAt(1, QColor(55, 105, 215));
    painter.fillRect(sky.rect(), gradient);
    painter.fillRect(QRect(120, 60, 210, 130), QColor(240, 30, 30));
  }
  const QColor backdrop = BackdropColor(sky);
  CHECK(backdrop.blue() > 180);
  CHECK(backdrop.red() < 80);

  // A scene running off every edge: three colors share the frame, none of them the backdrop.
  QImage scene(450, 250, QImage::Format_RGB32);
  {
    QPainter painter(&scene);
    painter.fillRect(QRect(0, 0, 150, 250), QColor(230, 210, 120));
    painter.fillRect(QRect(150, 0, 150, 250), QColor(60, 140, 50));
    painter.fillRect(QRect(300, 0, 150, 250), QColor(150, 90, 50));
  }
  const QColor mixed = BackdropColor(scene);
  // Whichever of them it starts from (the nearest hue), it comes out quieter and darker.
  const QColor colors[] = {{230, 210, 120}, {60, 140, 50}, {150, 90, 50}};
  const QColor* from = &colors[0];
  for (const QColor& color : colors) {
    if (std::abs(color.hsvHue() - mixed.hsvHue()) < std::abs(from->hsvHue() - mixed.hsvHue()))
      from = &color;
  }
  CHECK(mixed.hsvSaturationF() < from->hsvSaturationF() * 0.9);
  CHECK(mixed.valueF() < from->valueF() * 0.95);
}

TEST_CASE("A cover's flat frame is trimmed, but not a flat band of the picture") {
  QImage framed(600, 900, QImage::Format_RGB32);
  framed.fill(Qt::white);
  {
    QPainter painter(&framed);
    QLinearGradient gradient(0, 0, 600, 900);
    gradient.setColorAt(0, QColor(200, 30, 30));
    gradient.setColorAt(1, QColor(30, 30, 200));
    painter.fillRect(QRect(17, 20, 600 - 34, 900 - 38), gradient);
  }
  CHECK(TrimFrame(framed).size() == QSize(600 - 34, 900 - 38));

  // A sky 10% of the height, flat but part of the art.
  QImage sky(600, 900, QImage::Format_RGB32);
  sky.fill(QColor(40, 90, 200));
  QPainter(&sky).fillRect(QRect(0, 90, 600, 810), QColor(30, 140, 40));
  CHECK(TrimFrame(sky).size() == sky.size());
}
