# Android app host

The Android app is the playable host. It runs the same loader as a `NativeActivity` behind
`libxnuroid.so`, so the guest image executes inside a normal app process rather than from an
`adb shell`. Unity games, Objective-C and Swift UIKit apps, and 32-bit armv7 apps all use this host; see the
[README](../README.md#status) for the titles with recorded results.

## Build

```bash
./build_apk.sh
./build_apk.sh install
```

The first command builds `build/xnuroid.apk`. The `install` command builds, installs, and launches the app.
For Unity games, the loader by default follows the build's scene order past a splash scene whose video never prepares, so the game
starts at its main menu. `KEEP_SPLASH=1 ./build_apk.sh` keeps that splash instead, and the helper has the same
`Skip the launch video` tick box; the built APK then carries `LOADER_NO_VIDEO_SKIP=1` as its default.

The game bundle configured in `tools/game_config.py` is packaged into the APK as `assets/game/`, so the APK is
self-contained. Install it on an arm64 device, or on an emulator image that can run arm64 apps, with Android 12
(API 31) or newer. The bundled `libsysc++.so` comes from the device connected at build time, so rebuild with the
target device connected if it runs a different Android build. The build also writes `assets/game.files` (the file list)
and `assets/game.stamp` (a hash of the bundle's file names, sizes, and modification times). On first launch, and
whenever the stamp changes, the app copies the bundle to `<internalDataPath>/game/` before the loader starts,
because the guest opens its bundle with ordinary file calls. Updating the IPA and rebuilding therefore refreshes
the game on the next launch.

The APK package is `com.xnuroid.<name>`, the native library is `libxnuroid.so`, and the
activity is `com.xnuroid.HostActivity` (a `NativeActivity` subclass in `android/java` that adds the system document picker and plays AVPlayer/AVAudioPlayer media through `MediaPlayer`, with video in an overlay view). The install script pulls the device's
`/system/lib64/libc++.so` and ships it as `libsysc++.so`, because an app linker namespace cannot
open the system C++ library directly.

The package id, launcher label, and icon come from the game bundle configured in
`tools/game_config.py`. `tools/apk_branding.py` reads `CFBundleDisplayName` (or `CFBundleName`)
from its `Info.plist` as the label, derives `<name>` from `CFBundleName` (lowercase letters,
digits, and underscores), takes the largest loose `AppIcon` PNG listed under `CFBundleIcons`,
converts Apple's CgBI PNG format to a standard PNG, and wraps it in an adaptive icon. Without a configured bundle the label
is `xnuroid`, the package is `com.xnuroid.loader`, and the system default icon is used. Changing
games therefore installs a separate app instead of replacing the previous one.

## Display

The activity draws edge to edge, including under the camera cutout, and hides the status and
navigation bars until the user swipes from the screen edge. In engine mode the guest screen is 360 points wide at
scale 3, and its height follows the window's aspect ratio when the engine starts. The host reports
the system bars, the display cutout, and the mandatory gesture areas to the game as
`safeAreaInsets`. Unity's `Screen.safeArea` then keeps the HUD clear of those areas, as it would on an
iPhone with a notch.

In app mode and for armv7 apps, the guest screen size follows the device's aspect ratio and the app's minimum iOS
version. `LOADER_APP_SCREEN`, `LOADER_APP_ORIENTATION`, and `LOADER_APP_IDIOM` override it.

An app-mode app whose Info.plist lists both portrait and landscape is laid out again when the device turns. An app that
refuses the new orientation, and every armv7 app, stays upright and is fitted into the new surface.

## Running

arm64 apps written in Swift need Apple's build of the Swift runtime. `python tools/fetch_swift_runtime.py` takes it from the
toolchain swift.org publishes and stores it in `build/swift_ios`; the APK carries it whenever the configured app links
`/usr/lib/swift/libswiftCore.dylib`. For the command-line loader, push that directory to `/data/local/tmp/swiftrt_ios`
(or name it with `LOADER_SWIFT_IOS_DIR`). SwiftUI itself is not provided: screens an app builds with it stay empty.

armv7 Swift apps do not use that runtime. They run the 32-bit Swift libraries in their own `Frameworks` folder, which the
loader finds by itself.

On first launch the app asks once for all-files access, so that the guest's Documents folder can be kept in shared storage
under `xnuroid/<app name>`. If you decline, documents stay in the app's private storage. `LOADER_SHARED_DOCUMENTS=0`
skips the request.

`./build_apk.sh install` installs the APK and starts the activity. If no game bundle is configured, the APK
carries no game; the script then copies `/data/local/tmp/game` into the app's internal files directory with
`run-as` if the app has no game yet.

The app uses this layout:

| Path | Contents |
| --- | --- |
| `<internalDataPath>/game/` | The app bundle (`UnityFramework` or the app executable, `Info.plist`, resources), copied from the APK |
| `<internalDataPath>/game.stamp` | Stamp of the bundle last copied out of the APK |
| `<internalDataPath>/swift/` | Apple's Swift runtime, copied from the APK when the app needs it |
| `<internalDataPath>/sandbox/` | Guest-visible `Documents`, `Library`, and `Caches` tree |
| `<externalDataPath>/loader.env` | Optional `KEY=VALUE` environment overrides |
| `<externalDataPath>/out.txt`, `err.txt` | Loader standard output and error |
| `<externalDataPath>/exit.txt` | `EXIT=<code>` after the loader thread returns |

Pull logs with (replace `<name>` with the package suffix printed by the build):

```bash
adb pull /sdcard/Android/data/com.xnuroid.<name>/files/out.txt
adb pull /sdcard/Android/data/com.xnuroid.<name>/files/err.txt
```

Example `loader.env`:

```dotenv
LOADER_FRAMES=300
LOADER_FRAME_DIR=/sdcard/Android/data/com.xnuroid.<name>/files/frames
LOADER_GL_TRACE=1
```

The app sets `LOADER_ENGINE=8`, `LOADER_FDE=all`, and a very large `LOADER_FRAMES` before reading
`loader.env`, so values in that file override those defaults. See
[environment variables](environment-variables.md) for the full list.
