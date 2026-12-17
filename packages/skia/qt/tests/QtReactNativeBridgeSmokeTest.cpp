#include <atomic>
#include <memory>
#include <thread>
#include <vector>

#include <QGuiApplication>
#include <QQuickWindow>
#include <QTemporaryFile>
#include <QtTest/QTest>

#include <ReactCommon/tests/TestCallInvoker.h>
#include <hermes/hermes.h>

#include "RNSkJsiViewApi.h"
#include "RNSkPictureView.h"
#include "RNSkQtCanvasItem.h"
#include "RNSkQtManager.h"
#include "RNSkQtPlatformContext.h"

namespace RNSkia {

class QtReactNativeBridgeSmokeTest final : public QObject {
  Q_OBJECT

private slots:
  void pictureRendererSynchronizesJsAndGuiPictureAccess() {
    auto renderer = std::make_shared<RNSkPictureRenderer>([] {}, nullptr);
    SkPictureRecorder recorder;
    recorder.beginRecording(4, 4);
    const auto picture = recorder.finishRecordingAsPicture();
    std::atomic<bool> sawNull = false;
    std::vector<std::thread> workers;
    for (int index = 0; index < 4; ++index) {
      workers.emplace_back([renderer, picture, &sawNull]() {
        for (int iteration = 0; iteration < 1000; ++iteration) {
          renderer->setPicture(picture);
          if (renderer->getPicture() == nullptr) {
            sawNull.store(true);
          }
        }
      });
    }
    for (auto &worker : workers) {
      worker.join();
    }
    QVERIFY(!sawNull.load());
  }

  void invalidatedContextDoesNotInvokeDetachedAssetCallback() {
    auto runtime = facebook::hermes::makeHermesRuntime();
    auto callInvoker =
        std::make_shared<facebook::react::TestCallInvoker>(*runtime);
    auto context = std::make_shared<RNSkQtPlatformContext>(callInvoker, 1.0f);
    QTemporaryFile asset;
    QVERIFY(asset.open());
    asset.write("asset");
    asset.flush();
    std::atomic<bool> called = false;
    context->invalidate();
    context->performStreamOperation(asset.fileName().toStdString(),
                                    [&called](std::unique_ptr<SkStreamAsset>) {
                                      called.store(true);
                                    });
    QTest::qWait(100);
    QVERIFY(!called.load());
  }

  void installsBindingsAndAttachesQtCanvas() {
    auto runtime = facebook::hermes::makeHermesRuntime();
    auto callInvoker =
        std::make_shared<facebook::react::TestCallInvoker>(*runtime);
    RNSkQtCanvasItem item;
    item.setWidth(32);
    item.setHeight(16);
    item.setNativeId(42);

    RNSkQtManager manager(*runtime, callInvoker, 1.0f);
    manager.attachPictureView(42, &item);

    QVERIFY(runtime->global().hasProperty(*runtime, "SkiaApi"));
    QVERIFY(runtime->global().hasProperty(*runtime, "SkiaViewApi"));
    QVERIFY(manager.platformContext()->makeOffscreenSurface(8, 4, false));

    manager.detachPictureView(42);
    item.releaseNativeId();
  }

  void detachRetainsPictureUntilRelease() {
    auto runtime = facebook::hermes::makeHermesRuntime();
    auto callInvoker =
        std::make_shared<facebook::react::TestCallInvoker>(*runtime);
    RNSkQtCanvasItem item;
    item.setWidth(8);
    item.setHeight(8);
    item.setNativeId(43);
    RNSkQtManager manager(*runtime, callInvoker, 1.0f);
    const auto renderer = [](size_t nativeId) {
      const auto view = std::static_pointer_cast<RNSkPictureView>(
          ViewRegistry::getInstance().getView(nativeId));
      return view == nullptr ? nullptr
                             : std::static_pointer_cast<RNSkPictureRenderer>(
                                   view->getRenderer());
    };

    manager.attachPictureView(43, &item);
    const auto original = renderer(43);
    QVERIFY(original != nullptr);
    SkPictureRecorder recorder;
    recorder.beginRecording(8, 8);
    const auto picture = recorder.finishRecordingAsPicture();
    original->setPicture(picture);

    manager.detachPictureView(43);
    QVERIFY(renderer(43) == nullptr);
    manager.attachPictureView(43, &item);
    const auto restored = renderer(43);
    QVERIFY(restored != nullptr && restored != original);
    QCOMPARE(restored->getPicture().get(), picture.get());

    manager.releasePictureView(43);
    manager.attachPictureView(43, &item);
    QVERIFY(renderer(43)->getPicture() == nullptr);
    manager.releasePictureView(43);
    item.releaseNativeId();
  }

