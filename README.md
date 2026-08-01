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

| Backend | State |
|---|---|
| `wayland-egl` | implemented; **verified running** — four views, zero copies (x86_64) |
| `drm-kms-egl` | implemented; **verified running** on a Raspberry Pi 5 (aarch64, v3d) |
| `drm-kms-vulkan` | implemented; **verified running** on a Raspberry Pi 5 (aarch64, v3d) — see the host requirement below |
| `wayland-vulkan` | implemented; **verified running** — four views (x86_64, RADV) |
| `software` | not supported; there is no CPU floor yet |

The Vulkan producer is chosen by probing the active backend (`ihs_pv_vulkan_context`
before `ihs_pv_egl_context`), so it is no more per-display-path than the EGL one
is. The two Vulkan backends do not present the same way, though — `drm-kms-vulkan`
scans a dma-buf out through KMS, while `wayland-vulkan` fell back to a WSI
swapchain here (`dma-buf present disabled (modifiers=5)`) — so they are listed as
separately verified rather than inferred from each other.

`drm-kms-vulkan` needs a host new enough to composite platform views at all.
Before ivi-homescreen `b05d682b` that backend took the first Flutter backing
store and discarded every platform-view layer, so views negotiated, allocated,
and submitted with no error and simply never appeared — on an older host this
plugin looks like it is doing nothing.

`d01a5a96` is the version to actually run against: between the two, the host
learned to composite on the CPU-fence path as well, to advertise the dma-buf
formats a grant chooses from, and to wait the producer's acquire fence instead
of discarding it. Older hosts in that range render, but with the caveats noted
further down.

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

Verified on four backends:

- **`wayland-egl`**, x86_64 under Mutter — four views, 15 s.
- **`drm-kms-egl`**, Raspberry Pi 5 (aarch64, v3d, DSI 800x1280) — four views,
  30 s, driving KMS directly with no compositor. This path borrows the shell's
  `gbm_device` rather than opening a render node, and the log confirms the
  fallback never fired.
- **`drm-kms-vulkan`**, Raspberry Pi 5 (aarch64, v3d, HDMI 1280x1440) — four
  views rendering concurrently, with the Flutter UI drawn over them: dropdowns
  open and respond, and the composite is flicker-free. Descriptors held flat
  across the run and Vulkan validation stayed silent.
- **`wayland-vulkan`**, x86_64 under Mutter (RADV) — four views rendering, menus
  working. This one presents through a WSI swapchain rather than a scanned-out
  dma-buf, so it exercises a different present path from the DRM Vulkan run
  above. Descriptors stayed bounded and validation was silent.

Every run: each view built its ring, rendered, and submitted continuously with
zero submit failures, ring failures, or release-fence timeouts.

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

Two things earlier runs surfaced, both since fixed upstream:

- **The grant used to name no format.** With an empty format list in the
  requirement — documented as "any the backend offers" — `ihs_pv_negotiate`
  returned `IHS_PV_OK` with `grant.format.fourcc` left at 0, because the host
  advertised no formats for the negotiation to choose from. gbm allocates
  against a zero fourcc but `eglCreateImageKHR` then rejects the import with
  `EGL_BAD_MATCH`, so the failure surfaced late and read like a driver fault.
  Fixed in ivi-homescreen `5d6aacad`; the plugin keeps its XRGB8888 substitution
  (ARGB8888 when `needsAlpha`) as a fallback for older hosts, and says when it
  fires.
- **Acquire fences were being dropped.** The grant *is* explicit — the producer
  hands a `sync_file` to `ihs_pv_submit` on every frame — but the DRM Vulkan
  backend never took it, so the compositor sampled buffers the producer could
  still be writing. Fixed in ivi-homescreen `d01a5a96`.

  This one is worth spelling out because the plugin's own log misleads: the
  `implicit sync` in a view's first-frame line reports the **release** fence
  coming back -1, not the grant's sync mode. Release fences are still not
  returned, so pacing falls to `targetFps` rather than to compositor
  backpressure.

Known gaps. Most are deliberate at this stage; the renegotiation one is
not this repository's to close:

- **No software floor.** The negotiation asks for `TEXTURE_DMABUF_IMPORT`
  without the `SOFTWARE_SHM` bit, so it can hard-fail with
  `IHS_PV_ERR_UNSUPPORTED`. That is the honest outcome — a CPU-rendered
  Shadertoy frame is not a useful fallback.
- **Renegotiation is unreachable rather than untested.** This plugin handles
  `IhsPvCallbacks::renegotiate` by re-running `ihs_pv_negotiate` and rebuilding
  the ring at the new format. The host never fires it: the registry stores the
  callbacks table but has no call site for `renegotiate` on any backend, leased
  DRM included — a revoked lease is handled at process level by
  `lease_on_revoke` (exit or gate), not by renegotiating views.

  Of the two triggers the ABI names, one is delivered by a different route and
  the other not at all. **Plane pressure** is reported through the accessor
  rather than the callback: a view that loses its plane reads
  `ihs_pv_grant_drm_plane_id()` as 0, which a direct-scanout producer polls to
  see that its zero-GPU path is not being honored. **An output or mode change**
  has no path — `DrmOutputProvider::SupportsHotplug()` returns false because
  the udev monitor that would diff the connector set is not wired, and nothing
  connects the output layer to the platform-view registry.

  So unplugging a display produces nothing to observe, and this handler stays
  dead code until the host grows that path. It was previously described as
  implemented-but-untested, which pointed at the wrong half: it is not a drill
  waiting to be run.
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

  The host does leave both entries null (`kListener` in
  `platform_view_host.cc`), because the older `platform_view_listener` struct
  hands those two callbacks a bare id with no context to recover the view from.
  That is worth tidying, but it is not what makes the callbacks silent: filling
  them in would add a callback that still never fires. An earlier version of
  this note said a drag is "reset by the cancel touch action" instead — that
  was inferred rather than measured, and is not something to rely on.


## Requirements

- An **ivi-homescreen checkout with `libihs_shared` built**. This is the only
  external dependency the build hook cannot fetch itself.
- `egl`, `glesv2`, `gbm`, `libdrm` development packages.
- CMake ≥ 3.22 and a C++20 compiler.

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

Whichever matches must also carry a built `libihs_shared.so` under one of
`build-pv/`, `build/`, `build-drm/`, or `out/`.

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
others. A suspended view (scrolled out of the scene) stops rendering entirely
and holds its clock, so its animation does not jump forward on resume.

**Import, do not export.** The ring allocates each buffer with gbm and imports
it *as* a GL texture that the Image pass renders into. Rendering to a GL texture
and exporting it instead hands the compositor a stale snapshot.

**Teardown is synchronous.** `dispose` blocks until the engine thread has
released the view's GL objects, because the shell tears down the shared EGL
display immediately afterwards.

## Licensing

Apache-2.0. See `LICENSE` and `NOTICE`; parts of `native/src/` are derived from
Toyota Connected's `maplibre_view` and carry its copyright line.

**Shaders are not covered by this license.** The plugin ships none. Shaders
published on shadertoy.com are per-shader licensed and default to
CC BY-NC-SA 3.0 — check before bundling one, and check the license of any media
a shader's channels reference too. The example's shaders and its one texture
were written and generated for this repository.
