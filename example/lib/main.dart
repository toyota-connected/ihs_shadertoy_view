// Copyright 2026 Toyota Connected North America
//
// Licensed under the Apache License, Version 2.0 (the "License").
//
// A 2x2 grid of independent Shadertoy views.
//
// The quad is the point: it is what proves the single-engine-thread design
// actually shares one EGL context across N views instead of racing on per-view
// context creation. Each cell has its own shader, clock, and dma-buf ring, and
// the stats readout shows them being paced independently.
library;

import 'dart:io';

import 'package:flutter/material.dart';
import 'package:flutter/services.dart' show rootBundle;
import 'package:shadertoy_view/shadertoy_view.dart';

import 'shaders.dart';

void main() {
  runApp(const ShadertoyExampleApp());
}

class ShadertoyExampleApp extends StatelessWidget {
  const ShadertoyExampleApp({super.key});

  @override
  Widget build(BuildContext context) {
    return MaterialApp(
      title: 'shadertoy_view example',
      debugShowCheckedModeBanner: false,
      theme: ThemeData.dark(useMaterial3: true),
      home: const ShaderGridPage(),
    );
  }
}

/// Padding and inter-cell spacing, shared by the layout math below.
const double _gap = 8;

class ShaderGridPage extends StatefulWidget {
  const ShaderGridPage({super.key});

  @override
  State<ShaderGridPage> createState() => _ShaderGridPageState();
}

class _ShaderGridPageState extends State<ShaderGridPage> {
  @override
  Widget build(BuildContext context) {
    return Scaffold(
      appBar: AppBar(title: const Text('shadertoy_view — 4 independent views')),
      body: Padding(
        padding: const EdgeInsets.all(_gap),
        child: LayoutBuilder(
          builder: (context, constraints) {
            // Size the cells to the viewport rather than taking GridView's
            // default square aspect. Square cells are as tall as they are
            // wide, so on any display shorter than it is wide the second row
            // falls off the bottom — which is exactly what a 1280x720 window
            // on this grid does.
            const columns = 2;
            final rows = (initialShaders.length + columns - 1) ~/ columns;
            final cellWidth =
                (constraints.maxWidth - (_gap * (columns - 1))) / columns;
            final cellHeight =
                (constraints.maxHeight - (_gap * (rows - 1))) / rows;
            return GridView.count(
              crossAxisCount: columns,
              mainAxisSpacing: _gap,
              crossAxisSpacing: _gap,
              // Guard the ratio: a viewport can be reported at zero height for
              // a frame during startup or a mode change, and GridView rejects
              // a non-finite aspect.
              childAspectRatio: cellHeight > 0 ? cellWidth / cellHeight : 1.0,
              physics: const NeverScrollableScrollPhysics(),
              children: <Widget>[
                for (final shader in initialShaders)
                  ShaderCell(initial: shader),
              ],
            );
          },
        ),
      ),
    );
  }
}

/// One view plus its controls: a shader picker, pause, and a live stats
/// readout.
class ShaderCell extends StatefulWidget {
  const ShaderCell({super.key, required this.initial});

  final DemoShader initial;

  @override
  State<ShaderCell> createState() => _ShaderCellState();
}

class _ShaderCellState extends State<ShaderCell> {
  ShadertoyController? _controller;
  late DemoShader _current = widget.initial;
  bool _paused = false;
  double _renderScale = 1.0;
  ShadertoyStats? _stats;

  void _onCreated(ShadertoyController controller) {
    setState(() => _controller = controller);
    // The widget seeds a source-form shader itself; anything else has to be
    // applied once the controller exists.
    if (_current.isMultipass) {
      _applyShader(_current);
    }
    controller.compileError.addListener(() {
      final error = controller.compileError.value;
      if (error != null && mounted) {
        ScaffoldMessenger.of(
          context,
        ).showSnackBar(SnackBar(content: Text('${_current.name}: $error')));
      }
    });
  }

  void _setRenderScale(double scale) {
    setState(() => _renderScale = scale);
    _controller?.renderScale = scale;
  }

  void _select(DemoShader shader) {
    setState(() => _current = shader);
    _applyShader(shader);
  }

  /// Route a shader into the engine by the form it takes.
  ///
  /// A bare Image body goes straight across as a string. Multi-pass only exists
  /// in Shadertoy's JSON, and the engine parses that from a file rather than a
  /// buffer, so a bundled asset has to be written somewhere real first. Cached
  /// under the temp dir: the file has to outlive this call, since the engine
  /// reads it on its own thread.
  Future<void> _applyShader(DemoShader shader) async {
    final controller = _controller;
    if (controller == null) {
      return;
    }
    final asset = shader.jsonAsset;
    if (asset == null) {
      controller.setShaderSource(shader.source!);
      return;
    }
    try {
      final path = await _materializeAsset(asset);
      // Media first: a texture channel is resolved as the program is built, so
      // pointing the engine at the directory afterwards would leave the first
      // frames sampling black.
      for (final String m in shader.media) {
        await _materializeAsset(m, intoDirOf: asset);
      }
      if (!mounted) {
        return;
      }
      if (shader.media.isNotEmpty) {
        controller.setMediaDir(File(path).parent.path);
      }
      controller.setShaderFile(path);
    } on Object catch (e) {
      if (mounted) {
        ScaffoldMessenger.of(
          context,
        ).showSnackBar(SnackBar(content: Text('${shader.name}: $e')));
      }
    }
  }

