// Copyright 2026 Toyota Connected North America
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
library;

import 'dart:async';
import 'dart:ffi';

import 'package:ffi/ffi.dart';
import 'package:flutter/foundation.dart';

import 'ffi/stv.dart' as ffi;

/// A snapshot of one view's telemetry, copied out of the native ring so the
/// caller holds plain Dart values rather than a pointer that can go stale.
@immutable
class ShadertoyStats {
  const ShadertoyStats({
    required this.fps,
    required this.frame,
    required this.width,
    required this.height,
    required this.renderer,
    required this.paused,
    required this.suspended,
    required this.explicitSync,
  });

  /// Smoothed frames per second the view is actually producing.
  final double fps;

  /// Frames submitted since the view was created.
  final int frame;

  /// The size the shader renders at: the view's physical size times its
  /// render scale.
  final int width;
  final int height;

  /// One of [ffi.StvRenderer]; [ffi.StvRenderer.none] means the view is inert.
  final int renderer;

  final bool paused;

  /// True while the view is outside the composited scene and costing no GPU.
  final bool suspended;

  /// True when the grant honored explicit fences, so pacing rides the release
  /// fence rather than a timer.
  final bool explicitSync;

  @override
  String toString() =>
      'ShadertoyStats(fps: ${fps.toStringAsFixed(1)}, frame: $frame, '
      '${width}x$height, renderer: $renderer, paused: $paused, '
      'suspended: $suspended, explicitSync: $explicitSync)';
}

/// Drives one live [ShadertoyView] over the `stv_*` ABI.
///
/// The controller is handed to you by [ShadertoyView.onCreated] once the
/// embedder has assigned the view an id; it is valid until the view is
/// disposed. Every setter is safe to call afterwards — the native side ignores
/// requests for an unknown id — so a controller outliving its widget cannot
/// crash, it just stops having an effect.
///
/// Shader changes are asynchronous: the compile needs the render thread's GL
/// context, so [setShaderSource] and [setShaderFile] return once the request is
/// queued. Watch [compileError] for the outcome. A failed compile leaves the
/// previous shader running rather than blanking the view.
class ShadertoyController {
  ShadertoyController(this.viewId);

  /// The platform-view id the embedder assigned. Keys every native call.
  final int viewId;

  /// Reused across polls rather than allocated per call — [stats] is meant to
  /// be safe to call every frame.
  final Pointer<ffi.StvStats> _statsBuffer = calloc<ffi.StvStats>();

  final ValueNotifier<String?> _compileError = ValueNotifier<String?>(null);
  Timer? _errorPoll;
  int _lastGeneration = 0;

  _Playlist? _playlist;
  bool _disposed = false;

  /// The most recent compile diagnostic, or null when the last shader change
  /// succeeded. Updated by a poll started on the first listener, so a view
  /// nobody is watching costs nothing.
  ValueListenable<String?> get compileError {
    _ensureErrorPoll();
    return _compileError;
  }

  /// Replace the shader with a bare Shadertoy Image body — a
  /// `void mainImage(out vec4 fragColor, in vec2 fragCoord)` definition.
  /// Single-pass; use [setShaderFile] for multi-pass JSON.
  void setShaderSource(String source) {
    if (_disposed) {
      return;
    }
    final ptr = source.toNativeUtf8();
    try {
      ffi.stv_set_shader_source(viewId, ptr.cast<Char>());
    } finally {
      calloc.free(ptr);
    }
  }

  /// Replace the shader from a file: a Shadertoy export/API `.json`
  /// (multi-pass, with Common and Buffer A..D) or a bare `.frag`.
  void setShaderFile(String path) {
    if (_disposed) {
      return;
    }
    final ptr = path.toNativeUtf8();
    try {
      ffi.stv_set_shader_file(viewId, ptr.cast<Char>());
    } finally {
      calloc.free(ptr);
    }
  }

  /// Directory the engine resolves a shader's channel media against.
  ///
  /// A Shadertoy export names its media as a src like `/media/a/<hash>.png`,
  /// which only means something joined to a local directory. Set this *before*
  /// [setShaderFile]: channels are resolved as the program is built, so a
  /// media directory arriving afterwards leaves the shader's textures black
  /// until it is reloaded.
  void setMediaDir(String dir) {
    if (_disposed) {
      return;
    }
    final ptr = dir.toNativeUtf8();
    try {
      ffi.stv_set_media_dir(viewId, ptr.cast<Char>());
    } finally {
      calloc.free(ptr);
    }
  }

  /// Hold or release the shader clock. iTime stops advancing while paused and
  /// resumes without a jump; the view keeps its last frame and stops consuming
  /// GPU.
  set paused(bool value) {
    if (!_disposed) {
      ffi.stv_set_paused(viewId, value ? 1 : 0);
    }
  }

  /// Multiply the rate iTime advances at. 1.0 is real time, 0 freezes the
  /// animation while the loop keeps rendering, negative runs it backwards.
  set timeScale(double value) {
    if (!_disposed) {
      ffi.stv_set_time_scale(viewId, value);
    }
  }

  /// Cap the render rate. This is the pacing floor on an implicit-sync grant,
  /// where there is no release fence to throttle against.
  set targetFps(double value) {
    if (!_disposed) {
      ffi.stv_set_target_fps(viewId, value);
    }
  }

  /// Render at this fraction of the view's physical size, and let the shell
  /// scale the frame up. Clamped to 0.1–1.0. `iResolution`, `fragCoord`,
  /// `iMouse` and Buffer A–D all follow the render size.
  ///
  /// Shaders share the GPU with Flutter, and on a GPU that does not preempt
  /// the UI waits out every shader frame. Most shaders cost per pixel, so this
  /// shortens that wait; [targetFps] only spaces it out.
  set renderScale(double value) {
    if (!_disposed) {
      ffi.stv_set_render_scale(viewId, value);
    }
  }

