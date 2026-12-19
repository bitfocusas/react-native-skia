#include "RNSkQtGpuWindow.h"

#include <algorithm>
#include <atomic>
#include <cstring>

#include <QHash>
#include <QLoggingCategory>
#include <QMutex>
#include <QOpenGLContext>
#include <QOpenGLExtraFunctions>
#include <QOpenGLFunctions>
#include <QQuickWindow>
#include <QtGui/qopenglcontext_platform.h>

#include "RNSkQtGpuCanvasNode.h"
#include "include/gpu/ganesh/GrContextOptions.h"
#include "include/gpu/ganesh/gl/GrGLAssembleInterface.h"
#include "include/gpu/ganesh/gl/GrGLDirectContext.h"
#include "include/gpu/ganesh/gl/GrGLInterface.h"
#include "include/gpu/ganesh/gl/GrGLTypes.h"

// Debug output only when asked for, as with
// QT_LOGGING_RULES=rnqt.skia.gpu.debug=true.
Q_LOGGING_CATEGORY(lcRNSkQtGpu, "rnqt.skia.gpu", QtWarningMsg)

namespace RNSkia {
namespace {

struct Registry {
  QMutex mutex;
  QHash<const QQuickWindow *, RNSkQtGpuWindow *> windows;
};
// A window can outlive the statics, at exit.
Q_GLOBAL_STATIC(Registry, registry)

std::atomic<int> contextsMade{0};
std::atomic<int> contextsLive{0};
std::atomic<int> texturesLive{0};
std::atomic<int> glErrorsSeen{0};
std::atomic<int> blocksBegun{0};
std::atomic<int> replays{0};
// Injected faults to come, by RNSkQtGpuWindow::TestFault.
std::atomic<int> faultsToCome[4] = {};

// How often the resource cache usage goes to the debug log, in frames.
constexpr quint64 kCacheLogFrames = 600;

struct ProcSource {
  QOpenGLContext *context;
  bool egl;
};

bool isEglContext(QOpenGLContext *context) {
#if QT_CONFIG(egl)
  return context->nativeInterface<QNativeInterface::QEGLContext>() != nullptr;
#else
  Q_UNUSED(context);
  return false;
#endif
}

// Every GL function Skia uses comes from Qt's context; the artifact links no
// GL library. Skia also asks for eglQueryString and eglGetCurrentDisplay to
// read EGL extensions. glXGetProcAddress answers any name with a stub, so on a
// GLX context (xcb) those calls would crash: egl* functions only for an EGL
// context (Wayland, eglfs).
GrGLFuncPtr glProc(void *source, const char name[]) {
  const auto *procs = static_cast<const ProcSource *>(source);
  if (!procs->egl && std::strncmp(name, "egl", 3) == 0)
    return nullptr;
  return reinterpret_cast<GrGLFuncPtr>(procs->context->getProcAddress(name));
}

} // namespace

RNSkQtGpuWindow *RNSkQtGpuWindow::find(const QQuickWindow *window) {
  if (registry.isDestroyed())
    return nullptr;
  QMutexLocker lock(&registry->mutex);
  return registry->windows.value(window, nullptr);
}

RNSkQtGpuWindow *RNSkQtGpuWindow::forWindow(QQuickWindow *window) {
  if (auto *existing = find(window))
    return existing;
  return new RNSkQtGpuWindow(window);
}

RNSkQtGpuWindow::RNSkQtGpuWindow(QQuickWindow *window)
    : QObject(window), window_(window) {
  {
    QMutexLocker lock(&registry->mutex);
    registry->windows.insert(window, this);
  }
  // Both arrive on the render thread.
  connect(window, &QQuickWindow::beforeRendering, this,
          &RNSkQtGpuWindow::beforeRendering, Qt::DirectConnection);
  connect(window, &QQuickWindow::sceneGraphInvalidated, this,
          &RNSkQtGpuWindow::invalidated, Qt::DirectConnection);
}

RNSkQtGpuWindow::~RNSkQtGpuWindow() {
  // The window's scene graph is gone by now: ~QQuickWindow cleans up its
  // nodes and invalidates it before it deletes its children.
  if (registry.isDestroyed())
    return;
  QMutexLocker lock(&registry->mutex);
  registry->windows.remove(window_);
}

void RNSkQtGpuWindow::addNode(RNSkQtGpuCanvasNode *node) {
  nodes_.push_back(node);
}

void RNSkQtGpuWindow::removeNode(RNSkQtGpuCanvasNode *node) {
  nodes_.erase(std::remove(nodes_.begin(), nodes_.end(), node), nodes_.end());
}

void RNSkQtGpuWindow::discard(unsigned int texture, sk_sp<SkSurface> surface) {
  discarded_.push_back({texture, std::move(surface)});
}

int RNSkQtGpuWindow::contextsCreated() { return contextsMade; }
int RNSkQtGpuWindow::liveContexts() { return contextsLive; }
int RNSkQtGpuWindow::liveTextures() { return texturesLive; }
void RNSkQtGpuWindow::countTextures(int change) { texturesLive += change; }
int RNSkQtGpuWindow::glErrorsTaken() { return glErrorsSeen; }
void RNSkQtGpuWindow::countGlError() { ++glErrorsSeen; }
int RNSkQtGpuWindow::externalBlocks() { return blocksBegun; }
int RNSkQtGpuWindow::canvasesReplayed() { return replays; }
void RNSkQtGpuWindow::countReplay() { ++replays; }

void RNSkQtGpuWindow::injectFaultForTests(TestFault fault, int times) {
  faultsToCome[static_cast<int>(fault)] = times;
}

bool RNSkQtGpuWindow::faultForTests(TestFault fault) {
  auto &toCome = faultsToCome[static_cast<int>(fault)];
  int left = toCome.load();
  while (left > 0)
    if (toCome.compare_exchange_weak(left, left - 1))
      return true;
  return false;
}

int RNSkQtGpuWindow::maxTextureSize() {
  if (maxTextureSize_ == 0) {
    GLint limit = 0;
    QOpenGLContext::currentContext()->functions()->glGetIntegerv(
        GL_MAX_TEXTURE_SIZE, &limit);
    maxTextureSize_ = limit > 0 ? limit : 2048; // GLES 2's minimum
  }
  return maxTextureSize_;
}

bool RNSkQtGpuWindow::ensureContext() {
  // Called with glContext_ current.
  if (context_ != nullptr)
    return true;
  if (contextFailed_)
    return false;
  auto *current = glContext_;
  ProcSource procs{current, isEglContext(current)};
  const auto interface = GrGLMakeAssembledInterface(&procs, glProc);
  if (interface != nullptr && !faultForTests(TestFault::SkiaContext))
    context_ = GrDirectContexts::MakeGL(interface, GrContextOptions());
  if (context_ == nullptr) {
    contextFailed_ = true;
    qCWarning(lcRNSkQtGpu,
              "Skia could not use Qt's %s GL context; GPU "
              "canvases in this window stay empty",
              procs.egl ? "EGL" : "non-EGL");
    return false;
  }
  const auto version = current->format().version();
  if (current->isOpenGLES() ? version >= qMakePair(3, 0)
                            : version >= qMakePair(3, 3)) {
    auto *gl = current->functions();
    GLint attributes = 0, units = 0;
    gl->glGetIntegerv(GL_MAX_VERTEX_ATTRIBS, &attributes);
    gl->glGetIntegerv(GL_MAX_TEXTURE_IMAGE_UNITS, &units);
    vertexAttributes_ = std::max(attributes, 0);
    textureUnits_ = std::max(units, 0);
  }
  ++contextsMade;
  ++contextsLive;
  qCDebug(lcRNSkQtGpu, "GrDirectContext on Qt's %s %s context",
          procs.egl ? "EGL" : "non-EGL",
          current->isOpenGLES() ? "OpenGL ES" : "OpenGL");
  return true;
}

void RNSkQtGpuWindow::freeDiscarded() {
  if (discarded_.empty())
    return;
  // Skia lets go of a texture before it is deleted.
  for (auto &item : discarded_)
    item.surface.reset();
  auto *gl = QOpenGLContext::currentContext()->functions();
  for (auto &item : discarded_) {
    GLuint texture = item.texture;
    gl->glDeleteTextures(1, &texture);
    countTextures(-1);
  }
  discarded_.clear();
  if (context_ != nullptr)
    context_->resetContext(kTextureBinding_GrGLBackendState);
}

void RNSkQtGpuWindow::handBackToQt() {
  // Qt 6.4's GL backend never sets two things it takes to be zero, and
  // endExternalCommands() restores neither (qrhigles2.cpp, qtbase v6.4.2):
  // - each vertex attribute's divisor. executeCommandBuffer() starts from
  //   "no divisor set" and resets only the ones it set itself. On a
  //   compatibility profile or OpenGL ES context it draws in vertex array
  //   object 0, which Skia draws in too.
  // - the sampler object of each texture unit: it never calls glBindSampler.
  // Ganesh sets both, for example per-instance attributes for a stroke and a
  // sampler for its atlas. A divisor left on an attribute makes every Qt draw
  // fetch one vertex: the window shows the clear colour, this frame and every
  // later one, as Skia does not draw again until a canvas changes.
  auto *gl = glContext_->extraFunctions();
  for (int i = 0; i < vertexAttributes_; ++i)
    gl->glVertexAttribDivisor(GLuint(i), 0);
  for (int unit = 0; unit < textureUnits_; ++unit)
    gl->glBindSampler(GLuint(unit), 0);
}

void RNSkQtGpuWindow::beforeRendering() {
  ++frames_;
  const bool work =
      !discarded_.empty() || std::any_of(nodes_.begin(), nodes_.end(),
                                         [](const RNSkQtGpuCanvasNode *node) {
                                           return node->dirty();
                                         });
  if (work) {
    // Skia's context and every GL object here belong to one Qt context. With
    // any other current, or none, the work waits: no GL call.
    auto *current = QOpenGLContext::currentContext();
    if (glContext_ == nullptr)
      glContext_ = current;
    if (current == nullptr || current != glContext_) {
      if (!warnedNotCurrent_) {
        warnedNotCurrent_ = true;
        qCWarning(lcRNSkQtGpu, "beforeRendering without the window's GL "
                               "context current; Skia canvases wait");
      }
      return;
    }
    // Qt's GL commands so far run first; afterwards Qt restores its own state.
    window_->beginExternalCommands();
    ++blocksBegun;
    if (ensureContext()) {
      // Qt changed GL state since Skia last drew, and Skia caches it.
      context_->resetContext();
      freeDiscarded();
      for (auto *node : nodes_)
        node->render(context_.get());
      context_->flushAndSubmit();
      handBackToQt();
    } else {
      freeDiscarded();
      // The nodes hide their textures, which have no storage.
      for (auto *node : nodes_)
        node->render(nullptr);
    }
    window_->endExternalCommands();
  }
  if (context_ != nullptr && frames_ % kCacheLogFrames == 0 &&
      lcRNSkQtGpu().isDebugEnabled()) {
    int resources = 0;
    size_t bytes = 0;
    context_->getResourceCacheUsage(&resources, &bytes);
    qCDebug(lcRNSkQtGpu, "Skia GPU resource cache: %d resources, %zu bytes",
            resources, bytes);
  }
}

void RNSkQtGpuWindow::invalidated() {
  // Qt deletes the nodes before this; any left give their objects up here.
  for (auto *node : nodes_)
    node->releaseGpuResources();
  auto *current = QOpenGLContext::currentContext();
  if (current != nullptr && (glContext_ == nullptr || current == glContext_)) {
    freeDiscarded();
    if (context_ != nullptr) {
      context_->flushAndSubmit();
      context_.reset();
      --contextsLive;
    }
  } else {
    // Never a GL call without the context: Skia forgets its objects, and the
    // textures are left to the driver.
    qCWarning(lcRNSkQtGpu,
              "scene graph invalidated without its GL context current; %zu "
              "canvas textures leak",
              discarded_.size());
    if (context_ != nullptr) {
      context_->abandonContext();
      context_.reset();
      --contextsLive;
    }
    for (auto &item : discarded_)
      item.surface.reset();
    discarded_.clear();
  }
  glContext_ = nullptr;
  contextFailed_ = false;
  warnedNotCurrent_ = false;
  maxTextureSize_ = 0;
  vertexAttributes_ = 0;
  textureUnits_ = 0;
}

} // namespace RNSkia
