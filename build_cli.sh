#!/bin/bash
# Builds the command-line loader (xnuroid_loader) run from adb shell.
set -euo pipefail
cd "$(dirname "$0")"
SDK=$(cygpath -m "${ANDROID_SDK:-/c/Users/${USERNAME}/AppData/Local/Android/Sdk}")
BIN=$SDK/ndk/28.2.13676358/toolchains/llvm/prebuilt/windows-x86_64/bin
CXX=$BIN/clang++.exe
CC=$BIN/clang.exe
TARGET=--target=aarch64-linux-android31
mkdir -p build
# hot pixel loops are built optimized on their own
"$CXX" "$TARGET" -std=c++17 -O3 -c src/gfx/pvrtc.cpp -o build/pvrtc_cli.o
# iOS ships libsqlite3; the amalgamation is built in and exported so guest imports bind to it
[ build/sqlite3_cli.o -nt src/third_party/sqlite/sqlite3.c ] || "$CC" "$TARGET" -c -O2 -fPIC -DSQLITE_THREADSAFE=1 -DSQLITE_TEMP_STORE=3 -DSQLITE_OMIT_LOAD_EXTENSION=1 -DHAVE_USLEEP=1 src/third_party/sqlite/sqlite3.c -o build/sqlite3_cli.o
# Assets.car renditions are LZFSE-compressed; the amalgamation decodes them for the guest UIImage path
for lzfse_src in lzfse_decode lzfse_decode_base lzvn_decode_base lzfse_fse; do
  [ "build/lzfse_${lzfse_src}.o" -nt "src/third_party/lzfse/${lzfse_src}.c" ] || "$CC" "$TARGET" -c -O2 -Isrc/third_party/lzfse "src/third_party/lzfse/${lzfse_src}.c" -o "build/lzfse_${lzfse_src}.o"
done
# The loader's sources are compiled one clang process per translation unit. Handing all of them to a single
# invocation made the frontend generate IR for every unit in one address space and the host ran out of memory
# ("LLVM ERROR: out of memory", guest_fde.hpp put_sleb) with no diagnostic about the source; separate processes
# bound the peak RSS per unit and keep the same flags, optimisation level and exported symbols.
CFLAGS=("$TARGET" -std=c++17 -O1 -g1 -fno-omit-frame-pointer
        -Isrc/loader -Isrc/objc -Isrc/gfx -Isrc/platform -Isrc/app -Isrc)
ASFLAGS=("$TARGET" -Isrc/loader -Isrc/objc -Isrc/gfx -Isrc/platform -Isrc/app -Isrc)
SRCS=(src/loader/android_loader.cpp src/loader/armv7.cpp src/loader/apple_string.cpp
      src/gfx/gles_backend.cpp src/gfx/msl_glsl.cpp src/gfx/ttf.cpp
      src/platform/audio_unit.cpp src/platform/haptics.cpp src/loader/darwin_pthread.cpp
      src/app/app_runtime.cpp src/app/app_foundation.cpp src/app/app_foundation2.cpp
      src/app/app_scenekit.cpp src/app/app_plist.cpp src/app/app_uikit.cpp src/app/app_text.cpp
      src/app/app_nib.cpp src/app/app_gl.cpp src/app/app_audio.cpp src/app/app_cg.cpp
      src/app/app_misc.cpp src/app/app_patches.cpp src/app/app_darwin.cpp src/app/app_crypto.cpp
      src/app/app_av.cpp src/app/app_car.cpp src/app/app_main.cpp)
OBJS=()
for s in "${SRCS[@]}"; do
  o="build/cli_$(basename "$s" .cpp).o"
  "$CXX" "${CFLAGS[@]}" -c "$s" -o "$o"
  OBJS+=("$o")
done
for s in src/loader/trampolines.s src/app/app_msgsend.s; do
  o="build/cli_$(basename "$s" .s).o"
  "$CC" "${ASFLAGS[@]}" -c "$s" -o "$o"
  OBJS+=("$o")
done
"$CXX" "$TARGET" "${OBJS[@]}" \
    build/pvrtc_cli.o build/sqlite3_cli.o build/lzfse_lzfse_decode.o build/lzfse_lzfse_decode_base.o build/lzfse_lzvn_decode_base.o build/lzfse_lzfse_fse.o \
    -Wl,--export-dynamic-symbol='sqlite3_*' \
    -static-libstdc++ -ldl -lEGL -lGLESv3 -lz -laaudio -landroid -ljnigraphics -o xnuroid_loader
