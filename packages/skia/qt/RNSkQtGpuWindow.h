#pragma once

#include <QObject>

#include <vector>

#include "include/core/SkRefCnt.h"
#include "include/core/SkSurface.h"
#include "include/gpu/ganesh/GrDirectContext.h"

class QOpenGLContext;
class QQuickWindow;

namespace RNSkia {

class RNSkQtGpuCanvasNode;

// Skia's Ganesh context for one QQuickWindow on the OpenGL scene graph. A child
// of the window, made on the GUI thread on first use; everything else runs on
// the window's render thread. It makes one GrDirectContext on Qt's own GL
// context in the first beforeRendering that has work, draws every dirty canvas
// node of the window there in one external-commands block, and frees the
// context when the scene graph is invalidated.
class RNSkQtGpuWindow final : public QObject {
  Q_OBJECT

public:
  // GUI thread.
  static RNSkQtGpuWindow *forWindow(QQuickWindow *window);
  // Any thread.
  static RNSkQtGpuWindow *find(const QQuickWindow *window);

  ~RNSkQtGpuWindow() override;

  // Render thread.
  void addNode(RNSkQtGpuCanvasNode *node);
  void removeNode(RNSkQtGpuCanvasNode *node);
  // A texture and its Skia surface to free in the next frame, inside the
  // external block, or when the scene graph goes.
  void discard(unsigned int texture, sk_sp<SkSurface> surface);
  // Qt's GL context Skia draws with; null before the first draw.
  QOpenGLContext *glContext() const { return glContext_; }
  // GL_MAX_TEXTURE_SIZE of the current context, asked once.
  int maxTextureSize();

  // For tests and diagnostics, over all windows.
  static int contextsCreated();
  static int liveContexts();
  static int liveTextures();
  // Render thread: a canvas node made or deleted a GL texture.
  static void countTextures(int change);
  // GL errors the canvases took off a context with glGetError, which no later
  // glGetError reports: a test that watches GL errors adds these.
  static int glErrorsTaken();
  static void countGlError();
  // External-commands blocks begun, and canvas pictures replayed into their
  // textures in them: one block per window per frame however many canvases
  // changed. Render thread: a node replayed its picture.
  static int externalBlocks();
  static int canvasesReplayed();
  static void countReplay();

  // Test-only fault injection; production code never calls it. The next
  // `times` occurrences of `fault` act as if they failed: a sync without the
  // window's GL context, a texture allocation that fails (and allocates
  // nothing), Skia's wrap of the texture, or Skia's context on Qt's.
  enum class TestFault {
    SyncContext,
    TextureAllocation,
    TextureWrap,
    SkiaContext
  };
  static void injectFaultForTests(TestFault fault, int times = 1);
  // Any thread: true, once per injected time, when `fault` should happen now.
  static bool faultForTests(TestFault fault);

private:
  explicit RNSkQtGpuWindow(QQuickWindow *window);

  void beforeRendering();
  void invalidated();
  bool ensureContext();
  void freeDiscarded();
  void handBackToQt();

  struct Discarded {
    unsigned int texture;
    sk_sp<SkSurface> surface;
  };

  QQuickWindow *window_;
  sk_sp<GrDirectContext> context_;
  QOpenGLContext *glContext_ = nullptr;
  bool contextFailed_ = false;
  bool warnedNotCurrent_ = false;
  int maxTextureSize_ = 0;
  // What handBackToQt() sets back, asked with the context. Zero where the
  // context has no instancing or sampler objects, as GL before 3.3 and
  // OpenGL ES 2, which Skia then does not use either.
  int vertexAttributes_ = 0;
  int textureUnits_ = 0;
  std::vector<RNSkQtGpuCanvasNode *> nodes_;
  std::vector<Discarded> discarded_;
  quint64 frames_ = 0;
};

} // namespace RNSkia