  static final Map<String, String> _assetPaths = <String, String>{};

  /// Unpack a bundled asset to a real path.
  ///
  /// [intoDirOf] places it beside an already-unpacked asset, which is how a
  /// shader's media ends up in one directory the engine can be pointed at.
  /// Binary assets (textures) are read as bytes; reading them as a string
  /// would corrupt them.
  static Future<String> _materializeAsset(
    String asset, {
    String? intoDirOf,
  }) async {
    final cached = _assetPaths[asset];
    if (cached != null) {
      return cached;
    }
    final String dirPath;
    if (intoDirOf != null && _assetPaths[intoDirOf] != null) {
      dirPath = File(_assetPaths[intoDirOf]!).parent.path;
    } else {
      dirPath = (await Directory.systemTemp.createTemp('shadertoy_view_')).path;
    }
    final data = await rootBundle.load(asset);
    final file = File('$dirPath/${asset.split('/').last}');
    await file.writeAsBytes(
      data.buffer.asUint8List(data.offsetInBytes, data.lengthInBytes),
    );
    _assetPaths[asset] = file.path;
    return file.path;
  }

  void _togglePaused() {
    final controller = _controller;
    if (controller == null) {
      return;
    }
    setState(() => _paused = !_paused);
    controller.paused = _paused;
  }

  void _refreshStats() {
    final stats = _controller?.stats();
    if (stats != null && mounted) {
      setState(() => _stats = stats);
    }
  }

  @override
  Widget build(BuildContext context) {
    return DecoratedBox(
      decoration: BoxDecoration(
        border: Border.all(color: Colors.white24),
        borderRadius: BorderRadius.circular(4),
      ),
      child: Column(
        children: <Widget>[
          Expanded(
            child: ClipRRect(
              borderRadius: const BorderRadius.vertical(
                top: Radius.circular(3),
              ),
              child: ShadertoyView(
                // Null for a multi-pass entry; _onCreated applies that form
                // once the controller is available.
                shaderSource: widget.initial.source ?? '',
                // Permission, not an open device: the engine takes the
                // microphone only while a shader that samples an audio channel
                // is loaded, so this costs nothing until 'Spectrum' is picked.
                audioEnabled: true,
                onCreated: _onCreated,
              ),
            ),
          ),
          _ControlBar(
            shaders: demoShaders,
            current: _current,
            paused: _paused,
            renderScale: _renderScale,
            stats: _stats,
            onSelect: _select,
            onRenderScale: _setRenderScale,
            onTogglePaused: _togglePaused,
            onRefreshStats: _refreshStats,
          ),
        ],
      ),
    );
  }
}

/// Render scales the picker offers.
const List<double> _renderScales = <double>[1.0, 0.75, 0.5, 0.35, 0.25];

class _ControlBar extends StatelessWidget {
  const _ControlBar({
    required this.shaders,
    required this.current,
    required this.paused,
    required this.renderScale,
    required this.stats,
    required this.onSelect,
    required this.onRenderScale,
    required this.onTogglePaused,
    required this.onRefreshStats,
  });

  final List<DemoShader> shaders;
  final DemoShader current;
  final bool paused;
  final double renderScale;
  final ShadertoyStats? stats;
  final void Function(DemoShader) onSelect;
  final void Function(double) onRenderScale;
  final VoidCallback onTogglePaused;
  final VoidCallback onRefreshStats;

  @override
  Widget build(BuildContext context) {
    final stats = this.stats;
    return Padding(
      padding: const EdgeInsets.symmetric(horizontal: 8, vertical: 4),
      child: Row(
        children: <Widget>[
          DropdownButton<DemoShader>(
            value: current,
            underline: const SizedBox.shrink(),
            isDense: true,
            items: <DropdownMenuItem<DemoShader>>[
              for (final shader in shaders)
                DropdownMenuItem<DemoShader>(
                  value: shader,
                  child: Text(shader.name),
                ),
            ],
            onChanged: (shader) {
              if (shader != null) {
                onSelect(shader);
              }
            },
          ),
          // Render below the view's size and let the shell scale it up: the
          // control that keeps an expensive shader from stalling the UI.
          DropdownButton<double>(
            value: renderScale,
            underline: const SizedBox.shrink(),
            isDense: true,
            items: <DropdownMenuItem<double>>[
              for (final scale in _renderScales)
                DropdownMenuItem<double>(
                  value: scale,
                  child: Text('${(scale * 100).round()}%'),
                ),
            ],
            onChanged: (scale) {
              if (scale != null) {
                onRenderScale(scale);
              }
            },
          ),
          IconButton(
            tooltip: paused ? 'Resume' : 'Pause',
            icon: Icon(paused ? Icons.play_arrow : Icons.pause),
            onPressed: onTogglePaused,
          ),
          IconButton(
            tooltip: 'Refresh stats',
            icon: const Icon(Icons.speed),
            onPressed: onRefreshStats,
          ),
          Expanded(
            child: Text(
              stats == null
                  ? '—'
                  : '${stats.fps.toStringAsFixed(0)} fps  '
                        '${stats.width}x${stats.height}'
                        '${stats.explicitSync ? '  sync' : ''}',
              textAlign: TextAlign.right,
              style: Theme.of(context).textTheme.bodySmall,
              overflow: TextOverflow.ellipsis,
            ),
          ),
        ],
      ),
    );
  }
}
