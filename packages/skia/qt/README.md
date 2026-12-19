# Qt6 Canvas Host Bridge

Skia output reaches Qt6 through `QQuickItem` and a scene-graph texture.
`RNSkQtCanvasItem` draws one of two ways:

- **CPU raster** (the `linux-x86_64-cpu-raster` artifact, or any window not on
  the OpenGL scene graph): the item keeps an in-memory raster `SkSurface`; each
  draw copies a `QImage` snapshot into a scene-graph texture.
- **Ganesh on Qt's OpenGL context** (the `linux-x86_64-ganesh-gl` artifact, in
  a window whose scene graph is OpenGL): the draw is recorded into an
  `SkPicture`. `RNSkQtGpuWindow`, one per window, replays every changed
  canvas's picture into its own GL texture on Qt's render thread, in
  `QQuickWindow::beforeRendering`, inside one
  `beginExternalCommands()`/`endExternalCommands()` block per frame, after
  `GrDirectContext::resetContext()`. `RNSkQtGpuCanvasNode` shows the texture.
  The window's `GrDirectContext` is made on first use and freed when the scene
  graph is invalidated. A canvas that cannot get a texture is hidden and warns
  once under the `rnqt.skia.gpu` logging category; with
  `QT_LOGGING_RULES=rnqt.skia.gpu.debug=true` that category also numbers each
  context and logs Skia's budgeted resource cache usage every 600 frames,
  with the peak it reached after any frame, and that peak once more when the
  context is released.

No Graphite, Vulkan, Metal, or Dawn context exists here.

`RNSkQtCanvasItem::DrawCallback` matches common `RNSkCanvasProvider` callback
shape (`std::function<void(SkCanvas *)>`), without pulling React Native/JSI
headers into standalone Qt target.

## External Linux Skia artifact contract

Artifacts are external and intentionally not committed. Build or provide a
Linux x86_64 Skia artifact, CPU raster or Ganesh/GL (see below), with this
layout:

```text
$RNSK_QT_SKIA_ROOT/
  include/core/SkCanvas.h
  include/core/SkImageInfo.h
  include/core/SkSurface.h
  modules/                     # RNSkManager JSI module headers
  src/                         # RNSkManager-required Skia private headers
  lib/libskia.a                # core (plus Ganesh/GL), JSI modules, codecs, dependencies
```

An artifact must match Qt container C++ ABI and include headers from same
Skia revision as `libskia.a`. Bridge artifact retains CPU Skottie, SVG,
paragraph, JPEG, PNG, and WebP APIs required by common `RNSkManager`. Link ICU
with `RNSK_QT_SKIA_SYSTEM_LIBRARIES='icuuc;icui18n;icudata'`.

`manifest.json` `target` names one of two artifacts:

| `target` | GN args | Backends |
| --- | --- | --- |
| `linux-x86_64-cpu-raster` | `skia-linux-cpu.gn` | CPU raster only; every GPU backend disabled |
| `linux-x86_64-ganesh-gl` | `skia-linux-gl.gn` | CPU raster plus Ganesh on OpenGL |

The GL artifact keeps `skia_use_egl` and `skia_use_x11` off, so `libskia.a`
references no `gl*`, `egl*`, `glX*`, X11, xcb, or Wayland symbol and adds no
runtime library. Its host must pass Skia a `GrGLInterface` assembled from
Qt's `QOpenGLContext::getProcAddress` (`GrGLMakeAssembledInterface`).
`RNSkQtGpuWindow` does that, and answers `nullptr` for names that start with
`egl` unless the context is EGL (`QNativeInterface::QEGLContext`):
`glXGetProcAddress` returns a stub for any name, and Skia's EGL queries through
such a stub crash on xcb.

CMake reads `manifest.json`: target `linux-x86_64-ganesh-gl` sets
`RNSK_QT_GPU` to `ON` and adds `SK_GANESH` and `SK_GL` to `rnskia_qt_skia`'s
interface compile definitions. Target `linux-x86_64-cpu-raster`, or an
artifact without `manifest.json`, leaves `RNSK_QT_GPU` `OFF` and the build
unchanged. Any other target fails configuration.

## Reproducible Linux artifact and smoke test

