# Environment variables

See [`graphics-pipeline.md`](graphics-pipeline.md) for how the GL switches map onto render passes and
[`rendering-investigation.md`](rendering-investigation.md) for the procedures that use them.

The loader reads all of its runtime switches from the environment. Set them in the shell for the
command-line loader, or in `loader.env` on the device for the [Android app](android-app.md).

Most users need none of them. Unless a description gives a value, setting a variable to `1` turns it on; many switches
only test whether the variable exists, so leave it unset to turn it off. Tables: [general and engine mode](#general-and-engine-mode),
[app mode](#app-mode), [app-mode diagnostics](#app-mode-diagnostics), [engine-mode workarounds](#engine-mode-workarounds),
[engine-mode and loader diagnostics](#engine-mode-and-loader-diagnostics), [Swift runtime](#swift-runtime),
[armv7](#armv7), [armv7 diagnostics](#armv7-diagnostics).

## General and engine mode

| Variable | Meaning |
| --- | --- |
| `LOADER_GAME_DIR` | App bundle root. Default /data/local/tmp/game. |
| `LOADER_TMP_DIR` | Temporary directory used by shims. |
| `LOADER_SANDBOX_DIR` | Guest container root. Default /data/local/tmp/sandbox. |
| `LOADER_LIBCXX` | Path to the Android libc++ used for the guest’s std::__1 ABI. |
| `LOADER_ENGINE` | Enable engine mode. 1 no-graphics init, 2 startup helper first, 5 Unity runtime warmup, 6 graphics init, 7 first scene, 8 full app launch and run loop. Any value also enables nil-object behavior and GLES unless disabled. |
| `LOADER_FRAMES` | Run-loop ticks for engine 8. CLI default 300; the APK sets a very large value. |
| `LOADER_ENGINE_ARGS` | Extra engine command-line switches, space- or comma-separated. |
| `LOADER_NO_VIDEO_SKIP` | Any value except `0` disables the splash-video completion fallback and leaves a splash that waits on a `VideoPlayer` alone. By default the loader delivers the scene's `OnVideoCompleted` callback or, failing that, loads the next scene in build order. `KEEP_SPLASH=1 ./build_apk.sh` builds an APK with this set to `1`. |
| `LOADER_ENGINE_SKIP_1B304` | Skip the engine registration step at image+0x1b304. |
| `LOADER_NO_OBJC_RT` | Do not register the guest Objective-C runtime. |
| `LOADER_OBJC_NIL` | Enable nil-object behavior without entering engine mode. |
| `LOADER_PEEK` | Comma-separated hex image offsets to print at startup. |
| `LOADER_FDE` | Any non-empty value registers FDEs for all guest functions; all is conventional. |
| `LOADER_FDE_ONLY` | File containing 0x... image offsets; register only containing functions. |
| `LOADER_FDE_DUMP` | Log every registered FDE. |
| `LOADER_EXCEPTION_TEST` | 1 runs culture-free throw tests; parse runs the Int32.Parse("abc") test. Also enables unwind tracing. |
| `LOADER_TRACE_UNWIND` | Log calls to C++ exception/unwind imports. |
| `LOADER_EXCEPTION_BENCH` | With exception test 1, run 100 timed throw/catch round trips. |
| `LOADER_GLES` | 0 disables the GLES renderer even in engine mode. |
| `LOADER_MSL_TEST` | Translate every <dir>/*.metal to GLSL, compile it, print a report, and exit. |
| `LOADER_DUMP_MSL` | Write runtime MSL sources as <dir>/<n>.metal. |
| `LOADER_FRAME_DIR` | Save presented frames as PNG files in this directory. |
| `LOADER_FRAME_EVERY` | Save every Nth frame. Default 60. |
| `LOADER_GL_TRACE` | Log render passes and draws for the first N presented frames. |
| `LOADER_GL_TRACE_AT` | Log one specific presented frame. |
| `LOADER_GL_TRACE_TRIGGER` | File path checked every 5 frames. When it appears, the next frame is traced and the file is removed. An `x,y` line in the file sets the probe pixel. With `LOADER_FRAME_DIR`, the traced frame, the first texture of each draw, and each program's GLSL (`prog_<id>.glsl`) are saved. |
| `LOADER_GL_TRACE_PROBE` | `x,y` render-target pixel (Metal coordinates) printed after each traced draw. |
| `LOADER_GL_SKIP_DRAW` | Drop the Nth draw of each pass (debug). |
| `LOADER_GL_NO_DEPTH` | Debug: disable the depth test for every draw. |
| `LOADER_GL_NO_STENCIL` | Debug: disable the stencil test for every draw. |
| `LOADER_GL_SOLID` | Force a solid magenta fragment colour in every translated fragment shader (rewrites the vec4 output at the end of main). Proves draw coverage independently of the guest's state. |
| `LOADER_GL_SOLID_VS` | Force `gl_Position` from `gl_VertexID` so every draw covers the whole target (geometry debug). |
| `LOADER_DRAW_DUMP` | Read the pass's framebuffer back immediately after a full-size draw and write `frames/dbg_after_draw.png` (first 3 draws). |
| `LOADER_DEBUG_CLEAR` | Paint full-size colour clears magenta, so a frame that stays black shows whether any pass cleared colour at all. |
| `LOADER_DEBUG_CLEAR_DUMP` | Read the framebuffer back right after the pass clears and write `frames/dbg_after_clear.png` (first 2 passes). |
| `LOADER_DRAW_STATS` | Print draws per presented frame every 60 frames. |
| `LOADER_ENGINE_STRICT_UNRESOLVED` | Make engine mode abort on an unresolved function import instead of answering nil. |
| `LOADER_ENGINE_LEGACY_OFFSETS` | Use the legacy hand-replayed ObjC bootstrap offsets instead of the framework's own entry points. |
| `LOADER_LOG_PVRTC` | Log PVRTC decode timing. |
| `LOADER_TEX_PROFILE` | Texture profiler. Logs `[TEXPROF]` texture creation, a per-second summary, and anomalies: textures sampled with no upload or render, missing or wrong-target bindings, render feedback, draws whose texture swaps between a real texture and a tiny single-colour placeholder (Unity default textures), textures destroyed within 120 frames, re-uploads, dropped or unimplemented blits, zero-filled uniform blocks, short vertex buffers, dropped draws and incomplete framebuffers. Also logs each pipeline's vertex attributes and blend state once. With `LOADER_FRAME_DIR`, traces and dumps the frame after each of the first N anomalies. N is the value, default 6. |
| `LOADER_MEM_STATS` | Every 600 frames: live fake objects (top kinds) and GL texture memory (largest textures). Printed from the frame-dump point, so it needs `LOADER_FRAME_DIR` and `LOADER_FRAME_EVERY` to divide 600 for output. |
| `LOADER_REPOST_NOTES` | Re-deliver Unity's view lifecycle notifications (`kUnityViewWillLayoutSubviews` and friends) every 120 frames, to test whether the engine's display manager read the surface size before its observers existed. |
| `LOADER_SELECTOR_COUNTS` | At each frame dump, the 14 most-called Objective-C selectors since the previous dump (`[SEL] count name`). Shows where a title's per-frame host calls go; the totals are dominated by Metal render-pass descriptor construction. |
| `LOADER_PC_SAMPLES` | Sample count for `LOADER_PC_PROFILE` (default 4000). The sampler waits a jittered 0.5x-1.5x of the interval so it does not lock onto one phase of a repeating frame. |
| `LOADER_PASS_TRACE` | One compact block per render pass (first 12 passes): pipeline sets with vs/fs names, bound buffers/textures with handles and GL ids, viewport/scissor, depth-stencil state, every draw entry point with counts, and every draw rejected before rasterising with the code's reason. |
| `LOADER_PASS_TEX_DUMP=<frame>` | At that frame, dump the texture sampled by the 1080x2340 no-depth pass and print its colour histogram (`[PASSTEX]`, PNG into `LOADER_FRAME_DIR`). |
| `LOADER_UI_AUDIT` | Print the host surface state at startup, frame 300 and frame 600: application state, key window, root view controller and view geometry, every view owning a `CAMetalLayer`, that layer's bounds/drawableSize/contentsScale/pixelFormat, screen metrics, orientation, and a list of zero or inconsistent values. |
| `LOADER_FAKE_LIFE` | Track freed fake objects and log `[DEAD]` when a message reaches one; adds creating selectors to `LOADER_MEM_STATS`. Never reuses freed handles. |
| `LOADER_LOG_DEFAULTS` | Log NSUserDefaults (PlayerPrefs) saves to <sandbox>/Library/Preferences. |
| `LOADER_TOUCH` | Scripted taps: <frame>:<x>,<y>[,<frames held>];... in screen pixels. |
| `LOADER_VIDEO_SKIP_FRAME` | First frame the splash-video fallback may act on. Default 150. |
| `LOADER_STALL_ADVANCE` | 0 disables the startup escape hatch that continues into the next build scene when one scene has been active for `LOADER_STALL_SECONDS` without the player loading anything. Retried at most once per launch. |
| `LOADER_STALL_SECONDS` | Seconds a scene may stay active before the escape hatch fires. Default 15. |
| `LOADER_MANAGED_QUERY` | Comma list of frames at which to print managed state through the guest's exported IL2CPP API: `Time` fields, `SceneManager` scene names and root counts, `FindObjectsOfType` counts, `VideoPlayer` state, and a live object-type histogram. |
| `LOADER_MANAGED_CMD` | `<frame>:scene:<name>` or `<frame>:sceneindex:<n>` — load a scene through the guest's own `SceneManager` (`LOADER_MANAGED_CMD_FRAME` sets the frame when the frame is not given in the value). |
| `LOADER_MANAGED_INSPECT` | `<frame>:<Type>[,<Type>...]` — dump every field of the live instances of those managed types, decoding strings and primitive values. |
| `LOADER_MANAGED_STATIC` | `<frame>:<Type>::<Method>` — call one parameterless static method (e.g. `UnityEngine.Application::get_persistentDataPath`) and print its string result. |
| `LOADER_MANAGED_CALL` | `<frame>:<Type>::<Method>` — invoke one parameterless method on the first live instance of a type. |
| `LOADER_TRACE_HIT` | `<frame>:<Type>::<Method>[,<Type>::<Method>...]` — overwrite the first instruction of each method with `udf #0`. The first execution raises SIGILL, whose dump names the PC, so one run shows whether (and which) of a set of methods is ever reached. Diagnostic only: it stops the process. |
| `LOADER_AUDIO` | 0 disables AAudio and discards rendered samples, so a title runs silently. Worth setting for every test run when the device cannot be muted. |
| `LOADER_AUDIO_WAV` | Record rendered audio to this WAV path. |
| `LOADER_HAPTICS` | 0 disables vibration. |
| `LOADER_LOG_THREADS` | Log thread creation and exit. |
| `LOADER_LOG_BLOCKS` | Log block copies and invocations. |
| `LOADER_WATCHDOG` | Start a watchdog that dumps all thread stacks after N seconds, then exits 124. |
| `LOADER_WATCHDOG_COUNT` | Number of watchdog dumps. Default 1. |
| `LOADER_POISON_STRICT` | Fault on the first access to an unresolved data import instead of logging and continuing. |
| `LOADER_TRACE_DIRECT` | 1 logs the first calls per directly bound symbol, all logs every call, list logs the symbol list. |
| `BISECT_NO_VARIADIC_SHIMS` | Disable variadic shims for A/B comparison. |
| `LOADER_FAKE_HANDLE_SIZE` | Bytes allocated behind each fake object handle. Default 32. |

## App mode

| Variable | Meaning |
| --- | --- |
| `LOADER_APP` | `1` forces app mode, `0` forces it off. Default: on for an executable with `LC_MAIN` that imports UIKit's entry point. |
| `LOADER_APP_EXECUTABLE` | Executable file name inside the bundle, instead of the one the loader finds. |
| `LOADER_ALLOW_UNRESOLVED` | Run an image even when the load-time check finds Swift runtime imports it cannot satisfy. |
| `LOADER_APP_IOS_VERSION` | iOS version reported to the app. Default: the app's `MinimumOSVersion`, and at least 8.4. |
| `LOADER_IOS_VERSION` | Version used to answer compiler-generated availability checks. Default 15.0.0. |
| `LOADER_APP_ORIENTATION` | Orientation at launch: `portrait` forces portrait; any other value forces landscape. |
| `LOADER_APP_TURN` | Comma-separated seconds after launch at which a run without a window turns the screen, for apps that support both orientations. |
| `LOADER_APP_IDIOM` | `pad` presents the device as an iPad (768 x 1024 points). |
| `LOADER_APP_SCREEN` | Guest screen size in points, for example `568x320`. |
| `LOADER_APP_STORYBOARD` | `0` skips loading the main storyboard. |
| `LOADER_APP_OFFLINE_STORE` | `1` answers StoreKit from a local offline store; `own_all` also reports every product as owned. Unset or `0` turns it off. |
| `LOADER_APP_ALERTS` | `keep` leaves alerts and action sheets open instead of answering them automatically. |
| `LOADER_APP_KEEP_SDKS` | Keep bundled crash-reporting, analytics, and ad SDK entry points, which are stubbed by default. |
| `LOADER_APP_NO_PATCHES` | Skip the per-title patches in `src/app/app_patches.cpp`. |
| `LOADER_APP_TILT` | Comma list of `swapxy`, `flipx`, `flipy`, `flipz` to correct the motion sensor axes. |
| `LOADER_APP_TAP` | Scripted touches in guest points: `x,y@seconds` is a tap and `x,y>x2,y2@seconds` a drag. Separate entries with `;`. |
| `LOADER_APP_TURN` | Comma list of seconds after launch at which an app running without a window is rotated. |
| `LOADER_APP_MAX_FRAMES` | Exit after this many OpenGL ES frames. |
| `LOADER_MEDIA` | `0` replaces the host media player with timed playback. |
| `LOADER_SHARED_DOCUMENTS` | `0` keeps the app's Documents folder in private storage and does not ask for all-files access (Android app only). |
| `LOADER_SHARED_STORAGE` | Root under which the app's shared Documents folder is created. The Android app sets it once access is granted. |
| `LOADER_MAIN_QUEUE_TIMEOUT` | Seconds a main-queue job may run before the watchdog interrupts it. Default 2. |
| `LOADER_MAIN_QUEUE_RETRY` | Seconds between retries of a stuck main queue. Default 5; `0` disables retries. |

## App-mode diagnostics

| Variable | Meaning |
| --- | --- |
| `LOADER_APP_TRACE` | Trace categories: any of `av`, `bundle`, `gl`, `glcall`, `init`, `nib`, `note`, `swift`, `touch`, or `all`. |
| `LOADER_APP_FRAME_DIR` | Save OpenGL ES frames in this directory. |
| `LOADER_APP_FRAME_EVERY` | Save every Nth of those frames. Default 60. |
| `LOADER_UI_DUMP` | Write the composed screen to this PPM file. |
| `LOADER_UI_DUMP_FRAMES` | Number of distinct frames to write before stopping. Default 1; `0` keeps the file at the newest frame. |
| `LOADER_UI_TREE` | Log each controller's view and its subview count when it appears. |
| `LOADER_UI_LIFECYCLE` | Log controller appearance callbacks. |
| `LOADER_UI_TRACE` | Log `addSubview:` calls that were skipped. |
| `LOADER_UI_TRACE_TEXT` | Log the first text runs drawn. |
| `LOADER_UI_OVERLAY` | Draw the view-debug overlay over the composed windows. |
| `LOADER_UI_SELFTEST` | Delay composition until the app has built its views, then capture once. |
| `LOADER_UI_CAPTURE_DELAY` | Seconds before that capture. Default 10. |
| `LOADER_FAKE_CALC_UI` | Development aid for Calculator 3.24: install a loader-driven view tree and skip the app's own startup. |
| `LOADER_CG_SELFTEST` | Path for a CoreGraphics test drawing. |
| `LOADER_SCENE_TRACE` | List what every Nth SceneKit frame draws. |
| `LOADER_CAR_TRACE` | Trace the `Assets.car` decoder. |
| `LOADER_TRACE_IMAGE` | Trace image lookups in the asset catalog. |
| `LOADER_TOUCH_LOG` | Log touches delivered to buttons the loader drives. |
| `LOADER_APP_LOG_MOTION` | Log motion samples twice a second. |
| `LOADER_SERVICES_LOG` | Log Game Center access-point requests. |
| `LOADER_APP_NO_FREE` | Never free objects. |
| `LOADER_APP_ZOMBIES` | Keep freed objects as zombies to catch messages sent after release. |
| `LOADER_KEEP_ALIVE` | Recover from faults in guarded guest calls and keep the run loop going. |
| `LOADER_PARK_FAULTY_THREAD` | Park a worker thread that faults instead of ending the process. |
| `LOADER_INST_WIDEN` | Widen guest instance sizes to cover subclass ivars. Known to break JellyCar Worlds. |
| `LOADER_RT_CLASSES` | Log every class registered in the runtime. |
| `LOADER_RT_METHODS` | Log the view-lifecycle methods found on guest classes. |
| `LOADER_TRACE_CLASS` | Log class pointers rejected during lookup. |
| `LOADER_TRACE_MSG` | Log every message send. |
| `LOADER_TRACE_VC` | Log `viewDidLoad` lookups. |
| `LOADER_TRACE_MLIST` | Log method-list entries of view controller classes. |
| `LOADER_TRACE_MORE_CLASSES` | With the `swift` trace category, also list view controller methods. |
| `LOADER_STR_TRACE` | Log string accessors requested through the armv7 bridge. |
| `LOADER_SUPER_TRACE` | Log what `super` sends resolve to. |
| `LOADER_TRACE_DISPATCH` | Log Swift `asyncAfter` calls. |
| `LOADER_TRACE_DQSTATE` | Log main dispatch queue state. |
| `LOADER_TRACE_MAINBLOCK` | Log where a stuck main-queue job is executing. |

## Engine-mode workarounds

| Variable | Meaning |
| --- | --- |
| `LOADER_NO_BOOT_STEP` | Do not drive a boot scene that stays stuck. |
| `LOADER_BOOT_STEP_FRAMES` | Frames a boot scene may stay active before the loader drives it. Default 900. |
| `LOADER_NO_CLOUD_OFF` | Leave the game's iCloud save provider as built instead of turning remote storage off. |
| `LOADER_CLOUD_OFF_FRAME` | First frame at which remote storage is turned off. Default 300. |
| `LOADER_NO_FAKE_SYNC` | Do not mark the iCloud save provider as synchronized. |
| `LOADER_NO_LOCAL_PROVIDER` | Keep the iCloud save provider instead of switching to the local file provider. |
| `LOADER_VIDEO_SKIP_MAX` | Maximum number of video or scene skips per run. Default 12. |
| `LOADER_CPU_COUNT` | CPU count reported to the guest. Unset or `0` reports the real value. |
| `LOADER_NO_SIMD` | Hide SIMD CPU features, so Unity Burst code falls back to managed jobs. |

## Engine-mode and loader diagnostics

| Variable | Meaning |
| --- | --- |
| `LOADER_MANAGED_CMD_FRAME` | Frame at which `LOADER_MANAGED_CMD` runs when its value names none. Default 600. |
| `LOADER_IL2CPP_SYMS` | Symbol file used to name managed methods in backtraces. |
| `LOADER_IL2CPP_MODULES` | Write the IL2CPP code-generation module list to this file. |
| `LOADER_FIELD_DUMP` | Dump the fields of the save-provider classes. |
| `LOADER_SAVE_PROBE` | Frame at which to log what the game's file helper reports for candidate save paths. |
| `LOADER_PC_PROFILE` | Start the sampling profiler with this interval. See `LOADER_PC_SAMPLES`. |
| `LOADER_EXC_LOG` | Log C++ exceptions as the guest throws them. |
| `LOADER_FS_LOG` | Log `stat`, `lstat`, and `access` probes with the remapped path and result. |
| `LOADER_MAP_ASSERT` | Compare mapped segments with the Mach-O file. |
| `LOADER_DATA_PATCH` | `0x<vmaddr>=<value>;...` writes words into the image after mapping. |
| `LOADER_FDE_PERS_LOG` | Log personality-routine calls. |
| `LOADER_FDE_SKIP_DWARF` | Do not register functions that use DWARF unwind data. |
| `LOADER_FDE_SECTION` | Register FDEs as one section, the older method. The unwinder does not consult it; for comparison only. |
| `LOADER_AUDIO_LEVELS` | Log 16-bit output levels every 5 seconds. |
| `LOADER_PRESENT_LOG` | Log the first presents. |
| `LOADER_PRESENT_CTL` | File re-read every 30 frames: `0` default, `1` `glFinish` before presenting, `2` also after the swap, `3`-`8` drawable pool size, `9` band detectors. |
| `LOADER_PASS_TRACE_AT` | Restrict `LOADER_PASS_TRACE` to one frame and dump its render targets to `LOADER_FRAME_DIR`. |
| `LOADER_TEX_DUMP_AT` | Frame at which large textures are dumped to `LOADER_FRAME_DIR`. |
| `LOADER_DICT_LOG` | Log dictionary lookups that find nothing or an empty string. |
| `LOADER_STRING_TRACE` | Log string selectors answered by the fake Foundation. |
| `LOADER_OBJC_MISSING` | Log selectors that inert stand-in objects answer with nil. |
| `LOADER_MEM_LOG` | Record which message created each live fake object. |
| `LOADER_FAKE_NO_FREE` | Never free fake objects. |
| `LOADER_FAKE_GRACE` | Frames a released fake object is kept before it is reclaimed. Default 180. |
| `LOADER_FAKE_ORPHAN_FREE` | Also reclaim extra objects made by factory messages. Can cause a double release. |
| `LOADER_FAKE_ATTACH_KEEP` | Restore the older extra retain on attachment containers, which leaks. |
| `LOADER_BODY_DIV_PROBE` | Title-specific probe for the JellyCar Worlds mesh divisions. |
| `LOADER_BODY_FAN_PROBE` | Title-specific probe for the JellyCar Worlds triangle-fan setup. |

## Swift runtime

| Variable | Meaning |
| --- | --- |
| `LOADER_SWIFT_IOS_DIR` | Directory with Apple's iOS Swift runtime. Default `/data/local/tmp/swiftrt_ios`; the Android app uses the copy in its APK. |
| `LOADER_SWIFT_RUNTIME_DIR` | Directory with the older Android Swift runtime, used only when the iOS runtime is missing. Default `/data/local/tmp/swiftrt`. |
| `LOADER_SWIFT_DEALLOC_OFFSET` | Offset of the runtime's deallocation function, when it cannot be found automatically. |
| `LOADER_DICT_BRIDGE` | `cocoa` or `empty` selects an alternative `NSDictionary` bridge for comparison. |
| `LOADER_SWIFT_META_TRACE` | Log requirements with no matching protocol. |
| `LOADER_TRACE_SWIFT_STR` | Log `NSString` to Swift `String` bridging. |
| `LOADER_TRACE_STRCOMP` | Log string comparisons that could not be decoded. |
| `LOADER_TRACE_APPEND` | Log string appends. |
| `LOADER_TRACE_ARRAY` | Log array destruction. |
| `LOADER_TRACE_DICT` | Log dictionary resizes. |
| `LOADER_TRACE_ASSERT` | Log Swift assertion-failure arguments. |
| `LOADER_TRACE_ISOLATION` | Log actor isolation checks. |
| `LOADER_TRACE_OBJC_RC` | Log value-witness destroys of Objective-C references. |
| `LOADER_TRACE_WT` | Log witness-table lookups. |

## armv7

| Variable | Meaning |
| --- | --- |
| `LOADER_ARMV7_SWIFTCORE` | Path of the 32-bit `libswiftCore.dylib`. Default: the copy in the app's `Frameworks` folder. |
| `LOADER_ARMV7_DYLIBS` | Colon-separated overlay dylibs, dependencies first. Default: the `libswift*.dylib` files in the app's `Frameworks` folder. |
| `LOADER_ARMV7_STEPS` | Instruction budget for the image entry point. Default 2,000,000. |
| `LOADER_ARMV7_STEP_BUDGET` | Instruction budget for one guest call. Default 1,000,000,000. |
| `LOADER_ARMV7_CAREFUL` | Use the instrumented interpreter step instead of the fast loop. Several of the diagnostics below turn this on, so runs with them are slower. |

## armv7 diagnostics

| Variable | Meaning |
| --- | --- |
| `LOADER_ARMV7_TRACE` | Number of initial instructions to print. Default 12. |
| `LOADER_ARMV7_CALLS` | Print every message send and runtime call. |
| `LOADER_ARMV7_CALC_TRACE` | Log private `Calculate.framework` calls. |
| `LOADER_ARMV7_METHOD_TRACE` | Log each guest method call. |
| `LOADER_ARMV7_CALL_TRACE` | Trace Swift protocol-conformance requests. |
| `LOADER_ARMV7_PC_TRACE` | Trace a guest address range, `<lo>-<hi>` in hex. |
| `LOADER_ARMV7_TRACE_PC` | Trace from this hex address through the next 0x200 bytes. |
| `LOADER_ARMV7_AT_PC` | Dump state when this hex address executes. |
| `LOADER_ARMV7_ENTRY` | Report arrivals at this hex address. |
| `LOADER_ARMV7_ENTRY_PC` | Dump the metadata-cache entry state at this hex address. |
| `LOADER_ARMV7_INDIRECT` | Report the indirect call at this hex address. |
| `LOADER_ARMV7_COND_TRACE` | Trace conditional execution in a hex address range. |
| `LOADER_ARMV7_RING` | Print the last 64 control transfers on a trap. |
| `LOADER_ARMV7_BT` | Print probable return addresses from the guest stack on a trap. |
| `LOADER_ARMV7_STACK_TRACE` | Log block pushes and pops. |
| `LOADER_ARMV7_STALL_TRACE` | Show where a call was when its instruction budget ran out. |
| `LOADER_ARMV7_NULL_TRAP` | Stop at a branch into the null page instead of answering nil. |
| `LOADER_ARMV7_SURVEY` | Skip unknown instructions and list them. Results after a skip are meaningless. |
| `LOADER_ARMV7_STUB_SURVEY` | List missing entry points instead of stopping at the first. |
| `LOADER_ARMV7_STUB_LOG` | Log the first import stubs. |
| `LOADER_ARMV7_BIND_TRACE` | Log data-constant binds. |
| `LOADER_ARMV7_CLASSES` | Dump the guest class list. |
| `LOADER_ARMV7_META_DUMP` | Comma list of hex addresses whose metadata words are dumped. |
| `LOADER_ARMV7_DUMP` | Hex address to dump on a trap. |
| `LOADER_ARMV7_GEOM` | Log how rectangle arguments were decoded. |
| `LOADER_ARMV7_EXCL_TRACE` | Log exclusive loads and stores. |
| `LOADER_ARMV7_WATCH` | Watch stores to this hex address. |
| `LOADER_ARMV7_WATCH_VALUE` | Watch stores of this hex value. |
| `LOADER_ARMV7_REAL_GENERIC` | Use the guest runtime's own generic-metadata allocation instead of the loader's hooks. |
| `LOADER_ARMV7_NO_SIDE_CLASSES` | Do not register classes found in the Swift overlays. |
| `LOADER_SWIFT_MODEL_GENERIC` | Restore the older approximate generic-metadata model, for comparison only. |
| `LOADER_IMAGE_STUB_CALLS` | Handle calls through the image's own symbol stubs by name. |
| `LOADER_SWIFT_GLOBAL_TRACE` | Log values around `swift_once` initializers. |
| `LOADER_WATCH_CLASS` | With `LOADER_WATCH_IVAR`, watch a field of instances whose class name contains this text. |
| `LOADER_WATCH_IVAR` | Hex field offset used by `LOADER_WATCH_CLASS`. |
| `LOADER_WATCH_VAL` | Log every store of this hex value with the guest address and host caller. |
| `LOADER_WATCH_RANGE` | Log block transfers that touch a hex range, `<lo>-<hi>`. |
| `LOADER_STORE_PC_LO` | Start of a hex code range whose stores are logged. |
| `LOADER_STORE_PC_HI` | End of that range. |
| `LOADER_STORE_PC2_LO` | Start of a second such range. |
| `LOADER_STORE_PC2_HI` | End of the second range. |
| `LOADER_SP_BOUNDARY` | Log stack-pointer changes across control transfers. |
| `LOADER_VFP_TRACE` | Log VFP and NEON instructions. |
| `LOADER_HOSTREAD` | Log reads outside guest memory. |
| `LOADER_STUB_MAP` | Print the image's symbol-stub map. |
| `LOADER_STUB_NAME_TRACE` | Log stub names before they are handled. |
| `LOADER_CF_STRING_LOG` | Log answers involving CoreFoundation strings. |
| `LOADER_ZBLK` | Log zeroed blocks reserved for data symbols. |
| `LOADER_TRACE_NIL` | Log nil object replies with class, selector, and sender. |
| `LOADER_TRACE_OBJ` | Log the receiver and isa of message sends. |
| `LOADER_TRACE_RECV` | Log every selector sent to this hex address. |
