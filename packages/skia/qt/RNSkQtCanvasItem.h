#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <variant>

#include <QImage>
#include <QPointer>
#include <QQuickItem>
#include <QQuickWindow>

#include "include/core/SkMatrix.h"
#include "include/core/SkPath.h"
#ifdef RNSK_QT_GPU
#include "include/core/SkPicture.h"
#endif
#include "include/core/SkRRect.h"
#include "include/core/SkSize.h"
#include "include/core/SkSurface.h"

class QSGNode;
class SkCanvas;

namespace RNSkia {

// Qt Quick host of RNSkCanvasProvider's render callback contract. Draws on
// one of two paths, picked per window (see usesGpu()):
// - CPU: each draw rasterizes into an SkSurface on the GUI thread; the frame
//   uploads it as a texture.
// - GPU: each draw records an SkPicture on the GUI thread; the render thread
//   replays it with Skia's Ganesh into a GL texture (RNSkQtGpuWindow).
class RNSkQtCanvasItem : public QQuickItem {
  Q_OBJECT
  Q_PROPERTY(
      int nativeId READ nativeId WRITE setNativeId NOTIFY nativeIdChanged)
  Q_PROPERTY(int pixelWidth READ pixelWidth NOTIFY surfaceSizeChanged)
  Q_PROPERTY(int pixelHeight READ pixelHeight NOTIFY surfaceSizeChanged)

public:
  using DrawCallback = std::function<void(SkCanvas *)>;
  // A path is for shapes that no SkRRect describes. SkRRect scales radii down
  // until they fit its rectangle, and the inner edge of an uneven border can
  // have radii that do not.
  using RoundedClip = std::variant<SkRRect, SkPath>;

  // The canvas's pixel size as one value, for threads other than the GUI
  // thread (a JS-thread snapshot). It outlives the item, which sets it to 0x0
  // when it goes, so a reader never touches the item and never pairs the
  // width of one size with the height of another.
  class PixelSize {
  public:
    SkISize load() const {
      const auto bits = bits_.load(std::memory_order_acquire);
      return SkISize::Make(static_cast<int32_t>(bits >> 32),
                           static_cast<int32_t>(bits & 0xffffffffu));
    }
    void store(int width, int height) {
      bits_.store((static_cast<uint64_t>(static_cast<uint32_t>(width)) << 32) |
                      static_cast<uint32_t>(height),
                  std::memory_order_release);
    }

  private:
    std::atomic<uint64_t> bits_{0};
  };

  RNSkQtCanvasItem();
  ~RNSkQtCanvasItem() override;

  RNSkQtCanvasItem(const RNSkQtCanvasItem &) = delete;
  RNSkQtCanvasItem &operator=(const RNSkQtCanvasItem &) = delete;

  // Whether a canvas in `window` draws with Skia's Ganesh on Qt's OpenGL
  // context: only with the Ganesh/GL artifact (RNSK_QT_GPU) and the window's
  // scene graph on OpenGL. False while the window cannot tell its graphics
  // API yet. GUI thread.
  static bool usesGpu(const QQuickWindow *window);

  int nativeId() const;
  void setNativeId(int nativeId);
  int pixelWidth() const;
  int pixelHeight() const;
  // Any thread; see PixelSize.
  std::shared_ptr<const PixelSize> sharedPixelSize() const {
    return sharedPixelSize_;
  }
  // `blank` says that `draw` leaves the surface transparent; see isBlank().
  bool renderToCanvas(const DrawCallback &draw, bool blank = false);
  // The last draw was a blank one, and the size and the clip are still the
  // same. Another blank draw would change nothing. GUI thread.
  bool isBlank() const;
  // Keeps every draw inside `clip`, in item coordinates, with smooth edges and
  // transparent pixels outside. For a host that clips this item to a rounded
  // shape with a hard edge, as a stencil does. A new value emits
  // roundedClipChanged() and requests a redraw. The old shape stays until the
  // host has drawn; see newShapeNeedsDraw(). GUI thread.
  void setRoundedClip(std::optional<RoundedClip> clip);
  std::optional<RoundedClip> roundedClip() const;
  // The surface size or the rounded clip is not the one last drawn. GUI thread.
  bool hasNewShape() const;
  // The last draw. On the GPU path, the last picture rasterized on the CPU.
  QImage makeSnapshot() const;
  // How many times renderToCanvas() drew, on either path, for tests and
  // diagnostics.
  quint64 rasterCount() const;

