#include "RNSkQtManager.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include <QMetaObject>
#include <QPointer>
#include <QTimer>

#include "RNSkJsiViewApi.h"
#include "RNSkManager.h"
#include "RNSkPictureView.h"
#include "RNSkQtCanvasItem.h"
#include "RNSkQtPlatformContext.h"

namespace RNSkia {
namespace {

std::shared_ptr<facebook::react::CallInvoker>
requireCallInvoker(std::shared_ptr<facebook::react::CallInvoker> callInvoker) {
  if (!callInvoker) {
    throw std::invalid_argument(
        "RNSkQtManager requires an injected React Native CallInvoker.");
  }
  return callInvoker;
}

float requirePixelDensity(float pixelDensity) {
  if (pixelDensity <= 0.0f) {
    throw std::invalid_argument("RNSkQtManager pixel density must be positive.");
  }
  return pixelDensity;
}

double nowMs() {
  return std::chrono::duration<double, std::milli>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// Created and used on the GUI thread, where RNSkView schedules its draws.
// Only the size is also read on the JS thread (RNSkView::makeImageSnapshot),
// from the item's PixelSize, never from the item itself: the GUI thread can
// resize or delete the item meanwhile.
class RNSkQtCanvasProvider final : public RNSkCanvasProvider {
public:
  RNSkQtCanvasProvider(RNSkQtCanvasItem *item,
                       std::shared_ptr<std::atomic<double>> maxRedrawRate)
      : RNSkCanvasProvider([item = QPointer<RNSkQtCanvasItem>(item)]() {
          if (item != nullptr) {
            item->requestRedraw();
          }
        }),
        item_(item), size_(item->sharedPixelSize()),
        maxRedrawRate_(std::move(maxRedrawRate)) {}

  ~RNSkQtCanvasProvider() {
    // The timer is the item's child; the provider can die on another thread.
    if (deferred_ != nullptr) {
      deferred_->deleteLater();
    }
  }

  void setView(std::weak_ptr<RNSkView> view) { view_ = std::move(view); }

  // Any thread.
  int getWidth() override { return size_->load().width(); }
  int getHeight() override { return size_->load().height(); }
  SkISize getSize() override { return size_->load(); }
  bool renderToCanvas(const std::function<void(SkCanvas *)> &draw) override {
    if (item_ == nullptr) {
      return false;
    }
    // Without a picture a draw only clears. Ask the draw itself: JS can have
    // changed the renderer's picture since.
    const auto *pictureDraw = draw.target<RNSkPictureDraw>();
    const bool blank =
        pictureDraw != nullptr && pictureDraw->picture == nullptr;
    if (blank && item_->isBlank()) {
      return true;
    }
    const auto rate = maxRedrawRate_->load();
    if (rate > 0 && !item_->hasNewShape() && lastRasterMs_ > 0) {
      const auto periodMs = 1000.0 / rate;
      // A little slack for timer jitter, so a steady stream at the cap is
      // not pushed to every other period.
      const auto wait = lastRasterMs_ + periodMs - nowMs();
      if (wait > 1.0) {
        defer(wait);
        return true;
      }
    }
    if (deferred_ != nullptr) {
      deferred_->stop();
    }
    // Clearing does not count, or a canvas's first picture would wait for a
    // period.
    if (!blank) {
      lastRasterMs_ = nowMs();
    }
    return item_->renderToCanvas(draw, blank);
  }

private:
  void defer(double waitMs) {
    if (deferred_ == nullptr) {
      deferred_ = new QTimer(item_);
      deferred_->setTimerType(Qt::PreciseTimer);
      deferred_->setSingleShot(true);
      QObject::connect(deferred_, &QTimer::timeout, deferred_,
                       [view = view_]() {
                         // Draws the picture current now, not the one that
                         // was deferred.
                         if (const auto strong = view.lock()) {
                           strong->redraw();
                         }
                       });
    }
    if (!deferred_->isActive()) {
      deferred_->start(static_cast<int>(std::ceil(waitMs)));
    }
  }

  QPointer<RNSkQtCanvasItem> item_;
  std::shared_ptr<const RNSkQtCanvasItem::PixelSize> size_;
  std::shared_ptr<std::atomic<double>> maxRedrawRate_;
  std::weak_ptr<RNSkView> view_;
  QPointer<QTimer> deferred_;
  double lastRasterMs_ = 0;
};

} // namespace

class RNSkQtManager::Impl {
public:
  struct AttachedView {
    QPointer<RNSkQtCanvasItem> item;
    std::shared_ptr<RNSkPictureView> view;
    QMetaObject::Connection releasedConnection;
    QMetaObject::Connection destroyedConnection;
    QMetaObject::Connection newShapeConnection;
  };

  Impl(facebook::jsi::Runtime &runtime,
       std::shared_ptr<facebook::react::CallInvoker> jsCallInvoker,
       float pixelDensity)
      : context(std::make_shared<RNSkQtPlatformContext>(
            requireCallInvoker(jsCallInvoker),
            requirePixelDensity(pixelDensity))),
        manager(std::make_shared<RNSkManager>(
            &runtime, requireCallInvoker(std::move(jsCallInvoker)), context)),
        owner(&runtime) {
    // This runtime's pictures set before their views register stay its own:
    // another runtime alive at the same time numbers its views the same way.
    ViewRegistry::getInstance().scopePendingTo(owner);
  }