`qt-linux-cpu-raster-smoke` CI gate builds this contract from locked
`externals/skia` on Ubuntu amd64, then configures, builds, and CTests Qt6 smoke
target. It initializes only Skia submodule, installs Qt6/CMake/Ninja/GCC build
dependencies, and bootstraps Skia-pinned GN with checksum verification. It does
not use Docker or developer-local images. Skia build output cache key includes
runner OS/architecture, locked Skia revision, and `skia-linux-cpu.gn` hash; no
prefix fallback restores incompatible output. CI artifact is temporary and is
not published.

`qt/scripts/build-linux-cpu-skia.sh` remains local container harness. It copies
source into container scratch space; source checkout stays read-only. Output
path must not exist. Artifacts stay external.

```sh
git submodule update --init externals/skia externals/depot_tools
packages/skia/qt/scripts/build-linux-cpu-skia.sh /tmp/rnskia-skia-linux
RNSK_QT_SKIA_VARIANT=gl \
  packages/skia/qt/scripts/build-linux-cpu-skia.sh /tmp/rnskia-skia-linux-gl
```

`RNSK_QT_SKIA_VARIANT` is `cpu` (default, `skia-linux-cpu.gn`, target
`linux-x86_64-cpu-raster`) or `gl` (`skia-linux-gl.gn`, target
`linux-x86_64-ganesh-gl`); any other value fails. Both variants build the same
ninja targets from the same locked DEPS.

Script requires immutable image reference. Default is pinned local Qt toolchain
image `react-native-qt@sha256:88a75994099e6e91034fd29def5a2cf719aa5d5d8254e7d1af9b14c8f4dee8a6`.
Override only with digest, never mutable tag:

```sh
RNSK_QT_DOCKER_IMAGE='registry.example/qt6@sha256:...' \
  packages/skia/qt/scripts/build-linux-cpu-skia.sh /tmp/rnskia-skia-linux
```

CPU build uses `skia-linux-cpu.gn`: Ganesh, Graphite, GL, Vulkan, Dawn, ANGLE,
EGL, X11, and system font backends are disabled. `skia-linux-gl.gn` differs
only in `skia_enable_ganesh = true` and `skia_use_gl = true`. CPU codecs and JSI modules
are retained. Script fetches only locked Skia DEPS required by those modules.
Bare `depot_tools` GN wrapper expects a separately bootstrapped GN binary, so script uses locked
Skia checkout's `bin/fetch-gn`; downloaded pinned GN binary is SHA-256 checked
before execution. Result contains
`skia-args.gn` and `manifest.json` with locked Skia revision, image digest, GN
checksum, artifact target, and artifact checksums. Script writes manifest
before Qt smoke so CMake sees the target. Keep manifest with artifact; verify
it before external distribution.

To test a separately supplied artifact:

```sh
cmake -S packages/skia/qt -B /tmp/rnskia-qt-build \
  -DRNSK_QT_SKIA_ROOT=/opt/rnskia-skia-linux \
  -DRNSK_QT_SKIA_SYSTEM_LIBRARIES='icuuc;icui18n;icudata'
cmake --build /tmp/rnskia-qt-build
QT_QPA_PLATFORM=offscreen QT_QUICK_BACKEND=software \
  ctest --test-dir /tmp/rnskia-qt-build --output-on-failure
```

Smoke test draws opaque pixels, resizes CPU raster surface, redraws, and checks
snapshot dimensions plus pixels. `QT_QUICK_BACKEND=software` selects Qt
Quick's software scene graph (in Qt 6.4 `QSG_RHI_BACKEND` only picks an RHI
backend and cannot select it), so the canvas takes the CPU raster path with either
artifact.

## Qt host registration and lifecycle bridge

Qt hosts call `RNSkia::registerRNSkiaQtTypes()` before loading QML. It registers
one reusable QML type: `SkiaCanvas` in `org.shopify.RNSkia 1.0`.

```qml
import QtQuick 2.15
import org.shopify.RNSkia 1.0

SkiaCanvas {
  nativeId: 1001
  width: 320
  height: 180
}
```

`nativeId` is nonnegative integer host identity, matching numeric identity used
by `RNSkView`/`RNSkManager`; it is not QML object ID or React `nativeID` string.
Host must connect lifecycle signals before assigning ID:

- `nativeIdChanged(id)`: ID assigned, replaced, or cleared (`0`).
- `nativeIdReleased(id)`: previous nonzero ID must be detached. Emitted before
  replacement, `releaseNativeId()`, and item destruction.
