#include "RNSkQtCanvasItem.h"

#include <algorithm>
#include <cmath>
#include <utility>

#include <QQuickWindow>
#include <QSGSimpleTextureNode>

#include "include/core/SkCanvas.h"
#include "include/core/SkColor.h"
#include "include/core/SkImageInfo.h"
#include "include/core/SkMatrix.h"
#include "include/core/SkSurface.h"

namespace RNSkia {

RNSkQtCanvasItem::RNSkQtCanvasItem() {
  setFlag(ItemHasContents, true);
  connect(this, &QQuickItem::windowChanged, this, [this](QQuickWindow *) {
    stopWatchingWindow();
    const bool resized = ensureRasterSurface();
    // Also for a shape that the last window did not get to draw.
    if (hasNewShape())
      scheduleShapeDraw();
    if (resized)
      requestRedraw();
    else
      update();
  });
}

RNSkQtCanvasItem::~RNSkQtCanvasItem() {
  // ~QQuickItem leaves the window after the members are gone.
  disconnect(this, &QQuickItem::windowChanged, this, nullptr);
  releaseNativeId();
}

qreal RNSkQtCanvasItem::devicePixelRatio() const {
  return window() == nullptr ? 1.0 : window()->effectiveDevicePixelRatio();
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
  return surface_ != nullptr &&
         (!surfaceDrawn_ || roundedClip_ != drawnRoundedClip_);
}

bool RNSkQtCanvasItem::isBlank() const {
  // The surface follows a new device pixel ratio only at the next draw.
  return drawnBlank_ && surface_ != nullptr && !hasNewShape() &&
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
    surface_ =
        width > 0 && height > 0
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
    if (surface_ == nullptr) {
      return false;
    }
    drawLocked(draw);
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
  // The texture is stretched over the item, so this is where a point of the
  // item is in it.
  const auto toPixels =
      SkMatrix::Scale(static_cast<float>(pixelWidth_ / width()),
                      static_cast<float>(pixelHeight_ / height()));
  SkAutoCanvasRestore restore(canvas, true);
  if (const auto *path = std::get_if<SkPath>(&*roundedClip_)) {
    canvas->clipPath(path->makeTransform(toPixels), true);
  } else if (SkRRect clip;
             std::get<SkRRect>(*roundedClip_).transform(toPixels, &clip)) {
    canvas->clipRRect(clip, true);
  } else {
    canvas->clipRect(SkRect::MakeEmpty()); // an empty shape has no transform
  }
  draw(canvas);
}

QImage RNSkQtCanvasItem::makeSnapshotLocked() const {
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

QSGNode *RNSkQtCanvasItem::updatePaintNode(QSGNode *oldNode,
                                           UpdatePaintNodeData *) {
  auto *node = static_cast<QSGSimpleTextureNode *>(oldNode);
  if (window() == nullptr) {
    delete node;
    return nullptr;
  }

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
