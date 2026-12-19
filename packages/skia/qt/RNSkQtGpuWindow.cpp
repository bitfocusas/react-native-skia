#include "RNSkQtGpuWindow.h"

#include <algorithm>
#include <atomic>
#include <cstring>

#include <QHash>
#include <QLoggingCategory>
#include <QMutex>
#include <QOpenGLContext>
#include <QOpenGLFunctions>
#include <QQuickWindow>
#include <QtGui/qopenglcontext_platform.h>

#include "RNSkQtGpuCanvasNode.h"
#include "include/gpu/ganesh/GrContextOptions.h"
#include "include/gpu/ganesh/gl/GrGLAssembleInterface.h"
#include "include/gpu/ganesh/gl/GrGLDirectContext.h"
#include "include/gpu/ganesh/gl/GrGLInterface.h"
#include "include/gpu/ganesh/gl/GrGLTypes.h"

#ifndef GL_PIXEL_PACK_BUFFER
#define GL_PIXEL_PACK_BUFFER 0x88EB
#endif
#ifndef GL_PIXEL_UNPACK_BUFFER
#define GL_PIXEL_UNPACK_BUFFER 0x88EC
#endif
#ifndef GL_EXCLUSIVE_EXT
#define GL_EXCLUSIVE_EXT 0x8F11
#endif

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
std::atomic<int> texturesAbandoned{0};
std::atomic<int> glErrorsSeen{0};
std::atomic<int> blocksBegun{0};
std::atomic<int> replays{0};
// Injected faults to come, by RNSkQtGpuWindow::TestFault.
std::atomic<int> faultsToCome[5] = {};

// How often the resource cache usage and its peak go to the debug log, in
// frames. The peak is kept after every frame that drew, so it also covers what
// a page allocated and let go of between two reports.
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
int RNSkQtGpuWindow::abandonedTextures() { return texturesAbandoned; }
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
  // Which of the state handBackToQt() sets back this context has: the same
  // version and extension rules Skia's GrGLCaps uses to decide what it uses.
  const auto version = current->format().version();
  const bool es = current->isOpenGLES();
  const auto at = [&](int major, int minor) {
    return version >= qMakePair(major, minor);
  };
  handBack_ = {};
  handBack_.interface = interface;
  // GrGLAssembleInterface resolves the divisor where Skia may draw instanced
  // (GL 3.2, ARB_instanced_arrays, ES 3.0, EXT_ or ANGLE_instanced_arrays).
  if (interface->fFunctions.fVertexAttribDivisor) {
    GLint attributes = 0;
    current->functions()->glGetIntegerv(GL_MAX_VERTEX_ATTRIBS, &attributes);
    handBack_.vertexAttributes = std::max(attributes, 0);
  }
  // GrGLCaps::fSamplerObjectSupport.
  if (es ? at(3, 0)
         : at(3, 3) || interface->hasExtension("GL_ARB_sampler_objects")) {
    GLint units = 0;
    current->functions()->glGetIntegerv(GL_MAX_TEXTURE_IMAGE_UNITS, &units);
    handBack_.textureUnits = std::max(units, 0);
  }
  // GrGLCaps's transfer buffer type: pixel buffer objects.
  handBack_.pixelBuffers =
      es ? at(3, 0) || (interface->hasExtension("GL_NV_pixel_buffer_object") &&
                        interface->hasExtension("GL_EXT_unpack_subimage"))
         : at(2, 1) || interface->hasExtension("GL_ARB_pixel_buffer_object") ||
               interface->hasExtension("GL_EXT_pixel_buffer_object");
  contextNumber_ = ++contextsMade;
  ++contextsLive;
  peakResources_ = 0;
  peakBytes_ = 0;
  qCDebug(lcRNSkQtGpu, "GrDirectContext #%d on Qt's %s %s context",
          contextNumber_, procs.egl ? "EGL" : "non-EGL",
          current->isOpenGLES() ? "OpenGL ES" : "OpenGL");
  return true;
}

