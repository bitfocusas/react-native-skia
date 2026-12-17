#include <atomic>
#include <memory>
#include <thread>
#include <vector>

#include <QGuiApplication>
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

  // A clip that follows a moving item has to be in the frame that shows the
  // move, so it waits neither for the event loop nor for the redraw rate.
  void newRoundedClipDrawsAtOnce() {
    auto runtime = facebook::hermes::makeHermesRuntime();
    auto callInvoker =
        std::make_shared<facebook::react::TestCallInvoker>(*runtime);
    RNSkQtCanvasItem item;
    item.setWidth(40);
    item.setHeight(40);
    item.setNativeId(44);
    RNSkQtManager manager(*runtime, callInvoker, 1.0f);
    manager.attachPictureView(44, &item);
    SkPictureRecorder recorder;
    recorder.beginRecording(40, 40)->drawColor(SK_ColorRED);
    std::static_pointer_cast<RNSkPictureRenderer>(
        ViewRegistry::getInstance().getView(44)->getRenderer())
        ->setPicture(recorder.finishRecordingAsPicture());
    QTRY_COMPARE(item.makeSnapshot().pixelColor(0, 0).alpha(), 255);

    manager.setMaxRedrawRate(0.1);
    const auto before = item.rasterCount();
    const auto clip = SkRRect::MakeRectXY(SkRect::MakeWH(40, 40), 12, 12);
    item.setRoundedClip(clip);
    QCOMPARE(item.rasterCount(), before + 1);
    QCOMPARE(item.makeSnapshot().pixelColor(0, 0).alpha(), 0);
    QCOMPARE(item.makeSnapshot().pixelColor(20, 20).alpha(), 255);
    item.setRoundedClip(clip);
    QCOMPARE(item.rasterCount(), before + 1);
    item.setRoundedClip(std::nullopt);
    QCOMPARE(item.rasterCount(), before + 2);
    QCOMPARE(item.makeSnapshot().pixelColor(0, 0).alpha(), 255);

    manager.releasePictureView(44);
    item.setRoundedClip(clip);
    QCOMPARE(item.rasterCount(), before + 2);
    item.releaseNativeId();
  }
};

} // namespace RNSkia

QTEST_MAIN(RNSkia::QtReactNativeBridgeSmokeTest)
#include "QtReactNativeBridgeSmokeTest.moc"
