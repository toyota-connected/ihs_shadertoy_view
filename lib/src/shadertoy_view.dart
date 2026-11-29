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
// The platform-view widget. The pixels are composited by the ivi-homescreen
// registry from the dma-buf the engine submits; this widget only publishes the
// view, carries its creation parameters, and forwards pointer input.
library;

import 'dart:async';

import 'package:flutter/foundation.dart';
import 'package:flutter/gestures.dart';
import 'package:flutter/rendering.dart';
import 'package:flutter/services.dart';
import 'package:flutter/widgets.dart';

import 'ffi/stv.dart' as ffi;
import 'shadertoy_controller.dart';

/// The platform-view type the native factory registers for. Must match
/// `kViewType` in native/src/stv_ihs_pv.cc.
const String kShadertoyViewType = 'views/shadertoy-view';

/// Called once the embedder has created the view and assigned it an id.
typedef ShadertoyViewCreatedCallback =
    void Function(ShadertoyController controller);

bool _registered = false;

/// Installs the native factory with the shell's registry. Idempotent, and
/// called automatically before the first view is created — Dart is the only
/// thing that dlopens the engine library, so without it the shell would never
/// find the factory.
void ensureShadertoyRegistered() {
  if (_registered) {
    return;
  }
  _registered = true;
  ffi.stv_register_ihs_pv();
}

/// Renders a Shadertoy shader as a composited platform view.
///
/// Give it either [shaderSource] (a bare Shadertoy Image body) or [shaderPath]
/// (a Shadertoy export `.json` for multi-pass, or a `.frag`). [shaderPath] wins
/// if both are set. With neither, the engine renders shadertoy-cxx's built-in
/// default shader.
///
/// Everything else is adjustable at runtime through the [ShadertoyController]
/// handed to [onCreated]; the constructor arguments are only the initial state.
class ShadertoyView extends StatefulWidget {
  const ShadertoyView({
    super.key,
    this.shaderSource,
    this.shaderPath,
    this.mediaDir,
    this.paused = false,
    this.timeScale = 1.0,
    this.targetFps = 60.0,
    this.renderScale = 1.0,
    this.audioEnabled = false,
    this.needsAlpha = false,
    this.onCreated,
    this.hitTestBehavior = PlatformViewHitTestBehavior.opaque,
    this.gestureRecognizers = const <Factory<OneSequenceGestureRecognizer>>{},
  });

  /// A bare Shadertoy Image body — a
  /// `void mainImage(out vec4 fragColor, in vec2 fragCoord)` definition.
  final String? shaderSource;

  /// A Shadertoy export/API `.json` (multi-pass) or a bare `.frag`. Takes
  /// precedence over [shaderSource].
  final String? shaderPath;

  /// Directory Shadertoy channel media paths resolve against: a channel src of
  /// `/media/a/<hash>.png` is looked up as `<mediaDir>/<hash>.png`.
  final String? mediaDir;

  /// Start with the shader clock held.
  final bool paused;

  /// Initial multiplier on the rate iTime advances at.
  final double timeScale;

  /// Initial render-rate cap. This is what paces the loop on an implicit-sync
  /// grant; without it a shader will consume an entire GPU.
  final double targetFps;

  /// Initial fraction of the view's physical size the shader renders at; the
  /// shell scales the frame up. See [ShadertoyController.renderScale].
  final double renderScale;

  /// Feed audio capture to the shader's audio channels.
  final bool audioEnabled;

  /// Request a format with alpha. Shadertoy's Image pass is opaque, so the
  /// default is false; set it for a shader that deliberately emits alpha to
  /// composite under Flutter chrome.
  final bool needsAlpha;

  final ShadertoyViewCreatedCallback? onCreated;
  final PlatformViewHitTestBehavior hitTestBehavior;
  final Set<Factory<OneSequenceGestureRecognizer>> gestureRecognizers;

  @override
  State<ShadertoyView> createState() => _ShadertoyViewState();
}

