#!/bin/bash
# Configure (once), build and stage the native side for the APK:
#   jniLibs/arm64-v8a  libmain.so, librexruntime*.so, librexgpu-*.so,
#                      libSDL3*.so, libc++_shared.so
#   assets/Resources   fonts, button prompts and the RPF key
#
# usage: build_native.sh [jobs]      (default: number of CPUs - 2)
set -euo pipefail
. "$(dirname "$0")/env.sh"
JOBS="${1:-$(( $(nproc) > 3 ? $(nproc) - 2 : 1 ))}"

[ -d "$ANDROID_NDK" ] || { echo "no NDK at $ANDROID_NDK"; exit 1; }

python "$APP_DIR/scripts/materialize_symlinks.py"
"$APP_DIR/scripts/setup_host_tools.sh"

# Snapdragon 865 and every Android 10+ arm64 device we target are ARMv8.2:
# inline LSE atomics instead of outline-atomic calls, and native ELF TLS
# (API 29+) instead of emulated TLS. Both are hot in the guest thread.
#
# LIBERTY_CPU picks the CPU target of the native code:
#   compatible (default)  ARMv8.2 instructions, so it runs on every Android 10+
#                         arm64 phone, with instruction scheduling tuned for
#                         Cortex-A720-class cores (the Dimensity 8400's A725).
#   armv9                 The Cortex-A720/A725 instruction set (ARMv9.2). Faster
#                         on the Dimensity 8400 and newer, but the APK crashes
#                         on phones with older cores (e.g. Cortex-A78, A77).
#   a715                  The Cortex-A715/A510 instruction set (ARMv9.0): the
#                         Dimensity 8300/9200 class. Runs on those and newer.
case "${LIBERTY_CPU:-compatible}" in
  armv9) CPU_TARGET="-mcpu=cortex-a720" ;;
  a715) CPU_TARGET="-mcpu=cortex-a715" ;;
  compatible) CPU_TARGET="-march=armv8.2-a -mtune=cortex-a720" ;;
  *) echo "unknown LIBERTY_CPU '$LIBERTY_CPU' (use compatible, armv9 or a715)"; exit 1 ;;
esac
CPU_FLAGS="$CPU_TARGET -fno-emulated-tls"
echo "== CPU target: ${LIBERTY_CPU:-compatible} ($CPU_FLAGS)"

