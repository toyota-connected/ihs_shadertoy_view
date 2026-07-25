#!/bin/sh
#
# Copyright 2026 Joel Winarske
#
# Licensed under the Apache License, Version 2.0 (the "License").
#
# Build example/ into an ivi-homescreen bundle.
#
# This wraps `emb build` to work around two gaps in it that break any package
# carrying native assets. Both are in emb, not here, and this script goes away
# once they are fixed — see the "emb integration" section of the README.
#
#   1. emb runs `flutter build bundle` with no --target-platform. Flutter
#      defaults that to android-arm, so the hooks build code assets for Android:
#      NativeAssetsManifest.json is keyed "android_arm" and the .so is laid out
#      under native_assets/jniLibs/lib/armeabi-v7a/. The engine looks itself up
#      by the running target ("linux_x64"), finds nothing, and the @Native
#      bindings fail to resolve at runtime.
#
#   2. emb assembles the bundle from flutter_assets + libapp.so + the engine,
#      and never stages a native-asset .so into the bundle's lib/. The manifest
#      resolves the library by bare name, so it has to be on the loader path.
#
# Flutter's own linux-x64 hook path additionally insists on reading the app's
# CMakeCache.txt to match the compiler its GTK desktop target would use. An
# embedder app has no desktop build, so this writes the minimal cache that
# satisfies the lookup. The hook drives its own CMake and ignores the compiler
# config it is handed, so nothing downstream depends on the values.
#
# Usage: tool/emb_bundle.sh [arch] [workspace]
#   arch       x86_64 (default) | arm64
#   workspace  defaults to $FLUTTER_WORKSPACE

set -eu

ARCH="${1:-x86_64}"
WORKSPACE="${2:-${FLUTTER_WORKSPACE:-}}"

if [ -z "$WORKSPACE" ]; then
  echo "error: no workspace; pass one or source the workspace setup_env.sh" >&2
  exit 1
fi

PKG_DIR=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
APP_DIR="$PKG_DIR/example"

# Flutter's target-platform token, and the CMake cache subdirectory it derives
# from it.
case "$ARCH" in
  x86_64|x64) TARGET_PLATFORM=linux-x64; CMAKE_ARCH=x64 ;;
  arm64|aarch64) TARGET_PLATFORM=linux-arm64; CMAKE_ARCH=arm64 ;;
  *) echo "error: unsupported arch '$ARCH' (x86_64 or arm64)" >&2; exit 1 ;;
esac

EMB="dart run $WORKSPACE/emb_cli/bin/emb.dart"

echo "==> emb build (compiles the AOT libapp.so; its assets are discarded)"
$EMB build "$PKG_DIR" --arch "$ARCH" --mode release -w "$WORKSPACE"

echo "==> writing the CMakeCache.txt Flutter's linux hook path requires"
CXX=$(command -v clang++ || true)
if [ -z "$CXX" ]; then
  echo "error: clang++ not found; Flutter's linux code-asset path requires it" >&2
  exit 1
fi
CACHE_DIR="$APP_DIR/build/flutter_assets/linux/$CMAKE_ARCH/release"
mkdir -p "$CACHE_DIR"
cat > "$CACHE_DIR/CMakeCache.txt" <<EOF
CMAKE_AR:FILEPATH=$(command -v ar)
CMAKE_CXX_COMPILER:FILEPATH=$CXX
CMAKE_LINKER:FILEPATH=$(command -v ld)
EOF

echo "==> rebuilding the asset bundle for $TARGET_PLATFORM"
(cd "$APP_DIR" && flutter build bundle --release --target-platform="$TARGET_PLATFORM")

echo "==> reassembling the bundle from the corrected assets"
$EMB build "$PKG_DIR" --arch "$ARCH" --mode release -w "$WORKSPACE" --no-build

BUNDLE="$WORKSPACE/bundles/shadertoy_view-release-$ARCH"
SO="$BUNDLE/data/flutter_assets/native_assets/linux/libshadertoy_view.so"
if [ ! -f "$SO" ]; then
  echo "error: $SO missing — the code asset did not reach the bundle" >&2
  exit 1
fi

echo "==> staging libshadertoy_view.so onto the loader path"
cp "$SO" "$BUNDLE/lib/"

echo
echo "bundle: $BUNDLE"
echo "run:    LD_LIBRARY_PATH=$BUNDLE/lib ivi-homescreen -b $BUNDLE"
