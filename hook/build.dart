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
// CodeAsset. shadertoy-cxx is fetched and pinned by CMake, so the only
// external requirement is an ivi-homescreen checkout with libihs_shared built:
//
//   STV_IHS_DIR        = <ivi-homescreen source tree>
//   STV_IHS_BUILD_DIR  = <its build dir containing shared/libihs_shared.so>
//
// Both default to a sibling `ivi-homescreen` checkout with a `build` dir.

import 'dart:io';

import 'package:code_assets/code_assets.dart';
import 'package:hooks/hooks.dart';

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

    // flutter does not forward the parent process environment to the hook
    // subprocess, so fall back to the sibling-checkout layout when unset.
    final env = Platform.environment;
    final ihsDir = env['STV_IHS_DIR'] ?? '$pkgRoot../ivi-homescreen';
    final ihsBuildDir = env['STV_IHS_BUILD_DIR'] ?? '$ihsDir/build';

    if (!File('$ihsDir/shared/include/ihs/platform_view.h').existsSync()) {
      throw StateError(
        'ivi-homescreen not found at $ihsDir (no shared/include/ihs/'
        'platform_view.h). Set STV_IHS_DIR, or place a checkout as a sibling '
        'of this package.',
      );
    }

    final buildDir = input.outputDirectory.resolve('cmake/').toFilePath();
    await Directory(buildDir).create(recursive: true);

    final hasNinja = await _which('ninja');

    if (!File('${buildDir}CMakeCache.txt').existsSync()) {
      await _run('cmake', <String>[
        '-S', nativeRoot,
        '-B', buildDir,
        '-DCMAKE_BUILD_TYPE=Release',
        '-DSTV_IHS_DIR=$ihsDir',
        '-DSTV_IHS_BUILD_DIR=$ihsBuildDir',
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