# Profile-guided optimization (ZMOD Liberty, Phase 2), LIBERTY_PGO:
#   off (default)  normal build
#   generate       recording build: the game writes .profraw files every minute
#                  (os/android/pgo/README.md says where and what to do)
#   use            merges the recordings in os/android/pgo (.profraw files, or
#                  .zip files holding them) with the NDK's llvm-profdata and
#                  builds libmain and the renderer optimized with them
case "${LIBERTY_PGO:-off}" in
  off) PGO_VALUE="" ;;
  generate) PGO_VALUE="generate" ;;
  use)
    PGO_IN="$APP_DIR/pgo"
    PGO_WORK="$REPO/out/pgo"
    rm -rf "$PGO_WORK/raw" && mkdir -p "$PGO_WORK/raw"
    shopt -s nullglob
    for archive in "$PGO_IN"/*.zip; do
      python -m zipfile -e "$(cygpath -m "$archive" 2>/dev/null || echo "$archive")" \
        "$(cygpath -m "$PGO_WORK/raw" 2>/dev/null || echo "$PGO_WORK/raw")"
    done
    raws=("$PGO_IN"/*.profraw)
    while IFS= read -r -d '' found; do raws+=("$found"); done \
      < <(find "$PGO_WORK/raw" -name '*.profraw' -print0)
    shopt -u nullglob
    [ ${#raws[@]} -gt 0 ] || { echo "!! LIBERTY_PGO=use, but os/android/pgo has no .profraw or .zip files"; exit 1; }
    echo "== PGO: merging ${#raws[@]} recording(s)"
    "$NDK_BIN/llvm-profdata" merge -o "$PGO_WORK/merged.profdata" "${raws[@]}" \
      || { echo "!! llvm-profdata merge failed"; exit 1; }
    # The file name carries the profile's hash: a new profile changes the
    # compile flags, so every object is rebuilt with it (clang does not track
    # the .profdata file as a dependency).
    PGO_HASH="$(sha1sum "$PGO_WORK/merged.profdata" | cut -c1-12)"
    PGO_FILE="$PGO_WORK/liberty-$PGO_HASH.profdata"
    mv -f "$PGO_WORK/merged.profdata" "$PGO_FILE"
    PGO_VALUE="$(cygpath -m "$PGO_FILE" 2>/dev/null || echo "$PGO_FILE")"
    ;;
  *) echo "unknown LIBERTY_PGO '$LIBERTY_PGO' (use off, generate or use)"; exit 1 ;;
esac
echo "== PGO: ${LIBERTY_PGO:-off}${PGO_VALUE:+ ($PGO_VALUE)}"
# ccache, when installed (the CI installs it): compiled objects are reused by
# content, so a fresh checkout (new timestamps everywhere) recompiles only what
# really changed. LIBERTY_CCACHE=0 turns it off.
LAUNCHER=""
if [ "${LIBERTY_CCACHE:-1}" = "1" ] && command -v ccache >/dev/null 2>&1; then
  LAUNCHER="$(cygpath -m "$(command -v ccache)" 2>/dev/null || command -v ccache)"
  ccache --zero-stats >/dev/null 2>&1 || true
fi
echo "== compiler launcher: ${LAUNCHER:-none}"
# Reconfigure whenever the flags differ from the cached configuration, so a
# new CPU target really recompiles everything instead of reusing old objects.
if [ ! -f "$BUILD_DIR/build.ninja" ] || \
   ! grep -qxF -- "CMAKE_CXX_FLAGS:STRING=$CPU_FLAGS" "$BUILD_DIR/CMakeCache.txt" || \
   ! grep -qxF -- "LIBERTY_ANDROID_PGO:STRING=$PGO_VALUE" "$BUILD_DIR/CMakeCache.txt" || \
   ! grep -qxF -- "CMAKE_CXX_COMPILER_LAUNCHER:STRING=$LAUNCHER" "$BUILD_DIR/CMakeCache.txt"; then
  echo "== configuring $BUILD_TYPE in $BUILD_DIR"
  cmake -S "$REPO" -B "$BUILD_DIR" -G Ninja \
    -DCMAKE_C_FLAGS="$CPU_FLAGS" \
    -DCMAKE_CXX_FLAGS="$CPU_FLAGS" \
    -DCMAKE_TOOLCHAIN_FILE="$REPO/toolchains/android.cmake" \
    -DANDROID_NDK="$ANDROID_NDK" \
    -DANDROID_ABI=arm64-v8a \
    -DANDROID_PLATFORM=android-28 \
    -DANDROID_STL=c++_shared \
    -DLIBERTY_RECOMP_TARGET_PLATFORM=android \
    -DLIBERTY_RECOMP_ANDROID_RUNTIME_ASSETS=ON \
    -DCMAKE_BUILD_TYPE="$BUILD_TYPE" \
    -DLIBERTY_ANDROID_PGO="$PGO_VALUE" \
    -DCMAKE_C_COMPILER_LAUNCHER:STRING="$LAUNCHER" \
    -DCMAKE_CXX_COMPILER_LAUNCHER:STRING="$LAUNCHER" \
    -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
    -DREXGLUE_ENABLE_TRACY=OFF \
    -DGTA4_NATIVE_SPIRV_VAL="$(cygpath -m "$ANDROID_NDK/shader-tools/windows-x86_64/spirv-val.exe")" \
    -DGTA4_NATIVE_GLSLANG_VALIDATOR="$(cygpath -m "$REPO/out/host-tools/glslang/bin/glslangValidator.exe")" \
    -DGTA4_NATIVE_DXC_LIBRARY_PATH="$(cygpath -m "$REPO/out/host-tools/dxc/bin/x64")"
fi

# Calls between unhooked recompiled functions bypass the weak sub_X aliases so
# the compiler can inline them (idempotent; a new codegen loses the rewrite).
# Off by default: no measurable gain at the bridge, neither before registers
# became C++ locals nor after (2026-10-10, with functions named by address in
# the sources kept indirect as nfsmw-android does), and the first build with
# them crashed in game code. DIRECT_CALLS_ENABLE=1 turns them on.
DIRECT_CALLS="$REPO/glue/rexglue-sdk-main/gta4-recomp/tools/direct_calls.py"
if [ "${DIRECT_CALLS_ENABLE:-0}" = "1" ]; then
  python "$(cygpath -m "$DIRECT_CALLS")" apply
else
  python "$(cygpath -m "$DIRECT_CALLS")" undo
fi
echo "== building with $JOBS jobs"
# Every behaviour-changing cvar must be in the hack registry (safe mode).
# The checker is not in the upstream repository (it only exists in local
# checkouts), so it runs when present and is skipped otherwise.
HACK_CHECK="$REPO/glue/rexglue-sdk-main/gta4-recomp/tools/check_hack_registry.py"
if [ -f "$HACK_CHECK" ]; then
  python "$HACK_CHECK" || { echo "!! hack registry check failed"; exit 1; }
else
  echo "== hack registry check skipped (tools/check_hack_registry.py not in this checkout)"
fi
cmake --build "$BUILD_DIR" --target LibertyRecomp -- -j"$JOBS" || { echo "!! native build failed"; exit 1; }

echo "== staging libraries"
mkdir -p "$JNILIBS"
# Only the engine's libraries; the driver proxy's come from build_driver_proxy.sh.
rm -f "$JNILIBS"/libmain.so "$JNILIBS"/libliberty_install.so "$JNILIBS"/librexruntime.so "$JNILIBS"/librexgpu-*.so       "$JNILIBS"/libSDL3.so "$JNILIBS"/libc++_shared.so
for so in "$BUILD_DIR"/glue/gta4-recomp/libmain.so \
          "$BUILD_DIR"/glue/gta4-recomp/libliberty_install.so "$REX_OUT_DIR"/librexruntime.so \
          "$REX_OUT_DIR"/librexgpu-*.so "$REX_OUT_DIR"/libSDL3.so; do
  [ -f "$so" ] || continue
  # Packaged unstripped by default so ndk-stack and simpleperf can resolve
  # frames. STRIP=1 makes a smaller APK.
  if [ "${STRIP:-0}" = "1" ]; then
    "$NDK_BIN/llvm-strip" --strip-unneeded -o "$JNILIBS/$(basename "$so")" "$so"
  else
    cp "$so" "$JNILIBS/"
  fi
done
cp "$NDK_SYSROOT_LIB/libc++_shared.so" "$JNILIBS/"
# A stripped APK still profiles with simpleperf, but shows bare addresses.
# Address-sorted symbol lists of the unstripped libraries (stripping does not
# move code) map those addresses back to function names: out/symbols, uploaded
# by the GitHub workflow next to the APK.
if [ "${STRIP:-0}" = "1" ]; then
  SYMBOLS_DIR="$REPO/out/symbols"
  rm -rf "$SYMBOLS_DIR" && mkdir -p "$SYMBOLS_DIR"
  for so in "$BUILD_DIR"/glue/gta4-recomp/libmain.so "$REX_OUT_DIR"/librexruntime.so             "$REX_OUT_DIR"/librexgpu-*.so; do
    [ -f "$so" ] || continue
    "$NDK_BIN/llvm-nm" --defined-only --numeric-sort --demangle "$so"       > "$SYMBOLS_DIR/$(basename "$so").syms" || echo "!! symbol list failed for $so"
  done
fi

echo "== checks"
# A hook added after the hooked list was taken must not be bypassed.
NM_OUT="$(mktemp)"
"$NDK_BIN/llvm-nm" --defined-only "$BUILD_DIR/glue/gta4-recomp/libmain.so" > "$NM_OUT"
python "$(cygpath -m "$DIRECT_CALLS")" check "$(cygpath -m "$NM_OUT")" || {
  echo "!! run: direct_calls.py hooks <llvm-nm libmain.so> && direct_calls.py apply, then rebuild"; exit 1; }
rm -f "$NM_OUT"
"$NDK_BIN/llvm-nm" -D --defined-only "$JNILIBS/libmain.so" | grep -E ' SDL_main$' >/dev/null || {
  echo "!! SDL_main is not exported from libmain.so"; exit 1; }
# Every DT_NEEDED entry must be either staged here or a system library.
for so in "$JNILIBS"/*.so; do
  for need in $("$NDK_BIN/llvm-readelf" -d "$so" | sed -n 's/.*Shared library: \[\(.*\)\]/\1/p'); do
    case "$need" in
      libc.so|libm.so|libdl.so|liblog.so|libandroid.so|libvulkan.so|libEGL.so|libGLESv2.so|libGLESv3.so|libOpenSLES.so|libaaudio.so|libz.so|libmediandk.so|libnativewindow.so|libjnigraphics.so) ;;
      *) [ -f "$JNILIBS/$need" ] || { echo "!! $(basename "$so") needs $need, which is not staged"; exit 1; } ;;
    esac
  done
done
ls -la "$JNILIBS"

echo "== staging resources"
RES="$ASSETS/Resources"
rm -rf "$RES"
mkdir -p "$RES/button_prompts"
cp -r "$REPO/LibertyRecompLib/font_atlases" "$RES/"
cp -r "$REPO/LibertyRecompLib/private/button_prompts/." "$RES/button_prompts/"
[ -f "$REPO/LibertyRecompLib/aes_key.bin" ] && cp "$REPO/LibertyRecompLib/aes_key.bin" "$RES/"
du -sh "$RES"
echo "== done"
