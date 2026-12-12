#include "Icons.h"

#include <QAbstractButton>
#include <QAction>
#include <QIconEngine>
#include <QLabel>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>
#include <QTransform>
#include <algorithm>
#include <cmath>

#include "Theme.h"

namespace mira_gui::icons {
namespace {

// Everything below is drawn on a 16x16 grid and scaled to whatever size is
// being asked for, so one description covers every DPI.
constexpr qreal kGrid = 16.0;

QPainterPath Hub(qreal center) {
  QPainterPath hub;
  hub.addEllipse(QPointF(center, center), 2.0, 2.0);
  return hub;
}

void PaintGear(QPainter& painter) {
  constexpr int kTeeth = 6;
  constexpr qreal kCenter = kGrid / 2;

  // Outlined like the other glyphs: a body with teeth laid on top, rather than one polygon
  // alternating between two radii, which gives spikes that read as a sunburst at 16px. Six wide
  // teeth keep a gap inside each once stroked.
  QPainterPath gear;
  gear.addEllipse(QPointF(kCenter, kCenter), 4.6, 4.6);
  for (int tooth = 0; tooth < kTeeth; ++tooth) {
    QPainterPath one;
    one.addRoundedRect(QRectF(kCenter - 1.7, kCenter - 6.6, 3.4, 3.2), 0.6, 0.6);
    QTransform rotation;
    rotation.translate(kCenter, kCenter);
    rotation.rotate(tooth * 360.0 / kTeeth);
    rotation.translate(-kCenter, -kCenter);
    gear = gear.united(rotation.map(one));
  }
  painter.drawPath(gear.simplified());
  painter.drawPath(Hub(kCenter));
}

void PaintGlyph(QPainter& painter, Glyph glyph, const QColor& color) {
  QPen pen(color, 1.4, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
  painter.setPen(pen);
  painter.setBrush(Qt::NoBrush);

  switch (glyph) {
    case Glyph::Menu:
      for (const qreal y : {4.5, 8.0, 11.5}) painter.drawLine(QPointF(2.5, y), QPointF(13.5, y));
      return;
    case Glyph::Settings:
      PaintGear(painter);
      return;
    case Glyph::Minimize:
      painter.drawLine(QPointF(3.5, 8.0), QPointF(12.5, 8.0));
      return;
    case Glyph::Maximize:
      painter.drawRect(QRectF(3.5, 3.5, 9.0, 9.0));
      return;
    case Glyph::Restore:
      // The front window, then the one behind it clipped to an L so the two
      // do not read as a single grid at 16px.
      painter.drawRect(QRectF(3.0, 5.5, 7.5, 7.0));
      painter.drawPolyline(QPolygonF({QPointF(5.5, 5.0), QPointF(5.5, 3.0), QPointF(13.0, 3.0),
                                      QPointF(13.0, 10.0), QPointF(11.0, 10.0)}));
      return;
    case Glyph::Close:
      painter.drawLine(QPointF(4.0, 4.0), QPointF(12.0, 12.0));
      painter.drawLine(QPointF(12.0, 4.0), QPointF(4.0, 12.0));
      return;
    case Glyph::Home:
      painter.drawPolyline(QPolygonF({QPointF(2.5, 8.0), QPointF(8.0, 3.5), QPointF(13.5, 8.0)}));
      painter.drawPolyline(QPolygonF(
          {QPointF(4.0, 7.2), QPointF(4.0, 13.0), QPointF(12.0, 13.0), QPointF(12.0, 7.2)}));
      painter.drawRect(QRectF(6.5, 9.0, 3.0, 4.0));
      return;
    case Glyph::Plus:
      painter.drawLine(QPointF(8.0, 3.0), QPointF(8.0, 13.0));
      painter.drawLine(QPointF(3.0, 8.0), QPointF(13.0, 8.0));
      return;
    case Glyph::Search:
      painter.drawEllipse(QPointF(7.0, 7.0), 4.0, 4.0);
      painter.drawLine(QPointF(10.0, 10.0), QPointF(13.5, 13.5));
      return;
    case Glyph::Filter:
      painter.drawLine(QPointF(3.0, 4.5), QPointF(13.0, 4.5));
      painter.drawEllipse(QPointF(6.0, 4.5), 1.3, 1.3);
      painter.drawLine(QPointF(3.0, 8.0), QPointF(13.0, 8.0));
      painter.drawEllipse(QPointF(10.0, 8.0), 1.3, 1.3);
      painter.drawLine(QPointF(3.0, 11.5), QPointF(13.0, 11.5));
      painter.drawEllipse(QPointF(7.5, 11.5), 1.3, 1.3);
      return;
    case Glyph::SortArrows:
      painter.drawLine(QPointF(5.3, 3.3), QPointF(5.3, 12.7));
      painter.drawPolyline(QPolygonF({QPointF(3.3, 5.3), QPointF(5.3, 3.3), QPointF(7.3, 5.3)}));
      painter.drawLine(QPointF(10.7, 3.3), QPointF(10.7, 12.7));
      painter.drawPolyline(
          QPolygonF({QPointF(8.7, 10.7), QPointF(10.7, 12.7), QPointF(12.7, 10.7)}));
      return;
    case Glyph::ChevronDown:
      painter.drawPolyline(QPolygonF({QPointF(4.0, 6.0), QPointF(8.0, 10.0), QPointF(12.0, 6.0)}));
      return;
    case Glyph::ChevronUp:
      painter.drawPolyline(QPolygonF({QPointF(4.0, 10.0), QPointF(8.0, 6.0), QPointF(12.0, 10.0)}));
      return;
    case Glyph::Play:
      painter.setPen(Qt::NoPen);
      painter.setBrush(color);
      painter.drawPolygon(QPolygonF({QPointF(5.5, 4.3), QPointF(5.5, 11.7), QPointF(12.2, 8.0)}));
      return;
    case Glyph::Stop:
      painter.setPen(Qt::NoPen);
      painter.setBrush(color);
      painter.drawRoundedRect(QRectF(4.5, 4.5, 7.0, 7.0), 1.2, 1.2);
      return;
    case Glyph::Pause:
      painter.setPen(Qt::NoPen);
      painter.setBrush(color);
      painter.drawRoundedRect(QRectF(4.5, 4.0, 2.6, 8.0), 0.8, 0.8);
      painter.drawRoundedRect(QRectF(8.9, 4.0, 2.6, 8.0), 0.8, 0.8);
      return;
    case Glyph::CheckCircle:
      painter.drawEllipse(QPointF(8.0, 8.0), 5.5, 5.5);
      painter.drawPolyline(QPolygonF({QPointF(5.7, 8.3), QPointF(7.3, 10.0), QPointF(10.7, 6.2)}));
      return;
    case Glyph::Download:
      painter.drawLine(QPointF(8.0, 3.0), QPointF(8.0, 10.3));
      painter.drawPolyline(QPolygonF({QPointF(5.2, 8.5), QPointF(8.0, 11.3), QPointF(10.8, 8.5)}));
      painter.drawLine(QPointF(4.0, 13.0), QPointF(12.0, 13.0));
      return;
    case Glyph::Update:
      painter.drawLine(QPointF(8.0, 13.0), QPointF(8.0, 5.7));
      painter.drawPolyline(QPolygonF({QPointF(5.2, 7.5), QPointF(8.0, 4.7), QPointF(10.8, 7.5)}));
      painter.drawLine(QPointF(4.0, 3.0), QPointF(12.0, 3.0));
      return;
    case Glyph::Sliders:
      for (const qreal y : {4.5, 8.0, 11.5}) painter.drawLine(QPointF(2.5, y), QPointF(13.5, y));
      painter.setBrush(color);
      painter.drawEllipse(QPointF(10.5, 4.5), 1.6, 1.6);
      painter.drawEllipse(QPointF(5.5, 8.0), 1.6, 1.6);
      painter.drawEllipse(QPointF(9.0, 11.5), 1.6, 1.6);
      return;
    case Glyph::Dot:
      painter.setPen(Qt::NoPen);
      painter.setBrush(color);
      painter.drawEllipse(QPointF(8.0, 8.0), 3.5, 3.5);
      return;
    case Glyph::Pin: {
      // A pushpin: head, flared collar, then the needle.
      QPainterPath head;
      head.moveTo(5.5, 2.0);
      head.lineTo(10.5, 2.0);
      head.lineTo(10.0, 3.2);
      head.lineTo(10.0, 6.5);
      head.lineTo(12.5, 9.5);
      head.lineTo(3.5, 9.5);
      head.lineTo(6.0, 6.5);
      head.lineTo(6.0, 3.2);
      head.closeSubpath();
      painter.setBrush(color);
      painter.drawPath(head);
      painter.drawLine(QPointF(8.0, 9.5), QPointF(8.0, 14.5));
      return;
    }
    case Glyph::Store:
      painter.drawRoundedRect(QRectF(3.0, 5.5, 10.0, 8.5), 1.2, 1.2);
      painter.drawArc(QRectF(5.5, 2.5, 5.0, 6.0), 0, 180 * 16);
      return;
    case Glyph::Clock:
      painter.drawEllipse(QPointF(8.0, 8.0), 5.5, 5.5);
      painter.drawLine(QPointF(8.0, 5.0), QPointF(8.0, 8.0));
      painter.drawLine(QPointF(8.0, 8.0), QPointF(10.3, 9.3));
      return;
    case Glyph::Warning:
      painter.drawPolygon(QPolygonF({QPointF(8.0, 3.3), QPointF(14.0, 13.5), QPointF(2.0, 13.5)}));
      painter.drawLine(QPointF(8.0, 7.2), QPointF(8.0, 10.2));
      painter.setPen(Qt::NoPen);
      painter.setBrush(color);
      painter.drawEllipse(QPointF(8.0, 11.8), 0.7, 0.7);
      return;
    case Glyph::CircleX:
      painter.drawEllipse(QPointF(8.0, 8.0), 5.5, 5.5);
      painter.drawLine(QPointF(6.2, 6.2), QPointF(9.8, 9.8));
      painter.drawLine(QPointF(9.8, 6.2), QPointF(6.2, 9.8));
      return;
    case Glyph::Moon: {
      QPainterPath outer;
      outer.addEllipse(QPointF(7.5, 8.0), 5.2, 5.2);
      QPainterPath inner;
      inner.addEllipse(QPointF(10.0, 6.0), 4.6, 4.6);
      painter.setPen(Qt::NoPen);
      painter.setBrush(color);
      painter.drawPath(outer.subtracted(inner));
      return;
    }
    case Glyph::EyeSlash:
      painter.drawEllipse(QRectF(3.0, 5.5, 10.0, 5.0));
      painter.drawEllipse(QPointF(8.0, 8.0), 1.3, 1.3);
      painter.drawLine(QPointF(3.3, 3.3), QPointF(12.7, 12.7));
      return;
    case Glyph::Wrench: {
      QPainterPath ring;
      ring.arcMoveTo(QRectF(8.3, 2.3, 5.4, 5.4), 200.0);
      ring.arcTo(QRectF(8.3, 2.3, 5.4, 5.4), 200.0, 250.0);
      painter.drawPath(ring);
      painter.drawLine(QPointF(9.6, 7.4), QPointF(3.0, 14.0));
      return;
    }
    case Glyph::Runner:  // a wine glass, for Wine
      painter.drawPath([] {
        QPainterPath bowl;
        bowl.moveTo(4.5, 2.5);
        bowl.lineTo(11.5, 2.5);
        bowl.cubicTo(11.5, 6.0, 10.3, 8.5, 8.0, 8.5);
        bowl.cubicTo(5.7, 8.5, 4.5, 6.0, 4.5, 2.5);
        return bowl;
      }());
      painter.drawLine(QPointF(8.0, 8.5), QPointF(8.0, 13.0));
      painter.drawLine(QPointF(5.5, 13.5), QPointF(10.5, 13.5));
      painter.drawLine(QPointF(4.7, 5.2), QPointF(11.3, 5.2));
      return;
    case Glyph::Image:
      painter.drawRoundedRect(QRectF(2.5, 3.5, 11.0, 9.0), 1.0, 1.0);
      painter.drawEllipse(QPointF(6.0, 6.7), 1.0, 1.0);
      painter.drawPolyline(QPolygonF({QPointF(3.0, 11.0), QPointF(6.5, 7.5), QPointF(9.0, 10.0),
                                      QPointF(11.0, 8.0), QPointF(13.0, 10.0)}));
      return;
    case Glyph::Trash:
      painter.drawLine(QPointF(3.5, 5.0), QPointF(12.5, 5.0));
      painter.drawPolyline(
          QPolygonF({QPointF(6.3, 5.0), QPointF(6.3, 3.7), QPointF(9.7, 3.7), QPointF(9.7, 5.0)}));
      painter.drawRoundedRect(QRectF(4.7, 5.0, 6.6, 8.0), 1.0, 1.0);
      return;
    case Glyph::Refresh: {
      const QRectF bounds(2.7, 2.7, 10.6, 10.6);
      QPainterPath top;
      top.arcMoveTo(bounds, 55.0);
      top.arcTo(bounds, 55.0, 200.0);
      painter.drawPath(top);
      painter.drawPolyline(QPolygonF({QPointF(11.6, 2.9), QPointF(13.3, 5.3), QPointF(10.6, 5.9)}));
      QPainterPath bottom;
      bottom.arcMoveTo(bounds, 235.0);
      bottom.arcTo(bounds, 235.0, 200.0);
      painter.drawPath(bottom);
      painter.drawPolyline(QPolygonF({QPointF(4.4, 13.1), QPointF(2.7, 10.7), QPointF(5.4, 10.1)}));
      return;
    }
    case Glyph::Keyboard:
      painter.drawRoundedRect(QRectF(2.0, 5.0, 12.0, 8.0), 1.0, 1.0);
      painter.setPen(Qt::NoPen);
      painter.setBrush(color);
      for (const qreal x : {4.0, 6.5, 9.0, 11.5}) painter.drawRect(QRectF(x, 7.0, 1.2, 1.2));
      painter.drawRoundedRect(QRectF(4.0, 9.7, 8.7, 1.4), 0.6, 0.6);
      return;
    case Glyph::Info:
      painter.drawEllipse(QPointF(8.0, 8.0), 5.5, 5.5);
      painter.drawLine(QPointF(8.0, 7.3), QPointF(8.0, 11.0));
      painter.setPen(Qt::NoPen);
      painter.setBrush(color);
      painter.drawEllipse(QPointF(8.0, 5.2), 0.75, 0.75);
      return;
    case Glyph::Monitor:
      painter.drawRoundedRect(QRectF(2.0, 3.0, 12.0, 8.0), 1.2, 1.2);
      painter.drawLine(QPointF(8.0, 11.0), QPointF(8.0, 13.5));
      painter.drawLine(QPointF(5.5, 13.5), QPointF(10.5, 13.5));
      return;
    case Glyph::Sidebar:
      painter.drawRoundedRect(QRectF(2.0, 3.0, 12.0, 10.0), 1.2, 1.2);
      painter.drawLine(QPointF(6.0, 3.0), QPointF(6.0, 13.0));
      return;
    case Glyph::Folder:
      painter.drawPolygon(QPolygonF({QPointF(2.0, 4.0), QPointF(6.0, 4.0), QPointF(7.5, 5.5),
                                     QPointF(14.0, 5.5), QPointF(14.0, 12.5), QPointF(2.0, 12.5)}));
      return;
    case Glyph::Tag:
      painter.drawPolygon(QPolygonF({QPointF(2.5, 2.5), QPointF(8.0, 2.5), QPointF(13.5, 8.0),
                                     QPointF(8.0, 13.5), QPointF(2.5, 8.0)}));
      painter.drawEllipse(QPointF(5.5, 5.5), 1.0, 1.0);
      return;
    case Glyph::Gamepad:
      painter.drawRoundedRect(QRectF(1.5, 4.5, 13.0, 7.5), 3.2, 3.2);
      painter.drawLine(QPointF(4.0, 8.25), QPointF(6.5, 8.25));
      painter.drawLine(QPointF(5.25, 7.0), QPointF(5.25, 9.5));
      painter.drawEllipse(QPointF(10.5, 7.4), 0.5, 0.5);
      painter.drawEllipse(QPointF(11.8, 9.0), 0.5, 0.5);
      return;
    case Glyph::Copy: {
      // The page in front, and the corner of the one behind it.
      painter.drawRoundedRect(QRectF(5.5, 5.5, 8.0, 8.0), 1.4, 1.4);
      QPainterPath back;
      back.moveTo(3.5, 10.5);
      back.quadTo(2.5, 10.5, 2.5, 9.5);
      back.lineTo(2.5, 3.5);
      back.quadTo(2.5, 2.5, 3.5, 2.5);
      back.lineTo(9.5, 2.5);
      back.quadTo(10.5, 2.5, 10.5, 3.5);
      painter.drawPath(back);
      return;
    }
    case Glyph::Trophy:
      painter.drawPolyline(
          QPolygonF({QPointF(5.0, 2.5), QPointF(5.0, 6.0), QPointF(5.4, 7.6), QPointF(6.5, 9.0),
                     QPointF(8.0, 9.6), QPointF(9.5, 9.0), QPointF(10.6, 7.6), QPointF(11.0, 6.0),
                     QPointF(11.0, 2.5), QPointF(5.0, 2.5)}));
      painter.drawPolyline(
          QPolygonF({QPointF(5.0, 3.8), QPointF(2.6, 3.8), QPointF(2.8, 5.6), QPointF(5.3, 7.2)}));
      painter.drawPolyline(QPolygonF(
          {QPointF(11.0, 3.8), QPointF(13.4, 3.8), QPointF(13.2, 5.6), QPointF(10.7, 7.2)}));
      painter.drawLine(QPointF(8.0, 9.6), QPointF(8.0, 12.5));
      painter.drawLine(QPointF(5.5, 13.5), QPointF(10.5, 13.5));
      return;
    case Glyph::Lock:
      painter.drawRoundedRect(QRectF(3.5, 7.0, 9.0, 6.5), 1.5, 1.5);
      painter.drawArc(QRectF(5.5, 2.5, 5.0, 6.0), 0, 180 * 16);
      painter.drawLine(QPointF(5.5, 5.5), QPointF(5.5, 7.0));
      painter.drawLine(QPointF(10.5, 5.5), QPointF(10.5, 7.0));
      return;
    case Glyph::PlayCircle:
      painter.drawEllipse(QPointF(8.0, 8.0), 5.5, 5.5);
      painter.drawPolygon(QPolygonF({QPointF(6.8, 5.7), QPointF(6.8, 10.3), QPointF(10.5, 8.0)}));
      return;
    case Glyph::Save:  // a floppy disk
      painter.drawPolygon(QPolygonF({QPointF(2.5, 2.5), QPointF(11.0, 2.5), QPointF(13.5, 5.0),
                                     QPointF(13.5, 13.5), QPointF(2.5, 13.5)}));
      painter.drawRect(QRectF(5.0, 2.5, 5.0, 3.0));
      painter.drawRect(QRectF(4.5, 9.0, 7.0, 4.5));
      return;
    case Glyph::Chip:
      painter.drawRoundedRect(QRectF(4.5, 4.5, 7.0, 7.0), 1.0, 1.0);
      for (const qreal at : {6.25, 8.0, 9.75}) {
        painter.drawLine(QPointF(at, 2.0), QPointF(at, 4.5));
        painter.drawLine(QPointF(at, 11.5), QPointF(at, 14.0));
        painter.drawLine(QPointF(2.0, at), QPointF(4.5, at));
        painter.drawLine(QPointF(11.5, at), QPointF(14.0, at));
      }
      return;
    case Glyph::Mic:
      painter.drawRoundedRect(QRectF(6.0, 2.0, 4.0, 7.5), 2.0, 2.0);
      painter.drawArc(QRectF(3.5, 4.5, 9.0, 7.5), 180 * 16, 180 * 16);
      painter.drawLine(QPointF(8.0, 12.0), QPointF(8.0, 14.0));
      painter.drawLine(QPointF(5.5, 14.0), QPointF(10.5, 14.0));
      return;
    case Glyph::Layers:
      painter.drawPolygon(
          QPolygonF({QPointF(8.0, 2.5), QPointF(14.0, 5.8), QPointF(8.0, 9.1), QPointF(2.0, 5.8)}));
      painter.drawPolyline(QPolygonF({QPointF(2.0, 9.0), QPointF(8.0, 12.3), QPointF(14.0, 9.0)}));
      return;
    case Glyph::Target:
      painter.drawEllipse(QPointF(8.0, 8.0), 5.5, 5.5);
      painter.drawEllipse(QPointF(8.0, 8.0), 2.0, 2.0);
      return;
    case Glyph::CoverRows:
      for (const qreal y : {2.5, 6.25, 10.0}) {
        painter.drawRoundedRect(QRectF(2.0, y, 3.5, 3.5), 0.8, 0.8);
        painter.drawLine(QPointF(8.0, y + 1.75), QPointF(y > 9 ? 12.0 : 13.5, y + 1.75));
      }
      return;
    case Glyph::Banners:
      for (const qreal y : {2.5, 6.5, 10.5})
        painter.drawRoundedRect(QRectF(2.0, y, 12.0, 3.0), 1, 1);
      return;
    case Glyph::Shelf:
      for (const qreal x : {1.8, 6.3, 10.8})
        painter.drawRoundedRect(QRectF(x, 3.0, 3.4, 5.2), 0.8, 0.8);
      painter.drawLine(QPointF(1.8, 11.0), QPointF(14.2, 11.0));
      return;
    case Glyph::Grid:
      for (const qreal x : {2.5, 9.0}) {
        for (const qreal y : {2.5, 9.0}) painter.drawRoundedRect(QRectF(x, y, 4.5, 4.5), 0.8, 0.8);
      }
      return;
    case Glyph::ArrowLeft:
      painter.drawLine(QPointF(3.0, 8.0), QPointF(13.0, 8.0));
      painter.drawPolyline(QPolygonF({QPointF(7.0, 4.0), QPointF(3.0, 8.0), QPointF(7.0, 12.0)}));
      return;
    case Glyph::Reset: {
      // A circle drawn counter-clockwise from the right, nearly closed, ending in a corner
      // arrowhead at its lower right that points on around.
      const QRectF circle(2.7, 2.7, 10.6, 10.6);
      QPainterPath arc;
      arc.arcMoveTo(circle, 7.0);
      arc.arcTo(circle, 7.0, 331.0);
      painter.drawPath(arc);
      painter.drawPolyline(
          QPolygonF({QPointF(13.3, 13.3), QPointF(13.3, 10.0), QPointF(10.0, 10.0)}));
      return;
    }
    case Glyph::Eye:
      painter.drawEllipse(QRectF(2.5, 4.5, 11.0, 7.0));
      painter.drawEllipse(QPointF(8.0, 8.0), 1.6, 1.6);
      return;
    case Glyph::External:
      painter.drawPolyline(QPolygonF({QPointF(7.0, 3.5), QPointF(3.5, 3.5), QPointF(3.5, 12.5),
                                      QPointF(12.5, 12.5), QPointF(12.5, 9.0)}));
      painter.drawLine(QPointF(8.0, 8.0), QPointF(13.0, 3.0));
      painter.drawPolyline(QPolygonF({QPointF(9.5, 3.0), QPointF(13.0, 3.0), QPointF(13.0, 6.5)}));
      return;
    case Glyph::Grip:
    case Glyph::More: {
      painter.setPen(Qt::NoPen);
      painter.setBrush(color);
      const bool grip = glyph == Glyph::Grip;
      for (const qreal along : {4.0, 8.0, 12.0}) {
        if (grip) {
          painter.drawEllipse(QPointF(6.0, along), 1.0, 1.0);
          painter.drawEllipse(QPointF(10.0, along), 1.0, 1.0);
        } else {
          painter.drawEllipse(QPointF(along, 8.0), 1.2, 1.2);
        }
      }
      return;
    }
  }
}

// Paints the glyph at whatever size and pixel ratio it's asked for, so it stays sharp on a scaled
// screen.
class GlyphEngine : public QIconEngine {
 public:
  GlyphEngine(Glyph glyph, const QColor& color) : glyph_(glyph), color_(color) {}

  void paint(QPainter* painter, const QRect& rect, QIcon::Mode mode, QIcon::State) override {
    QColor color = color_;
    if (mode == QIcon::Disabled) color.setAlphaF(color.alphaF() * 0.4);
    painter->save();
    painter->setRenderHint(QPainter::Antialiasing);
    const qreal side = std::min(rect.width(), rect.height());
    painter->translate(rect.x() + (rect.width() - side) / 2, rect.y() + (rect.height() - side) / 2);
    painter->scale(side / kGrid, side / kGrid);
    PaintGlyph(*painter, glyph_, color);
    painter->restore();
  }

  QPixmap pixmap(const QSize& size, QIcon::Mode mode, QIcon::State state) override {
    return scaledPixmap(size, mode, state, 1.0);
  }

  QPixmap scaledPixmap(const QSize& size, QIcon::Mode mode, QIcon::State state,
                       qreal scale) override {
    QPixmap pixmap(size * scale);
    pixmap.setDevicePixelRatio(scale);
    pixmap.fill(Qt::transparent);
    QPainter painter(&pixmap);
    paint(&painter, QRect(QPoint(), size), mode, state);
    return pixmap;
  }

  QIconEngine* clone() const override { return new GlyphEngine(glyph_, color_); }

 private:
  Glyph glyph_;
  QColor color_;
};

}  // namespace

QIcon For(Glyph glyph) {
  return For(glyph, theme::Current().text);
}

QIcon For(Glyph glyph, const QColor& color) {
  return QIcon(new GlyphEngine(glyph, color));
}

void Follow(QAbstractButton* button, Glyph glyph, Role role) {
  const auto apply = [button, glyph, role] { button->setIcon(For(glyph, theme::Current().*role)); };
  apply();
  QObject::connect(theme::Notifier::Instance(), &theme::Notifier::Changed, button, apply);
}

void Follow(QAction* action, Glyph glyph, Role role) {
  const auto apply = [action, glyph, role] { action->setIcon(For(glyph, theme::Current().*role)); };
  apply();
  QObject::connect(theme::Notifier::Instance(), &theme::Notifier::Changed, action, apply);
}

void Follow(QLabel* label, Glyph glyph, int size, Role role) {
  const auto apply = [label, glyph, size, role] {
    label->setPixmap(For(glyph, theme::Current().*role).pixmap(size, size));
  };
  apply();
  QObject::connect(theme::Notifier::Instance(), &theme::Notifier::Changed, label, apply);
}

}  // namespace mira_gui::icons