- `surfaceSizeChanged(pixelWidth, pixelHeight)`: CPU surface resized after Qt
  geometry/device-pixel-ratio change.
- `redrawRequested(id)`: emitted by `requestRedraw()`. Host renders through
  `renderToCanvas()` then Qt schedules scene-graph update.
- `roundedClipChanged()`: `setRoundedClip()` got a new value. Emitted before
  the `redrawRequested(id)` it causes.
- `newShapeNeedsDraw()`: nothing has drawn this surface size or rounded clip
  yet. Emitted on the GUI thread from `updatePolish()`, normally once per frame,
  or from the event loop when the item has no window or the window is hidden or
  not exposed. A parent that changes the size or clip again from its own
  `updatePolish()` causes one more for the same frame. A host that calls
  `renderToCanvas()` before it returns is in the next frame; one that only
  answers `redrawRequested(id)` later can show a blank or wrongly clipped frame
  first. A size or clip set after the frame's polish is drawn for the frame
  after.

`releaseNativeId()` is explicit unmount path. `RNSkQtCanvasItem` also releases
remaining ID during destruction. `renderToCanvas()` remains native C++ API;
QML cannot supply arbitrary Skia callback. This lets React Native Qt host map
its own mounted view lifecycle, renderer, and manager onto item without this
library inventing competing registry.

`rnskia_qt_canvas_qml_integration` loads `SkiaCanvas` from QML through explicit
registration, exercises native-ID replacement/release, resize/redraw signals,
and verifies Skia frame via offscreen `QQuickView::grabWindow()`.

## Clipping by ancestor items

By default `RNSkQtCanvasItem` sets no clip and no layer of its own. Its frame is one
`QSGSimpleTextureNode` covering `boundingRect()`, so ancestor scene-graph clip
nodes (for example a React Native Qt View with `overflow: 'hidden'`) clip it
like any other item, on the software and RHI renderers, through redraws and
resizes. The GPU path keeps that: `RNSkQtGpuCanvasNode` is a texture node too,
so it stays an ordinary clipped node. (A `QSGRenderNode` would have to honour
the `RenderState` scissor and stencil Qt passes to `render()`; one that ignores
them draws outside clipped ancestors.)

An ancestor that clips to a rounded shape with the stencil leaves a hard edge.
`setRoundedClip()` takes that shape, in item coordinates, as an `SkRRect` or,
when no `SkRRect` describes it, as an `SkPath`. Every draw then stays inside it
with antialiased edges: the surface is cleared first, since a `clear` inside the
callback respects the clip. Without a rounded clip the callback gets the surface
as the last draw left it.

`RNSkQtManager` answers `newShapeNeedsDraw()`: a new size and a new clip are
normally drawn once, with their last values, just before the frame that shows
them and ahead of `setMaxRedrawRate()`. So a clip following a moving item is in
the same frame as the move, however many steps the move took. Without a window,
or in one that is hidden or not exposed, a canvas has no frame to wait for and
draws from the event loop instead.

## React Native Qt host bridge (explicit opt-in)

Standalone QML target still has no React Native dependency. Build bridge only
when host supplies **both** explicit parameters; CMake does not find, fetch, or
invent React Native Qt/Fabric dependencies:

```sh
cmake -S packages/skia/qt -B /tmp/rnskia-qt-rn \
  -DRNSK_QT_SKIA_ROOT=/opt/rnskia-skia-linux \
  -DRNSK_QT_REACT_NATIVE_INCLUDE_DIRS='/opt/rn/ReactCommon/callinvoker;/opt/rn/ReactCommon/jsi;/opt/rn/ReactCommon;/opt/rn/ReactCommon/react/nativemodule/core;/opt/rn/ReactCommon/runtimeexecutor' \
  -DRNSK_QT_REACT_NATIVE_LIBRARIES='reactnative;jsi;react_utils'
cmake --build /tmp/rnskia-qt-rn --target rnskia_qt_react_native
```

## Persistent React Native Qt integration smoke

> **Status: native-link smoke passed.** Qt standalone, QML lifecycle, and RN
> Qt/Hermes bridge CTests passed against real CPU-raster Skia. This validates
> explicit host construction only; it does not validate Fabric, TurboModule, JS
> exports, GPU rendering, or production packaging.

Build artifact first, then validate bridge against sibling React Native Qt
worktree's running amd64 toolchain container. Script checks `/src` mount,
uses installed real Hermes/JSI support libraries, configures explicit include,
library, and Skia-root parameters, links bridge smoke, and runs it:

