#include <doctest.h>

#include <QImage>
#include <QPainter>
#include <algorithm>
#include <cstdlib>

#include "NavWindow.h"
#include "library/CoverArt.h"
#include "library/PaintedCovers.h"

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

TEST_CASE("A blurred cover is only as big as asked, and a smaller one stretched looks the same") {
  nav_test::App();
  QImage art(600, 900, QImage::Format_RGB32);
  {
    QPainter painter(&art);
    QLinearGradient gradient(0, 0, 600, 900);
    gradient.setColorAt(0, QColor(220, 40, 40));
    gradient.setColorAt(0.5, QColor(40, 200, 60));
    gradient.setColorAt(1, QColor(40, 40, 220));
    painter.fillRect(art.rect(), gradient);
  }
  const QSize size(1600, 900);
  const QPixmap cover = QPixmap::fromImage(art);
  const QImage whole = BlurredCover(cover, size).toImage();
  REQUIRE(whole.size() == size);  // a portrait cover's overflow is cropped, not kept
  const QPixmap half = BlurredCover(cover, size, Qt::AlignCenter, 2);
  REQUIRE(half.size() == size / 2);

  const QImage stretched =
      half.toImage().scaled(size, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
  int furthest = 0;
  for (int y = 0; y < size.height(); y += 7) {
    for (int x = 0; x < size.width(); x += 7) {
      const QColor a = whole.pixelColor(x, y), b = stretched.pixelColor(x, y);
      furthest = std::max({furthest, std::abs(a.red() - b.red()), std::abs(a.green() - b.green()),
                           std::abs(a.blue() - b.blue())});
    }
  }
  CHECK(furthest <= 3);

  // Kept from the top left, it starts on the art's top left color.
  const QColor corner =
      BlurredCover(cover, size, Qt::AlignTop | Qt::AlignLeft).toImage().pixelColor(4, 4);
  CHECK(corner.red() > 150);
  CHECK(corner.blue() < 90);
}

TEST_CASE("A tile keeps one painted copy of its cover, until it changes or images are dropped") {
  nav_test::App();
  PaintedCovers covers(64 * 1024);
  QPixmap first(10, 15), second(20, 30);
  covers.Keep("a", "one", first);
  covers.Keep("b", "one", first);
  REQUIRE(covers.Find("a", "one") != nullptr);
  CHECK(covers.Find("a", "one")->size() == first.size());

  covers.Keep("a", "two", second);  // the next frame of an animated cover, or a new size
  CHECK(covers.Find("a", "one") == nullptr);
  REQUIRE(covers.Find("a", "two") != nullptr);
  CHECK(covers.Find("a", "two")->size() == second.size());
  CHECK(covers.Find("b", "one") != nullptr);

  PaintedCovers::ForgetAll();
  CHECK(covers.Find("a", "two") == nullptr);
  CHECK(covers.Find("b", "one") == nullptr);
}
