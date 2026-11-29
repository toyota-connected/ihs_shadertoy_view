// Copyright 2026 Toyota Connected North America
//
// Licensed under the Apache License, Version 2.0 (the "License").
//
// Demo shaders, written for this example.
//
// Nothing here is copied from shadertoy.com: shaders published there are
// per-shader licensed and default to CC BY-NC-SA 3.0, which does not fit an
// Apache-2.0 package. If you point the example at your own .json exports, check
// their license first.
library;

/// A shader plus the label the picker shows for it.
///
/// Either a bare Image body ([source]) or a Shadertoy JSON asset
/// ([jsonAsset]). The two take different routes into the engine: a body is a
/// string handed straight to `setShaderSource`, while multi-pass exists only in
/// the JSON form, which the engine reads from a file — so the asset has to be
/// unpacked to a real path first. See `_applyShader` in main.dart.
class DemoShader {
  const DemoShader.source(this.name, this.source)
    : jsonAsset = null,
      media = const <String>[];
  const DemoShader.json(
    this.name,
    this.jsonAsset, {
    this.media = const <String>[],
  }) : source = null;

  final String name;
  final String? source;
  final String? jsonAsset;

  /// Assets the shader's channels reference, unpacked beside the JSON so the
  /// engine's media directory can resolve them.
  final List<String> media;

  bool get isMultipass => jsonAsset != null;
}

/// The four the grid opens with. Kept at four deliberately: the quad is what
/// demonstrates one engine thread driving N views, and it stops being a
/// demonstration if the count drifts with the length of the picker's list.
/// Every entry in [demoShaders] is still selectable per cell.
List<DemoShader> get initialShaders => demoShaders.take(4).toList();

const List<DemoShader> demoShaders = <DemoShader>[
  DemoShader.source('Plasma', _plasma),
  DemoShader.source('Rings', _rings),
  DemoShader.source('Tunnel', _tunnel),
  DemoShader.source('Checker', _checker),
  // Buffer A samples its own previous frame to build a decaying trail, and the
  // Image pass reads Buffer A — the case a single-pass renderer cannot express.
  DemoShader.json('Trail (multi-pass)', 'assets/feedback_trail.json'),
  // Samples a texture channel. Its media lives beside the JSON and is unpacked
  // with it, because the engine resolves a Shadertoy src ("/media/a/<x>.png")
  // against a media directory on disk, not against the asset bundle.
  DemoShader.json(
    'Textured',
    'assets/textured.json',
    media: <String>['assets/checker.png'],
  ),
  // Samples an audio channel. Pick it in more than one cell to see the sharing:
  // every view reads the same capture, so their bars move in lockstep rather
  // than each opening its own microphone. Picking anything else back gives the
  // device up — capture follows the shader, not the view.
  DemoShader.json('Spectrum (audio)', 'assets/spectrum.json'),
];

/// Layered sine waves — the cheapest thing that still looks alive, so it is a
/// fair baseline when comparing frame pacing across backends.
const String _plasma = '''
void mainImage(out vec4 fragColor, in vec2 fragCoord) {
  vec2 uv = fragCoord / iResolution.xy;
  float t = iTime * 0.6;
  float v = sin(uv.x * 9.0 + t)
          + sin(uv.y * 11.0 - t * 1.3)
          + sin((uv.x + uv.y) * 7.0 + t * 0.7);
  vec3 col = 0.5 + 0.5 * cos(vec3(0.0, 2.1, 4.2) + v * 1.4);
  fragColor = vec4(col, 1.0);
}
''';

/// Concentric rings centered on the pointer. Touch it to confirm the iMouse
/// mapping: the rings should follow your finger, and the Y axis should not be
/// inverted.
const String _rings = '''
void mainImage(out vec4 fragColor, in vec2 fragCoord) {
  vec2 res = iResolution.xy;
  // Fall back to the center until the view has been touched.
  vec2 center = iMouse.z > 0.0 ? iMouse.xy : res * 0.5;
  float d = distance(fragCoord, center) / min(res.x, res.y);
  float rings = 0.5 + 0.5 * sin(d * 48.0 - iTime * 3.0);
  vec3 col = mix(vec3(0.03, 0.05, 0.12), vec3(0.2, 0.8, 1.0), rings);
  fragColor = vec4(col, 1.0);
}
''';

/// A cheap perspective tunnel: polar coordinates with the radius inverted, so
/// the texture appears to recede. Exercises a per-pixel divide.
const String _tunnel = '''
void mainImage(out vec4 fragColor, in vec2 fragCoord) {
  vec2 p = (fragCoord * 2.0 - iResolution.xy) / min(iResolution.x, iResolution.y);
  float r = length(p);
  float a = atan(p.y, p.x);
  // Guard the divide so the center pixel does not go to infinity.
  float depth = 0.35 / max(r, 0.04) + iTime * 0.8;
  float bands = 0.5 + 0.5 * sin(depth * 6.0 + a * 4.0);
  vec3 col = vec3(bands) * vec3(1.0, 0.65, 0.35) * clamp(r * 1.6, 0.0, 1.0);
  fragColor = vec4(col, 1.0);
}
''';

/// A scrolling checkerboard. Deliberately high-contrast and axis-aligned: it
/// makes stride, flip, and scaling mistakes in the dma-buf path obvious at a
/// glance, which a smooth gradient would hide.
const String _checker = '''
void mainImage(out vec4 fragColor, in vec2 fragCoord) {
  vec2 uv = fragCoord / 32.0 + vec2(iTime * 0.7, iTime * 0.35);
  float c = mod(floor(uv.x) + floor(uv.y), 2.0);
  vec3 col = mix(vec3(0.08), vec3(0.85, 0.85, 0.9), c);
  fragColor = vec4(col, 1.0);
}
''';