```sh
packages/skia/qt/scripts/build-linux-cpu-skia.sh /tmp/rnskia-skia-linux
packages/skia/qt/scripts/run-react-native-qt-integration.sh \
  /tmp/rnskia-skia-linux
```

Defaults target sibling `../expo-qt6-wayland-deb`, container
`react-native-qt-qt6-amd64-worktree`, and support prefix
`/work/rn-support-install`. Override with
`RNSK_QT_REACT_NATIVE_WORKTREE`, `RNSK_QT_REACT_NATIVE_CONTAINER`, and
`RNSK_QT_REACT_NATIVE_SUPPORT_DIR`. Source and artifact are copied into
container's persistent build volume; host checkouts remain unmodified.
`rnskia_qt_react_native_smoke` creates real Hermes runtime and React Native
`TestCallInvoker`, installs `RNSkManager` bindings, attaches Qt canvas, and
checks bindings plus CPU offscreen surface creation. This passed with Clang 18,
installed React Native Qt support libraries, and real CPU-raster Skia artifact.

`RNSkQtManager` is explicit host glue. Construct it on injected JSI runtime's
thread, with React Native Qt's real `CallInvoker`; manager installs upstream
`RNSkManager` JSI APIs on that runtime. No Fabric discovery, automatic
component registration, or fake call invoker exists.

```cpp
#include "RNSkQtManager.h"

// Host owns runtime, callInvoker, and manager lifetime. density comes from
// mounted item's QQuickWindow, for example window->effectiveDevicePixelRatio().
auto skiaManager = std::make_unique<RNSkia::RNSkQtManager>(
    runtime, callInvoker, item->window()->effectiveDevicePixelRatio());

item->setNativeId(1001); // Host mount identity, before attachment.
skiaManager->attachPictureView(1001, item);

// Host detach path, for example a transient remove or failed-transaction
// rollback. Last picture is retained and restored by the next attach.
skiaManager->detachPictureView(1001);
skiaManager->attachPictureView(1001, item);

// Host unmount path. Item nativeIdReleased also releases this mapping.
skiaManager->releasePictureView(1001);
item->releaseNativeId();
```

Attach each mounted `RNSkQtCanvasItem` after assigning its nonzero `nativeId`.
On native-ID replacement, item first emits `nativeIdReleased`; host assigns new
ID then calls `attachPictureView(newId, item)`. `RNSkQtManager` creates common
`RNSkPictureView`/`RNSkManager` bindings; Qt host remains owner of mount,
layout, Fabric descriptor/view registration, and call-invoker lifetime.

`RNSkQtPlatformContext` supports queued Qt main-thread dispatch, local plain
paths, `file://`, and `qrc:/` streams, `qCritical` error logging, CPU raster
offscreen surfaces, and Skia empty custom font manager (font bytes remain usable
through upstream APIs). `getDirectContext()` returns `nullptr`, so raster
image calls from JS (`makeImageSnapshot`, `readPixels`, `makeNonTextureImage`)
work. Native-view screenshots, video, native buffers, and GPU textures throw
explicit unsupported errors. HTTP/network URIs are not loaded.

Fabric component descriptor/view registration, TurboModule registration, JS/TS
exports, input/event bridging, React lifecycle ownership, and production
packaging remain host responsibilities. Do not register QML `SkiaCanvas` as
`SkiaPictureView`; this bridge only attaches host-provided mounted items.

## Validation record

| Slice | State | Evidence |
| --- | --- | --- |
| Qt CPU-raster canvas smoke | passed | Qt6 CMake/CTest with real Linux Skia artifact |
| QML native-ID lifecycle smoke | passed | Qt6 offscreen CTest with real Linux Skia artifact |
| Reproducible Linux artifact | passed | locked GN configuration and container build harness |
| GitHub CI gate | added | upstream-only `qt-linux-cpu-raster-smoke` job; not run from fork branch |
| RN Qt/Hermes manager smoke | passed | Clang 18 CMake/link/CTest against installed RN Qt support, Hermes, and real artifact |

The Qt implementation draws on the CPU raster or, with the Ganesh/GL
artifact on an OpenGL scene graph, with Ganesh on Qt's own GL context. Graphite,
GPU textures handed to JS, and release packaging (owned by the React Native Qt
host) are out of scope.
