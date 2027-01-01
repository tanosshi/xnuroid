# xnuroid

xnuroid runs iOS apps whose code is already readable inside a normal Android arm64 process. arm64 images are mapped,
rebound, and executed natively; 32-bit armv7 images run under a built-in interpreter. Calls into Darwin libc, dyld,
Mach, pthread, Foundation, UIKit, Metal, OpenGL ES, SceneKit, and audio are handled by assembly trampolines, shims,
fake objects, or translation layers.

The loader picks one of three paths from the executable:

| Path | Used for | Frameworks |
| :--- | :--- | :--- |
| Engine mode | arm64 Unity IL2CPP games | Stateful fakes in `src/objc`, Metal on OpenGL ES 3.2 |
| App mode | arm64 Objective-C and Swift UIKit apps | Native implementations in `src/app`, Apple's Swift runtime |
| armv7 | 32-bit apps | ARM and Thumb-2 interpreter bridged to the app-mode frameworks |

This is **not a general-purpose iOS emulator**. It supports the APIs that the titles below exercise, and other apps are
likely to hit something missing. The Android app is the playable host; the command-line build is the diagnostic host.
Status below comes from recorded runs, the commit history, and the code.

## Status

### Apps

| Title | Type | Recorded result | Host |
| :--- | :--- | :--- | :--- |
| Calculator 3.24 (`com.andyworks.calculator`) | arm64, Swift, SceneKit | Works | APK, emulator |
| Calculator (iOS 9.3) | armv7, interpreted | Works; 8×6, AC, and 8÷0 checked with real taps. Stays upright when the device turns, so there is no scientific layout | APK, emulator |
| GLview 6.4.99 (`com.realtechvr.glview`) | arm64 | OpenGL ES 3.0 and ES 1.1 scenes render; follows device rotation | APK, emulator |
| Calculator (iOS 14.6) | arm64, Swift 5 | Works, including live rotation between the portrait and scientific keypads; arithmetic and a square root checked with real taps, trigonometry, logarithms, memory, and factorial in the command-line loader. The Copy/Paste menu is not drawn | APK, emulator |

After the latest loader changes, the Calculator 3.24 APK was only checked to launch and draw its keypad, the GLview APK
only on its first screen and while rotating, and the iOS 9.3 Calculator only in the command-line loader.

### Games

Super Leap Day is reported working by the maintainer. None of these were retested for this update.

| Title | Type | Recorded result |
| :--- | :--- | :--- |
| The original Unity IL2CPP development title | arm64, engine mode | Loading screen, title screen, and gameplay on a physical device |
| Super Leap Day 1.7.2 | arm64, Unity 2020.3, engine mode | Works, except networking |
| Pocket God | arm64, Objective-C, OpenGL ES 1.1 | Runs |
| JellyCar Worlds 2.2.0 | arm64, Unity 2021.3, engine mode | **Partial.** A tutorial level was reached and driven with touch on the emulator, but results were intermittent. The last recorded run crashed during boot |
| PPSSPP | arm64, app mode | **Partial.** Boots with the OpenGL backend and has received audio fixes; no game compatibility is recorded |
| Infinity Blade III | arm64, app mode | **Partial.** Starts its intro movie; intermittent heap corruption shortly after startup is a known issue |

### Components

| Area | State | Evidence |
| :--- | :--- | :--- |
| Mach-O load | VERIFIED | arm64 and armv7 images, fat binaries, classic dyld info, and chained fixups. |
| IL2CPP boot and managed invoke | VERIFIED | `_il2cpp_init` returns 1; `Math.Max(7, 42)` through `il2cpp_runtime_invoke` returns 42. |
| Unity engine startup | VERIFIED | `LOADER_ENGINE=8` launches `UnityAppController` and ticks the main run loop. |
| Swift apps | VERIFIED | Run on Apple's iOS Swift runtime, mapped next to the guest image. SwiftUI is not provided. |
| armv7 interpreter | VERIFIED | Runs the iOS 9.3 Calculator from an installed APK. The instruction fuzz suite has not been rerun since the latest changes. |
| UIKit | PARTIAL | Controls, bars, tables, scrolling, Auto Layout, animations, text layout, and compiled nibs, as far as the tested apps use them. |
| Rendering | VERIFIED | Metal is emulated on OpenGL ES 3.2; guest OpenGL ES and SceneKit content render through GLES. |
| Input | VERIFIED | NativeActivity touch events become `UITouch` events; scripted taps are supported. |
| Audio | VERIFIED | AudioUnit, AUGraph, and OpenAL output is played through AAudio. |
| Haptics | VERIFIED | UIKit feedback generators drive the Android vibrator through JNI. |
| Managed exceptions | PARTIAL | Compact-unwind FDE synthesis and culture-free throw tests exist. |
| General iOS support | TODO | Only the titles above are recorded. |

