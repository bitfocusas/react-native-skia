#include <atomic>
#include <functional>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

#include <QGuiApplication>
#include <QQuickWindow>
#include <QSGRendererInterface>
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

  // A JS-thread snapshot while the GUI thread resizes the canvas: every
  // snapshot is one of the canvas's sizes, never the width of one with the
  // height of the other.
  void snapshotWhileResizingHasOneOfTheSizes() {
    auto runtime = facebook::hermes::makeHermesRuntime();
    auto callInvoker =
        std::make_shared<facebook::react::TestCallInvoker>(*runtime);
    RNSkQtCanvasItem item;
    item.setSize({100, 10});
    item.setNativeId(44);
    RNSkQtManager manager(*runtime, callInvoker, 1.0f);
    manager.attachPictureView(44, &item);
    const auto view = ViewRegistry::getInstance().getView(44);
    QVERIFY(view != nullptr);

    std::atomic<bool> done = false;
    std::atomic<int> snapshots = 0;
    std::atomic<int> torn = 0;
    std::thread js([&]() {
      while (!done.load()) {
        const auto image = view->makeImageSnapshot(nullptr);
        if (image == nullptr)
          continue;
        ++snapshots;
        const auto size = image->dimensions();
        if (size != SkISize::Make(100, 10) && size != SkISize::Make(10, 100))
          ++torn;
      }
    });
    for (int resize = 0; resize < 200000; ++resize)
      item.setSize(resize % 2 ? QSizeF(10, 100) : QSizeF(100, 10));
    done.store(true);
    js.join();
    QVERIFY(snapshots.load() > 0);
    QCOMPARE(torn.load(), 0);
    manager.releasePictureView(44);
    item.releaseNativeId();
  }

  // A snapshot that holds the view while its canvas goes finds no canvas,
  // and makes no image, without touching the deleted item.
  void snapshotAfterTheCanvasIsGoneMakesNoImage() {
    auto runtime = facebook::hermes::makeHermesRuntime();
    auto callInvoker =
        std::make_shared<facebook::react::TestCallInvoker>(*runtime);
    auto item = std::make_unique<RNSkQtCanvasItem>();
    item->setSize({32, 16});
    item->setNativeId(45);
    RNSkQtManager manager(*runtime, callInvoker, 1.0f);
    manager.attachPictureView(45, item.get());
    const auto view = ViewRegistry::getInstance().getView(45);
    QVERIFY(view != nullptr);
    QVERIFY(view->makeImageSnapshot(nullptr) != nullptr);
    item.reset();
    QVERIFY(ViewRegistry::getInstance().getView(45) == nullptr);
    sk_sp<SkImage> image;
    std::thread js([&]() { image = view->makeImageSnapshot(nullptr); });
    js.join();
    QVERIFY(image == nullptr);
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

  // Every runtime numbers its canvases from the same start, and a canvas may
  // set its first picture before its view registers. An id an earlier,
  // destroyed manager used must take that picture in the next runtime.
  void nextRuntimeSetsAPictureBeforeItsViewRegisters() {
    constexpr size_t id = 46;
    const auto picture = [] {
      const auto view = std::static_pointer_cast<RNSkPictureView>(
          ViewRegistry::getInstance().getView(id));
      return view == nullptr ? nullptr
                             : std::static_pointer_cast<RNSkPictureRenderer>(
                                   view->getRenderer())
                                   ->getPicture();
    };
    RNSkQtCanvasItem item;
    item.setWidth(8);
    item.setHeight(8);
    item.setNativeId(id);
    {
      auto runtime = facebook::hermes::makeHermesRuntime();
      auto callInvoker =
          std::make_shared<facebook::react::TestCallInvoker>(*runtime);
      RNSkQtManager manager(*runtime, callInvoker, 1.0f);
      manager.attachPictureView(id, &item);
      manager.releasePictureView(id);
    }

    auto runtime = facebook::hermes::makeHermesRuntime();
    auto callInvoker =
        std::make_shared<facebook::react::TestCallInvoker>(*runtime);
    RNSkQtManager manager(*runtime, callInvoker, 1.0f);
    runtime->evaluateJavaScript(
        std::make_shared<facebook::jsi::StringBuffer>(
            "const recorder = SkiaApi.PictureRecorder();"
            "recorder.beginRecording();"
            "SkiaViewApi.setJsiProperty(46, 'picture',"
            "  recorder.finishRecordingAsPicture());"),
        "first-picture.js");
    manager.attachPictureView(id, &item);
    QVERIFY(picture() != nullptr);
    manager.releasePictureView(id);
    item.releaseNativeId();
  }

  // A picture set on an id whose view never registers (a canvas that is
  // never mounted) stays pending in the process-wide registry. It belongs to
  // the runtime that set it: once that runtime's manager is gone, the next
  // runtime's view with the same id starts blank.
  void pendingPictureOfADestroyedRuntimeIsDropped() {
    constexpr size_t id = 47;
    {
      auto runtime = facebook::hermes::makeHermesRuntime();
      auto callInvoker =
          std::make_shared<facebook::react::TestCallInvoker>(*runtime);
      RNSkQtManager manager(*runtime, callInvoker, 1.0f);
      runtime->evaluateJavaScript(
          std::make_shared<facebook::jsi::StringBuffer>(
              "const recorder = SkiaApi.PictureRecorder();"
              "recorder.beginRecording();"
              "SkiaViewApi.setJsiProperty(47, 'picture',"
              "  recorder.finishRecordingAsPicture());"),
          "pending-picture.js");
    }

    auto runtime = facebook::hermes::makeHermesRuntime();
    auto callInvoker =
        std::make_shared<facebook::react::TestCallInvoker>(*runtime);
    RNSkQtManager manager(*runtime, callInvoker, 1.0f);
    RNSkQtCanvasItem item;
    item.setWidth(8);
    item.setHeight(8);
    item.setNativeId(id);
    manager.attachPictureView(id, &item);
    const auto view = std::static_pointer_cast<RNSkPictureView>(
        ViewRegistry::getInstance().getView(id));
    QVERIFY(view != nullptr);
    QVERIFY(std::static_pointer_cast<RNSkPictureRenderer>(view->getRenderer())
                ->getPicture() == nullptr);
    manager.releasePictureView(id);
    item.releaseNativeId();
  }

  // Two runtimes alive at once both set a picture on the same id before its
  // view registers; each picture's cull rect tells them apart. Destroying the
  // first drops only its own picture: the second runtime's view still starts
  // with the second runtime's picture.
  void pendingPictureSurvivesAnotherRuntimesTeardown() {
    constexpr size_t id = 48;
    const auto setPicture = [](facebook::jsi::Runtime &runtime, int side) {
      runtime.evaluateJavaScript(
          std::make_shared<facebook::jsi::StringBuffer>(
              "(function () {"
              "  const rect = SkiaApi.XYWHRect(0, 0, " +
              std::to_string(side) + ", " + std::to_string(side) +
              ");"
              "  const recorder = SkiaApi.PictureRecorder();"
              "  recorder.beginRecording(rect).drawRect(rect, SkiaApi.Paint());"
              "  SkiaViewApi.setJsiProperty(48, 'picture',"
              "    recorder.finishRecordingAsPicture());"
              "})();"),
          "overlapping-picture.js");
    };

    auto runtimeA = facebook::hermes::makeHermesRuntime();
    auto managerA = std::make_unique<RNSkQtManager>(
        *runtimeA,
        std::make_shared<facebook::react::TestCallInvoker>(*runtimeA), 1.0f);
    auto runtimeB = facebook::hermes::makeHermesRuntime();
    RNSkQtManager managerB(
        *runtimeB,
        std::make_shared<facebook::react::TestCallInvoker>(*runtimeB), 1.0f);

    setPicture(*runtimeA, 3);
    setPicture(*runtimeB, 5);
    managerA.reset();
    runtimeA.reset();

    RNSkQtCanvasItem item;
    item.setWidth(8);
    item.setHeight(8);
    item.setNativeId(id);
    managerB.attachPictureView(id, &item);
    const auto view = std::static_pointer_cast<RNSkPictureView>(
        ViewRegistry::getInstance().getView(id));
    QVERIFY(view != nullptr);
    const auto picture =
        std::static_pointer_cast<RNSkPictureRenderer>(view->getRenderer())
            ->getPicture();
    QVERIFY(picture != nullptr);
    QCOMPARE(picture->cullRect().width(), 5.0f);
    managerB.releasePictureView(id);
    item.releaseNativeId();
  }

  // A new size or clip is in the very next frame, drawn once with the last
  // values, and waits neither for the event loop nor for the redraw rate.
  // grabWindow() renders a frame without running the event loop.
  void newShapesDrawOnceBeforeTheNextFrame() {
    Canvas canvas(44);
    auto &[id, runtime, manager, window, item] = canvas;
    window.show();
    QVERIFY(QTest::qWaitForWindowExposed(&window));
    setPicture(44, SK_ColorRED);
    QTRY_COMPARE(item.makeSnapshot().pixelColor(0, 0).alpha(), 255);
    settle(window);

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
    setPicture(45, SK_ColorRED);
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

  // A frame without a picture, before JS has submitted one, must not start the
  // period that the first picture then waits for.
  void firstPictureDoesNotWaitForTheRedrawRate() {
    Canvas canvas(46);
    canvas.manager.setMaxRedrawRate(0.1);
    canvas.window.show();
    QVERIFY(QTest::qWaitForWindowExposed(&canvas.window));
    canvas.window.grabWindow();
    canvas.view()->requestRedraw();
    QCoreApplication::processEvents();
    QCOMPARE(canvas.item.makeSnapshot().pixelColor(0, 0).alpha(), 0);

    setPicture(46, SK_ColorRED);
    QCoreApplication::processEvents();
    QCOMPARE(canvas.item.makeSnapshot().pixelColor(0, 0), QColor(Qt::red));
    // The next one does wait.
    setPicture(46, SK_ColorBLUE);
    QCoreApplication::processEvents();
    QCOMPARE(canvas.item.makeSnapshot().pixelColor(0, 0), QColor(Qt::red));

    // Taking the picture away clears the canvas.
    canvas.manager.setMaxRedrawRate(0);
    canvas.renderer()->setPicture(nullptr);
    QCoreApplication::processEvents();
    QCOMPARE(canvas.item.makeSnapshot().pixelColor(0, 0).alpha(), 0);
  }

  // Without a picture there is only the clear, and once is enough, with or
  // without a redraw rate: more of them would show nothing new.
  void redrawsWithoutAPictureClearOnce_data() {
    QTest::addColumn<double>("rate");
    QTest::newRow("capped") << 0.1;
    QTest::newRow("not capped") << 0.0;
  }
  void redrawsWithoutAPictureClearOnce() {
    QFETCH(double, rate);
    Canvas canvas(49);
    auto &item = canvas.item;
    auto &manager = canvas.manager;
    manager.setMaxRedrawRate(rate);
    canvas.window.show();
    QVERIFY(QTest::qWaitForWindowExposed(&canvas.window));
    canvas.view()->requestRedraw();
    settle(canvas.window);
    auto expected = item.rasterCount();
    QCOMPARE(expected, quint64{1});
    const auto redrawManyTimes = [&canvas] {
      for (int turn = 0; turn < 5; ++turn) {
        canvas.view()->requestRedraw();
        settle(canvas.window);
      }
      canvas.renderer()->setPicture(nullptr);
      settle(canvas.window);
    };
    redrawManyTimes();
    QCOMPARE(item.rasterCount(), expected);

    // A new size and a new clip are drawn once each.
    item.setWidth(50);
    settle(canvas.window);
    QCOMPARE(item.rasterCount(), ++expected);
    redrawManyTimes();
    QCOMPARE(item.rasterCount(), expected);
    item.setRoundedClip(SkRRect::MakeRectXY(SkRect::MakeWH(50, 40), 12, 12));
    settle(canvas.window);
    QCOMPARE(item.rasterCount(), ++expected);
    redrawManyTimes();
    QCOMPARE(item.rasterCount(), expected);

    // So is the clear after the host's own draw, and after a picture.
    QVERIFY(item.renderToCanvas(
        [](SkCanvas *surface) { surface->clear(SK_ColorBLUE); }));
    ++expected;
    redrawManyTimes();
    QCOMPARE(item.rasterCount(), ++expected);
    QCOMPARE(item.makeSnapshot().pixelColor(25, 20).alpha(), 0);
    setPicture(49, SK_ColorRED);
    settle(canvas.window);
    QCOMPARE(item.rasterCount(), ++expected);
    QCOMPARE(item.makeSnapshot().pixelColor(25, 20), QColor(Qt::red));
    manager.setMaxRedrawRate(0); // the clear waits for the rate
    canvas.renderer()->setPicture(nullptr);
    settle(canvas.window);
    QCOMPARE(item.rasterCount(), ++expected);
    QCOMPARE(item.makeSnapshot().pixelColor(25, 20).alpha(), 0);
    manager.setMaxRedrawRate(rate);
    redrawManyTimes();
    QCOMPARE(item.rasterCount(), expected);

    // The item keeps its cleared surface when it is attached again.
    manager.detachPictureView(49);
    manager.attachPictureView(49, &item);
    redrawManyTimes();
    QCOMPARE(item.rasterCount(), expected);
  }

  // JS can change the picture after a raster has read it. What that raster
  // draws decides whether the redraw rate counts it.
  void redrawRateCountsThePictureThatWasDrawn_data() {
    QTest::addColumn<bool>("hadPicture");
    QTest::newRow("first picture set meanwhile") << false;
    QTest::newRow("picture taken away meanwhile") << true;
  }
  void redrawRateCountsThePictureThatWasDrawn() {
    QFETCH(bool, hadPicture);
    Canvas canvas(48);
    canvas.manager.setMaxRedrawRate(0.1);
    if (hadPicture)
      setPicture(48, SK_ColorRED);
    canvas.renderAndMeanwhile([&canvas, hadPicture] {
      if (hadPicture)
        canvas.renderer()->setPicture(nullptr);
      else
        setPicture(48, SK_ColorRED);
    });
    const auto drawn = [&canvas] {
      return canvas.item.makeSnapshot().pixelColor(0, 0);
    };
    QCOMPARE(drawn().alpha(), hadPicture ? 255 : 0);
    // The first picture comes at once. Clearing waits behind the real raster.
    QCoreApplication::processEvents();
    QCOMPARE(drawn(), QColor(Qt::red));
  }

  // Where no frame comes soon, the event loop draws. The first frame then adds
  // no raster.
  void newShapesAreDrawnWithoutAFrame_data() {
    QTest::addColumn<QString>("sequence");
    for (const char *name :
         {"window not shown", "detached before the frame",
          "detached after the event loop ran",
          "detached and back before the event loop", "hidden before the frame",
          "hidden after the event loop ran", "shown before the event loop"})
      QTest::newRow(name) << QString::fromLatin1(name);
  }
  void newShapesAreDrawnWithoutAFrame() {
    QFETCH(QString, sequence);
    const bool startsHidden = sequence == "window not shown" ||
                              sequence == "shown before the event loop";
    Canvas canvas(47);
    auto &item = canvas.item;
    auto &window = canvas.window;
    if (!startsHidden) {
      window.show();
      QVERIFY(QTest::qWaitForWindowExposed(&window));
    }
    setPicture(47, SK_ColorRED);
    QTRY_COMPARE(item.makeSnapshot().pixelColor(0, 0).alpha(), 255);
    settle(window);
    canvas.manager.setMaxRedrawRate(0.1);
    const auto before = item.rasterCount();

    item.setWidth(50);
    QCOMPARE(item.rasterCount(), before);
    if (sequence == "detached before the frame") {
      item.setParentItem(nullptr);
    } else if (sequence == "detached and back before the event loop") {
      item.setParentItem(nullptr);
      item.setParentItem(window.contentItem());
      QCOMPARE(window.grabWindow().pixelColor(45, 20), QColor(Qt::red));
    } else if (sequence == "hidden before the frame") {
      window.hide();
    } else if (sequence.endsWith("after the event loop ran")) {
      // Posted events only: no timer, so no frame.
      QCoreApplication::sendPostedEvents();
      QCOMPARE(item.rasterCount(), before);
      if (sequence.startsWith("hidden"))
        window.hide();
      else
        item.setParentItem(nullptr);
    } else if (sequence == "shown before the event loop") {
      window.show();
      QVERIFY(QTest::qWaitForWindowExposed(&window));
    }
    if (sequence != "detached and back before the event loop")
      QCoreApplication::processEvents();
    QCOMPARE(item.makeSnapshot().pixelColor(45, 20), QColor(Qt::red));
    QCOMPARE(item.rasterCount(), before + 1);

    item.setParentItem(window.contentItem());
    window.show();
    QVERIFY(QTest::qWaitForWindowExposed(&window));
    QCOMPARE(window.grabWindow().pixelColor(45, 20), QColor(Qt::red));
    QCoreApplication::processEvents();
    QCOMPARE(item.rasterCount(), before + 1);
  }

private:
  // Runs `meanwhile` once the renderer has read its picture, then hands the
  // draw on to the canvas's own provider.
  class InterruptedProvider final : public RNSkCanvasProvider {
  public:
    InterruptedProvider(std::shared_ptr<RNSkCanvasProvider> target,
                        std::function<void()> meanwhile)
        : RNSkCanvasProvider([] {}), target_(std::move(target)),
          meanwhile_(std::move(meanwhile)) {}
    int getWidth() override { return target_->getWidth(); }
    int getHeight() override { return target_->getHeight(); }
    bool renderToCanvas(const std::function<void(SkCanvas *)> &draw) override {
      meanwhile_();
      return target_->renderToCanvas(draw);
    }

  private:
    std::shared_ptr<RNSkCanvasProvider> target_;
    std::function<void()> meanwhile_;
  };

  // Reaches the protected provider of a view.
  struct ProviderAccess : RNSkPictureView {
    static std::shared_ptr<RNSkCanvasProvider> of(RNSkView &view) {
      return (view.*&ProviderAccess::getCanvasProvider)();
    }
  };

  // A 40x40 canvas at the corner of a window that is not shown yet.
  struct Canvas {
    explicit Canvas(int nativeId) : id(nativeId) {
      window.setColor(Qt::black);
      window.resize(60, 60);
      item.setParentItem(window.contentItem());
      item.setWidth(40);
      item.setHeight(40);
      item.setNativeId(id);
      manager.attachPictureView(id, &item);
    }
    ~Canvas() {
      manager.releasePictureView(id);
      item.releaseNativeId();
    }
    std::shared_ptr<RNSkView> view() const {
      return ViewRegistry::getInstance().getView(id);
    }
    std::shared_ptr<RNSkPictureRenderer> renderer() const {
      return std::static_pointer_cast<RNSkPictureRenderer>(
          view()->getRenderer());
    }
    void renderAndMeanwhile(std::function<void()> meanwhile) const {
      renderer()->renderImmediate(std::make_shared<InterruptedProvider>(
          ProviderAccess::of(*view()), std::move(meanwhile)));
    }

    int id;
    std::unique_ptr<facebook::jsi::Runtime> runtime =
        facebook::hermes::makeHermesRuntime();
    RNSkQtManager manager{
        *runtime, std::make_shared<facebook::react::TestCallInvoker>(*runtime),
        1.0f};
    QQuickWindow window;
    RNSkQtCanvasItem item;
  };

  // Lets every draw that is still queued happen.
  static void settle(QQuickWindow &window) {
    if (window.isExposed())
      window.grabWindow();
    QCoreApplication::processEvents();
  }

  static void setPicture(size_t nativeId, SkColor color) {
    SkPictureRecorder recorder;
    recorder.beginRecording(60, 60)->drawColor(color);
    std::static_pointer_cast<RNSkPictureRenderer>(
        ViewRegistry::getInstance().getView(nativeId)->getRenderer())
        ->setPicture(recorder.finishRecordingAsPicture());
  }
};

} // namespace RNSkia

QTEST_MAIN(RNSkia::QtReactNativeBridgeSmokeTest)
#include "QtReactNativeBridgeSmokeTest.moc"
