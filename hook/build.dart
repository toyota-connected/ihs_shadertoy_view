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
/// hold libihs_shared.so in one of [_ihsLibraryDirs] for the link to succeed.
const List<String> _ihsBuildCandidates = <String>[
  'build-pv',
  'build',
  'build-drm',
  'out',
];

/// Where libihs_shared can sit inside a build directory. ivi-homescreen 3.0
/// emits it under shell/lib; shared/ is where earlier trees put it, and where
/// a hand-made link to it usually lives.
const List<String> _ihsLibraryDirs = <String>['shared', 'shell/lib'];

/// A resolved ivi-homescreen checkout: source tree plus the build directory
/// holding libihs_shared.
class _Ihs {
  const _Ihs(this.sourceDir, this.buildDir);

  final String sourceDir;
  final String buildDir;
}

/// CMake toolchain file for cross-compiling to [target], or null.
///
/// Read from `.stv_toolchain_<arch>.cmake` in the package root — a path, or the
/// toolchain file itself. Same reasoning as `.stv_ihs_dir`: the hook runner
/// sanitizes the environment, so a variable set in the shell cannot reach here.
///
/// `emb cross` already generates exactly this kind of file (it writes
/// `<cache>/cross-<triple>-<key>/<triple>-<key>-toolchain.cmake`), so pointing
/// at one of those is the intended use.
String? _findCrossToolchain(String packageRoot, String archName) {
  final pointer = File('$packageRoot.stv_toolchain_$archName.cmake');
  if (!pointer.existsSync()) {
    return null;
  }
  // Either the toolchain file itself, or a one-line file naming one.
  final contents = pointer.readAsStringSync().trim();
  if (contents.isNotEmpty &&
      !contents.contains('\n') &&
      File(contents).existsSync()) {
    return contents;
  }
  return pointer.path;
}

/// The sysroot a CMake toolchain file selects, by reading `CMAKE_SYSROOT` (or
/// the `_xc_sysroot` helper emb writes) out of it. Null if it names none.
String? _sysrootOf(String toolchainFile) {
  final text = File(toolchainFile).readAsStringSync();
  // Prefer the literal helper — CMAKE_SYSROOT is often set from it by
  // reference ("${_xc_sysroot}"), which cannot be resolved without CMake.
  for (final name in const ['_xc_sysroot', 'CMAKE_SYSROOT']) {
    final match = RegExp('set\\s*\\(\\s*$name\\s+"([^"]+)"').firstMatch(text);
    final value = match?.group(1);
    if (value != null &&
        !value.contains(r'${') &&
        Directory(value).existsSync()) {
      return value;
    }
  }
  return null;
}

/// pkg-config environment confining a cross build to [sysroot].
///
/// CMAKE_SYSROOT does not reach pkg-config, and pkg-config's own default search
/// path is the host's. Without this, `pkg_check_modules` resolves host `.pc`
/// files and hands the cross compiler host include paths — which either fails
/// on a missing header or, worse, silently enables a dependency the target does
/// not have.
Map<String, String> _pkgConfigEnv(String sysroot) {
  final dirs = <String>[
    for (final base in <String>['$sysroot/usr/lib', '$sysroot/usr/share'])
      if (Directory(base).existsSync())
        for (final entity in Directory(base).listSync())
          if (entity is Directory &&
              Directory('${entity.path}/pkgconfig').existsSync())
            '${entity.path}/pkgconfig',
    if (Directory('$sysroot/usr/share/pkgconfig').existsSync())
      '$sysroot/usr/share/pkgconfig',
    if (Directory('$sysroot/usr/lib/pkgconfig').existsSync())
      '$sysroot/usr/lib/pkgconfig',
  ];
  return <String, String>{
    // LIBDIR, not PATH: this REPLACES the default search path rather than
    // prepending to it, so host .pc files cannot leak in.
    'PKG_CONFIG_LIBDIR': dirs.join(':'),
    'PKG_CONFIG_SYSROOT_DIR': sysroot,
  };
}

