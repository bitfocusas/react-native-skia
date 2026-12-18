#pragma once

#include <optional>
#include <variant>

#include "include/core/SkCanvas.h"
#include "include/core/SkColor.h"
#include "include/core/SkMatrix.h"
#include "include/core/SkPath.h"
#ifdef RNSK_QT_GPU
#include "include/core/SkPicture.h"
#endif
#include "include/core/SkRRect.h"
#include "include/core/SkRect.h"

namespace RNSkia {

// Internal to the Qt canvas: how both paths apply a rounded clip.

// Clips `canvas` to `clip`, in item coordinates, with smooth edges. `toPixels`
// maps a point of the item to the surface, which is stretched over the item.
inline void clipToRoundedShape(SkCanvas *canvas,
                               const std::variant<SkRRect, SkPath> &clip,
                               const SkMatrix &toPixels) {
  if (const auto *path = std::get_if<SkPath>(&clip)) {
    canvas->clipPath(path->makeTransform(toPixels), true);
  } else if (SkRRect pixels;
             std::get<SkRRect>(clip).transform(toPixels, &pixels)) {
    canvas->clipRRect(pixels, true);
  } else {
    canvas->clipRect(SkRect::MakeEmpty()); // an empty shape has no transform
  }
}

#ifdef RNSK_QT_GPU
// The GPU path only. The whole surface from `picture`: transparent first, then
// the picture inside the clip.
inline void
drawClippedPicture(SkCanvas *canvas, const sk_sp<SkPicture> &picture,
                   const std::optional<std::variant<SkRRect, SkPath>> &clip,
                   const SkMatrix &toPixels) {
  canvas->clear(SK_ColorTRANSPARENT);
  SkAutoCanvasRestore restore(canvas, true);
  if (clip)
    clipToRoundedShape(canvas, *clip, toPixels);
  canvas->drawPicture(picture);
}
#endif

} // namespace RNSkia
