#pragma once

#include <QSGSimpleTextureNode>
#include <QSize>

#include <optional>

#include "RNSkQtCanvasItem.h"
#include "include/core/SkMatrix.h"
#include "include/core/SkPicture.h"
#include "include/core/SkRefCnt.h"
#include "include/core/SkSurface.h"

class GrDirectContext;
class QQuickWindow;

namespace RNSkia {

class RNSkQtGpuWindow;

// What one renderToCanvas() on the GPU path handed over. The picture is
// immutable, so the render thread can replay it.
struct RNSkQtGpuPicture {
  sk_sp<SkPicture> picture;
  // The texture's size: the canvas's pixel size when it recorded.
  QSize pixelSize;
  // The rounded clip, in item coordinates, and the scale from item to pixels
  // that the CPU path uses for it (pixel size over item size, which is the
  // device pixel ratio up to rounding).
  std::optional<RNSkQtCanvasItem::RoundedClip> clip;
  SkMatrix toPixels;
  quint64 version = 0;
};

// One canvas in the scene graph on the GPU path: a texture node that owns one
// GL texture (GL_RGBA8) and the Skia surface on it. Lives on the render thread.
// Its window's RNSkQtGpuWindow draws it in beforeRendering. Ancestor clips
// apply to it as to any texture node.
class RNSkQtGpuCanvasNode final : public QSGSimpleTextureNode {
public:
  RNSkQtGpuCanvasNode(RNSkQtGpuWindow *owner, QQuickWindow *window);
  ~RNSkQtGpuCanvasNode() override;

  RNSkQtGpuCanvasNode(const RNSkQtGpuCanvasNode &) = delete;
  RNSkQtGpuCanvasNode &operator=(const RNSkQtGpuCanvasNode &) = delete;

  // Sync (GUI thread blocked). A new size makes a new texture; the old one
  // goes to the window to free in the external block. A size over the GL
  // limit gets no storage of that size (see render()). False without the
  // window's GL context current.
  bool sync(const RNSkQtGpuPicture &picture);
  bool dirty() const { return dirty_; }
  // beforeRendering, inside begin/endExternalCommands, with the window's GL
  // context current; after resetContext() when `context` is not null. Null:
  // Skia could not use the GL context.
  //
  // A texture that cannot be drawn (too large, no Skia context, allocation or
  // Skia's wrap failed) gets a 1x1 transparent storage instead, so Qt samples
  // transparency, never undefined memory. It is not tried again at that size;
  // a new size tries again. Each cause is logged once per node.
  void render(GrDirectContext *context);
  // The scene graph goes while the node lives: its texture and surface go to
  // the window, to free with the context current.
  void releaseGpuResources();

private:
  enum Failure : unsigned {
    kTooLarge = 1,
    kNoSkiaContext = 2,
    kAllocation = 4,
    kWrap = 8,
  };
  void fail(Failure cause, GrDirectContext *context, const char *why);

  RNSkQtGpuWindow *owner_;
  QQuickWindow *window_;
  unsigned int texture_ = 0;
  QSize textureSize_;
  sk_sp<SkSurface> surface_;
  RNSkQtGpuPicture picture_;
  bool dirty_ = false;
  // This texture shows transparency: drawing at its size failed.
  bool failed_ = false;
  Failure pendingFailure_ = kTooLarge;
  bool failurePending_ = false;
  unsigned warned_ = 0;
};

} // namespace RNSkia
