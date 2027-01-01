#!/bin/bash
# Builds the command-line loader (xnuroid_loader) run from adb shell.
set -euo pipefail
cd "$(dirname "$0")"
source ./build_sources.sh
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
CFLAGS=("$TARGET" -std=c++17 -O1 -g1 -fno-omit-frame-pointer "${INCLUDES[@]}")
ASFLAGS=("$TARGET" "${INCLUDES[@]}")
compile_sources cli
"$CXX" "$TARGET" "${OBJS[@]}" \
    build/pvrtc_cli.o build/sqlite3_cli.o \
    -Wl,--export-dynamic-symbol='sqlite3_*' \
    -static-libstdc++ -ldl -lEGL -lGLESv3 -lz -laaudio -landroid -ljnigraphics -o xnuroid_loader
