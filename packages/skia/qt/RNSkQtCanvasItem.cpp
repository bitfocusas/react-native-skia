#include "RNSkQtCanvasItem.h"

#include <algorithm>
#include <cmath>
#include <utility>

#include <QQuickWindow>
#include <QSGRendererInterface>
#include <QSGSimpleTextureNode>

#include "RNSkQtRoundedClip.h"
#include "include/core/SkCanvas.h"
#include "include/core/SkColor.h"
#include "include/core/SkImageInfo.h"
#include "include/core/SkMatrix.h"
#include "include/core/SkSurface.h"

#ifdef RNSK_QT_GPU
#include "RNSkQtGpuCanvasNode.h"
#include "RNSkQtGpuWindow.h"
#include "include/core/SkPictureRecorder.h"
#endif

namespace RNSkia {

RNSkQtCanvasItem::RNSkQtCanvasItem() {
  setFlag(ItemHasContents, true);
  connect(this, &QQuickItem::windowChanged, this, [this](QQuickWindow *) {
    stopWatchingWindow();
    const bool switched = updatePath();
    const bool resized = ensureRasterSurface();
    // Also for a shape that the last window did not get to draw.
    if (hasNewShape())
      scheduleShapeDraw();
    if (resized || switched)
      requestRedraw();
    else
      update();
  });
}

RNSkQtCanvasItem::~RNSkQtCanvasItem() {
  // ~QQuickItem leaves the window after the members are gone.
  disconnect(this, &QQuickItem::windowChanged, this, nullptr);
  // A snapshot from now on, or one that has yet to read the size, finds no
  // canvas.
  sharedPixelSize_->store(0, 0);
  releaseNativeId();
}

qreal RNSkQtCanvasItem::devicePixelRatio() const {
  return window() == nullptr ? 1.0 : window()->effectiveDevicePixelRatio();
}

bool RNSkQtCanvasItem::usesGpu(const QQuickWindow *window) {
#ifdef RNSK_QT_GPU
  const auto *renderer =
      window == nullptr ? nullptr : window->rendererInterface();
  return renderer != nullptr &&
         renderer->graphicsApi() == QSGRendererInterface::OpenGL;
#else
  Q_UNUSED(window);
  return false;
#endif
}

bool RNSkQtCanvasItem::updatePath() {
#ifdef RNSK_QT_GPU
  QObject::disconnect(graphicsApiConnection_);
  auto *current = window();
  // Out of a window the canvas keeps its path and its last draw, so one that
  // comes back to the same kind of window needs no new draw.
  if (current == nullptr)
    return false;
  const auto *renderer = current->rendererInterface();
  if (renderer == nullptr ||
      renderer->graphicsApi() == QSGRendererInterface::Unknown) {
    // The CPU path until the scene graph knows its API; then the path is
    // picked once more, and a switch draws again before the next frame. A
    // window's API does not change while it lives.
    graphicsApiConnection_ = connect(
        current, &QQuickWindow::sceneGraphInitialized, this,
        [this] {
          if (updatePath()) {
            ensureRasterSurface();
            requestShapeDraw();
          }
        },
        Qt::QueuedConnection);
  }
  const bool gpu = usesGpu(current);
  // Its render thread cannot make a QObject child of the window.
  if (gpu)
    RNSkQtGpuWindow::forWindow(current);
  if (gpu == gpu_)
    return false;
  {
    std::lock_guard<std::mutex> lock(rasterMutex_);
    gpu_ = gpu;
    picture_.reset();
    surface_ = !gpu && pixelWidth_ > 0 && pixelHeight_ > 0
                   ? SkSurfaces::Raster(
                         SkImageInfo::MakeN32Premul(pixelWidth_, pixelHeight_))
                   : nullptr;
    surfaceDrawn_ = false;
    textureDirty_ = true;
  }
  return true;
#else
  return false; // only the CPU path
#endif
}

bool RNSkQtCanvasItem::hasCanvasLocked() const {
#ifdef RNSK_QT_GPU
  if (gpu_)
    return pixelWidth_ > 0 && pixelHeight_ > 0;
#endif
  return surface_ != nullptr;
}

SkMatrix RNSkQtCanvasItem::toPixelsLocked() const {
  // The texture is stretched over the item, so this is where a point of the
  // item is in it.
  return SkMatrix::Scale(static_cast<float>(pixelWidth_ / width()),
                         static_cast<float>(pixelHeight_ / height()));
}

int RNSkQtCanvasItem::nativeId() const { return nativeId_; }

void RNSkQtCanvasItem::setNativeId(int nativeId) {
  nativeId = std::max(0, nativeId);
  if (nativeId == nativeId_) {
    return;
  }
  if (nativeId_ != 0) {
    emit nativeIdReleased(nativeId_);
  }
  nativeId_ = nativeId;
  emit nativeIdChanged(nativeId_);
}

int RNSkQtCanvasItem::pixelWidth() const {
  std::lock_guard<std::mutex> lock(rasterMutex_);
  return pixelWidth_;
}

int RNSkQtCanvasItem::pixelHeight() const {
  std::lock_guard<std::mutex> lock(rasterMutex_);
  return pixelHeight_;
}

void RNSkQtCanvasItem::releaseNativeId() { setNativeId(0); }

void RNSkQtCanvasItem::requestRedraw() {
  emit redrawRequested(nativeId_);
  update();
}

void RNSkQtCanvasItem::requestShapeDraw() {
  scheduleShapeDraw();
  requestRedraw();
}

void RNSkQtCanvasItem::scheduleShapeDraw() {
  polish();
  drawShapeUnlessFrameComes();
}

void RNSkQtCanvasItem::drawShapeUnlessFrameComes() {
  if (shapeCheckQueued_)
    return;
  shapeCheckQueued_ = true;
  QMetaObject::invokeMethod(
      this,
      [this] {
        shapeCheckQueued_ = false;
        if (!hasNewShape())
          return;
        auto *current = window();
        if (current == nullptr || !current->isVisible() ||
            !current->isExposed()) {
          emit newShapeNeedsDraw();
          return;
        }
        // A frame comes and polishes the item, unless the window goes first.
        stopWatchingWindow();
        watchedWindow_ = current;
        current->installEventFilter(this);
      },
      Qt::QueuedConnection);
}

void RNSkQtCanvasItem::stopWatchingWindow() {
  if (watchedWindow_ != nullptr)
    watchedWindow_->removeEventFilter(this);
  watchedWindow_ = nullptr;
}

bool RNSkQtCanvasItem::eventFilter(QObject *watched, QEvent *event) {
  // Qt sends Expose for a lost exposure too. The window's state is settled
  // only after the event.
  if (watched == watchedWindow_ &&
      (event->type() == QEvent::Hide || event->type() == QEvent::Expose))
    drawShapeUnlessFrameComes();
  return QQuickItem::eventFilter(watched, event);
}

bool RNSkQtCanvasItem::hasNewShape() const {
  // Only the GUI thread writes these, so it reads them without the lock.
  return hasCanvasLocked() &&
         (!surfaceDrawn_ || roundedClip_ != drawnRoundedClip_);
}

bool RNSkQtCanvasItem::isBlank() const {
  // The surface follows a new device pixel ratio only at the next draw.
  return drawnBlank_ && hasCanvasLocked() && !hasNewShape() &&
         wantedSurfaceSize() == QSize(pixelWidth_, pixelHeight_);
}

QSize RNSkQtCanvasItem::wantedSurfaceSize() const {
  const auto scale = devicePixelRatio();
  return {std::max(0, static_cast<int>(std::ceil(width() * scale))),
          std::max(0, static_cast<int>(std::ceil(height() * scale)))};
}

bool RNSkQtCanvasItem::ensureRasterSurface() {
  const auto size = wantedSurfaceSize();
  const int width = size.width(), height = size.height();
  bool changed = false;
  {
    std::lock_guard<std::mutex> lock(rasterMutex_);
    if (width == pixelWidth_ && height == pixelHeight_) {
      return false;
    }
    pixelWidth_ = width;
    pixelHeight_ = height;
    sharedPixelSize_->store(width, height);
#ifdef RNSK_QT_GPU
    const bool raster = !gpu_;
#else
    const bool raster = true;
#endif
    surface_ =
        raster && width > 0 && height > 0
            ? SkSurfaces::Raster(SkImageInfo::MakeN32Premul(width, height))
            : nullptr;
    surfaceDrawn_ = false;
    textureDirty_ = true;
    changed = true;
  }
  if (changed) {
    emit surfaceSizeChanged(width, height);
  }
  return changed;
}

bool RNSkQtCanvasItem::renderToCanvas(const DrawCallback &draw, bool blank) {
  ensureRasterSurface();
  {
    std::lock_guard<std::mutex> lock(rasterMutex_);
    if (!hasCanvasLocked()) {
      return false;
    }
#ifdef RNSK_QT_GPU
    if (gpu_) {
      // The render thread replays it.
      SkPictureRecorder recorder;
      draw(recorder.beginRecording(SkRect::MakeIWH(pixelWidth_, pixelHeight_)));
      picture_ = recorder.finishRecordingAsPicture();
      pictureSize_ = QSize(pixelWidth_, pixelHeight_);
      pictureClip_ = roundedClip_;
      pictureToPixels_ = toPixelsLocked();
      ++pictureVersion_;
    } else {
      drawLocked(draw);
    }
#else
    drawLocked(draw);
#endif
    surfaceDrawn_ = true;
    drawnBlank_ = blank;
    drawnRoundedClip_ = roundedClip_;
    textureDirty_ = true;
    ++rasterCount_;
  }
  stopWatchingWindow();
  update();
  return true;
}

void RNSkQtCanvasItem::setRoundedClip(std::optional<RoundedClip> clip) {
  {
    std::lock_guard<std::mutex> lock(rasterMutex_);
    if (roundedClip_ == clip) {
      return;
    }
    roundedClip_ = std::move(clip);
  }
  emit roundedClipChanged();
  requestShapeDraw();
}

std::optional<RNSkQtCanvasItem::RoundedClip>
RNSkQtCanvasItem::roundedClip() const {
  std::lock_guard<std::mutex> lock(rasterMutex_);
  return roundedClip_;
}

void RNSkQtCanvasItem::drawLocked(const DrawCallback &draw) {
  auto *canvas = surface_->getCanvas();
  if (!roundedClip_) {
    draw(canvas);
    return;
  }
  // The callback's own clear respects the clip and would leave the last
  // frame's pixels outside it.
  canvas->clear(SK_ColorTRANSPARENT);
  SkAutoCanvasRestore restore(canvas, true);
  clipToRoundedShape(canvas, *roundedClip_, toPixelsLocked());
  draw(canvas);
}

#ifdef RNSK_QT_GPU
QImage RNSkQtCanvasItem::rasterizePictureLocked() const {
  if (picture_ == nullptr) {
    return {};
  }
  const auto info =
      SkImageInfo::MakeN32Premul(pictureSize_.width(), pictureSize_.height());
  auto surface = SkSurfaces::Raster(info);
  if (surface == nullptr) {
    return {};
  }
  drawClippedPicture(surface->getCanvas(), picture_, pictureClip_,
                     pictureToPixels_);
  QImage image(pictureSize_, QImage::Format_ARGB32_Premultiplied);
  if (!surface->readPixels(info, image.bits(), image.bytesPerLine(), 0, 0)) {
    return {};
  }
  image.setDevicePixelRatio(devicePixelRatio());
  return image;
}

#endif

QImage RNSkQtCanvasItem::makeSnapshotLocked() const {
#ifdef RNSK_QT_GPU
  if (gpu_) {
    return rasterizePictureLocked();
  }
#endif
  if (surface_ == nullptr) {
    return {};
  }
  QImage image(pixelWidth_, pixelHeight_, QImage::Format_ARGB32_Premultiplied);
  if (!surface_->readPixels(
          SkImageInfo::MakeN32Premul(pixelWidth_, pixelHeight_), image.bits(),
          image.bytesPerLine(), 0, 0)) {
    return {};
  }
  image.setDevicePixelRatio(devicePixelRatio());
  return image;
}

quint64 RNSkQtCanvasItem::rasterCount() const {
  std::lock_guard<std::mutex> lock(rasterMutex_);
  return rasterCount_;
}

QImage RNSkQtCanvasItem::makeSnapshot() const {
  std::lock_guard<std::mutex> lock(rasterMutex_);
  return makeSnapshotLocked();
}

void RNSkQtCanvasItem::geometryChange(const QRectF &newGeometry,
                                      const QRectF &oldGeometry) {
  QQuickItem::geometryChange(newGeometry, oldGeometry);
  if (ensureRasterSurface())
    requestShapeDraw();
  else
    update();
}

void RNSkQtCanvasItem::updatePolish() {
  QQuickItem::updatePolish();
  // Anything that drew in the meantime drew the new shape.
  if (hasNewShape())
    emit newShapeNeedsDraw();
}

#ifdef RNSK_QT_GPU
QSGNode *RNSkQtCanvasItem::updateGpuNode(QSGNode *oldNode) {
  auto *node = dynamic_cast<RNSkQtGpuCanvasNode *>(oldNode);
  if (node == nullptr) {
    delete oldNode;
  }
  RNSkQtGpuPicture picture;
  {
    std::lock_guard<std::mutex> lock(rasterMutex_);
    // A picture of another size waits for its redraw, as the CPU path shows a
    // new surface until then: never a texture of the old size stretched.
    if (pictureSize_ == QSize(pixelWidth_, pixelHeight_))
      picture = {picture_, pictureSize_, pictureClip_, pictureToPixels_,
                 pictureVersion_};
  }
  auto *owner = RNSkQtGpuWindow::find(window());
  if (picture.picture == nullptr || owner == nullptr) {
    delete node;
    return nullptr;
  }
  if (node == nullptr) {
    node = new RNSkQtGpuCanvasNode(owner, window());
  }
  if (!node->sync(picture)) {
    // Without the window's GL context: the picture stays here for another
    // sync, which nothing else may ask for. The node keeps what it shows only
    // at the picture's size, never a texture of the old size.
    QMetaObject::invokeMethod(this, [this] { update(); }, Qt::QueuedConnection);
    if (node->hasTexture() && node->textureSize() == picture.pixelSize)
      return node;
    delete node;
    return nullptr;
  }
  node->setRect(boundingRect());
  return node;
}
#endif

QSGNode *RNSkQtCanvasItem::updatePaintNode(QSGNode *oldNode,
                                           UpdatePaintNodeData *) {
  // Sync: the render thread, with the GUI thread blocked.
  if (window() == nullptr) {
    delete oldNode;
    return nullptr;
  }
#ifdef RNSK_QT_GPU
  if (gpu_) {
    return updateGpuNode(oldNode);
  }
  if (dynamic_cast<RNSkQtGpuCanvasNode *>(oldNode) != nullptr) {
    delete oldNode;
    oldNode = nullptr;
  }
#endif
  auto *node = static_cast<QSGSimpleTextureNode *>(oldNode);

  QImage snapshot;
  bool textureDirty = false;
  {
    std::lock_guard<std::mutex> lock(rasterMutex_);
    if (surface_ == nullptr) {
      delete node;
      return nullptr;
    }
    // A new node has no texture: Qt drops the old one when the item leaves its
    // window, while the surface stays.
    textureDirty = textureDirty_ || node == nullptr;
    if (textureDirty) {
      snapshot = makeSnapshotLocked();
      textureDirty_ = false;
    }
  }

  if (node == nullptr) {
    node = new QSGSimpleTextureNode();
    node->setOwnsTexture(true);
  }
  if (textureDirty) {
    node->setTexture(window()->createTextureFromImage(snapshot));
  }
  node->setRect(boundingRect());
  return node;
}

} // namespace RNSkia
