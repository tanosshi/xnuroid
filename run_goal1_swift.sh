#!/bin/bash
# Goal 1 (iOS 8 Calculator.app.ipa) device setup: push the app, its bundled era-matched armv7 Swift
# runtime (Frameworks/*.dylib from the IPA), and run it with the side-image hooks bound.
# Usage: bash run_goal1_swift.sh          (run after build_cli.sh; needs adb with emulator-5554 up)
set -euo pipefail
cd "$(dirname "$0")"
DEV=emulator-5554
APP=build/g1/Payload/Calculator.app
BIN=/data/local/tmp/calc8
RT=$BIN/Frameworks

if [ ! -f "$APP/Calculator" ]; then
  mkdir -p build/g1 && (cd build/g1 && unzip -oq ../../Calculator.app.ipa)
fi

adb -s $DEV shell mkdir -p $RT
# the app binary and its Info.plist/lproj resources
adb -s $DEV push "$APP/Calculator" $BIN/Calculator
adb -s $DEV push "$APP/Info.plist" $BIN/Info.plist 2>/dev/null || true
for d in "$APP"/*.lproj; do
  [ -d "$d" ] || continue
  name=$(basename "$d")
  adb -s $DEV shell mkdir -p "$BIN/$name"
  for f in "$d"/*; do adb -s $DEV push "$f" "$BIN/$name/$(basename "$f")"; done
done
# the bundled iOS 8 Swift runtime dylibs — these satisfy the 512 undefined imports natively
for f in "$APP"/Frameworks/*.dylib; do adb -s $DEV push "$f" "$RT/$(basename "$f")"; done
adb -s $DEV push xnuroid_loader /data/local/tmp/xnuroid_loader
adb -s $DEV shell chmod 755 /data/local/tmp/xnuroid_loader $BIN/Calculator

adb -s $DEV shell "cd /data/local/tmp/calc8 && \
  LOADER_GAME_DIR=/data/local/tmp/calc8 \
  LOADER_ARMV7_SWIFTCORE=$RT/libswiftCore.dylib \
  LOADER_ARMV7_DYLIBS=$RT/libswiftDarwin.dylib:$RT/libswiftDispatch.dylib:$RT/libswiftObjectiveC.dylib:$RT/libswiftFoundation.dylib:$RT/libswiftCoreGraphics.dylib:$RT/libswiftCoreAudio.dylib:$RT/libswiftCoreImage.dylib:$RT/libswiftSecurity.dylib:$RT/libswiftUIKit.dylib \
  timeout 240 ./xnuroid_loader ./Calculator" > run_goal1.out 2> run_goal1.err
echo "exit=$? (see run_goal1.out / run_goal1.err)"
tail -5 run_goal1.err