class _ShadertoyViewState extends State<ShadertoyView>
    with SingleTickerProviderStateMixin {
  // The registry swaps in the newest submitted dma-buf, but a composited
  // platform view is only re-drawn when Flutter produces a frame. A retained-
  // mode UI goes idle after mount, which would freeze an animated shader on
  // its first frame. An always-running ticker keeps a frame scheduled every
  // vsync so the view re-composites with whatever the engine last submitted.
  late final AnimationController _repaint = AnimationController(
    vsync: this,
    duration: const Duration(seconds: 1),
  )..repeat();

  @override
  void dispose() {
    _repaint.dispose();
    super.dispose();
  }

  @override
  Widget build(BuildContext context) {
    return PlatformViewLink(
      viewType: kShadertoyViewType,
      surfaceFactory: (context, controller) {
        // Built once and handed to AnimatedBuilder as `child`, so the ticker
        // still schedules a frame each vsync without rebuilding the surface.
        final surface = PlatformViewSurface(
          controller: controller,
          hitTestBehavior: widget.hitTestBehavior,
          gestureRecognizers: widget.gestureRecognizers,
        );
        final animated = AnimatedBuilder(
          animation: _repaint,
          child: surface,
          builder: (_, child) => child!,
        );
        // Nothing in the platform-view plumbing reports a size change to the
        // embedder on its own, so the render ring would stay at whatever size
        // the view was created with. Watch the constraints and forward them.
        return LayoutBuilder(
          builder: (context, constraints) {
            if (controller is _ShadertoyPlatformViewController) {
              final size = constraints.biggest;
              // Deferred: resize dispatches a platform message, which must not
              // happen while the tree is being laid out.
              WidgetsBinding.instance.addPostFrameCallback(
                (_) => unawaited(controller.resize(size)),
              );
            }
            return animated;
          },
        );
      },
      onCreatePlatformView: (params) {
        ensureShadertoyRegistered();
        final controller = _ShadertoyPlatformViewController(
          params.id,
          widget,
          params.onPlatformViewCreated,
          widget.onCreated,
        );
        unawaited(controller.create());
        return controller;
      },
    );
  }
}

/// Drives the `flutter/platform_views` channel for one view and owns its
/// [ShadertoyController].
class _ShadertoyPlatformViewController extends PlatformViewController {
  // Positional because Dart forbids private named parameters, so the fields
  // can only be filled by initializing formals this way. The class is private
  // and has one call site.
  _ShadertoyPlatformViewController(
    this._viewId,
    this._config,
    this._onCreated,
    this._onControllerReady,
  );

  static const MethodChannel _channel = MethodChannel(
    'flutter/platform_views',
    StandardMethodCodec(),
  );

  // Android MotionEvent actions. The flutter/platform_views 'touch' contract is
  // the Android motion-event shape: the embedder reads the action and pointer
  // coordinates out of it and hands them to the native on_touch callback.
  static const int _actionDown = 0;
  static const int _actionUp = 1;
  static const int _actionMove = 2;
  static const int _actionCancel = 3;

  final int _viewId;
  final ShadertoyView _config;
  final PlatformViewCreatedCallback _onCreated;
  final ShadertoyViewCreatedCallback? _onControllerReady;

  ShadertoyController? _controller;
  Size? _lastSize;
  bool _created = false;
  bool _disposed = false;

  /// Forward a new laid-out size to the embedder, which resizes the compositor
  /// surface and calls the view's native resize callback — where the render
  /// ring is rebuilt. Nothing else tells the native side the view's size, so
  /// without this a resized view keeps rendering at its original resolution.
  Future<void> resize(Size size) async {
    if (!_created || _disposed || size == _lastSize) {
      return;
    }
    if (size.width <= 0 || size.height <= 0) {
      return;
    }
    _lastSize = size;
    await _channel.invokeMethod<void>('resize', <String, dynamic>{
      'id': _viewId,
      'width': size.width,
      'height': size.height,
    });
  }

  @override
  int get viewId => _viewId;

