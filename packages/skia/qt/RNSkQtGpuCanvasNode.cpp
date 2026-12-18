#include "RNSkQtGpuCanvasNode.h"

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
  if (context == nullptr ||
      (owner_->glContext() != nullptr && context != owner_->glContext()))
    return false;
  if (texture_ == 0 || picture.pixelSize != textureSize_) {
    releaseGpuResources();
    // Binds nothing, so Qt's GL state stays as it was. The storage comes at
    // draw time, inside the external block.
    GLuint texture = 0;
    context->functions()->glGenTextures(1, &texture);
    if (texture == 0)
      return false;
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
    dirty_ = true;
  }
  if (dirty_ || picture.version != picture_.version) {
    picture_ = picture;
    dirty_ = true;
    markDirty(DirtyMaterial);
  }
  return true;
}

void RNSkQtGpuCanvasNode::fail(Failure cause, GrDirectContext *context,
                               const char *why) {
  failed_ = true;
  failurePending_ = false;
  surface_.reset();
  auto *gl = QOpenGLContext::currentContext()->functions();
  const quint32 transparent = 0;
  gl->glBindTexture(GL_TEXTURE_2D, texture_);
  gl->glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA,
                   GL_UNSIGNED_BYTE, &transparent);
  gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  gl->glBindTexture(GL_TEXTURE_2D, 0);
  if (context != nullptr)
    context->resetContext(kTextureBinding_GrGLBackendState |
                          kPixelStore_GrGLBackendState);
  if ((warned_ & cause) == 0) {
    warned_ |= cause;
    qCWarning(lcRNSkQtGpu, "Skia canvas of %dx%d pixels stays empty: %s",
              textureSize_.width(), textureSize_.height(), why);
  }
}

void RNSkQtGpuCanvasNode::render(GrDirectContext *context) {
  if (!dirty_ || texture_ == 0)
    return;
  dirty_ = false;
  if (failed_)
    return; // not again at this size
  if (failurePending_) {
    fail(pendingFailure_, context, "larger than GL_MAX_TEXTURE_SIZE");
    return;
  }
  if (context == nullptr) {
    fail(kNoSkiaContext, context, "Skia cannot use Qt's GL context");
    return;
  }
  const int width = textureSize_.width(), height = textureSize_.height();
  if (surface_ == nullptr) {
    auto *gl = QOpenGLContext::currentContext()->functions();
    // An error from before is not this allocation's.
    for (GLenum error = gl->glGetError(); error != GL_NO_ERROR;
         error = gl->glGetError())
      qCWarning(lcRNSkQtGpu, "GL error 0x%x before a canvas texture", error);
    gl->glBindTexture(GL_TEXTURE_2D, texture_);
    gl->glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, nullptr);
    const GLenum error = gl->glGetError();
    gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    gl->glBindTexture(GL_TEXTURE_2D, 0);
    // Skia caches the texture binding.
    context->resetContext(kTextureBinding_GrGLBackendState);
    if (error != GL_NO_ERROR) {
      fail(kAllocation, context, "GL could not allocate its texture");
      return;
    }
    const GrGLTextureInfo info{GL_TEXTURE_2D, texture_, GL_RGBA8};
    surface_ = SkSurfaces::WrapBackendTexture(
        context,
        GrBackendTextures::MakeGL(width, height, skgpu::Mipmapped::kNo, info),
        kTopLeft_GrSurfaceOrigin, 0, kRGBA_8888_SkColorType, nullptr, nullptr);
    if (surface_ == nullptr) {
      fail(kWrap, context, "Skia could not draw into its GL texture");
      return;
    }
  }
  drawClippedPicture(surface_->getCanvas(), picture_.picture, picture_.clip,
                     picture_.toPixels);
}

void RNSkQtGpuCanvasNode::releaseGpuResources() {
  if (texture_ != 0)
    owner_->discard(texture_, std::move(surface_));
  texture_ = 0;
  surface_.reset();
  textureSize_ = {};
}

} // namespace RNSkia
