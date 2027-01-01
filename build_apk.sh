#!/bin/bash
# Builds build/xnuroid.apk: the loader as libxnuroid.so behind a NativeActivity (android/AndroidManifest.xml).
#   ./build_apk.sh            build
#   ./build_apk.sh install    build, install, launch
#   KEEP_SPLASH=1 ./build_apk.sh   keep the game's own launch video (the splash scene is left alone instead of
#                                  being skipped), i.e. LOADER_NO_VIDEO_SKIP=1 is the built-in default
# The configured game bundle (tools/game_config.py) is packaged as assets/game/ and copied out on first launch.
set -euo pipefail
export MSYS_NO_PATHCONV=1
cd "$(dirname "$0")"
source ./build_sources.sh

SDK=$(cygpath -m "${ANDROID_SDK:-/c/Users/${USERNAME}/AppData/Local/Android/Sdk}")
NDK=$SDK/ndk/28.2.13676358
# Newest installed build-tools (the pinned 36.1.0 is not on every machine); override with BUILD_TOOLS.
BT=$SDK/build-tools/${BUILD_TOOLS:-$(ls "$SDK/build-tools" | sort -V | tail -1)}
PLATFORM=$SDK/platforms/android-36/android.jar
CXX=$NDK/toolchains/llvm/prebuilt/windows-x86_64/bin/clang++.exe
CC=$NDK/toolchains/llvm/prebuilt/windows-x86_64/bin/clang.exe
TARGET=--target=aarch64-linux-android31
ADB=$SDK/platform-tools/adb.exe
GLUE=$NDK/sources/android/native_app_glue
OUT=build/apk

rm -rf "$OUT"
mkdir -p "$OUT/lib/arm64-v8a"

"$CC" "$TARGET" -c -O2 -fPIC -I"$GLUE" "$GLUE/android_native_app_glue.c" -o build/native_app_glue.o
"$CXX" "$TARGET" -std=c++17 -O3 -fPIC -fvisibility=hidden -c src/gfx/pvrtc.cpp -o build/pvrtc_apk.o
# iOS ships libsqlite3; the amalgamation is built in with default visibility so guest imports bind to it
[ build/sqlite3_apk.o -nt src/third_party/sqlite/sqlite3.c ] || "$CC" "$TARGET" -c -O2 -fPIC -DSQLITE_THREADSAFE=1 -DSQLITE_TEMP_STORE=3 -DSQLITE_OMIT_LOAD_EXTENSION=1 -DHAVE_USLEEP=1 src/third_party/sqlite/sqlite3.c -o build/sqlite3_apk.o
# KEEP_SPLASH=1 bakes LOADER_NO_VIDEO_SKIP=1 into the APK, so the game plays its own splash; loader.env can still
# turn skipping back on with LOADER_NO_VIDEO_SKIP=0.
CFLAGS=("$TARGET" -std=c++17 -O1 -g1 -fno-omit-frame-pointer -fPIC -fvisibility=hidden -DLOADER_LIBRARY -I"$GLUE" "${INCLUDES[@]}")
[ -n "${KEEP_SPLASH:-}" ] && CFLAGS+=(-DXNUROID_KEEP_SPLASH)
ASFLAGS=("$TARGET" -fPIC "${INCLUDES[@]}")
SRCS+=(src/platform/android_app.cpp)
compile_sources apk
"$CXX" "$TARGET" -shared "${OBJS[@]}" build/native_app_glue.o build/pvrtc_apk.o build/sqlite3_apk.o \
    -u ANativeActivity_onCreate -static-libstdc++ -landroid -llog -lEGL -lGLESv3 -lz -laaudio -ldl -ljnigraphics \
    -o "$OUT/lib/arm64-v8a/libxnuroid.so"

# The app's linker namespace cannot load /system/lib64/libc++.so; ship the phone's own copy under another name.
# Pulled again when a different phone (build fingerprint) is connected; kept when none is.
FINGERPRINT=$("$ADB" shell getprop ro.build.fingerprint 2>/dev/null | tr -d '\r' || true)
if [ ! -f build/libsysc++.so ] || { [ -n "$FINGERPRINT" ] && [ "$FINGERPRINT" != "$(cat build/libsysc++.device 2>/dev/null)" ]; }; then
    # Pulled under another name first: an interrupted pull must not leave a partial file that later builds reuse.
    # An x86_64 emulator keeps the arm64 copy its translator uses in a directory of its own.
    LIBCXX=$("$ADB" shell 'ls /system/lib64/arm64/libc++.so 2>/dev/null || echo /system/lib64/libc++.so' | tr -d '\r')
    "$ADB" pull "$LIBCXX" build/libsysc++.so.part >/dev/null ||
        { rm -f build/libsysc++.so.part; echo "connect the arm64 device once so build/libsysc++.so can be pulled" >&2; exit 1; }
    mv -f build/libsysc++.so.part build/libsysc++.so
    echo "$FINGERPRINT" > build/libsysc++.device
fi
cp build/libsysc++.so "$OUT/lib/arm64-v8a/libsysc++.so"

