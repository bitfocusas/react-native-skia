#include "RNSkQtGpuCanvasNode.h"

#include <QByteArray>
#include <QLoggingCategory>
#include <QOpenGLContext>
#include <QOpenGLFunctions>
#include <QQuickWindow>
#include <QtQuick/qsgtexture_platform.h>

#include "RNSkQtGpuWindow.h"
#include "RNSkQtRoundedClip.h"
#include "include/core/SkCanvas.h"
#include "include/gpu/ganesh/GrBackendSurface.h"
#include "include/gpu/ganesh/GrDirectContext.h"
#include "include/gpu/ganesh/GrTypes.h"
#include "include/gpu/ganesh/SkSurfaceGanesh.h"
#include "include/gpu/ganesh/gl/GrGLBackendSurface.h"
#include "include/gpu/ganesh/gl/GrGLTypes.h"

#ifndef GL_RGBA8
#define GL_RGBA8 0x8058
#endif

Q_DECLARE_LOGGING_CATEGORY(lcRNSkQtGpu)

namespace RNSkia {

RNSkQtGpuCanvasNode::RNSkQtGpuCanvasNode(RNSkQtGpuWindow *owner,
                                         QQuickWindow *window)
    : owner_(owner), window_(window) {
  // The node owns the QSGTexture wrapper; the GL texture is its own.
  setOwnsTexture(true);
  owner_->addNode(this);
}

RNSkQtGpuCanvasNode::~RNSkQtGpuCanvasNode() {
  owner_->removeNode(this);
  // No GL here: Qt deletes nodes in sync and at shutdown, outside the
  // external block. The window frees them in its next one, or with the scene
  // graph.
  releaseGpuResources();
}

bool RNSkQtGpuCanvasNode::sync(const RNSkQtGpuPicture &picture) {
  auto *context = QOpenGLContext::currentContext();
  if (RNSkQtGpuWindow::faultForTests(RNSkQtGpuWindow::TestFault::SyncContext) ||
      context == nullptr ||
      (owner_->glContext() != nullptr && context != owner_->glContext()))
    return false;
  if (texture_ == 0 || picture.pixelSize != textureSize_) {
    // Binds nothing, so Qt's GL state stays as it was. The storage comes at
    // draw time, inside the external block. Without a name the node keeps
    // what it has.
    GLuint texture = 0;
    context->functions()->glGenTextures(1, &texture);
    if (texture == 0)
      return false;
    releaseGpuResources();
    texture_ = texture;
    RNSkQtGpuWindow::countTextures(1);
    textureSize_ = picture.pixelSize;
    // Checked before any storage: no GL error and no huge wrapper for a size
    // the context cannot hold.
    const int limit = owner_->maxTextureSize();
    failed_ = false;
    failurePending_ =
        textureSize_.width() > limit || textureSize_.height() > limit;
    pendingFailure_ = kTooLarge;
    setTexture(QNativeInterface::QSGOpenGLTexture::fromNative(
        texture_, window_, failurePending_ ? QSize(1, 1) : textureSize_,
        QQuickWindow::TextureHasAlphaChannel));
    // No storage yet: nothing to show until render() draws it.
    hide(true);
    dirty_ = true;
  }
  if (dirty_ || picture.version != picture_.version) {
    picture_ = picture;
    dirty_ = true;
    markDirty(DirtyMaterial);
  }
  return true;
}

void RNSkQtGpuCanvasNode::hide(bool hidden) {
  if (hidden_ == hidden)
    return;
  hidden_ = hidden;
  markDirty(DirtySubtreeBlocked);
}

void RNSkQtGpuCanvasNode::warnOnce(Failure cause, const char *message) {
  if ((warned_ & cause) != 0)
    return;
  warned_ |= cause;
  qCWarning(lcRNSkQtGpu, "Skia canvas of %dx%d pixels %s", textureSize_.width(),
            textureSize_.height(), message);
}

void RNSkQtGpuCanvasNode::fail(Failure cause, const char *why) {
  // No fallback storage, which could fail as well: the node shows nothing.
  failed_ = true;
  failurePending_ = false;
  surface_.reset();
  hide(true);
  if ((warned_ & cause) == 0)
    warnOnce(cause, QByteArray("stays empty: ").append(why).constData());
}

void RNSkQtGpuCanvasNode::render(GrDirectContext *context) {
  if (!dirty_ || texture_ == 0)
    return;
  dirty_ = false;
  if (failed_)
    return; // not again at this size
  if (failurePending_) {
    fail(pendingFailure_, "larger than GL_MAX_TEXTURE_SIZE");
    return;
  }
  if (context == nullptr) {
    fail(kNoSkiaContext, "Skia cannot use Qt's GL context");
    return;
  }
  const int width = textureSize_.width(), height = textureSize_.height();
  if (surface_ == nullptr) {
    auto *gl = QOpenGLContext::currentContext()->functions();
    // An error from before is not this allocation's. It is counted for tests
    // that watch GL errors, as glGetError no longer reports it, and logged
    // once. Bounded: a lost context may report one without end.
    for (int i = 0; i < 64; ++i) {
      const GLenum error = gl->glGetError();
      if (error == GL_NO_ERROR)
        break;
      RNSkQtGpuWindow::countGlError();
      if ((warned_ & kErrorBefore) == 0)
        warnOnce(kErrorBefore,
                 QByteArray("found GL error 0x")
                     .append(QByteArray::number(error, 16))
                     .append(" pending before its texture allocation, not "
                             "its own; later ones are counted, not logged")
                     .constData());
    }
    gl->glBindTexture(GL_TEXTURE_2D, texture_);
    GLenum error = GL_OUT_OF_MEMORY;
    if (!RNSkQtGpuWindow::faultForTests(
            RNSkQtGpuWindow::TestFault::TextureAllocation)) {
      gl->glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA,
                       GL_UNSIGNED_BYTE, nullptr);
      error = gl->glGetError();
      if (error != GL_NO_ERROR)
        RNSkQtGpuWindow::countGlError();
    }
    gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    gl->glBindTexture(GL_TEXTURE_2D, 0);
    // Skia caches the texture binding.
    context->resetContext(kTextureBinding_GrGLBackendState);
    if (error != GL_NO_ERROR) {
      fail(kAllocation, "GL could not allocate its texture");
      return;
    }
    const GrGLTextureInfo info{GL_TEXTURE_2D, texture_, GL_RGBA8};
    if (!RNSkQtGpuWindow::faultForTests(
            RNSkQtGpuWindow::TestFault::TextureWrap))
      surface_ = SkSurfaces::WrapBackendTexture(
          context,
          GrBackendTextures::MakeGL(width, height, skgpu::Mipmapped::kNo, info),
          kTopLeft_GrSurfaceOrigin, 0, kRGBA_8888_SkColorType, nullptr,
          nullptr);
    if (surface_ == nullptr) {
      fail(kWrap, "Skia could not draw into its GL texture");
      return;
    }
  }
  drawClippedPicture(surface_->getCanvas(), picture_.picture, picture_.clip,
                     picture_.toPixels);
  RNSkQtGpuWindow::countReplay();
  hide(false);
}

void RNSkQtGpuCanvasNode::releaseGpuResources() {
  if (texture_ != 0)
    owner_->discard(texture_, std::move(surface_));
  texture_ = 0;
  surface_.reset();
  textureSize_ = {};
}

} // namespace RNSkia
