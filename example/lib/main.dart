// Copyright 2026 Joel Winarske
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

import 'package:flutter/material.dart';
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
      appBar: AppBar(
        title: const Text('shadertoy_view — 4 independent views'),
      ),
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
            final rows = (demoShaders.length + columns - 1) ~/ columns;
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
              childAspectRatio:
                  cellHeight > 0 ? cellWidth / cellHeight : 1.0,
              physics: const NeverScrollableScrollPhysics(),
              children: <Widget>[
                for (final shader in demoShaders)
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
  ShadertoyStats? _stats;

  void _onCreated(ShadertoyController controller) {
    setState(() => _controller = controller);
    controller.compileError.addListener(() {
      final error = controller.compileError.value;
      if (error != null && mounted) {
        ScaffoldMessenger.of(context).showSnackBar(
          SnackBar(content: Text('${_current.name}: $error')),
        );
      }
    });
  }

  void _select(DemoShader shader) {
    setState(() => _current = shader);
    _controller?.setShaderSource(shader.source);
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
                shaderSource: widget.initial.source,
                onCreated: _onCreated,
              ),
            ),
          ),
          _ControlBar(
            shaders: demoShaders,
            current: _current,
            paused: _paused,
            stats: _stats,
            onSelect: _select,
            onTogglePaused: _togglePaused,
            onRefreshStats: _refreshStats,
          ),
        ],
      ),
    );
  }
}

class _ControlBar extends StatelessWidget {
  const _ControlBar({
    required this.shaders,
    required this.current,
    required this.paused,
    required this.stats,
    required this.onSelect,
    required this.onTogglePaused,
    required this.onRefreshStats,
  });

  final List<DemoShader> shaders;
  final DemoShader current;
  final bool paused;
  final ShadertoyStats? stats;
  final void Function(DemoShader) onSelect;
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