- **VERIFIED** means observed in a real run or recorded in the project's commit history.
- **PARTIAL** means some of it works, with known gaps.
- **TODO** means not implemented.

## How it works

**Loading.** The loader takes the arm64 slice of a thin or fat Mach-O, maps its segments, applies rebases and binds
(classic dyld info or chained fixups), and executes `__mod_init_func`. The image and the generated trampoline pool live
in one combined reservation so that branch instructions and TLS veneers
stay within +/-128 MB.

**Calls and ABI.** Each import gets a trampoline that loads a `TrampolineEntry*` into `x17` and the
target into `x16`, leaving `x0`-`x7` intact for the shim. Shims cover Darwin/bionic differences:
variadic arguments, 192-byte `jmp_buf`, `stat`/`dirent` layouts, `open`/`fcntl`/`ioctl` flags,
`qsort_r` argument order, pthread attributes, Darwin TSD, dyld, Mach, and GCD calls.

**Engine mode.** In engine mode the guest’s own Objective-C classes and categories are
registered, so messages reach real method implementations. Foundation and UIKit are stateful fakes:
views keep frames and layers, windows keep root controllers, `CAMetalLayer` hands out drawables,
`CADisplayLink` fires, containers store objects, and the main run loop delivers timers, queued
`dispatch_async` blocks, and touches. Blocks and `__block` variables are copied to the heap.

**App mode.** An executable with `LC_MAIN` that imports `UIApplicationMain` runs through `src/app`, which implements the
Objective-C runtime, Foundation, UIKit, QuartzCore, CoreGraphics, text layout, OpenGL ES, OpenAL, SceneKit, and media
playback. SceneKit archives are loaded, animated, and rendered with GLES.

**Swift.** arm64 Swift apps run on Apple's own build of the Swift runtime. The loader supplies the Foundation, Combine,
and coding entry points they expect. SwiftUI is not provided, so screens built with it stay empty.

**32-bit apps.** Current phones may have no 32-bit userland, so armv7 code is interpreted inside the arm64 process. Guest
memory is placed below 4 GB so that 32-bit pointers are valid host addresses, and messages and C calls are marshalled to
the same app-mode frameworks. See [armv7 support](docs/armv7-support.md).

**Graphics.** Metal objects are emulated on GLES 3.2: devices, queues, buffers, textures, samplers,
depth-stencil states, render pipelines, encoders, and render passes. Runtime-compiled MSL is
translated to GLSL ES 3.20. ASTC, ETC2, and PVRTC textures are supported; PVRTC decodes on the GPU
with a compute shader and falls back to multithreaded CPU decoding. Presenting a drawable blits it to
the NativeActivity window.

**Audio and haptics.** AudioUnit output is routed to AAudio. If no device is available, or
`LOADER_AUDIO=0` is set, a timed thread drives the callback and discards samples. UIKit impact,
notification, and selection feedback generators call the Android vibrator.

**Unwinding.** The guest relies mostly on compact unwind. The loader parses `__unwind_info`,
synthesizes DWARF FDEs, and registers them with bionic’s LLVM libunwind. Each function gets one
coarse CFI row; the guest’s own `__eh_frame` FDEs are registered in place. Registration can cover
every function or only offsets listed in a file.

## Requirements