/// ELF `e_machine` values for the architectures this package targets.
const Map<String, int> _elfMachineFor = <String, int>{
  'x64': 0x3E,
  'arm64': 0xB7,
  'riscv64': 0xF3,
  'arm': 0x28,
};

/// The ELF `e_machine` of [path], or null if it is not an ELF file.
///
/// `e_machine` is a little-endian u16 at offset 18 of the header, which is the
/// same place in both ELF32 and ELF64.
int? _elfMachine(String path) {
  final file = File(path);
  if (!file.existsSync()) {
    return null;
  }
  final handle = file.openSync();
  try {
    final header = handle.readSync(20);
    if (header.length < 20 ||
        header[0] != 0x7F ||
        header[1] != 0x45 || // 'E'
        header[2] != 0x4C || // 'L'
        header[3] != 0x46) {
      return null; // not ELF
    }
    return header[18] | (header[19] << 8);
  } finally {
    handle.closeSync();
  }
}

bool _hasIhsHeaders(String dir) =>
    File('$dir/shared/include/ihs/platform_view.h').existsSync();

/// The libihs_shared in [buildDir], searching [_ihsLibraryDirs] in order, or
/// null when none of them holds one.
File? _findIhsLibrary(String buildDir) {
  for (final rel in _ihsLibraryDirs) {
    final dir = Directory('$buildDir/$rel');
    if (!dir.existsSync()) {
      continue;
    }
    for (final entity in dir.listSync()) {
      if (entity is File &&
          entity.uri.pathSegments.last.startsWith('libihs_shared.so')) {
        return entity;
      }
    }
  }
  return null;
}