# The activity (android/java): NativeActivity plus activity results, for the system document picker.
rm -rf build/classes build/dex
mkdir -p build/classes build/dex
"${JAVAC:-javac}" --release 11 -nowarn -classpath "$PLATFORM" -d build/classes android/java/com/xnuroid/HostActivity.java
"$BT/d8.bat" --min-api 31 --lib "$PLATFORM" --output build/dex $(find build/classes -name '*.class')

# Package id, label and launcher icon come from the configured game's Info.plist (tools/game_config.py).
rm -rf build/res build/res.zip build/static_res.zip
PKG=$(python -I tools/apk_branding.py build/res android/AndroidManifest.xml build/AndroidManifest.xml)
# PKG_SUFFIX=.diagnostic installs a build beside the normal one instead of replacing it.
if [ -n "${PKG_SUFFIX:-}" ]; then
    sed -i "s/package=\"$PKG\"/package=\"$PKG$PKG_SUFFIX\"/" build/AndroidManifest.xml
    PKG="$PKG$PKG_SUFFIX"
    echo "package id: $PKG"
fi
"$BT/aapt2.exe" compile --dir build/res -o build/res.zip
"$BT/aapt2.exe" compile --dir android/res -o build/static_res.zip
"$BT/aapt2.exe" link -o build/base.apk --manifest build/AndroidManifest.xml -I "$PLATFORM" \
    --min-sdk-version 31 --target-sdk-version 33 build/res.zip build/static_res.zip
# Native libraries, plus the game bundle as assets/game/<path> with its file list (game.files) and a stamp of
# names, sizes and mtimes (game.stamp) that tells the app when to copy it out again.
python -I - build/base.apk "$OUT" build/dex/classes.dex <<'EOF'
import hashlib, os, sys, zipfile
sys.path.insert(0, "tools")
import game_config
apk, root, dex = sys.argv[1], sys.argv[2], sys.argv[3]
STORED = {".png", ".jpg", ".jpeg", ".mp3", ".m4a", ".aac", ".ogg", ".mp4", ".zip"}
with zipfile.ZipFile(apk, "a", zipfile.ZIP_DEFLATED) as z:
    for d, _, files in os.walk(os.path.join(root, "lib")):
        for f in files:
            p = os.path.join(d, f)
            z.write(p, os.path.relpath(p, root).replace(os.sep, "/"))
    z.write(dex, "classes.dex")
    try:
        bundle = game_config.app_bundle_dir()
    except RuntimeError:
        bundle = None
    if bundle is None or not (bundle / "Info.plist").is_file():
        print("assets: no game bundle configured; the APK carries no game", file=sys.stderr)
        sys.exit(0)
    def pack(kind, source):
        names, h, total = [], hashlib.sha1(), 0
        for d, dirs, files in os.walk(source):
            dirs.sort()
            for f in sorted(files):
                p = os.path.join(d, f)
                rel = os.path.relpath(p, source).replace(os.sep, "/")
                st = os.stat(p)
                h.update(f"{rel}\0{st.st_size}\0{st.st_mtime_ns}\n".encode())
                stored = os.path.splitext(f)[1].lower() in STORED
                z.write(p, f"assets/{kind}/" + rel, zipfile.ZIP_STORED if stored else zipfile.ZIP_DEFLATED)
                names.append(rel)
                total += st.st_size
        stamp = h.hexdigest()[:16]
        z.writestr(f"assets/{kind}.files", "\n".join(names) + "\n")
        z.writestr(f"assets/{kind}.stamp", stamp)
        open(os.path.join(root, f"{kind}.stamp"), "w").write(stamp)
        print(f"assets: {os.path.basename(source)}, {len(names)} files, {total >> 20} MB, stamp {stamp}", file=sys.stderr)
    pack("game", bundle)
    # Apps written in Swift run on Apple's own build of the Swift runtime (tools/fetch_swift_runtime.py).
    if b"/usr/lib/swift/libswiftCore.dylib" in game_config.app_executable_path().read_bytes():
        if os.path.isfile("build/swift_ios/libswiftCore.dylib"):
            pack("swift", "build/swift_ios")
        else:
            print("assets: this app needs the Swift runtime; run tools/fetch_swift_runtime.py", file=sys.stderr)
EOF
"$BT/zipalign.exe" -f -P 16 4 build/base.apk build/aligned.apk
"$BT/apksigner.bat" sign --ks "$(cygpath -m "$HOME/.android/debug.keystore")" --ks-pass pass:android --key-pass pass:android \
    --out build/xnuroid.apk build/aligned.apk
echo "built build/xnuroid.apk"

if [ "${1:-}" = "install" ]; then
    "$ADB" install -r build/xnuroid.apk
    # Without a bundled game, fall back to the shell-run layout already on the device (the app cannot read files adb
    # writes into its dirs, so stream them in as the app user).
    if [ ! -f "$OUT/game.stamp" ] && ! "$ADB" shell "run-as $PKG test -f files/game/Info.plist"; then
        "$ADB" shell "cd /data/local/tmp/game && tar -chf - . | run-as $PKG sh -c 'mkdir -p files/game && tar -C files/game -xf -'" || true
    fi
    "$ADB" shell "rm -f /sdcard/Android/data/$PKG/files/exit.txt; am start -S -n $PKG/com.xnuroid.HostActivity"
fi