- Windows with Git Bash/MSYS (the build scripts use `cygpath`) and a working `adb`
- **Python 3.10+** (required for the helper GUI, APK branding, and tools)
- Android NDK `28.2.13676358`
- Android SDK build-tools `36.1.0` (or newer; scripts will fallback to the newest installed version) and platform `android-36`
- An arm64 Android device, API 31 or newer, or an emulator image that can run arm64 apps
- An IPA whose code is already readable (xnuroid never removes platform protection)
- For arm64 Swift apps, Apple's Swift runtime: run `python tools/fetch_swift_runtime.py` once before building the APK

The build scripts default the SDK location to `%LOCALAPPDATA%\Android\Sdk`
(overridable with `ANDROID_SDK`). Edit the version variables if your SDK differs.

### Pointing the analysis scripts at your IPA

The scripts in `tools/` read the guest bundle location from
`game_config.py`, which ships empty. Extract your IPA and create a
local, git-ignored `game_config_local.py` beside it:

```python
GAME_ROOT = "path/to/extracted-ipa"   # folder that contains Payload/
APP_NAME = "YourApp"                  # YourApp.app lives inside Payload/
```

You can also set the `LOADER_GAME_DIR` and `LOADER_APP_NAME` environment
variables instead. `run_phases.ps1` accepts the same folder through `-GameDir`.

## Helper app

`xnuroid-helper.exe` (attached to each tagged release) or `python gui/xnuroid_gui.py` does the whole Android app flow
without a terminal. Put the exe in the repository folder and open it, or drop an `.ipa` onto it.

- Checks Git Bash, Python, the Android SDK parts, a JDK, and the debug signing key, and fixes what it can (SDK packages
  through `sdkmanager`, the debug keystore through `keytool`).
- Watches for a USB-debugging phone and reports unauthorized, non-arm64, or pre-Android 12 devices.
- Takes an `.ipa`, an unpacked folder, a `Payload` folder, or a `.app`. IPAs are unpacked into `games/`. It reads the
  `cryptid` of every `LC_ENCRYPTION_INFO(_64)` command in the main executable and the bundled frameworks, and refuses
  copies whose code the platform still protects.
- Expects arm64 code and flags armv7-only apps as unable to run. For those, choose `Use it anyway` or build from the
  terminal.
- Writes `tools/game_config_local.py`, runs `./build_apk.sh install`, and reads `err.txt` / `out.txt` from the phone if
  the game closes right after launch. The last build log is kept in `build/helper_last_build.log`.

## Build

### Build the command-line loader

```bash
./build_cli.sh
```

This produces `xnuroid_loader` in the repository root. It links EGL, GLESv3, zlib, AAudio, android, jnigraphics, and dl.

For the Android app host (build and run), see the [Android app host](docs/android-app.md) document.

> **Note:** `CMakeLists.txt` is stale. It builds only the host-side `macho-inspect` tool from
> `src/host/main.cpp` and `src/host/chained_fixups.cpp`; it does not build either loader. Use the shell scripts.

## Running

### 1. Playable APK Host (Recommended)

The standard way to run an app or game on your device is through the Android APK, which automatically packages your app bundle into `assets/game/`. 

You can run this entirely through the **Helper app** (see above), or from the terminal:
```bash
./build_apk.sh install
```
There is no need to manually push bundle files via `adb` when using the APK host.

### 2. Command-line loader (Diagnostic)

If you are running the diagnostic CLI (`xnuroid_loader`) instead of the APK, you must manually stage the loader and the bundle on the device:

```bash
adb push xnuroid_loader /data/local/tmp/
adb push <app>/UnityFramework /data/local/tmp/game/
adb push <app>/Info.plist /data/local/tmp/game/
adb push <app>/Data /data/local/tmp/game/Data
adb shell chmod 755 /data/local/tmp/xnuroid_loader
adb shell /data/local/tmp/xnuroid_loader
```

The commands above stage a Unity game. For any other app, push the whole contents of its `.app` folder to
`/data/local/tmp/game/`; the loader reads the executable name from `Info.plist`. Swift apps also need
`build/swift_ios` pushed to `/data/local/tmp/swiftrt_ios` (or the directory named by `LOADER_SWIFT_IOS_DIR`).