  // Host calls this on detach; destruction releases any remaining id too.
  Q_INVOKABLE void releaseNativeId();
  // QML or host requests a render; host performs it through renderToCanvas().
  Q_INVOKABLE void requestRedraw();

signals:
  void nativeIdChanged(int nativeId);
  void nativeIdReleased(int nativeId);
  void surfaceSizeChanged(int pixelWidth, int pixelHeight);
  void redrawRequested(int nativeId);
  void roundedClipChanged();
  // Nothing has drawn this surface size or rounded clip yet. Draw now, not
  // later. Emitted on the GUI thread, from one of two places:
  // - When Qt polishes the item, just before the next frame, which then shows
  //   the draw. So normally once per frame however often the size and clip
  //   changed, also for a hidden item. The exception is a parent that changes
  //   them again while Qt still polishes, from its own updatePolish(): that is
  //   one more draw for the same frame. A size or clip set after that, for
  //   example from QQuickWindow::afterAnimating with the threaded render loop,
  //   is drawn for the frame after.
  // - From the event loop when no frame will come soon: the item has no window,
  //   or the window is hidden or not exposed.
  void newShapeNeedsDraw();

protected:
  void geometryChange(const QRectF &newGeometry,
                      const QRectF &oldGeometry) override;
  void updatePolish() override;
  bool eventFilter(QObject *watched, QEvent *event) override;
  QSGNode *updatePaintNode(QSGNode *oldNode,
                           UpdatePaintNodeData *data) override;

private:
  QSize wantedSurfaceSize() const;
  bool updatePath();
  bool hasCanvasLocked() const;
  SkMatrix toPixelsLocked() const;
#ifdef RNSK_QT_GPU
  QSGNode *updateGpuNode(QSGNode *oldNode);
  QImage rasterizePictureLocked() const;
#endif
  bool ensureRasterSurface();
  void requestShapeDraw();
  void scheduleShapeDraw();
  void drawShapeUnlessFrameComes();
  void stopWatchingWindow();
  void drawLocked(const DrawCallback &draw);
  QImage makeSnapshotLocked() const;
  qreal devicePixelRatio() const;

  // GUI draw/resize and scene-graph snapshot can run on different threads.
  mutable std::mutex rasterMutex_;
  sk_sp<SkSurface> surface_;
  std::optional<RoundedClip> roundedClip_;
  std::optional<RoundedClip> drawnRoundedClip_;
  int nativeId_ = 0;
  int pixelWidth_ = 0;
  int pixelHeight_ = 0;
  const std::shared_ptr<PixelSize> sharedPixelSize_ =
      std::make_shared<PixelSize>();
  bool surfaceDrawn_ = false;
  bool drawnBlank_ = false;
  bool textureDirty_ = true;
  quint64 rasterCount_ = 0;
#ifdef RNSK_QT_GPU
  // The GPU path: no surface_; each draw records picture_ instead. GUI thread
  // writes; the scene graph copies them in sync. RNSK_QT_GPU is a public
  // definition of rnskia_qt_canvas, so every user of this header sees it.
  bool gpu_ = false;
  sk_sp<SkPicture> picture_;
  QSize pictureSize_;
  std::optional<RoundedClip> pictureClip_;
  SkMatrix pictureToPixels_;
  quint64 pictureVersion_ = 0;
  // While the window cannot tell its graphics API yet.
  QMetaObject::Connection graphicsApiConnection_;
#endif
  // While a frame has to draw a new shape: its window, in case it hides first.
  QPointer<QQuickWindow> watchedWindow_;
  bool shapeCheckQueued_ = false;
};

} // namespace RNSkia
