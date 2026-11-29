/*
 * Copyright 2026 Toyota Connected North America
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifndef STV_API_H_
#define STV_API_H_

#include <stddef.h>
#include <stdint.h>

/*
 * Runtime control ABI for libshadertoy_view.so.
 *
 * The library publishes a "views/shadertoy-view" platform view through the
 * ivi-homescreen ihs_pv ABI. Dart dlopens it (native assets), calls
 * stv_register_ihs_pv() once before the first view is created, and then drives
 * each live view through the calls below, keyed by the platform-view id the
 * embedder assigned.
 *
 * Every entry point is safe to call from any thread and is a no-op for an
 * unknown or already-disposed view id — a Dart controller can outlive its view
 * without racing teardown. Calls that need a GL context (the set-shader pair)
 * are queued to the render thread and complete asynchronously; poll
 * StvStats::shader_generation to learn when one landed and
 * StvStats::last_result / stv_last_error() for the outcome.
 *
 * Playlists are deliberately NOT here: cycling is driven from Dart with a timer
 * over stv_set_shader_file, which keeps this ABI small and puts the policy
 * where the app can see it.
 */

#ifdef __cplusplus
extern "C" {
#endif

#if defined(_WIN32)
#define STV_EXPORT __declspec(dllexport)
#else
#define STV_EXPORT __attribute__((visibility("default")))
#endif

/* Which producer path a view ended up on (StvStats::renderer). */
typedef enum StvRenderer {
  STV_RENDERER_NONE = 0, /* inert — negotiation or context probe failed */
  STV_RENDERER_GL = 1,
  STV_RENDERER_VULKAN = 2
} StvRenderer;

/* Result codes. Mirrors the ihs_pv convention: 0 is success, negative is not.
 */
typedef enum StvResult {
  STV_OK = 0,
  STV_ERR_INVALID = -1,    /* null/oversized argument, bad struct_size */
  STV_ERR_NO_VIEW = -2,    /* no live view with that id */
  STV_ERR_COMPILE = -3,    /* shader failed to compile or link */
  STV_ERR_IO = -4,         /* file could not be read or parsed */
  STV_ERR_NO_RENDERER = -5 /* the view is inert; nothing to render with */
} StvResult;

/*
 * Per-view telemetry. struct_size-first, additive growth only: set struct_size
 * to sizeof(StvStats) before calling stv_stats().
 *
 * @shader_generation increments once per completed set-shader request (success
 * or failure), so a poller can tell "my request landed" from "still pending"
 * without a callback. @last_result is the StvResult of the most recently
 * completed request; on STV_ERR_COMPILE, stv_last_error() has the detail.
 */
typedef struct StvStats {
  size_t struct_size;
  double fps;     /* smoothed frames per second */
  uint64_t frame; /* frames submitted since the view was created */
  uint32_t width; /* the size the shader renders at: physical pixels times the
                     render scale */
  uint32_t height;
  uint32_t shader_generation;
  int32_t last_result;   /* StvResult of the last completed set-shader */
  uint8_t renderer;      /* StvRenderer */
  uint8_t paused;        /* 1 while the clock is held */
  uint8_t suspended;     /* 1 while the view is out of the scene */
  uint8_t explicit_sync; /* 1 when the grant honored explicit fences */
} StvStats;

/*
 * Install the "views/shadertoy-view" factory with the shell's platform-view
 * registry. Must be called once, on the platform thread, before the first view
 * of that type is created; the registry is process-global, so repeat calls
 * simply replace the factory with the same one. Dart is the only thing that
 * dlopens this library, so without this call the shell never finds the factory.
 */
STV_EXPORT void stv_register_ihs_pv(void);

/*
 * Replace @view_id's shader with @frag_src, a bare Shadertoy Image body (a
 * `void mainImage(out vec4, in vec2)` definition). Single-pass; use
 * stv_set_shader_file for multi-pass JSON.
 *
 * Returns STV_OK once the request is QUEUED, not once it compiled — the compile
 * needs the render thread's GL context. Watch StvStats::shader_generation for
 * completion. A failed compile leaves the previous shader running.
 */
STV_EXPORT int32_t stv_set_shader_source(uint64_t view_id,
                                         const char* frag_src);

/*
 * Replace @view_id's shader from a file: a Shadertoy export/API `.json`
 * (multi-pass, with Common and Buffer A..D) or a bare `.frag`. Queued, with the
 * same completion semantics as stv_set_shader_source.
 */
STV_EXPORT int32_t stv_set_shader_file(uint64_t view_id, const char* path);

/* Hold (1) or release (0) the shader clock. iTime stops advancing while
 * paused and resumes without a jump; the view keeps its last frame on screen
 * and stops consuming GPU. */
STV_EXPORT void stv_set_paused(uint64_t view_id, int32_t paused);

/* Multiply the rate iTime advances at. 1.0 is real time; 0 freezes without
 * pausing the render loop. Negative values run the clock backwards. */
STV_EXPORT void stv_set_time_scale(uint64_t view_id, double scale);

/* Reset iTime and iFrame to zero. */
STV_EXPORT void stv_restart_time(uint64_t view_id);

/* Directory Shadertoy media channel paths resolve against — a channel src of
 * "/media/a/<hash>.png" is looked up as "<dir>/<hash>.png". Applies to shaders
 * loaded after this call. */
STV_EXPORT void stv_set_media_dir(uint64_t view_id, const char* dir);

/* Enable (1) or disable (0) audio capture feeding kAudio channels. Disabled
 * views sample a silent black texture. */
STV_EXPORT void stv_set_audio_enabled(uint64_t view_id, int32_t enable);

/*
 * Cap the render rate to @fps. This is the pacing floor on an implicit-sync
 * grant, where there is no release fence to throttle against and a shader would
 * otherwise free-run and starve the Flutter raster thread. On an explicit-sync
 * grant the release fence paces the loop and this acts as an additional cap.
 * <= 0 restores the default (60).
 */
STV_EXPORT void stv_set_target_fps(uint64_t view_id, double fps);

/*
 * Render at @scale times the view's physical size, and let the shell scale the
 * frame up to the view. 1.0 is full size; values are clamped to [0.1, 1.0], and
 * <= 0 restores 1.0. iResolution, fragCoord, iMouse and Buffer A-D all follow
 * the render size, so a shader sees a smaller canvas rather than a cropped one.
 *
 * Shaders share the GPU with Flutter, and on a GPU that does not preempt, the
 * UI waits out every shader frame. Most shaders cost per pixel, so this is the
 * control that shortens that wait; stv_set_target_fps only spaces it out.
 */
STV_EXPORT void stv_set_render_scale(uint64_t view_id, double scale);

/*
 * Copy the most recent compile/link diagnostic for @view_id into @buf as a
 * NUL-terminated string, truncating to @len. Returns the number of bytes
 * written excluding the terminator, or a negative StvResult. Empty when the
 * last request succeeded.
 */
STV_EXPORT int32_t stv_last_error(uint64_t view_id, char* buf, size_t len);

/* Fill @out with @view_id's telemetry. Set out->struct_size first. */
STV_EXPORT int32_t stv_stats(uint64_t view_id, StvStats* out);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* STV_API_H_ */