  // A new size or clip is in the very next frame, drawn once with the last
  // values, and waits neither for the event loop nor for the redraw rate.
  // grabWindow() renders a frame without running the event loop.
  void newShapesDrawOnceBeforeTheNextFrame() {
    auto runtime = facebook::hermes::makeHermesRuntime();
    auto callInvoker =
        std::make_shared<facebook::react::TestCallInvoker>(*runtime);
    QQuickWindow window;
    window.setColor(Qt::black);
    window.resize(60, 60);
    window.show();
    QVERIFY(QTest::qWaitForWindowExposed(&window));
    RNSkQtCanvasItem item;
    item.setParentItem(window.contentItem());
    item.setWidth(40);
    item.setHeight(40);
    item.setNativeId(44);
    RNSkQtManager manager(*runtime, callInvoker, 1.0f);
    manager.attachPictureView(44, &item);
    setRedPicture(44);
    QTRY_COMPARE(item.makeSnapshot().pixelColor(0, 0).alpha(), 255);
    window.grabWindow();
    QCoreApplication::processEvents();

    manager.setMaxRedrawRate(0.1);
    const auto clip = SkRRect::MakeRectXY(SkRect::MakeWH(50, 30), 12, 12);
    auto before = item.rasterCount();
    item.setRoundedClip(SkRRect::MakeRectXY(SkRect::MakeWH(40, 40), 12, 12));
    item.setRoundedClip(clip);
    item.setWidth(50);
    item.setHeight(30);
    QCOMPARE(item.rasterCount(), before);
    auto frame = window.grabWindow();
    QCOMPARE(frame.pixelColor(0, 0), QColor(Qt::black));
    QCOMPARE(frame.pixelColor(45, 15), QColor(Qt::red));
    QCOMPARE(item.rasterCount(), before + 1);
    QCoreApplication::processEvents();
    window.grabWindow();
    QCOMPARE(item.rasterCount(), before + 1);

    // Back to the drawn clip within one frame: nothing to draw.
    manager.setMaxRedrawRate(0); // which would hide a needless draw
    item.setRoundedClip(std::nullopt);
    item.setRoundedClip(clip);
    window.grabWindow();
    QCoreApplication::processEvents();
    QCOMPARE(item.rasterCount(), before + 1);

    // A hidden item keeps up, so that it is right when shown.
    item.setVisible(false);
    item.setRoundedClip(std::nullopt);
    window.grabWindow();
    QCOMPARE(item.rasterCount(), before + 2);
    item.setVisible(true);
    QCOMPARE(window.grabWindow().pixelColor(0, 0), QColor(Qt::red));
    QCOMPARE(item.rasterCount(), before + 2);

    manager.releasePictureView(44);
    item.setRoundedClip(clip);
    window.grabWindow();
    QCOMPARE(item.rasterCount(), before + 2);
    item.releaseNativeId();
  }

  // Without a window there is no frame to wait for: the event loop draws.
  void newShapesDrawFromTheEventLoopWithoutAWindow() {
    auto runtime = facebook::hermes::makeHermesRuntime();
    auto callInvoker =
        std::make_shared<facebook::react::TestCallInvoker>(*runtime);
    RNSkQtCanvasItem item;
    item.setWidth(40);
    item.setHeight(40);
    item.setNativeId(45);
    RNSkQtManager manager(*runtime, callInvoker, 1.0f);
    manager.attachPictureView(45, &item);
    setRedPicture(45);
    QTRY_COMPARE(item.makeSnapshot().pixelColor(0, 0).alpha(), 255);
    QCoreApplication::processEvents();

    manager.setMaxRedrawRate(0.1);
    const auto before = item.rasterCount();
    item.setWidth(50);
    item.setRoundedClip(SkRRect::MakeRectXY(SkRect::MakeWH(50, 40), 12, 12));
    QCOMPARE(item.rasterCount(), before);
    QCoreApplication::processEvents();
    QCOMPARE(item.rasterCount(), before + 1);
    QCOMPARE(item.makeSnapshot().pixelColor(0, 0).alpha(), 0);
    QCOMPARE(item.makeSnapshot().pixelColor(45, 20).alpha(), 255);

    // Already drawn, so its first frame adds no raster.
    QQuickWindow window;
    window.resize(60, 60);
    window.show();
    QVERIFY(QTest::qWaitForWindowExposed(&window));
    item.setParentItem(window.contentItem());
    window.grabWindow();
    QCoreApplication::processEvents();
    QCOMPARE(item.rasterCount(), before + 1);
    item.setParentItem(nullptr);
    manager.releasePictureView(45);
    item.releaseNativeId();
  }

  // Nor does a window that is not shown: its first frame brings the draw.
  void newShapesWaitForAHiddenWindowsFirstFrame() {
    auto runtime = facebook::hermes::makeHermesRuntime();
    auto callInvoker =
        std::make_shared<facebook::react::TestCallInvoker>(*runtime);
    QQuickWindow window;
    window.setColor(Qt::black);
    window.resize(60, 60);
    RNSkQtCanvasItem item;
    item.setParentItem(window.contentItem());
    item.setWidth(40);
    item.setHeight(40);
    item.setNativeId(46);
    RNSkQtManager manager(*runtime, callInvoker, 1.0f);
    manager.attachPictureView(46, &item);
    setRedPicture(46);
    QTRY_COMPARE(item.makeSnapshot().pixelColor(0, 0).alpha(), 255);
    QCoreApplication::processEvents();

    const auto before = item.rasterCount();
    for (const int width : {45, 50}) {
      item.setWidth(width);
      QCoreApplication::processEvents();
    }
    QCOMPARE(item.rasterCount(), before);
    window.show();
    QVERIFY(QTest::qWaitForWindowExposed(&window));
    QCOMPARE(window.grabWindow().pixelColor(45, 20), QColor(Qt::red));
    QCOMPARE(item.rasterCount(), before + 1);
    manager.releasePictureView(46);
    item.releaseNativeId();
  }

private:
  static void setRedPicture(size_t nativeId) {
    SkPictureRecorder recorder;
    recorder.beginRecording(60, 60)->drawColor(SK_ColorRED);
    std::static_pointer_cast<RNSkPictureRenderer>(
        ViewRegistry::getInstance().getView(nativeId)->getRenderer())
        ->setPicture(recorder.finishRecordingAsPicture());
  }
};

} // namespace RNSkia

QTEST_MAIN(RNSkia::QtReactNativeBridgeSmokeTest)
#include "QtReactNativeBridgeSmokeTest.moc"