void RNSkQtGpuWindow::notePeakCacheUsage() {
  // Diagnostics only; the cheap category check comes first.
  if (context_ == nullptr || !lcRNSkQtGpu().isDebugEnabled())
    return;
  int resources = 0;
  size_t bytes = 0;
  context_->getResourceCacheUsage(&resources, &bytes);
  peakResources_ = std::max(peakResources_, resources);
  peakBytes_ = std::max(peakBytes_, bytes);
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
  // GL state Qt 6.4's GL backend (qrhigles2.cpp, qtbase v6.4.2) takes to be
  // at its default without ever setting it, and that Ganesh (GrGLGpu.cpp at
  // the pinned Skia) can leave changed. endExternalCommands() restores none
  // of it. Everything else Ganesh changes Qt sets itself before it relies on
  // it (with each pipeline, clear, viewport, framebuffer, vertex and index
  // buffer, texture and program it binds), or Ganesh sets back itself.
  const auto &gl = handBack_.interface->fFunctions;
  // Vertex attribute divisors. executeCommandBuffer() starts from "no divisor
  // set" and resets only the ones it set; on a compatibility profile or
  // OpenGL ES context it draws in vertex array object 0, as Ganesh does.
  // Ganesh's per-instance attributes (a stroke) left every Qt draw fetching
  // one vertex: a blank window.
  for (int i = 0; i < handBack_.vertexAttributes; ++i)
    gl.fVertexAttribDivisor(GLuint(i), 0);
  // Sampler objects. Qt never calls glBindSampler; a sampler Ganesh leaves on
  // a unit overrides the filtering and wrapping of Qt's texture there.
  for (int unit = 0; unit < handBack_.textureUnits; ++unit)
    gl.fBindSampler(GLuint(unit), 0);
  // Unpack alignment. Ganesh's uploads (uploadTexData) set 1 and leave it;
  // Qt uploads QImages with rows aligned to 4 and sets the alignment only
  // when it needs another value, so its glyph uploads came out sheared. Qt
  // reads back only 4-byte RGBA, where the pack alignment does not matter.
  gl.fPixelStorei(GL_UNPACK_ALIGNMENT, 4);
  // Pixel buffer bindings. Ganesh's buffer transfers leave a buffer bound;
  // Qt never binds one, and with one bound its uploads and reads would take
  // their client pointers as offsets into it.
  if (handBack_.pixelBuffers) {
    gl.fBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    gl.fBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
  }
  // Dithering. Ganesh turns it off in resetContext(); Qt never sets it and
  // draws with GL's default, on, as it does without Skia.
  gl.fEnable(GL_DITHER);
  // Window rectangles (EXT_window_rectangles), which Ganesh's stencil clips
  // set and Qt never does: back to none, GL's default. Resolved only where
  // the extension is.
  if (gl.fWindowRectangles)
    gl.fWindowRectangles(GL_EXCLUSIVE_EXT, 0, nullptr);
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
      notePeakCacheUsage();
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
    qCDebug(lcRNSkQtGpu,
            "Skia GPU resource cache, context #%d: %d resources, %zu bytes; "
            "peak %d resources, %zu bytes",
            contextNumber_, resources, bytes, peakResources_, peakBytes_);
  }
}

void RNSkQtGpuWindow::invalidated() {
  // Qt deletes the nodes before this; any left give their objects up here.
  for (auto *node : nodes_)
    node->releaseGpuResources();
  if (context_ != nullptr && lcRNSkQtGpu().isDebugEnabled())
    qCDebug(lcRNSkQtGpu,
            "Skia GPU resource cache, context #%d released: peak %d "
            "resources, %zu bytes",
            contextNumber_, peakResources_, peakBytes_);
  auto *current = QOpenGLContext::currentContext();
  if (current != nullptr && (glContext_ == nullptr || current == glContext_) &&
      !faultForTests(TestFault::InvalidateWithoutContext)) {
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
    // Left to the driver: no longer live, but counted.
    const auto left = static_cast<int>(discarded_.size());
    texturesLive -= left;
    texturesAbandoned += left;
    discarded_.clear();
  }
  glContext_ = nullptr;
  contextFailed_ = false;
  warnedNotCurrent_ = false;
  maxTextureSize_ = 0;
  handBack_ = {};
  peakResources_ = 0;
  peakBytes_ = 0;
}

} // namespace RNSkia
