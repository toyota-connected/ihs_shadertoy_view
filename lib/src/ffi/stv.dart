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
//
// dart:ffi bindings to libshadertoy_view.so, built by hook/build.dart. The
// @DefaultAsset id matches the CodeAsset name the hook publishes, so the
// @Native symbols resolve against the bundled engine library. Mirrors
// native/include/stv_api.h.
@DefaultAsset('package:shadertoy_view/src/ffi/stv.dart')
library;

import 'dart:ffi';

/// Which producer path a view ended up on. Mirrors `StvRenderer`.
abstract final class StvRenderer {
  /// Inert — negotiation or the backend probe failed.
  static const int none = 0;
  static const int gl = 1;
  static const int vulkan = 2;
}

/// Result codes. Mirrors `StvResult`; 0 is success, negative is not.
abstract final class StvResult {
  static const int ok = 0;
  static const int errInvalid = -1;
  static const int errNoView = -2;
  static const int errCompile = -3;
  static const int errIo = -4;
  static const int errNoRenderer = -5;
}

/// Per-view telemetry. Mirrors `StvStats`; set [structSize] before calling
/// [stv_stats].
final class StvStats extends Struct {
  @Size()
  external int structSize;

  @Double()
  external double fps;

  @Uint64()
  external int frame;

  @Uint32()
  external int width;

  @Uint32()
  external int height;

  /// Increments once per completed set-shader request, success or failure, so
  /// a poller can tell "my request landed" from "still pending".
  @Uint32()
  external int shaderGeneration;

  /// The [StvResult] of the most recently completed set-shader request.
  @Int32()
  external int lastResult;

  /// A [StvRenderer] value.
  @Uint8()
  external int renderer;

  @Uint8()
  external int paused;

  @Uint8()
  external int suspended;

  @Uint8()
  external int explicitSync;
}

/// Installs the "views/shadertoy-view" factory with the shell's platform-view
/// registry. Dart is the only thing that dlopens this library, so this must run
/// once — before the first view is created — or the shell never finds the
/// factory.
@Native<Void Function()>()
external void stv_register_ihs_pv();

@Native<Int32 Function(Uint64, Pointer<Char>)>()
external int stv_set_shader_source(int viewId, Pointer<Char> fragSrc);

@Native<Int32 Function(Uint64, Pointer<Char>)>()
external int stv_set_shader_file(int viewId, Pointer<Char> path);

@Native<Void Function(Uint64, Int32)>()
external void stv_set_paused(int viewId, int paused);

@Native<Void Function(Uint64, Double)>()
external void stv_set_time_scale(int viewId, double scale);

@Native<Void Function(Uint64)>()
external void stv_restart_time(int viewId);

@Native<Void Function(Uint64, Pointer<Char>)>()
external void stv_set_media_dir(int viewId, Pointer<Char> dir);

@Native<Void Function(Uint64, Int32)>()
external void stv_set_audio_enabled(int viewId, int enable);

@Native<Void Function(Uint64, Double)>()
external void stv_set_target_fps(int viewId, double fps);

@Native<Void Function(Uint64, Double)>()
external void stv_set_render_scale(int viewId, double scale);

@Native<Int32 Function(Uint64, Pointer<Char>, Size)>()
external int stv_last_error(int viewId, Pointer<Char> buf, int len);

@Native<Int32 Function(Uint64, Pointer<StvStats>)>()
external int stv_stats(int viewId, Pointer<StvStats> out);
