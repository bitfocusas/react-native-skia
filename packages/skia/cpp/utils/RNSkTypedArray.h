#pragma once

#include <cmath>
#include <cstdint>
#include <utility>

#include "include/core/SkImageInfo.h"
#include <jsi/jsi.h>

namespace RNSkia {

namespace jsi = facebook::jsi;

class RNSkTypedArray {
public:
  // Where readPixels writes: the typed array handed back to JS, and the
  // address of its first byte. The address includes the view's byteOffset
  // into its ArrayBuffer.
  struct Destination {
    jsi::Value array;
    void *pixels = nullptr;
  };

  // The row stride readPixels uses for `info`: `value` when it is given,
  // otherwise tightly packed rows. Returns 0 for a stride Skia cannot use
  // (not a whole number, shorter than a row, or not a multiple of the pixel
  // size), so a caller can fail before any byte is written.
  static size_t rowBytes(const jsi::Value &value, const SkImageInfo &info) {
    if (value.isUndefined()) {
      return info.minRowBytes();
    }
    if (!value.isNumber()) {
      return 0;
    }
    const double requested = value.asNumber();
    if (!std::isfinite(requested) || requested < 0 ||
        requested > static_cast<double>(INT32_MAX) ||
        requested != std::floor(requested)) {
      return 0;
    }
    const auto stride = static_cast<size_t>(requested);
    return info.validRowBytes(stride) ? stride : 0;
  }

  // The destination for `info` read with `rowBytes` per row: `value` if it is
  // a typed array that holds every row, or a new array of that size when
  // `value` is not an object. Every row but the last spans `rowBytes`, so the
  // size is computed from the stride, not from tightly packed rows.
  // Returns no pixels (and an undefined array) when the read cannot fit, or
  // its size overflows; the caller then returns null to JS. Also
  // throws a JS error when `value` is an object but not a typed array.
  static Destination getDestination(jsi::Runtime &runtime,
                                    const jsi::Value &value,
                                    const SkImageInfo &info, size_t rowBytes) {
    if (rowBytes == 0 || info.isEmpty()) {
      return {};
    }
    const auto reqSize = info.computeByteSize(rowBytes);
    if (reqSize == 0 || SkImageInfo::ByteSizeOverflowed(reqSize)) {
      return {};
    }
    jsi::Object array = [&]() {
      if (value.isObject()) {
        return value.asObject(runtime);
      }
      const bool floats = info.colorType() == kRGBA_F32_SkColorType;
      auto ctor = runtime.global().getPropertyAsFunction(
          runtime, floats ? "Float32Array" : "Uint8Array");
      const auto elements = floats ? (reqSize + 3) / 4 : reqSize;
      return ctor.callAsConstructor(runtime, static_cast<double>(elements))
          .asObject(runtime);
    }();
    // Bounds come from the ArrayBuffer itself, so an object that only claims
    // a byteLength cannot send the write past the end of its memory.
    const auto buffer = array.getProperty(runtime, "buffer");
    if (!buffer.isObject() ||
        !buffer.asObject(runtime).isArrayBuffer(runtime)) {
      throw jsi::JSError(runtime,
                         "readPixels: the destination must be a typed array.");
    }
    auto arrayBuffer = buffer.asObject(runtime).getArrayBuffer(runtime);
    const auto offset = byteCount(array.getProperty(runtime, "byteOffset"));
    const auto length = byteCount(array.getProperty(runtime, "byteLength"));
    const auto capacity = arrayBuffer.size(runtime);
    if (offset < 0 || length < 0 ||
        static_cast<double>(offset) + static_cast<double>(length) >
            static_cast<double>(capacity) ||
        static_cast<size_t>(length) < reqSize) {
      return {};
    }
    auto *pixels = arrayBuffer.data(runtime) + static_cast<size_t>(offset);
    return {jsi::Value(std::move(array)), pixels};
  }

private:
  // A non-negative whole number of bytes, or -1.
  static double byteCount(const jsi::Value &value) {
    if (!value.isNumber()) {
      return -1;
    }
    const double bytes = value.asNumber();
    return std::isfinite(bytes) && bytes >= 0 && bytes == std::floor(bytes)
               ? bytes
               : -1;
  }
};

} // namespace RNSkia