Override the bundle root with `LOADER_GAME_DIR`. The default writable container is
`/data/local/tmp/sandbox`; override it with `LOADER_SANDBOX_DIR`.

### 3. Desktop Harness
For desktop-side Mach-O testing, use `tools/macho_runner.py`. This is a Unicorn-based desktop harness for the Mach-O, which powers scripts like `test_unity.py` and `headless_il2cpp.py`.

### Launch stages

These stages apply to Unity games. Without `LOADER_ENGINE`, the diagnostic path runs these stages:

1. Register the IL2CPP log callback.
2. Set the data directory.
3. Call `_il2cpp_init`.
4. Enumerate assemblies and classes.
5. Call `il2cpp_string_new`.
6. Invoke a managed method.
7. Optionally run exception tests with `LOADER_EXCEPTION_TEST=1` or `LOADER_EXCEPTION_TEST=parse`.

With `LOADER_ENGINE` set, the headless sequence is skipped and the engine path runs instead.
`LOADER_ENGINE=8` performs the full `UIApplicationMain`-style launch and enters the run loop.

## Built with AI
Note on development: This project is a proof of concept generated using autonomous AI coding agents driven by adb logcat traces, disassembly, and automated hardware testing. All shader translations, mock apis, and system patches were written through agentic prompts and automated execution loops. If you spot weird inline comments, AI patterns, or unusual code structure, that is why. Everything was generated through automated loops and steered by me.

## Environment variables

See the [environment variables](docs/environment-variables.md) reference.

## Rendering

The Metal-to-GLES renderer is mapped in [graphics-pipeline.md](docs/graphics-pipeline.md): object model,
per-frame call flow, function anchors, shader-translation rules and the measured invariants. The
[rendering investigation](docs/rendering-investigation.md) log holds the per-title measurements, the
diagnostic procedures (frame dumps, SOLID/coverage proofs, draw censuses) and the open questions.

## Test harness
run_matrix.txt defines device runs as name|environment. The current entries are the default run
and an engine-7/FDE run.
run_phases.ps1 builds, deploys, runs the matrix, and writes device_logs\<timestamp>\SUMMARY.txt.

> **Warning:** Its compile command predates the current source list and only targets `android_loader.cpp`, `apple_string.cpp`, and `trampolines.s`. Prefer building with `build_cli.sh`, then run:

```powershell
powershell -ExecutionPolicy Bypass -File run_phases.ps1 -SkipBuild
```

`-Push` uploads logs to a `device-logs` branch using a throwaway clone. `watch_runner.ps1` polls
`main`, fast-forwards on new commits, and runs the same quick matrix.

## Known limitations
- Few titles. The results above are not evidence of general iOS, UIKit, or Unity compatibility, and several have not been
retested since the latest loader changes.
- Partial Metal. The MSL-to-GLSL translator and Metal object model cover the paths the tested titles use. Unsupported
shader features or pipeline state can fail or render incorrectly.
- Partial frameworks. Foundation, UIKit, QuartzCore, AVFoundation, CoreFoundation, and SceneKit exist only to the extent
the tested titles exercise them. Unknown selectors may return nil or an inert object.
- No SwiftUI. Screens an app builds with it stay empty.
- Interpreted armv7. 32-bit apps run slower than native code.
- Approximate unwinding. Synthesized FDEs use one CFI row per function, which is sufficient for call-site unwinding but
not a full replacement for compact unwind. Managed exceptions remain PARTIAL.
- Unresolved imports remain. Engine and app mode answer an unresolved function with 0, which can hide a missing feature;
the headless diagnostic path aborts instead. Outside app mode, unresolved data imports read from poison pages.
- No platform decryption. xnuroid never removes protection; the executable must already be readable.
- No arm64e or pointer authentication support. Tested guests are arm64 and armv7.
- `tools/ipa_preflight.py` predates Swift and armv7 support and still reports those apps as unable to boot.
- The CLI path is diagnostic. The playable experience is the APK host.
