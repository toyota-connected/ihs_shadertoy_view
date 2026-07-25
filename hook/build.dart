// Copyright 2026 Joel Winarske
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
// Builds native/ into libshadertoy_view.so and publishes it as a bundled
// CodeAsset. shadertoy-cxx is fetched and pinned by CMake, so the only external
// requirement is an ivi-homescreen checkout with libihs_shared already built.
//
// That checkout is located from the FILESYSTEM, never from the environment.
// Flutter's hook runner executes this hook in a sanitized subprocess, so an
// STV_IHS_DIR exported in the calling shell does not arrive here — using it
// would look like it worked and silently fall back. See _findIhs.

import 'dart:io';

import 'package:code_assets/code_assets.dart';
import 'package:hooks/hooks.dart';

/// Where an ivi-homescreen checkout can be, relative to an ancestor directory
/// of this package. `app/…` is the emb workspace layout ($FLUTTER_WORKSPACE);
/// the bare names cover a plain sibling checkout.
const List<String> _ihsRelativeCandidates = <String>[
  'app/ihs-pv',
  'app/ivi-homescreen',
  'ihs-pv',
  'ivi-homescreen',
];

/// Build directories to try inside a checkout, most specific first. Each must
/// contain shared/libihs_shared.so for the link to succeed.
const List<String> _ihsBuildCandidates = <String>[
  'build-pv',
  'build',
  'build-drm',
  'out',
];

/// A resolved ivi-homescreen checkout: source tree plus the build directory
/// holding libihs_shared.
class _Ihs {
  const _Ihs(this.sourceDir, this.buildDir);

  final String sourceDir;
  final String buildDir;
}

bool _hasIhsHeaders(String dir) =>
    File('$dir/shared/include/ihs/platform_view.h').existsSync();

bool _hasIhsLibrary(String buildDir) =>
    Directory('$buildDir/shared').existsSync() &&
    Directory('$buildDir/shared')
        .listSync()
        .whereType<File>()
        .any((f) => f.uri.pathSegments.last.startsWith('libihs_shared.so'));

/// Find a usable ivi-homescreen checkout, or null.
///
/// Walks up from [packageRoot] trying each [_ihsRelativeCandidates] under every
/// ancestor, so the package works both inside an emb workspace (where it sits
/// at `<workspace>/app/shadertoy_view` next to `app/ihs-pv`) and beside a plain
/// checkout. A `.stv_ihs_dir` file in the package root overrides everything,
/// which is what a checkout living outside any workspace uses.
_Ihs? _findIhs(String packageRoot) {
  final candidates = <String>[];

  // Explicit local override: one line naming the checkout. Not tracked in git.
  final override = File('$packageRoot.stv_ihs_dir');
  if (override.existsSync()) {
    final named = override.readAsStringSync().trim();
    if (named.isNotEmpty) {
      candidates.add(named);
    }
  }

  var dir = Directory(packageRoot).absolute;
  // The package is typically 1–3 levels below the workspace root; 6 covers a
  // deep layout without walking to /.
  for (var depth = 0; depth < 6; depth++) {
    for (final rel in _ihsRelativeCandidates) {
      candidates.add('${dir.path}/$rel');
    }
    final parent = dir.parent;
    if (parent.path == dir.path) {
      break; // reached the filesystem root
    }
    dir = parent;
  }

  for (final source in candidates) {
    if (!_hasIhsHeaders(source)) {
      continue;
    }
    for (final rel in _ihsBuildCandidates) {
      final buildDir = '$source/$rel';
      if (_hasIhsLibrary(buildDir)) {
        return _Ihs(source, buildDir);
      }
    }
  }
  return null;
}

void main(List<String> args) async {
  await build(args, (input, output) async {
    if (!input.config.buildCodeAssets) {
      return;
    }

    if (Platform.environment.containsKey('SKIP_NATIVE_BUILD')) {
      stderr.writeln('SKIP_NATIVE_BUILD set — skipping the native build.');
      return;
    }

    final pkgRoot = input.packageRoot.toFilePath();
    final nativeRoot = '${pkgRoot}native';

    final ihs = _findIhs(pkgRoot);
    if (ihs == null) {
      throw StateError(
        'No ivi-homescreen checkout with libihs_shared built was found near '
        '$pkgRoot.\n'
        'Looked for ${_ihsRelativeCandidates.join(", ")} under this package '
        'and its ancestors, each containing shared/include/ihs/'
        'platform_view.h and one of '
        '${_ihsBuildCandidates.join("/")}/shared/libihs_shared.so.\n'
        'Build ivi-homescreen, or write its path into $pkgRoot.stv_ihs_dir. '
        'Note that STV_IHS_DIR in your shell will NOT reach this hook — the '
        'Flutter hook runner does not forward the environment.',
      );
    }
    stderr.writeln('using ivi-homescreen at ${ihs.sourceDir} '
        '(libihs_shared from ${ihs.buildDir})');

    final buildDir = input.outputDirectory.resolve('cmake/').toFilePath();
    await Directory(buildDir).create(recursive: true);

    final hasNinja = await _which('ninja');

    if (!File('${buildDir}CMakeCache.txt').existsSync()) {
      await _run('cmake', <String>[
        '-S', nativeRoot,
        '-B', buildDir,
        '-DCMAKE_BUILD_TYPE=Release',
        '-DSTV_IHS_DIR=${ihs.sourceDir}',
        '-DSTV_IHS_BUILD_DIR=${ihs.buildDir}',
        if (hasNinja) ...<String>['-G', 'Ninja'],
      ]);
    }

    await _run('cmake', <String>['--build', buildDir, '--parallel']);

    final libFile = File('${buildDir}libshadertoy_view.so');
    if (!libFile.existsSync()) {
      throw StateError('libshadertoy_view.so not found at ${libFile.path}');
    }

    output.assets.code.add(
      CodeAsset(
        package: input.packageName,
        name: 'src/ffi/stv.dart',
        linkMode: DynamicLoadingBundled(),
        file: libFile.uri,
      ),
    );

    // Re-run the build when any source or the CMake definition changes.
    for (final dir in <String>['src', 'include']) {
      final directory = Directory('$nativeRoot/$dir');
      if (!directory.existsSync()) {
        continue;
      }
      for (final entity in directory.listSync(recursive: true)) {
        if (entity is! File) {
          continue;
        }
        final path = entity.path;
        if (path.endsWith('.cc') ||
            path.endsWith('.cpp') ||
            path.endsWith('.c') ||
            path.endsWith('.h') ||
            path.endsWith('.hpp')) {
          output.dependencies.add(entity.uri);
        }
      }
    }
    output.dependencies.add(Uri.file('$nativeRoot/CMakeLists.txt'));

    stderr.writeln('libshadertoy_view built: ${libFile.path}');
  });
}

Future<bool> _which(String command) async {
  try {
    final result = await Process.run('which', <String>[command]);
    return result.exitCode == 0;
  } catch (_) {
    return false;
  }
}

Future<void> _run(String executable, List<String> args) async {
  final process = await Process.start(
    executable,
    args,
    mode: ProcessStartMode.inheritStdio,
  );
  final code = await process.exitCode;
  if (code != 0) {
    throw StateError('$executable ${args.join(' ')} failed ($code)');
  }
}
