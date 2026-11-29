# shadertoy_view

Shadertoy shaders as an [ivi-homescreen](https://github.com/toyota-connected/ivi-homescreen)
platform view.

Each view renders a single- or multi-pass Shadertoy Image shader with
[shadertoy-cxx](https://github.com/jwinarske/shadertoy-cxx) **directly into a
dma-buf the compositor imports** — the Image pass draws into the exported
buffer, so there is no intermediate render target, no blit, and no readback.
The engine publishes itself through the `ihs_pv` platform-view ABI and is loaded
by Dart through native assets.

## Status

Targets ivi-homescreen 3.0 (shared ABI 1.23): the [`v3.0.0`][ihs-3.0] release
and the `v3.0` branch after it. The plugin-facing surface has not moved since
the tag — `shared/` (`ihs/platform_view.h` and `libihs_shared`) is unchanged at
`9c6dac86` (`v3.0.0-113`), and this package builds against that tree as it is.
The runs in the table are on 3.0.0. The two DRM backends have been re-run at
`9c6dac86` on the Raspberry Pi 5: four views each, no submit failures, clean
exit. The two Wayland backends have not been re-run on the branch.

What the branch changes is on the host side, and a view gets it without a
rebuild: the shell now draws a platform view under the mutations Flutter wraps
it in. `Transform.scale`, `ClipRect`, `ClipRRect`, `Opacity` and
`FadeTransition`, rotation, mirroring and perspective all apply to the view,
where 3.0.0 drew it upright, opaque and unclipped at its laid-out size. A view
under an animated scale keeps one buffer size, so it is not resized every
frame.

| Backend | State |
|---|---|
| `wayland-egl` | implemented; **verified running** on 3.0 — four views, zero copies (x86_64, radeonsi) |
| `drm-kms-egl` | implemented; **verified running** on 3.0 — Raspberry Pi 5 (aarch64, v3d) |
| `drm-kms-vulkan` | implemented; **verified running** on 3.0 — Raspberry Pi 5 (aarch64, v3d) |
| `wayland-vulkan` | implemented; **verified running** on 3.0 — four views (x86_64, RADV) |
| `software` | not supported; there is no CPU floor yet |

[ihs-3.0]: https://github.com/toyota-connected/ivi-homescreen/releases/tag/v3.0.0

The Vulkan producer is chosen by probing the active backend (`ihs_pv_vulkan_context`
before `ihs_pv_egl_context`), so it is no more per-display-path than the EGL one
is. The two Vulkan backends do not present the same way, though — `drm-kms-vulkan`
scans a dma-buf out through KMS, while `wayland-vulkan` fell back to a WSI
swapchain here (`dma-buf present disabled (modifiers=5)`) — so they are listed as
separately verified rather than inferred from each other.

**Run it against 3.0.** The plugin follows the 3.0 contract: `ihs_pv_submit`
consumes the frame's fds on every return, a plugin on the shell's Vulkan device
never calls `vkDeviceWaitIdle`, factory registration runs on the platform
thread, and a rebuilt ring takes fresh buffer ids and retires the old ones. The
3.0-only entry points it uses (`ihs_pv_post_platform_task`,
`ihs_pv_is_platform_thread`, `ihs_pv_retire_buffer`) are weak imports, so the
library still loads on an older host. But older hosts are not tested, and
early DRM Vulkan hosts did not composite platform views at all: views
negotiated, allocated, and submitted with no error and never appeared.

Platform views need a host built with **`BUILD_COMPOSITOR=ON`**. Every run
above used it. The `rpi5-*` emb targets set it for the DRM backends, but the
default is off, so a hand-configured Wayland build has to ask for it.

**3.0 grants a real modifier**, where older hosts left the choice to the
producer. On AMD under `wayland-egl` that is a DCC modifier, which keeps
compression metadata in a second memory plane even for XRGB8888. The ring
imports and submits every plane the allocator lays out, and the Vulkan exporter
does the same. The 3.0 Vulkan backends only ever grant single-plane modifiers
(Broadcom UIF on the Pi, a non-DCC AMD tiling on RADV), so the multi-plane
Vulkan submit is in place but not reached against 3.0.

The EGL path covers both Wayland and DRM/KMS through one producer: the ABI
abstracts the display path, so the plugin only cares whether
`ihs_pv_egl_context` answers and whether it was handed a `gbm_device`.

### What each renderer supports

Both renderers run single- and multi-pass programs; they differ in which
`iChannel` kinds resolve to something real.

| | EGL / GLES | Vulkan |
|---|---|---|
| Single-pass Image | yes | yes |
| Multi-pass (Common, Buffer A–D) | yes | yes |
| `iChannel` ← Buffer A–D | yes | yes |
| `iChannel` ← texture file | yes | yes |
| `iChannel` ← cubemap | yes | yes |
| `iChannel` ← 3D volume | yes | yes (procedural noise) |
| `iChannel` ← audio FFT | yes | yes |
| `iChannel` ← keyboard | all-zero (as Shadertoy stub) | all-zero |

Shadertoy publishes no volume format, so a volume channel is a deterministic
32³ noise block on both renderers — seeded identically, so a shader looks the
same on either rather than merely non-empty on each. Cubemaps take face 0 from
the channel's src and faces 1–5 from `<stem>_<i><ext>` beside it. An audio
channel is a 512×2 capture texture, FFT on row 0 and waveform on row 1.

Capture is shared: one device serves every view, opened the first time some
shader samples an audio channel and closed when the last one stops. A view's
claim on the device follows the program it is running, not the fact that it was
created with audio permitted — switch a view to a shader with no audio channel
and it gives the device back. `stv_set_audio_enabled` is the policy on top of
that: off means silence regardless of what the shader asks for.

Keyboard is all-zero on both, which is what Shadertoy's own stub is, so a
shader reading it sees no keys held rather than nothing at all.

Verified against ivi-homescreen 3.0.0 on four backends, with the example on
Flutter 3.47.9:

- **`wayland-egl`**, x86_64 under Mutter (AMD, radeonsi) — four views on the
  two-plane DCC modifier, explicit sync. Clean exit over repeated runs.
- **`wayland-vulkan`**, x86_64 under Mutter (RADV) — four views with
  `VK_LAYER_KHRONOS_validation` active and no validation messages. Clean exit
  over repeated runs. This backend presents through a WSI swapchain
  (`dma-buf present disabled (modifiers=5)`), so it exercises a different
  present path from the DRM Vulkan run below.
- **`drm-kms-egl`**, Raspberry Pi 5 (aarch64, v3d, HDMI) on Debian 13 — four
  views, explicit sync, driving KMS directly with no compositor. Clean exit on
  two runs.
- **`drm-kms-vulkan`**, Raspberry Pi 5 (aarch64, v3d, HDMI) on Debian 13 — four
  views on Broadcom UIF with the validation layer confirmed loaded and no
  validation messages. Clean exit on two runs.

On both Wayland backends, repeated window resizes rebuild every ring. Each
rebuild retires the old ring's three buffer ids, and the ids advance 0–2, 3–5,
6–8 per view. Every run: each view built its ring, rendered, and submitted with
no submit failures while running. A submit that races shutdown can still fail
once with `-4` (`IHS_PV_ERR_NO_REGISTRY`), because the host removes the registry
before the producer stops. The view logs it once and the process still exits 0.

## The Vulkan path needs a GLSL compiler on the target

The EGL path hands GLSL to the driver, which compiles it. Vulkan consumes
SPIR-V, and shadertoy-cxx produces it either by linking glslang or by **running
`glslangValidator` (or `glslc`) as a subprocess** — `SHADERTOY_GLSLANG_LINK`
chooses, and defaults to linking when the build can find glslang. This package
leaves it at that default, so **read the configure output rather than
assuming**: a build that links has already answered whether a compiler exists,
while a build that shells out defers the question to the device.

The aarch64 sysroot here has no glslang, so cross builds still take the
subprocess path — which means the binary has to exist on the device, not just on
the build host. Without it every shader fails at compile time:

```
shadertoy: SPIR-V compilation failed (need glslangValidator or glslc on PATH,
           or set SHADERTOY_GLSLANG)
```

Views still negotiate, allocate, and submit; they just render nothing, so the
symptom is black views rather than an obvious build error. On Debian/Raspberry
Pi OS: `apt install glslang-tools`. Recent glslang installs the binary as
`glslang` and no longer ships the `glslangValidator` alias, so point
`SHADERTOY_GLSLANG` at it (or symlink) if the search fails.

So for any image built this way it is a real deployment requirement, not a
dev-only convenience. Putting glslang in the target sysroot removes it: the
build then links the compiler and the device needs nothing.

Two things older hosts got wrong; 3.0 carries the fixes for both:

- **The grant named no format.** With an empty format list in the
  requirement — documented as "any the backend offers" — `ihs_pv_negotiate`
  returned `IHS_PV_OK` with `grant.format.fourcc` left at 0, because the host
  advertised no formats for the negotiation to choose from. gbm allocates
  against a zero fourcc but `eglCreateImageKHR` then rejects the import with
  `EGL_BAD_MATCH`, so the failure surfaced late and read like a driver fault.
  The plugin keeps its XRGB8888 substitution (ARGB8888 when `needsAlpha`) as a
  fallback for older hosts, and says when it fires.
- **Acquire fences were dropped.** The producer hands a `sync_file` to
  `ihs_pv_submit` on every frame of an explicit grant, but the DRM Vulkan
  backend never took it, so the compositor sampled buffers the producer could
  still be writing.

The `explicit` / `implicit sync` in a view's first-frame line reports whether
the **release** fence came back from `ihs_pv_submit`, not the grant's sync mode.
On 3.0 both EGL backends return one, so the ring paces on compositor
backpressure. Both Vulkan backends report `implicit` (no release fence), and
the Vulkan producer paces on its own slot fences and `targetFps`.

Known gaps:

- **An expensive shader slows Flutter and the other views.** Shaders share the
  GPU with Flutter, and a long shader frame stalls the UI for its whole length,
  whatever `targetFps` is. `renderScale` is the control that shortens it.
  Measured on a Pi 5 in
  [Shaders share the GPU with Flutter](#shaders-share-the-gpu-with-flutter).
- **On drm-kms-egl, Flutter can stay at 30 fps after a GPU overload.** After a
  few seconds of a shader that saturates the GPU, ending the load -- by pausing
  the view or lowering its `renderScale` -- sometimes leaves Flutter presenting
  at exactly 30 fps while every view renders at 59, even with the expensive view
  paused. Seen on a Pi 5 in ten of eleven runs. Turning off the shell's vsync
  pacing (`IVI_VSYNC_PACE=0`) or its adaptive repaint window
  (`IVI_DRM_REPAINT_WINDOW_ADAPT=0`) does not clear it, and neither does a
  wider window (`IVI_DRM_REPAINT_WINDOW_US=12000`); drm-kms-vulkan recovers.
  The fix belongs in the shell, not this plugin. Running it with
  `--drm-pipeline-depth=2` avoids the latch (three of three runs) and also
  roughly triples Flutter's rate during the overload (12.8 fps against 3.7).
  What the shell is doing: in this example every frame goes through its GL
  composite path, because each view has a rounded clip. At the default depth
  of 1, that path waits for the previous page flip and then holds the commit
  until shortly before the next vblank. Once latched, the flip event reaches
  the shell about 16 ms after its vblank, so the shell commits at once, just
  before the next vblank, and misses it. Each later flip is seen late the
  same way, which holds Flutter at exactly 30. Why the event arrives late
  after an overload -- the vc4 driver or the shell's event handling -- is
  not yet known; tracked in
  [ivi-homescreen#913](https://github.com/toyota-connected/ivi-homescreen/issues/913).
- **No software floor.** The negotiation asks for `TEXTURE_DMABUF_IMPORT`
  without the `SOFTWARE_SHM` bit, so it can hard-fail with
  `IHS_PV_ERR_UNSUPPORTED`. That is the honest outcome — a CPU-rendered
  Shadertoy frame is not a useful fallback.
- **Renegotiation is reachable but not yet exercised.** This plugin handles
  `IhsPvCallbacks::renegotiate` by re-running `ihs_pv_negotiate` and rebuilding
  the ring at the new format. Before 3.0 the host never fired it. In 3.0 it
  does: when a view's output appears, is lost, moves, or changes mode, the shell
  renegotiates every platform view on it. A producer can also ask with
  `ihs_pv_request_renegotiate`. None of the runs above changed outputs, so the
  rebuild-on-renegotiate path has not been run yet. The plugin also does not
  call `ihs_pv_request_renegotiate` itself: a view whose submits keep failing
  logs once and keeps retrying the same grant every frame, rather than asking
  for a new one.

  **Plane pressure** is reported through the accessor rather than the callback:
  a view that loses its plane reads `ihs_pv_grant_drm_plane_id()` as 0.
- **`accept_gesture` / `reject_gesture` are an iOS concept the ABI inherited.**
  Nothing on Linux sends them. Flutter emits `acceptGesture`/`rejectGesture` on
  the `flutter/platform_views` channel from exactly one place in the framework
  — `DarwinPlatformViewController` in `services/platform_views.dart`, which is
  the `UiKitView` controller. Their documented behavior gives the inheritance
  away: releasing touches buffered "on the embedded UIView".

  This plugin builds its view from `PlatformViewLink` and
  `PlatformViewSurface`, whose render object settles the gesture arena itself.
  When its recognizer wins it flushes the cached pointer events into
  `dispatchPointerEvent`; when it loses it drops them and stops tracking the
  pointer. No platform message is sent either way, so a plugin sees touches but
  never an arbitration result.

  Before 3.0 the host also left both entries null in `kListener`
  (`platform_view_host.cc`). 3.0 forwards them, so the host is no longer part
  of the reason. They stay silent because nothing on the Flutter side sends
  them. This plugin still wires `reject_gesture` to cancel the drag, in case a
  future framework sends it. An earlier version of this note said a drag is
  "reset by the cancel touch action" instead — that was inferred rather than
  measured, and is not something to rely on.


## Requirements

- An **ivi-homescreen 3.0 checkout with `libihs_shared` built**, configured
  with `BUILD_COMPOSITOR=ON`. This is the only external dependency the build
  hook cannot fetch itself.
- `egl`, `glesv2`, `gbm`, `libdrm` development packages. `libpipewire-0.3` (or
  ALSA) is optional and enables audio capture.
- CMake ≥ 3.22 and a C++20 compiler.
- Flutter 3.47.9 stable is what the lock files resolve against.

shadertoy-cxx is fetched and pinned by CMake; nothing to stage.

## Building

### Finding ivi-homescreen

The build hook links against `libihs_shared`, and it locates that checkout
**from the filesystem, never from the environment**. Flutter's hook runner
executes build hooks in a sanitized subprocess, so an `STV_IHS_DIR` exported in
your shell does not reach the hook — it would appear to work and silently fall
back. Resolution order:

1. `.stv_ihs_dir` in the package root — a one-line file naming the checkout.
   Gitignored; this is what an out-of-workspace clone uses.
2. Walking up from the package, any ancestor containing `app/ihs-pv`,
   `app/ivi-homescreen`, `ihs-pv`, or `ivi-homescreen`. This is the emb
   workspace layout, so dropping the package at `<workspace>/app/shadertoy_view`
   needs no configuration at all.

Whichever matches must also carry a built `libihs_shared.so` in
`<build>/shell/lib/` (where an ivi-homescreen 3.0 build puts it) or
`<build>/shared/`, where `<build>` is one of `build-pv/`, `build/`,
`build-drm/`, or `out/`.

### Cross-compiling

The hook honors the target architecture it is given. Building for a different
architecture needs a CMake toolchain file, named from the package root as
`.stv_toolchain_<arch>.cmake` — either the toolchain file itself, or a one-line
file containing a path to one. `emb cross` already generates suitable files
under its cache. Environment variables are no use here for the same reason as
`.stv_ihs_dir`: the hook runner sanitizes them.

Without one, a cross build **fails** rather than quietly producing a host-
architecture library labeled as the target — that bundle assembles and only
fails once it reaches the device.

The toolchain file must name a `CMAKE_SYSROOT`; the hook derives the
`PKG_CONFIG_LIBDIR` / `PKG_CONFIG_SYSROOT_DIR` confinement from it. Without
that, `pkg-config` answers from the host and either fails on a missing header or
silently enables a dependency the target does not have — ALSA, in the case that
caught this.

`libihs_shared` must of course also be built for the target. It is
architecture-specific, so one checkout cannot serve both a host and a cross
build: use `.stv_ihs_dir_<arch>`, which takes precedence over `.stv_ihs_dir`.
The hook reads the library's ELF `e_machine` and refuses one built for the
wrong architecture, rather than leaving you with the linker's "file in wrong
format".

### Bundling for ivi-homescreen

```bash
. <workspace>/setup_env.sh
emb build . --arch x86_64 --mode release      # or --arch arm64
```

That produces `<workspace>/bundles/shadertoy_view-release-<arch>/`, runnable as:

```bash
LD_LIBRARY_PATH=<bundle>/lib ivi-homescreen -b <bundle>
```

### emb integration

`emb.yaml` declares the host dependencies and the arch x mode matrix, so
`emb deps --packages ..` and `emb build .` both work, and `emb build` alone
produces a runnable bundle.

That requires emb with [toyota-connected/emb_cli#128][emb-pr] (merged
2026-07-28). Before it, three things went wrong for any package carrying code
assets: `flutter build bundle` ran without `--target-platform` so the hooks
built for Android; assembled bundles never staged the code asset into `lib/`
where the loader looks for it; and the `--native-assets` probe used the old
`native_assets.yaml` spelling.

One part of that is upstream in Flutter rather than emb: its linux code-asset
path (`cCompilerConfigLinux`) insists on reading the app's `CMakeCache.txt` to
match the compiler its **GTK desktop** target would use, and requires clang. An
embedder app has no desktop build, so emb synthesizes a minimal cache. Flutter
already supports skipping the lookup (`mustMatchAppBuild: false`), but nothing
reaches it from `build bundle` — when that is plumbed through, the shim can go.

[emb-pr]: https://github.com/toyota-connected/emb_cli/pull/128

## Using it

```dart
ShadertoyView(
  shaderSource: myImageShaderBody,   // or shaderPath: 'shader.json'
  onCreated: (controller) {
    controller.targetFps = 30;       // pacing cap
    controller.renderScale = 0.5;    // render at half size; the shell scales up
    controller.setPlaylist(paths, interval: const Duration(seconds: 20));
  },
)
```

`shaderPath` accepts a Shadertoy export/API `.json` (multi-pass, with the Common
tab and Buffer A–D) or a bare `.frag`.

A texture channel names its image the way Shadertoy does — a src like
`/media/a/<hash>.png` — which only means something joined to a local directory,
so **set `mediaDir` before the shader**. Channels are resolved as the program is
built, so a media directory arriving afterwards leaves that shader's textures
black until it is reloaded. The engine reads both the shader and its media from
the filesystem rather than from the asset bundle; `example/lib/main.dart`
unpacks a bundled `.json` and its images into one temp directory and points
`mediaDir` at it, which is the shortest path from a Flutter asset to a running
shader.

The `ShadertoyController` handed to `onCreated` drives the view at runtime:
shader replacement, pause, time scale, target fps, media dir, audio, and a
`compileError` listenable. Shader changes are asynchronous — the compile needs
the render thread's context — so watch `compileError` for the outcome.

`compileError` carries the compiler's own text, not just the fact of a failure:
the pass that failed, the line, and every error rather than only the first. A
failed compile leaves the previous shader running, so it can be shown without
the view going blank.

**Playlists are Dart-side**, a timer over `setShaderFile`, so cycling policy
stays where the app can see and change it rather than behind the C ABI.

## Shaders share the GPU with Flutter

A view renders on its own thread, but not on its own GPU. An expensive shader
takes frames from Flutter and from the other views, and `targetFps` limits how
often that happens, not how long each time lasts. **Keep a single shader frame
within one display refresh** (about 16 ms at 60 Hz), or the UI hitches every
time the shader draws.

Measured on a Raspberry Pi 5 (v3d, 1280x1440 at 60 Hz) against ivi-homescreen
`9c6dac86`. Four 628x632 views ran, three on the example's light shaders and
view 0 on a deliberately heavy one: a loop of sin/cos per pixel, at two costs.
Flutter's rate is the rate the engine produced frames at, from the shell's
vsync profile. Runs of 15 s, the first 3 s dropped.

| view 0 shader | view 0 `targetFps` | other views, EGL / Vulkan | Flutter, EGL / Vulkan |
|---|---|---|---|
| light (baseline) | 60 | 59 / 58 fps | 59 / 60 fps |
| heavy (27 fps uncapped) | 60 | 27 / 26 | 3.9 / 10 |
| heavy | 20 | 59 / 59 | 21 / 30 |
| heavy | 10 | 59 / 59 | 40 / 45 |
| heavy | 5 | 59 / 59 | 50 / 53 |
| heavy | 2 | 59 / 59 | 56 / 56 |
| very heavy (5.6 fps uncapped) | 60 | 5.6 / 5.7 | 0.9 / 3.6 |
| very heavy | 2 | 53 / 42 | 39 / 39 |
| very heavy | 1 | 55 / 51 | 50 / 49 |

What it shows:

- **Uncapped, one heavy view drags everything down.** The other views fall to
  its rate on both backends: on EGL because one engine thread renders every
  view in turn, on Vulkan because every producer submits to the one GPU queue.
  Flutter falls further still.
- **Capping the heavy view frees the others.** Once its `targetFps` is below
  what the shader can reach, the light views go back to 59 fps.
- **Flutter gets back frames in proportion, not all of them.** It loses about
  the GPU time the shader spends. On EGL the fit is close: each heavy frame
  costs Flutter about two refreshes, so 60 minus twice the cap.
- **The stalls do not shrink.** With the very heavy shader capped at 1 fps,
  Flutter averages 50 fps but freezes for about 180 ms (EGL) or 200 ms
  (Vulkan) once a second, each time that shader draws. A lower `targetFps`
  spaces the hitches out; it does not make them shorter.

So the per-frame cost is the number to watch, rather than the frame rate. The
likely reason Flutter waits out each shader frame is that v3d runs GPU jobs to
completion without preempting them. That is an inference, not something
measured, and a desktop GPU that preempts may do better; none was tested.

### Render scale

`renderScale` (`ShadertoyView(renderScale:)`, `controller.renderScale`, or
`stv_set_render_scale`) renders a view at a fraction of its physical size, and
the shell scales the frame up to the view. `iResolution`, `fragCoord`, `iMouse`
and Buffer A–D all follow the render size, so a shader sees a smaller canvas
rather than a cropped one. It is clamped to 0.1–1.0 and can change while the
view runs.

Most Shadertoy shaders cost per pixel, so this shortens each shader frame where
`targetFps` only spaces them out. Same setup as above, `targetFps` left at 60:

| view 0 shader | `renderScale` | view 0, EGL / Vulkan | other views, EGL / Vulkan | Flutter, EGL / Vulkan |
|---|---|---|---|---|
| heavy | 1.0 | 27 / 25 fps | 27 / 26 fps | 3.9 / 10 fps |
| heavy | 0.75 | 46 / 43 | 46 / 45 | 6.7 / 16 |
| heavy | 0.5 | 59 / 59 | 59 / 59 | 54 / 57 |
| heavy | 0.35 | 59 / 59 | 59 / 59 | 59 / 59 |
| very heavy | 0.5 | 23 / 19 | 22 / 20 | 3.0 / 8.5 |
| very heavy | 0.35 | 42 / 37 | 43 / 38 | 6.1 / 15 |
| very heavy | 0.25 | 59 / 56 | 59 / 57 | 40 / 40 |

- **It works until the shader is still GPU-bound.** While the scaled shader
  cannot reach its `targetFps`, it keeps the GPU saturated and Flutter is
  starved, as at full size: at 0.75 the heavy shader ran at 46 fps and Flutter
  at 6.7. Flutter only recovers once a shader frame fits with room to spare.
- **Reaching `targetFps` is not enough.** At 0.25 the very heavy shader holds
  59 fps, but each frame still costs about a sixteenth of its full-size one
  (an estimated 11 ms, not measured), and Flutter runs at 40. What decides Flutter's rate is the GPU time the shader spends per
  second -- render scale and `targetFps` together.
- **Changing it at runtime takes effect within a second** on both backends:
  the ring is rebuilt at the new size and the old buffers retired. On EGL,
  lowering it to end an overload can leave Flutter at 30 fps unless the shell
  runs with `--drm-pipeline-depth=2`; see Known gaps.

So set `renderScale` so that a shader frame stays well inside a refresh, then
use `targetFps` for whatever budget remains. A view that reached its target
before scaling gains nothing from a lower scale but a softer picture.

## Design notes

**One engine thread, N views.** Every view is a `shadertoy::GlRenderer` plus its
own dma-buf ring, driven in turn on a single thread sharing one EGL context with
the shell's. The alternative — a context and thread per view — is what raced on
vc4/v3d in `maplibre_view` and left cells blank.

**Pacing by release fence.** A Shadertoy shader will consume an entire GPU given
the chance. On an explicit-sync grant a ring slot is only handed out once the
compositor's release fence for it has signaled, which is real backpressure; on
an implicit-sync grant `targetFps` is the cap. The fence check is non-blocking:
one engine thread drives every view, so a view whose buffer is still in flight
skips the frame and retries at its next deadline rather than stalling the
others. That keeps a view waiting on the compositor from holding up the rest;
it does not help against a shader that is slow on the GPU, which the engine
thread waits out like any other render (see
[Shaders share the GPU with Flutter](#shaders-share-the-gpu-with-flutter)).
A suspended view (scrolled out of the scene) stops rendering entirely
and holds its clock, so its animation does not jump forward on resume.

**Import, do not export.** The ring allocates each buffer with gbm and imports
it *as* a GL texture that the Image pass renders into. Rendering to a GL texture
and exporting it instead hands the compositor a stale snapshot.

**Teardown is synchronous.** `dispose` blocks until the engine thread has
released the view's GL objects, because the shell tears down the shared EGL
display immediately afterwards.

## Licensing

Apache-2.0, Copyright 2026 Toyota Connected North America. See `LICENSE` and
`NOTICE`; `NOTICE` lists the parts of `native/src/` derived from Toyota
Connected's `maplibre_view`, and each of those files says so in its header.

The repository holds no third-party code, but the library it builds does:
shadertoy-cxx, and the stb_image and nlohmann/json it vendors, are linked into
`libshadertoy_view.so` statically, and so is glslang on a build that finds it.
All are permissively licensed (MIT and BSD; glslang's generated parser is GPL-3
with the Bison exception). Their notices are in `LICENSE` after the Apache
text, which is where Flutter collects what it writes to a bundle's
`NOTICES.Z`, so a bundle built from this package carries them.

**Shaders are not covered by this license.** The plugin ships none. Shaders
published on shadertoy.com are per-shader licensed and default to
CC BY-NC-SA 3.0 — check before bundling one, and check the license of any media
a shader's channels reference too. The example's shaders and its one texture
were written and generated for this repository.
