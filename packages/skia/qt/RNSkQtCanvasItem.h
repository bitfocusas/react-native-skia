#pragma once

#include <functional>
#include <mutex>
#include <optional>

#include <QImage>
#include <QQuickItem>

#include "include/core/SkRRect.h"
#include "include/core/SkSurface.h"

class QSGNode;
class SkCanvas;

namespace RNSkia {

// CPU-raster counterpart of RNSkCanvasProvider's render callback contract.
class RNSkQtCanvasItem : public QQuickItem {
  Q_OBJECT
  Q_PROPERTY(
      int nativeId READ nativeId WRITE setNativeId NOTIFY nativeIdChanged)
  Q_PROPERTY(int pixelWidth READ pixelWidth NOTIFY surfaceSizeChanged)
  Q_PROPERTY(int pixelHeight READ pixelHeight NOTIFY surfaceSizeChanged)

public:
  using DrawCallback = std::function<void(SkCanvas *)>;

  RNSkQtCanvasItem();
  ~RNSkQtCanvasItem() override;

  RNSkQtCanvasItem(const RNSkQtCanvasItem &) = delete;
  RNSkQtCanvasItem &operator=(const RNSkQtCanvasItem &) = delete;

  int nativeId() const;
  void setNativeId(int nativeId);
  int pixelWidth() const;
  int pixelHeight() const;
  bool renderToCanvas(const DrawCallback &draw);
  // Keeps every draw inside `clip`, in item coordinates, with smooth edges and
  // transparent pixels outside. For a host that clips this item to a rounded
  // shape with a hard edge, as a stencil does. A new value emits
  // roundedClipChanged() and requests a redraw. The old shape stays until the
  // host has drawn; RNSkQtManager draws at once. GUI thread.
  void setRoundedClip(std::optional<SkRRect> clip);
  std::optional<SkRRect> roundedClip() const;
  QImage makeSnapshot() const;
  // How many times renderToCanvas() drew, for tests and diagnostics.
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

protected:
  void geometryChange(const QRectF &newGeometry,
                      const QRectF &oldGeometry) override;
  QSGNode *updatePaintNode(QSGNode *oldNode,
                           UpdatePaintNodeData *data) override;

private:
  bool ensureRasterSurface();
  void drawLocked(const DrawCallback &draw);
  QImage makeSnapshotLocked() const;
  qreal devicePixelRatio() const;

  // GUI draw/resize and scene-graph snapshot can run on different threads.
  mutable std::mutex rasterMutex_;
  sk_sp<SkSurface> surface_;
  std::optional<SkRRect> roundedClip_;
  int nativeId_ = 0;
  int pixelWidth_ = 0;
  int pixelHeight_ = 0;
  bool textureDirty_ = true;
  quint64 rasterCount_ = 0;
};

} // namespace RNSkia