  ~Impl() {
    // Prevent detached asset workers from entering JSI callbacks while manager
    // and Hermes bindings are being released.
    context->invalidate();
    for (const auto &[nativeId, attached] : views) {
      QObject::disconnect(attached.releasedConnection);
      QObject::disconnect(attached.destroyedConnection);
      QObject::disconnect(attached.newShapeConnection);
      manager->unregisterSkiaView(nativeId);
    }
    // Every runtime numbers its canvases from the same start, so the next
    // runtime in this process reuses these ids. On Qt a canvas sets its first
    // picture before its view registers, which an id left unregistered here
    // would drop.
    for (const auto nativeId : usedIds) {
      ViewRegistry::getInstance().forgetUnregistered(nativeId);
    }
    // Properties this runtime set on ids whose views never registered (a
    // canvas that never mounted) would keep their pictures alive. Only this
    // runtime's are removed; another runtime's on the same ids stay.
    ViewRegistry::getInstance().removeOwnedBy(owner);
  }

  // Removes registry entry and picture view. Returns last submitted picture.
  sk_sp<SkPicture> detach(size_t nativeId) {
    const auto found = views.find(nativeId);
    if (found == views.end()) {
      return nullptr;
    }
    QObject::disconnect(found->second.releasedConnection);
    QObject::disconnect(found->second.destroyedConnection);
    QObject::disconnect(found->second.newShapeConnection);
    auto picture = std::static_pointer_cast<RNSkPictureRenderer>(
                       found->second.view->getRenderer())
                       ->getPicture();
    manager->unregisterSkiaView(nativeId);
    views.erase(found);
    return picture;
  }

  std::shared_ptr<RNSkQtPlatformContext> context;
  std::shared_ptr<RNSkManager> manager;
  // This runtime: identifies its entries in ViewRegistry, never dereferenced.
  const facebook::jsi::Runtime *owner;
  std::unordered_map<size_t, AttachedView> views;
  // Every id attached by this manager's runtime.
  std::unordered_set<size_t> usedIds;
  // Pictures of detached, not yet released views. Picture payload stays
  // JSI-owned elsewhere; this keeps only the last drawn reference.
  std::unordered_map<size_t, sk_sp<SkPicture>> retainedPictures;
  std::shared_ptr<std::atomic<double>> maxRedrawRate =
      std::make_shared<std::atomic<double>>(0.0);
};

RNSkQtManager::RNSkQtManager(
    facebook::jsi::Runtime &runtime,
    std::shared_ptr<facebook::react::CallInvoker> jsCallInvoker,
    float pixelDensity)
    : impl_(std::make_unique<Impl>(runtime, std::move(jsCallInvoker),
                                   pixelDensity)) {}

RNSkQtManager::~RNSkQtManager() = default;

void RNSkQtManager::attachPictureView(size_t nativeId, RNSkQtCanvasItem *item) {
  if (nativeId == 0 || item == nullptr || item->nativeId() != nativeId) {
    throw std::invalid_argument(
        "attachPictureView requires a nonzero nativeId assigned to its Qt item.");
  }
  auto retained = impl_->detach(nativeId);
  if (const auto found = impl_->retainedPictures.find(nativeId);
      found != impl_->retainedPictures.end()) {
    if (retained == nullptr) {
      retained = std::move(found->second);
    }
    impl_->retainedPictures.erase(found);
  }

  auto provider =
      std::make_shared<RNSkQtCanvasProvider>(item, impl_->maxRedrawRate);
  auto view = std::make_shared<RNSkPictureView>(impl_->context, provider);
  provider->setView(view);
  view->setNativeId(nativeId);
  if (retained != nullptr) {
    // Restore before registration: pending JS properties applied by
    // registerSkiaView still replace the retained picture.
    std::static_pointer_cast<RNSkPictureRenderer>(view->getRenderer())
        ->setPicture(std::move(retained));
  }
  impl_->manager->registerSkiaView(nativeId, view, impl_->owner);
  impl_->usedIds.insert(nativeId);

  Impl::AttachedView attached;
  attached.item = item;
  attached.view = std::move(view);
  attached.releasedConnection = QObject::connect(
      item, &RNSkQtCanvasItem::nativeIdReleased, item,
      [this, nativeId](int releasedId) {
        if (releasedId == static_cast<int>(nativeId)) {
          releasePictureView(nativeId);
        }
      });
  attached.destroyedConnection = QObject::connect(
      item, &QObject::destroyed, item,
      [this, nativeId](QObject *) { releasePictureView(nativeId); });
  const auto weakView = std::weak_ptr<RNSkPictureView>(attached.view);
  // Not queued: a new size, or a clip that follows a moving item, belongs in
  // the frame that shows it. The item also asks when no frame comes.
  attached.newShapeConnection = QObject::connect(
      item, &RNSkQtCanvasItem::newShapeNeedsDraw, item, [weakView] {
        if (const auto view = weakView.lock())
          view->redraw();
      });
  impl_->views.emplace(nativeId, std::move(attached));
}

void RNSkQtManager::detachPictureView(size_t nativeId) {
  if (auto picture = impl_->detach(nativeId); picture != nullptr) {
    impl_->retainedPictures.insert_or_assign(nativeId, std::move(picture));
  } else {
    impl_->retainedPictures.erase(nativeId);
  }
}

void RNSkQtManager::releasePictureView(size_t nativeId) {
  (void)impl_->detach(nativeId);
  impl_->retainedPictures.erase(nativeId);
}

void RNSkQtManager::setMaxRedrawRate(double framesPerSecond) {
  impl_->maxRedrawRate->store(
      std::isfinite(framesPerSecond) && framesPerSecond > 0
          ? std::min(framesPerSecond, 1000.0)
          : 0.0);
}

double RNSkQtManager::maxRedrawRate() const {
  return impl_->maxRedrawRate->load();
}

std::shared_ptr<RNSkManager> RNSkQtManager::skiaManager() const {
  return impl_->manager;
}

std::shared_ptr<RNSkQtPlatformContext>
RNSkQtManager::platformContext() const {
  return impl_->context;
}

} // namespace RNSkia