/// Find a usable ivi-homescreen checkout, or null.
///
/// Walks up from [packageRoot] trying each [_ihsRelativeCandidates] under every
/// ancestor, so the package works both inside an emb workspace (where it sits
/// at `<workspace>/app/shadertoy_view` next to `app/ihs-pv`) and beside a plain
/// checkout. A `.stv_ihs_dir` file in the package root overrides everything,
/// which is what a checkout living outside any workspace uses.
_Ihs? _findIhs(String packageRoot, String archName) {
  final candidates = <String>[];

  // Explicit local overrides: one line naming the checkout. Not tracked in git.
  // The per-arch file wins, because libihs_shared is architecture-specific —
  // one checkout cannot serve both a host and a cross build.
  for (final name in <String>['.stv_ihs_dir_$archName', '.stv_ihs_dir']) {
    final override = File('$packageRoot$name');
    if (!override.existsSync()) {
      continue;
    }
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

  final wanted = _elfMachineFor[archName];
  final wrongArch = <String>[];

  for (final source in candidates) {
    if (!_hasIhsHeaders(source)) {
      continue;
    }
    for (final rel in _ihsBuildCandidates) {
      final buildDir = '$source/$rel';
      final lib = _findIhsLibrary(buildDir);
      if (lib == null) {
        continue;
      }
      // Reject a libihs_shared built for a different architecture. Without this
      // the link fails with "file in wrong format", which does not say which
      // side is wrong or where the offending library came from.
      final machine = _elfMachine(lib.path);
      if (wanted != null && machine != null && machine != wanted) {
        wrongArch.add('${lib.path} (e_machine 0x${machine.toRadixString(16)})');
        continue;
      }
      return _Ihs(source, buildDir);
    }
  }
  if (wrongArch.isNotEmpty) {
    throw StateError(
      'Found libihs_shared, but built for the wrong architecture — this build '
      'targets $archName (e_machine '
      '0x${wanted?.toRadixString(16) ?? "?"}):\n'
      '  ${wrongArch.join("\n  ")}\n'
      'Point $packageRoot.stv_ihs_dir_$archName at an ivi-homescreen build '
      'for $archName. The per-arch file takes precedence over .stv_ihs_dir, so '
      'a host and a cross build can coexist.',
    );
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

    // Honor the target architecture. Building for the host regardless would
    // still "succeed" — the library is produced, the bundle assembles, and the
    // mismatch only shows up as a load failure on the device. Fail here
    // instead, where the reason is obvious.
    final target = input.config.code.targetArchitecture;
    final crossToolchain = target == Architecture.current
        ? null
        : _findCrossToolchain(pkgRoot, target.name);
    if (target != Architecture.current && crossToolchain == null) {
      throw StateError(
        'Cross build requested (host ${Architecture.current}, target $target) '
        'but no CMake toolchain file was found for it.\n'
        'Write one to $pkgRoot.stv_toolchain_${target.name}.cmake, or put '
        'the path to one in that file. `emb cross` generates a suitable '
        'toolchain file under its cache.\n'
        'Refusing to build for ${Architecture.current} and label it $target — '
        'that produces a bundle that only fails once it reaches the device.',
      );
    }
    // pkg-config has to be confined to the sysroot too. CMAKE_SYSROOT does not
    // reach it, and its default search path is the host's — so without this a
    // cross build resolves host .pc files and either fails on a missing header
    // or silently enables a dependency the target does not have.
    var crossEnv = const <String, String>{};
    if (crossToolchain != null) {
      final sysroot = _sysrootOf(crossToolchain);
      if (sysroot == null) {
        throw StateError(
          'The toolchain file $crossToolchain names no CMAKE_SYSROOT, so '
          'pkg-config cannot be confined to the target and would resolve host '
          'packages into a $target build.',
        );
      }
      crossEnv = _pkgConfigEnv(sysroot);
      stderr.writeln(
        'cross-compiling for $target using $crossToolchain (sysroot $sysroot)',
      );
    }

    final ihs = _findIhs(pkgRoot, target.name);
    if (ihs == null) {
      throw StateError(
        'No ivi-homescreen checkout with libihs_shared built was found near '
        '$pkgRoot.\n'
        'Looked for ${_ihsRelativeCandidates.join(", ")} under this package '
        'and its ancestors, each containing shared/include/ihs/'
        'platform_view.h and one of '
        '${_ihsBuildCandidates.join("/")} holding libihs_shared.so in '
        '${_ihsLibraryDirs.join(" or ")}.\n'
        'Build ivi-homescreen, or write its path into '
        '$pkgRoot.stv_ihs_dir_${target.name} (or .stv_ihs_dir). '
        'Note that STV_IHS_DIR in your shell will NOT reach this hook — the '
        'Flutter hook runner does not forward the environment.',
      );
    }
    stderr.writeln(
      'using ivi-homescreen at ${ihs.sourceDir} '
      '(libihs_shared from ${ihs.buildDir})',
    );

    final buildDir = input.outputDirectory.resolve('cmake/').toFilePath();
    await Directory(buildDir).create(recursive: true);

    final hasNinja = await _which('ninja');

    if (!File('${buildDir}CMakeCache.txt').existsSync()) {
      await _run('cmake', <String>[
        '-S',
        nativeRoot,
        '-B',
        buildDir,
        if (crossToolchain != null) '-DCMAKE_TOOLCHAIN_FILE=$crossToolchain',
        '-DCMAKE_BUILD_TYPE=Release',
        '-DSTV_IHS_DIR=${ihs.sourceDir}',
        '-DSTV_IHS_BUILD_DIR=${ihs.buildDir}',
        if (hasNinja) ...<String>['-G', 'Ninja'],
      ], environment: crossEnv);
    }

    await _run('cmake', <String>[
      '--build',
      buildDir,
      '--parallel',
    ], environment: crossEnv);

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

Future<void> _run(
  String executable,
  List<String> args, {
  Map<String, String> environment = const <String, String>{},
}) async {
  final process = await Process.start(
    executable,
    args,
    environment: environment,
    mode: ProcessStartMode.inheritStdio,
  );
  final code = await process.exitCode;
  if (code != 0) {
    throw StateError('$executable ${args.join(' ')} failed ($code)');
  }
}