  /// Directory Shadertoy channel media paths resolve against. Applies to
  /// shaders loaded after this call.
  set mediaDir(String value) {
    if (_disposed) {
      return;
    }
    final ptr = value.toNativeUtf8();
    try {
      ffi.stv_set_media_dir(viewId, ptr.cast<Char>());
    } finally {
      calloc.free(ptr);
    }
  }

  /// Enable or disable audio capture feeding `iChannel` audio inputs.
  set audioEnabled(bool value) {
    if (!_disposed) {
      ffi.stv_set_audio_enabled(viewId, value ? 1 : 0);
    }
  }

  /// Reset iTime and iFrame to zero.
  void restartTime() {
    if (!_disposed) {
      ffi.stv_restart_time(viewId);
    }
  }

  /// Read the view's current telemetry, or null if the view is gone.
  ShadertoyStats? stats() {
    if (_disposed) {
      return null;
    }
    _statsBuffer.ref.structSize = sizeOf<ffi.StvStats>();
    if (ffi.stv_stats(viewId, _statsBuffer) != ffi.StvResult.ok) {
      return null;
    }
    final s = _statsBuffer.ref;
    return ShadertoyStats(
      fps: s.fps,
      frame: s.frame,
      width: s.width,
      height: s.height,
      renderer: s.renderer,
      paused: s.paused != 0,
      suspended: s.suspended != 0,
      explicitSync: s.explicitSync != 0,
    );
  }

  // ── Playlist ───────────────────────────────────────────────────────────
  //
  // Cycling is Dart policy, not native: it is a timer over setShaderFile, so
  // the app can see and change it without an ABI round trip.

  /// Cycle through [paths] every [interval], starting immediately with the
  /// first entry. An empty list clears any existing playlist.
  void setPlaylist(List<String> paths, {Duration? interval}) {
    _playlist?.dispose();
    _playlist = null;
    if (_disposed || paths.isEmpty) {
      return;
    }
    _playlist = _Playlist(
      paths: List<String>.unmodifiable(paths),
      interval: interval,
      load: setShaderFile,
    );
  }

  /// Advance the playlist by [delta] entries, wrapping at either end. The
  /// cycle timer restarts, so a manual step gets a full interval on screen.
  void stepPlaylist(int delta) => _playlist?.step(delta);

  /// The playlist entry currently loaded, or null when there is no playlist.
  String? get currentShader => _playlist?.current;

  /// Index into the playlist, or -1 when there is no playlist.
  int get playlistIndex => _playlist?.index ?? -1;

  void _ensureErrorPoll() {
    if (_disposed || _errorPoll != null) {
      return;
    }
    // The native side has no callback into Dart, so completion is observed
    // through the generation counter: it ticks once per finished set-shader
    // request, and only then is it worth reading the diagnostic.
    const pollInterval = Duration(milliseconds: 250);
    _errorPoll = Timer.periodic(pollInterval, (_) {
      if (_disposed) {
        return;
      }
      _statsBuffer.ref.structSize = sizeOf<ffi.StvStats>();
      if (ffi.stv_stats(viewId, _statsBuffer) != ffi.StvResult.ok) {
        return;
      }
      final generation = _statsBuffer.ref.shaderGeneration;
      if (generation == _lastGeneration) {
        return;
      }
      _lastGeneration = generation;
      _compileError.value = _statsBuffer.ref.lastResult == ffi.StvResult.ok
          ? null
          : _readLastError();
    });
  }

  String _readLastError() {
    const capacity = 4096;
    final buffer = calloc<Char>(capacity);
    try {
      final written = ffi.stv_last_error(viewId, buffer, capacity);
      if (written <= 0) {
        return 'shader change failed';
      }
      return buffer.cast<Utf8>().toDartString(length: written);
    } finally {
      calloc.free(buffer);
    }
  }

  /// Releases the controller's own resources. Called for you when the view is
  /// disposed; the native view's teardown is driven by the platform-view
  /// channel, not from here.
  void dispose() {
    if (_disposed) {
      return;
    }
    _disposed = true;
    _errorPoll?.cancel();
    _errorPoll = null;
    _playlist?.dispose();
    _playlist = null;
    _compileError.dispose();
    calloc.free(_statsBuffer);
  }
}

/// A timer over a list of shader paths. Deliberately Dart-side: cycling is app
/// policy, and keeping it here means no native state to keep in sync.
class _Playlist {
  _Playlist({
    required this.paths,
    required Duration? interval,
    required this.load,
  }) {
    _apply();
    final period = interval;
    if (period != null && period > Duration.zero && paths.length > 1) {
      _timer = Timer.periodic(period, (_) => step(1));
      _period = period;
    }
  }

  final List<String> paths;
  final void Function(String path) load;

  Timer? _timer;
  Duration? _period;
  int index = 0;

  String get current => paths[index];

  void step(int delta) {
    if (paths.isEmpty) {
      return;
    }
    // Dart's % on a negative left operand still yields a non-negative result,
    // so stepping backwards past zero wraps correctly.
    index = (index + delta) % paths.length;
    _apply();
    // Restart the timer so a manual step gets a full interval on screen rather
    // than whatever was left of the current one.
    final period = _period;
    if (period != null) {
      _timer?.cancel();
      _timer = Timer.periodic(period, (_) => step(1));
    }
  }

  void _apply() => load(current);

  void dispose() {
    _timer?.cancel();
    _timer = null;
  }
}