  /// creationParams as a StandardMessageCodec map. Every value is a string so
  /// the native decoder stays free of the 8-byte alignment the full codec needs
  /// for float64.
  Uint8List _encodeParams() {
    final params = <String, String>{
      if (_config.shaderSource != null) 'shader': _config.shaderSource!,
      if (_config.shaderPath != null) 'shader_path': _config.shaderPath!,
      if (_config.mediaDir != null) 'media_dir': _config.mediaDir!,
      'paused': _config.paused.toString(),
      'time_scale': _config.timeScale.toString(),
      'target_fps': _config.targetFps.toString(),
      'render_scale': _config.renderScale.toString(),
      'audio': _config.audioEnabled.toString(),
      'needs_alpha': _config.needsAlpha.toString(),
    };
    final encoded = const StandardMessageCodec().encodeMessage(params);
    if (encoded == null) {
      return Uint8List(0);
    }
    return encoded.buffer.asUint8List(
      encoded.offsetInBytes,
      encoded.lengthInBytes,
    );
  }

  /// [size] is the laid-out size of the view. It matters: the embedder has no
  /// other source for the view's geometry at create time, and a view created
  /// with no size cannot allocate its render ring until a resize arrives.
  /// [position] is not sent — the compositor takes the view's position from the
  /// Flutter layer.
  @override
  Future<void> create({Size? size, Offset? position}) => _create(size);

  Future<void> _create(Size? size) async {
    if (_created || _disposed) {
      return;
    }
    if (size != null) {
      _lastSize = size;
    }
    await _channel.invokeMethod<dynamic>('create', <String, dynamic>{
      'id': _viewId,
      'viewType': kShadertoyViewType,
      'direction': 0, // LTR
      'hybrid': true,
      if (size != null) 'width': size.width,
      if (size != null) 'height': size.height,
      'params': _encodeParams(),
    });
    if (_disposed) {
      // Disposed mid-create; tear the just-created view back down rather than
      // leaking a live view with no controller.
      await _channel.invokeMethod<dynamic>('dispose', <String, dynamic>{
        'id': _viewId,
        'hybrid': true,
      });
      return;
    }
    _created = true;
    final controller = ShadertoyController(_viewId);
    _controller = controller;
    _onCreated(_viewId);
    _onControllerReady?.call(controller);
  }

  static int? _androidAction(PointerEvent event) {
    if (event is PointerDownEvent) {
      return _actionDown;
    }
    if (event is PointerMoveEvent) {
      return _actionMove;
    }
    if (event is PointerUpEvent) {
      return _actionUp;
    }
    if (event is PointerCancelEvent) {
      return _actionCancel;
    }
    return null; // hover, scroll — nothing a Shadertoy shader consumes
  }

  @override
  Future<void> dispatchPointerEvent(PointerEvent event) async {
    if (!_created || _disposed) {
      return;
    }
    final action = _androidAction(event);
    if (action == null) {
      return;
    }
    // One contact, in view-local logical pixels. The coords row is the Android
    // PointerCoords layout, with x at index 7 and y at index 8 — the indices
    // the embedder reads.
    final x = event.localPosition.dx;
    final y = event.localPosition.dy;
    await _channel.invokeMethod<void>('touch', <Object?>[
      _viewId, // 0: view id
      0, // 1: downTime (unused downstream)
      event.timeStamp.inMilliseconds, // 2: eventTime
      action, // 3: action
      1, // 4: pointer count
      <List<int>>[
        <int>[0, 1], // 5: pointerProperties: [pointerId, TOOL_TYPE_FINGER]
      ],
      <List<double>>[
        <double>[0, 1, 1, 0, 0, 0, 0, x, y], // 6: pointerCoords (x@7, y@8)
      ],
      0, // 7: metaState
      0, // 8: buttonState
      1.0, // 9: xPrecision
      1.0, // 10: yPrecision
      0, // 11: deviceId
      0, // 12: edgeFlags
      0, // 13: source
      0, // 14: flags
      0, // 15: motionEventId
    ]);
  }

  @override
  Future<void> clearFocus() async {
    if (!_created) {
      return;
    }
    await _channel.invokeMethod<void>('clearFocus', _viewId);
  }

  @override
  Future<void> dispose() async {
    if (_disposed) {
      return;
    }
    _disposed = true;
    _controller?.dispose();
    _controller = null;
    if (_created) {
      await _channel.invokeMethod<void>('dispose', <String, dynamic>{
        'id': _viewId,
        'hybrid': true,
      });
    }
  }
}
