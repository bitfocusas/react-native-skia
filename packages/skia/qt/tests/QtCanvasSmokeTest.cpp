#include "RNSkQtCanvasItem.h"

#include <cmath>

#include <QGuiApplication>
#include <QQuickWindow>
#include <QSGRendererInterface>
#include <QtTest/QSignalSpy>
#include <QtTest/QTest>

#include "include/core/SkCanvas.h"
#include "include/core/SkColor.h"
#include "include/core/SkPathBuilder.h"
#include "include/core/SkRRect.h"

namespace {

bool hasNonTransparentPixel(const QImage &image) {
  for (int y = 0; y < image.height(); ++y) {
    const auto *line = reinterpret_cast<const QRgb *>(image.constScanLine(y));
    for (int x = 0; x < image.width(); ++x) {
      if (qAlpha(line[x]) != 0) {
        return true;
      }
    }
  }
  return false;
}

class QtCanvasSmokeTest final : public QObject {
  Q_OBJECT

private slots:
  // CTest selects Qt Quick's software scene graph with QT_QUICK_BACKEND
  // (QSG_RHI_BACKEND only picks an RHI backend in Qt 6.4), so these tests
  // check the CPU raster path whatever Skia artifact is linked.
  void initTestCase() {
    QQuickWindow window;
    window.resize(16, 16);
    window.show();
    QVERIFY(QTest::qWaitForWindowExposed(&window));
    QCOMPARE(window.rendererInterface()->graphicsApi(),
             QSGRendererInterface::Software);
  }

  void serializesRepeatedResizeDrawAndSnapshot() {
    RNSkia::RNSkQtCanvasItem item;
    for (int iteration = 1; iteration <= 32; ++iteration) {
      const int width = iteration * 3;
      const int height = iteration * 2;
      item.setWidth(width);
      item.setHeight(height);
      QVERIFY(item.renderToCanvas([iteration](SkCanvas *canvas) {
        canvas->clear(iteration % 2 == 0 ? SK_ColorRED : SK_ColorBLUE);
      }));
      const QImage snapshot = item.makeSnapshot();
      QCOMPARE(snapshot.size(), QSize(width, height));
      QVERIFY(hasNonTransparentPixel(snapshot));
    }
  }

  void drawsResizesRedrawsAndSnapshots() {
    RNSkia::RNSkQtCanvasItem item;
    item.setWidth(32);
    item.setHeight(24);

    QVERIFY(item.renderToCanvas([](SkCanvas *canvas) {
      canvas->clear(SK_ColorTRANSPARENT);
      canvas->drawColor(SK_ColorRED);
    }));
    const QImage initial = item.makeSnapshot();
    QCOMPARE(initial.size(), QSize(32, 24));
    QVERIFY(hasNonTransparentPixel(initial));

    item.setWidth(64);
    item.setHeight(40);
    QCOMPARE(item.pixelWidth(), 64);
    QCOMPARE(item.pixelHeight(), 40);
    QVERIFY(item.renderToCanvas([](SkCanvas *canvas) {
      canvas->clear(SK_ColorTRANSPARENT);
      canvas->drawColor(SK_ColorBLUE);
    }));
    const QImage resized = item.makeSnapshot();
    QCOMPARE(resized.size(), QSize(64, 40));
    QVERIFY(hasNonTransparentPixel(resized));
    QCOMPARE(resized.pixelColor(0, 0), QColor::fromRgba(SK_ColorBLUE));
  }

  // Its own CTest entry runs this at device pixel ratio 2. Leaving the window
  // reads as ratio 1 there, a new surface size.
  void destructionInAWindowLeavesTheSurfaceAlone() {
    QQuickWindow window;
    window.resize(40, 40);
    window.show();
    auto *item = new RNSkia::RNSkQtCanvasItem;
    item->setParentItem(window.contentItem());
    item->setWidth(40);
    item->setHeight(40);
    int resizes = 0;
    QObject::connect(item, &RNSkia::RNSkQtCanvasItem::surfaceSizeChanged,
                     [&resizes] { ++resizes; });
    delete item;
    QCOMPARE(resizes, 0);
  }

  // Out of the window Qt drops the node with its texture, but the surface
  // stays and nothing draws it again.
  void reattachedUnchangedStillShows() {
    QQuickWindow window;
    window.setColor(Qt::black);
    window.resize(40, 40);
    QQuickItem parent(window.contentItem());
    RNSkia::RNSkQtCanvasItem item;
    item.setParentItem(&parent);
    item.setWidth(40);
    item.setHeight(40);
    window.show();
    QVERIFY(QTest::qWaitForWindowExposed(&window));
    QVERIFY(item.renderToCanvas(
        [](SkCanvas *canvas) { canvas->clear(SK_ColorRED); }));
    QCOMPARE(window.grabWindow().pixelColor(20, 20), QColor(Qt::red));
    parent.setParentItem(nullptr);
    QCOMPARE(window.grabWindow().pixelColor(20, 20), QColor(Qt::black));
    parent.setParentItem(window.contentItem());
    QCOMPARE(window.grabWindow().pixelColor(20, 20), QColor(Qt::red));
    QCOMPARE(item.rasterCount(), quint64{1});
  }

