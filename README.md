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
| `wayland-egl` | implemented; **verified running** — four views, zero copies |
| `drm-kms-egl` | implemented (uses the shell's gbm device when present), untested |
| `wayland-vulkan` | not implemented — view creation fails with a diagnostic |
| `drm-kms-vulkan` | not implemented — view creation fails with a diagnostic |
| `software` | not supported; there is no CPU floor yet |

The EGL path covers both Wayland and DRM/KMS through one producer: the ABI
abstracts the display path, so the plugin only cares whether
`ihs_pv_egl_context` answers and whether it was handed a `gbm_device`.

On `wayland-egl` under Mutter, all four views of the example build their rings,
render, and submit continuously with no submit failures, ring failures, or
release-fence timeouts. Two things that run surfaced there and are worth knowing:

- **The grant can name no format.** With an empty format list in the
  requirement — documented as "any the backend offers" —
  `ihs_pv_negotiate` returns `IHS_PV_OK` with `grant.format.fourcc` left at 0.
  gbm will allocate against a zero fourcc, but `eglCreateImageKHR` then rejects
  the import with `EGL_BAD_MATCH`, so the failure surfaces late and reads like a
  driver fault. The plugin substitutes XRGB8888 (ARGB8888 when `needsAlpha`) and
  says so. This looks like an ivi-homescreen bug: a grant should carry the
  format it chose.
- **Explicit sync was not granted.** The requirement asks for
  `EXPLICIT_PREFERRED`, but the grant honored implicit sync and
  `ihs_pv_submit` returns no release fence, so pacing falls to `targetFps`
  rather than to compositor backpressure. The explicit-sync path is therefore
  written but not yet exercised on real hardware.

Known gaps, all deliberate at this stage rather than overlooked:

- **No software floor.** The negotiation asks for `TEXTURE_DMABUF_IMPORT`
  without the `SOFTWARE_SHM` bit, so it can hard-fail with
  `IHS_PV_ERR_UNSUPPORTED`. That is the honest outcome — a CPU-rendered
  Shadertoy frame is not a useful fallback.
- **Renegotiation is implemented but untested on real hardware.** A revoked
  grant re-runs `ihs_pv_negotiate` and rebuilds the ring at the new format; the
  mode-switch drill that would prove it has not been run.
- **Compile diagnostics go to stderr.** `stv_last_error` reports *that* a shader
  failed, not the GLSL log: shadertoy-cxx's `SetProgram` returns a bool and
  writes the log to stderr. A failed compile leaves the previous shader running.
- **`accept_gesture` / `reject_gesture` never fire.** The registry currently
  passes null for both (`kListener` in `platform_view_host.cc`), so a drag is
  reset by the cancel touch action instead.
- **Audio is per-view, not fanned out.** `stv_set_audio_enabled` reaches the
  renderer, but the shared capture source that feeds N views one FFT is not
  wired yet.

## Requirements

- An **ivi-homescreen checkout with `libihs_shared` built**. This is the only
  external dependency the build hook cannot fetch itself.
- `egl`, `glesv2`, `gbm`, `libdrm` development packages.
- CMake ≥ 3.22 and a C++20 compiler.

shadertoy-cxx is fetched and pinned by CMake; nothing to stage.

### The shadertoy-cxx patch

`third_party/patches/0001-gl-renderer-output-framebuffer.patch` is applied to
the fetched tree at configure time. It is **required, not an optimization**:

`GlRenderer::RenderPass` hard-binds framebuffer 0 for the Image pass, so the
renderer can only draw to the window-system default framebuffer. The engine
thread runs on a surfaceless EGL context, which has no default framebuffer at
all — without the patch every view renders to nothing. The patch adds
`SetOutputFramebuffer(GLuint)`, defaulting to 0 so existing swapchain hosts are
unaffected.

Once that lands upstream, drop the `PATCH_COMMAND` from `native/CMakeLists.txt`
and move the pin forward.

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

### Bundling for ivi-homescreen

```bash
. <workspace>/setup_env.sh
./tool/emb_bundle.sh x86_64          # or arm64
```

That produces `<workspace>/bundles/shadertoy_view-release-<arch>/`, runnable as:

```bash
LD_LIBRARY_PATH=<bundle>/lib ivi-homescreen -b <bundle>
```

### emb integration

`emb.yaml` declares the host dependencies and the arch × mode matrix, so
`emb deps --packages ..` and `emb build .` both work. But **`emb build` alone
does not currently produce a runnable bundle for this package**, because of two
gaps in emb's handling of native assets. `tool/emb_bundle.sh` exists to work
around them and should be deleted once they are fixed.

1. **No `--target-platform`.** `AotBuilder.build` (and `buildAssets`) invoke
   `flutter build bundle` without one, and Flutter defaults that to
   `android-arm`. The hooks therefore build code assets for Android:
   `NativeAssetsManifest.json` is keyed `android_arm` and the library is laid
   out under `native_assets/jniLibs/lib/armeabi-v7a/`. At runtime the engine
   looks itself up by the running target (`linux_x64`), finds no entry, and the
   `@Native` bindings fail to resolve. The fix is to pass
   `--target-platform=linux-<arch>` derived from the build arch.

2. **Native-asset libraries are not staged.** `BundleBuilder.assemble` copies
   `flutter_assets`, `libapp.so`, and the engine, so a code asset lands only at
   `data/flutter_assets/native_assets/linux/`. The manifest resolves it by bare
   name (`["absolute", "libshadertoy_view.so"]`), which means the loader has to
   find it — it needs to be copied into the bundle's `lib/` alongside
   `libflutter_engine.so`.

A third issue is upstream in Flutter rather than emb: its linux code-asset path
(`cCompilerConfigLinux`) insists on reading the app's `CMakeCache.txt` to match
the compiler its **GTK desktop** target would use, and requires clang. An
embedder app has no desktop build, so the script writes a minimal cache to
satisfy the lookup. Nothing depends on the values — this hook drives its own
CMake and ignores the compiler config it is handed.

Separately, `emb`'s `AotBuilder._nativeAssets` probes for
`<build-dir>/native_assets.yaml`; Flutter 3.44 emits `native_assets.json`. That
flag is consequently never passed. It does not break this package — the engine
reads `NativeAssetsManifest.json` from the asset bundle at runtime — but the
probe is dead code as written.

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
tab and Buffer A–D) or a bare `.frag`. Channel media resolves against
`mediaDir`.

The `ShadertoyController` handed to `onCreated` drives the view at runtime:
shader replacement, pause, time scale, target fps, media dir, audio, and a
`compileError` listenable. Shader changes are asynchronous — the compile needs
the render thread's GL context — so watch `compileError` for the outcome.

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
CC BY-NC-SA 3.0 — check before bundling one. The example's shaders were written
for this repository.