  void roundedClipClearsOutside() {
    RNSkia::RNSkQtCanvasItem item;
    item.setWidth(40);
    item.setHeight(40);
    const auto draw = [&item] {
      // What the picture renderer does: its clear respects the clip.
      return item.renderToCanvas([](SkCanvas *canvas) {
        canvas->clear(SK_ColorTRANSPARENT);
        canvas->drawColor(SK_ColorRED);
      });
    };
    QVERIFY(draw());
    const QImage square = item.makeSnapshot();
    QCOMPARE(square.pixelColor(0, 0).alpha(), 255);

    item.setRoundedClip(SkRRect::MakeRectXY(SkRect::MakeWH(40, 40), 12, 12));
    QVERIFY(draw());
    const QImage rounded = item.makeSnapshot();
    for (const QPoint corner :
         {QPoint(0, 0), QPoint(39, 0), QPoint(39, 39), QPoint(0, 39)}) {
      QCOMPARE(rounded.pixelColor(corner).alpha(), 0);
    }
    QCOMPARE(rounded.pixelColor(20, 0), square.pixelColor(20, 0));
    QCOMPARE(rounded.pixelColor(20, 20), square.pixelColor(20, 20));
    int partial = 0;
    for (int y = 0; y < 12; ++y) {
      for (int x = 0; x < 12; ++x) {
        const int alpha = rounded.pixelColor(x, y).alpha();
        partial += alpha > 20 && alpha < 235;
      }
    }
    QVERIFY(partial > 0);

    // A moved clip leaves nothing of the old one behind.
    item.setRoundedClip(
        SkRRect::MakeRectXY(SkRect::MakeXYWH(-20, 0, 40, 40), 12, 12));
    QVERIFY(draw());
    const QImage moved = item.makeSnapshot();
    QCOMPARE(moved.pixelColor(0, 0).alpha(), 255);
    QCOMPARE(moved.pixelColor(30, 20).alpha(), 0);

    item.setRoundedClip(std::nullopt);
    QVERIFY(draw());
    QCOMPARE(item.makeSnapshot(), square);
  }

  // For shapes that are not an SkRRect, here a 20x40 box whose top left curve
  // runs past its top right corner.
  void roundedClipTakesAPath() {
    RNSkia::RNSkQtCanvasItem item;
    item.setWidth(40);
    item.setHeight(40);
    const auto draw = [&item] {
      return item.renderToCanvas(
          [](SkCanvas *canvas) { canvas->drawColor(SK_ColorRED); });
    };
    item.setRoundedClip(SkRRect::MakeOval(SkRect::MakeWH(40, 40)));
    QVERIFY(draw());
    const auto clip = SkPathBuilder()
                          .moveTo(0, 40)
                          .arcTo(SkRect::MakeWH(80, 80), 180, 60, false)
                          .lineTo(20, 40)
                          .close()
                          .detach();
    item.setRoundedClip(clip);
    QVERIFY(item.hasNewShape());
    QVERIFY(draw());
    QVERIFY(!item.hasNewShape());
    item.setRoundedClip(SkPath(clip));
    QVERIFY(!item.hasNewShape());
    const auto image = item.makeSnapshot();
    int partial = 0;
    for (int y = 0; y < 40; ++y) {
      for (int x = 0; x < 40; ++x) {
        const int alpha = image.pixelColor(x, y).alpha();
        const auto distance = std::hypot(39.5 - x, 39.5 - y) - 40;
        const bool outside = x >= 20 || distance > 0.8;
        if (outside || distance < -0.8) {
          QCOMPARE(alpha, outside ? 0 : 255);
        }
        partial += alpha > 20 && alpha < 235;
      }
    }
    QVERIFY(partial > 10);
  }

  // Without a clip the callback gets the surface as the last draw left it.
  void drawsWithoutAClipAreNotCleared() {
    RNSkia::RNSkQtCanvasItem item;
    item.setWidth(8);
    item.setHeight(8);
    QVERIFY(item.renderToCanvas(
        [](SkCanvas *canvas) { canvas->clear(SK_ColorRED); }));
    int saves = -1;
    QVERIFY(item.renderToCanvas(
        [&saves](SkCanvas *canvas) { saves = canvas->getSaveCount(); }));
    QCOMPARE(saves, 1);
    QCOMPARE(item.makeSnapshot().pixelColor(0, 0),
             QColor::fromRgba(SK_ColorRED));
  }

  void onlyANewRoundedClipRequestsARedraw() {
    RNSkia::RNSkQtCanvasItem item;
    item.setWidth(40);
    item.setHeight(40);
    QSignalSpy redraws(&item, &RNSkia::RNSkQtCanvasItem::redrawRequested);
    QSignalSpy clips(&item, &RNSkia::RNSkQtCanvasItem::roundedClipChanged);
    const auto clip = SkRRect::MakeRectXY(SkRect::MakeWH(40, 40), 12, 12);
    item.setRoundedClip(std::nullopt);
    QCOMPARE(redraws.count(), 0);
    item.setRoundedClip(clip);
    QCOMPARE(redraws.count(), 1);
    QCOMPARE(clips.count(), 1);
    QVERIFY(item.roundedClip() == RNSkia::RNSkQtCanvasItem::RoundedClip(clip));
    item.setRoundedClip(clip);
    QCOMPARE(redraws.count(), 1);
    item.setRoundedClip(std::nullopt);
    QCOMPARE(redraws.count(), 2);
    QCOMPARE(clips.count(), 2);
    QVERIFY(!item.roundedClip());
  }
};

} // namespace

QTEST_MAIN(QtCanvasSmokeTest)
#include "QtCanvasSmokeTest.moc"
