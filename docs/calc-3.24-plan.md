# Calculator 3.24 on SM-S926B — long-term plan

Status: living document. Update the Status log at the end of every work session; it is the source of truth when a
session starts cold.

## 1. Target (what "fully working" means, measurably)

- **T1** The app process runs 60 s on the device with no abort, no SIGSEGV, no unresolved-symbol trap.
- **T2** A first frame that the app itself draws (not the storyboard background) is visible in the app's window.
- **T3** The calculator UI is visible: keys/display, correct layout, at least one theme.
- **T4** Interaction: a tap on a key changes the display; the app's own arithmetic produces the result.
- **T5** Lifecycle: background/resume, rotation if supported, no crash after 10 minutes of use.

T1 is already met headlessly. T2 is the hard gate: it needs the app's SwiftUI/SceneKit view tree to exist.

## 2. Established facts (do not re-litigate without new evidence)

- The IPA is arm64, Swift, SwiftUI-first: 1127 SwiftUI imports, 721 `libswiftCore`, 506 Foundation, 302 StoreKit,
  112 `libswift_Concurrency`, 60 Combine, 40 CryptoKit, plus SceneKit (20), QuartzCore (12), Metal/AVFoundation.
- The storyboard defines only a navigation controller and an empty `UIView`; no controls exist in any nib.
- The loader has no Swift runtime: Swift imports resolve to no-ops, so no Swift code with runtime dependencies runs.
- Result of that combination: the maximum loader-side render is the storyboard background (white 1080x1920 frame,
  `build/ui_frame.png`).
- Therefore T2+ is a **runtime project**, not a bug-fix project. Any plan that says "patch a few more UIKit shims and
  the calculator appears" is wrong.

## 3. Work tracks

### P0 — Baseline lock (short, first)

- Keep the arm64 build independent of the other agent's in-progress `armv7.cpp`: link `build/armv7_stub.cpp`
  (`build/build_apk_stub.sh`, and the manual CLI link in the session log). Never edit `armv7.cpp`,
  `armv7_bridge.hpp`, `docs/armv7-support.md`, `tools/host*`.
- Keep the invalid-free fix in `dealloc_object`: objects from `low_alloc` (0x50000000..0x6fffffff) must not reach
  `free()`. Without it every arm64 dealloc aborts.
- Add a repeatable harness: push loader, run N seconds with `LOADER_UI_DUMP`, assert exit 137 (timeout, not abort),
  assert frame exists, log hash + painted-pixel count.
- Deliverable: green harness run; white frame reproduced from a clean build.

### P1 — arm64 Swift runtime bring-up (the real engineering)

Goal: the app's own Swift code executes, including `@main`/`App.main` up to the point where SwiftUI is required.

1. **Symbol inventory.** Classify every imported symbol into: Swift runtime ABI (allocation, metadata, retain/release,
   demangling, `swift_once`, protocol conformance, value witnesses, concurrency), Foundation/ObjC bridging, SwiftUI
   framework API, SceneKit/Metal, vendored libs. Produce `build/calc324-symbols.tsv` and counts per class.
2. **Runtime acquisition.** Obtain an arm64 `libswiftCore.dylib` (+ `libswift_Concurrency`, `libswiftFoundation`-family
   as needed) matching a modern iOS. Candidate sources: an arm64 IPSW `dyld_shared_cache` extraction, or a simulator
   runtime image. Verify loadable by our ELF-side loader (Mach-O arm64 dylib mapping, chained fixups, exports trie).
3. **Side-image loading.** Generalize the loader from "one main image" to "main image + framework images", with a
   shared symbol table so the app's binds resolve into the side image. The armv7 agent already prototyped this for
   32-bit `libswiftCore`; port the idea, not the code.
4. **ABI shims.** Implement the runtime entry points the app actually calls, driven by crashes: `swift_allocObject`,
   metadata accessors/caches, `swift_retain/release`, `swift_getTypeByMangledName*`, witness-table lookups,
   `swift_once`, `swift_demangle`, ObjC bridging (`_bridgeToObjectiveC`, `String` bridging).
5. **Class metadata.** Register the app's Swift classes with real metadata (currently parsed for the ObjC side), so
   `class_getName`, `respondsToSelector`, and ObjC message dispatch agree with Swift's view of them.
6. **Verification.** Instrumented runs: global initializers complete; `App.main` entered; the first SwiftUI call
   identified by name. Exit gate **G1**: the app reaches a SwiftUI framework call, and the remaining blocker is
   SwiftUI itself, proven by a symbol-level trace.

### P2 — SwiftUI / SceneKit strategy (decision gate G2)

Three mutually exclusive routes. Choose with evidence from P1, not optimism.

- **A. Real Apple frameworks.** Load Apple's arm64 SwiftUI/UIKit/SceneKit. Dependency closure includes CoreAnimation,
  Metal, Accessibility, text/rendering services, and XPC to system daemons. Expected verdict: not self-contained on
  Android. Gate question: does a minimal SwiftUI view tree render with only frameworks we can host?
- **B. Compatibility layer.** Implement the SwiftUI ABI subset this binary uses (ViewBuilder, View protocol, layout,
  environment, text, shapes) rendering into the loader compositor, plus SceneKit scene loading for the keys.
  This is a multi-month project. Gate question: how many distinct SwiftUI generic instantiations/metadata symbols
  does the binary require? Produce the count before committing.
- **C. Replica.** Rebuild the calculator natively for Android from the app's assets/scenes/behavior. Fast, visually
  faithful, but it is **not the IPA running** and must be labelled that way.

P2 ends with a written verdict per route (evidence, effort, risk) and a chosen route. Route C is never presented as
success for the loader goal.

### P3 — Execution of the chosen route

Milestones: first app-drawn frame (T2), full keypad (T3), input/arithmetic (T4), lifecycle (T5). Each milestone has a
harness check and a saved frame.

### P4 — Hardening

Themes, launch animation (`FirstLaunchIntro.mp4`), audio, StoreKit stubs, long-run stability, APK packaging with the
normal `build_apk.sh` once `armv7.cpp` compiles again.

## 4. Coordination with the other agent

- Their work: armv7 interpreter, VFP/NEON, 32-bit ObjC bridge, 32-bit `libswiftCore` side image, docs/armv7-support.md.
- Shared files they touch: `src/app/app.hpp` (`send()` routing), `src/app/app_runtime.cpp` (`low_alloc`), `src/app/app_uikit.cpp`
  (bridge registration), `src/objc/objc_runtime.hpp` (`register_placeholder`).
- Rules: re-read shared files immediately before editing; never revert their changes; rebuild after their saves;
  if a build error points into their half-written file, build with the stub and continue.

## 5. Verification harness (every session)

```
export MSYS_NO_PATHCONV=1
adb push xnuroid_loader /data/local/tmp/xnuroid_loader && adb shell chmod 755 /data/local/tmp/xnuroid_loader
adb shell "cd /data/local/tmp/calc324 && LOADER_APP=1 LOADER_ALLOW_UNRESOLVED=1 LOADER_AUDIO=0 \
  LOADER_GAME_DIR=/data/local/tmp/calc324 LOADER_UI_DUMP=/data/local/tmp/ui.ppm timeout -s KILL 20 \
  /data/local/tmp/xnuroid_loader" > run.log 2>&1
```

Pass: exit 137, no `CRASH`/`Aborted`, `ui dump: wrote`, painted pixels recorded. Fail: any abort, missing frame.
No foreground launches on the user's screen.

## 6. Risks

- SwiftUI is closed and deeply tied to iOS userland; routes A and B may both prove infeasible. G2 exists so that is
  discovered with numbers, not opinions.
- Runtime dylib provenance/licensing for side-loading Apple binaries is the user's call.
- Concurrent edits by the other agent can break the build at any moment.
- The app is a moving target only if it updates; 3.24 is fixed.

## 7. G2 evidence so far (2026-11-13)

- Lifecycle: `_$s5UIKit17UIApplicationMain...` + `_$s7SwiftUI19UIHostingControllerC8rootViewACyxGx_tcfc` — the app is a
  UIKit app hosting SwiftUI, not a pure SwiftUI `App`.
- 1,114 SwiftUI symbols in the app's mangled imports (`docs/calc-3.24-symbols.md`), 407 Foundation, 288 StoreKit, 60 Combine.
- SceneKit is used through ObjC classes (`SCNView`, `SCNAction`, `SCNAnimationPlayer`, `SCNSceneRenderer`, ...), with
  129 named geometries in one theme scene alone — the themes are animated 3D characters, not a static keypad.
- Theme JSONs hold colors and character-pair kerning only; no key layout. Nothing in the bundle can be rasterised into
  the calculator UI without the app's code.
- The 3.23 IPA is encrypted (`SC_Info`, cryptid 0) and unusable as a fallback.
- The only Swift runtime present on the device (`/data/local/tmp/fw/libswiftCore.dylib`) is armv7; the arm64 Swift
  runtime would have to be sourced separately.
- Verdict for loader-native: requires an arm64 Swift runtime plus functioning SwiftUI and SceneKit — no incremental
  loader change produces the calculator UI.

## 8. Loader capability work (2026-11-13)

- **Fixed:** Swift classes' relative method lists point their name field at a *selector slot* holding the string, not
  at the string itself. The runtime read the slot bytes as a name, so Swift `@objc` methods were registered under
  garbage selectors and never dispatched (garbage also passed the old class-name validation by luck of ASLR).
  `read_method_list_locked` now validates selector bytes as ASCII and decodes the slot (including an unapplied
  chained-fixup rebase).
- **Result:** the app's `AppDelegate` now exposes `application:didFinishLaunchingWithOptions:` etc., and the loader calls
  into the app's Swift code for the first time. Deterministic across runs.
- **Wall:** the delegate's Swift body calls Swift concurrency runtime entry points (`_$sScMMa` — `Swift.Actor` metadata
  accessor, then `_$sScM6sharedScMvgZ` — `Actor.shared` getter). The loader has no Swift runtime, so the guest traps.
- Next: side-load an arm64 Swift runtime (see P1.2) or implement the ABI subset; after that, SwiftUI remains.

## 9. Launch path after the method-list fix

With three concurrency records answered (`ScMMa`, `ScM6sharedScMvgZ`, `ScA15unownedExecutorScevgTj`), the launch path
now completes: `application:didFinishLaunchingWithOptions:` runs, `ViewController viewDidLoad` runs, appearance
callbacks run, and the loader enters the main run loop with no crash.

The live view tree at that point (LOADER_UI_TREE=1):

```
UIWindow (320x568)
  UIView (UINavigationController's view)
    UIView white 320x568   <- the storyboard's empty view, no subviews
```

No `UIHostingController` host view exists, and no SwiftUI/SceneKit call is recorded by the unresolved-symbol shim during
launch. The app's own Swift code therefore runs its launch overrides but never materialises its SwiftUI content; the
frame remains the storyboard background. This is the SwiftUI boundary, now observed rather than inferred.

The three concurrency records are deliberate placeholders; they keep the launch path alive for runtime work and must be
replaced by real implementations once an arm64 Swift runtime is available.

## 10. UIScene lifecycle (2026-11-14)

- Added `UIScene`, `UIWindowScene`, `UISceneSession`, `UISceneConfiguration`, `UISceneConnectionOptions` stand-ins,
  `UIWindow initWithWindowScene:`, and the scene-delegate call
  (`scene:willConnectToSession:options:`, then `sceneWillEnterForeground:`/`sceneDidBecomeActive:`).
- Reading `UIApplicationSceneManifest` from Info.plist maps `module.Class` to the runtime name
  (`_TtC<len>module<len>Class`).
- Result on the calculator: `scene: andyworks_calculator.SceneDelegate` runs, no crash, still no UI. The delegate's
  Swift body returns without creating a window or hosting controller (no `UIWindow initWithWindowScene:` log), so the
  view tree and white frame are unchanged. The next wall inside the delegate is Swift/ObjC metadata and SwiftUI, not
  the scene plumbing.

## 11. Why the scene delegate cannot run yet (2026-11-22)

`_TtC20andyworks_calculator13SceneDelegate` exposes 7 methods at boot, but the relative method list entry for
`scene:willConnectToSession:options:` has an **IMP offset of 0**: the implementation is not a static thunk in the binary.
The entry's list header is valid (`0x8000000c`, 13 entries), and `AppDelegate`'s entries do carry nonzero IMPs (which is
why those run), so this is specific to methods whose implementation Swift synthesises from metadata at load time.

Calling the entry's computed address jumps into data (SIGSEGV at an unmapped address). The loader now refuses an IMP
outside the image and logs it instead of crashing. Until a Swift runtime materialises those implementations, no code
in the scene delegate can execute, and the window/hosting controller it would create cannot exist.

## 12. Status log

- 2026-11-22: SceneDelegate method entries carry no static IMP (0) — Swift runtime must synthesise them. Guard added.
- 2026-11-14: Scene lifecycle implemented; SceneDelegate executes; no window/UI created; frame stays white.
- 2026-11-14: Launch path completes (delegate, viewDidLoad, appearance) with the concurrency placeholders; view tree has
  no SwiftUI host; white frame. No GUI yet.
- 2026-11-13: Swift method dispatch fixed; delegate executes; stops on missing Swift concurrency symbols. No UI yet.
- 2026-11-13: G2 evidence collected (see section 7). Route A (host Apple frameworks) is not self-contained on Android;
  route B (SwiftUI compatibility) is a multi-month runtime project; route C (replica) is not the IPA. Decision needed
  before spending the next block of work.
- 2026-11-13: T1 met headlessly (25 s, 0 crashes, 2,070,360 px frame). Invalid-free fixed. APK with compositor
  installed, unlaunched. T2..T5 blocked on SwiftUI/Swift runtime. Plan written.

## 2026-11-22: the wall is the missing Darwin Swift runtime, not method dispatch

Binary facts (arm64 `andyworks-calculator`, file offsets, verified with llvm-objdump `--dyld-info`):

- Imports by dylib: **7858 libswiftCore**, 2376 SwiftUI, 178 libswift_Concurrency, 215 StoreKit,
  156 Combine, 42 libswiftDispatch, 40 CryptoKit, 28 SceneKit, 10 libswiftObservation, 6 libswiftSceneKit.
  The IPA has no `Frameworks/` directory: every one of those is an OS dylib that lives in iOS's dyld shared
  cache and does not exist in the Android process.
- The app is a thin Mach-O: `LC_MAIN` -> `UIApplicationMain(argc, argv, nil, NSStringFromClass(AppDelegate))`.
  Its own code is fully compiled, as asserted: `AppDelegate` methods at file `0x35f54/0x35fd4/0x36104/0x36184`,
  `SceneDelegate` ro at `0x9d0f10` with `willConnect` = `0x36e7c` (an empty @MainActor executor-check thunk),
  `ViewController` method list at `0x795738` with `viewDidLoad` = `0x5d0c`.
- `viewDidLoad` builds the whole UI asynchronously:
  `DispatchQueue.main.asyncAfter(deadline: .now() + 1.0) { ... }` via the libswiftDispatch overlay thunk
  `_$sSo17OS_dispatch_queueC8DispatchE10asyncAfter...`.
- Reached at runtime now: `AppDelegate.application:didFinishLaunchingWithOptions:` ->
  `_$sSa034_makeUniqueAndReserveCapacityIfNotB0yyFyXl_Ts5` (Swift.Array `_makeUniqueAndReserveCapacityIfNotUnique`,
  specialized for AnyObject) at image+0x17ffc. That machine code is in **libswiftCore**, not in this binary,
  so it cannot be reached by parsing or calling `__TEXT,__text` more carefully.

Loader fixes made while proving this (kept; real bugs):

- `boot_guest` rewrote `__objc_selrefs` slots with `sel((char*)*slot)` without decoding chained-fixup values
  first. Raw slots (`0x1<<56 | target`) were interned as garbage, which silently dropped 8 of 17
  `ViewController` methods (including `viewDidLoad`). Slots are now decoded, or recovered by reverse lookup
  when they point at an interned heap copy.
- Real `SceneDelegate`/`ViewController`/`PrimaryView` ObjC method lists located and parsed with real IMPs;
  `viewDidLoad` now resolves.
- libswiftDispatch `asyncAfter(deadline:qos:flags:execute:)` overlay shim added (schedules the copied block).
- Core libswiftCore object-model shims added: `swift_allocObject`/`initStackObject`/`deallocObject`,
  `swift_retain(_n)`/`swift_release(_n)` and the `_xN` register thunks, `swift_beginAccess`/`endAccess`,
  `swift_unknownObjectWeak*`.

Consequence: running this IPA to a rendered UI on Android requires an arm64 **Darwin** Swift runtime
(and SceneKit/SwiftUI) implementation, not further reverse engineering of this executable. The app's own
machine code is all present; the libraries it calls into are not on this device.

## 2026-11-22 (second pass): Swift runtime side-loaded, launch reaches the app's own run loop

The wall recorded above (no arm64 Darwin Swift runtime) has been worked around, not solved: a **real Android aarch64
Swift 6.2 runtime** is pushed to `/data/local/tmp/swiftrt` and dlopen'ed by `app::SwiftRuntime`
(`LOADER_SWIFT_RUNTIME_DIR`). The arm64 Swift ABI is the same on both platforms; only the libraries differ. Loaded:
`libc++_shared`, `libBlocksRuntime`, `libdispatch`, `libswiftCore`, `libswift_Concurrency`, `libswiftSwiftOnoneSupport`,
`libswift_StringProcessing`, `libswiftSynchronization`, `libswiftDispatch` (`libswiftObservation` fails on a missing
`swift::threading::fatal`, harmless).

Run command used for every result below (device SM-S926B, 20-25 s, no foreground launch):

```
cd /data/local/tmp/calc324 && LOADER_APP=1 LOADER_ALLOW_UNRESOLVED=1 LOADER_AUDIO=0   LOADER_SWIFT_RUNTIME_DIR=/data/local/tmp/swiftrt LOADER_GAME_DIR=/data/local/tmp/calc324   timeout -s KILL 25 /data/local/tmp/xnuroid_loader
```

**Reached (observed):** AppDelegate `didFinishLaunchingWithOptions:` runs to completion, the storyboard loads
(`ViewController` view nib, 16 objects; `UINavigationController` nib, 33 objects), the app's own Swift build creates a
`_TtC10SimpleCore10LaunchView`, adds it to the controller's view and activates four anchor constraints, a notification
observer is registered, `SceneDelegate` is reached, and the process **enters the main run loop and drains the main
queue**. `ViewController.viewDidLoad`'s `DispatchQueue.main.asyncAfter` block runs and calls the app's own persistence
code (`UserDefaults`, `JSONEncoder`).

**Still not reached:** a `UIHostingController` (SwiftUI) or any SceneKit view. The app's keypad/display are SwiftUI and
SceneKit; **no pixels from the app and no touch handling exist yet**. T2-T4 remain blocked on SwiftUI/SceneKit, exactly
as G2 predicted; the Swift runtime was necessary but is not sufficient.

Loader changes made in this pass (all real bugs):

- **Dictionary bridging.** `Dictionary<String, Any>` is `guaranteedNative`, so the compiler deletes the cocoa branch
  from every inlined subscript; a cocoa word (`pointer | 1 << 62`, confirmed from `_BridgeStorage.init(objC:)` in the
  Android runtime) makes the inlined `find()` read the tag as a bucket pointer, and fabricated native storage needs
  String keys that libswiftCore must hash and compare itself. The bridge now answers with the runtime's own empty
  dictionary singleton (`__RawDictionaryStorage.empty`) and logs the keys it drops (the 44 are `Info.plist`'s). A fresh
  install reads defaults for every key it did not write, which is what this launch does.
- **Inlined String comparison.** `==` / `<` / `>` on String are `@inlinable` and compile to a call to
  `_stringCompareWithSmolCheck(_:_:expecting:)` in libswiftCore; that import is now shimmed and decodes both operands
  (inline small string 0xE0|count, native large string count + storage + 0x20) before comparing, so a String built by
  either toolchain compares correctly instead of walking off the heap.
- **`JSONEncoder.encode` thunk ABI.** The stdlib generic thunk passes the result buffer in **x0**, not x8; writing
  through x8 stored zeros at an uninitialised pointer. The shim now writes an empty 16-byte `Data` through x0.
- **Nib loading.** `load_nib` had no guard at two of its call sites (storyboard entry point, recursive view nibs): an
  escaping C++ exception reached `std::terminate` and aborted the process. All call sites now go through a wrapper that
  logs and returns nil.
- **`app_runtime.cpp:172`** did not compile (`reinterpret_cast` between two integral types, `unsigned long long` ->
  `Class`); changed to `static_cast` so the arm64 build links again.
- **Assertion diagnostics.** `_assertionFailure` reports the message, file and line before returning instead of a
  silent swallow; the trap after it is still the app's own.

- **Unmapped class pointers.** `class_name()` called `rc_of_class_exact()` on a 32-bit guest word (a truncated metadata
  pointer from a stubbed accessor), which read `class_t.cache` through an unmapped address and took the process down
  before the run loop. `rc_of_class_exact` now rejects any pointer the kernel has no page for (`mincore`) and the
  caller reports `?`.

**State after these fixes:** two consecutive 20 s runs reach `run loop: pumping` and are killed by `timeout`
(exit 137) with no signal, no trap and no assertion. The app is alive inside its own main run loop.

**Why still no pixels.** `LOADER_UI_TREE=1` shows one `UIWindow` `(0,0 320x568)` with `bg=nil` and **zero subviews**,
and the compositor logs `painted 0 px of 1080 x 1920`. The storyboard's initial `NavigationController` and the
`ViewController` view were built (see above), but nothing ever attaches them to a window: `SceneDelegate
scene:willConnectToSession:options:` has no static IMP in the image (Swift synthesises it), so the loader skips the
scene lifecycle, and no `scene(_:willConnectTo:options:)` runs to create the window's root view controller. Attaching
the storyboard controller to the existing window in the harness is the next concrete step for UIKit-level pixels; the
SwiftUI keypad still cannot be built at all.

**Open blockers, in order:** (1) the app's launch-side Swift code silently degrades to nil state (empty bridged
`Info.plist` dictionary, stubbed JSON/Data layer, no `SceneDelegate` callback), so the scene never connects; (2) even
once a window is wired, SwiftUI (2376 imports) and SceneKit are unimplemented, so the calculator UI cannot render;
(3) the objective-C/`NSObject` fake class hierarchy is still thin enough that `NSObject` messages
(`copyWithZone:`, `NSAssertionHandler`) are answered generically rather than correctly.

## 2026-11-22 (third pass): the class lookup was truncating every arm64 class

This pass found and fixed the reason the storyboard produced no real objects, and then found the next wall. It is a hard
wall, not a bug: **the app fatalErrors in `SimpleCore/Goods.swift` during launch**, and its UI is SwiftUI.

**The bug (`rc_of_class`).** The loader was written for 32-bit guests, where every class address is below 4 GB:

```cpp
if (v > 0xFFFFFFFFull) return rc_of_class_exact(static_cast<Class>(v & 0xFFFFFFFFull));   // before
```

An arm64 guest's classes are mapped by the host far above 4 GB (`_TtC20andyworks_calculator20NavigationController` at
`0x72fa9a74c8`), so that line sent **every app class** to an unmapped low word (`0xfa9a74c8`). Consequences: nib/storyboard
class names "degraded to ?" and the storyboard produced no view controller; `class_name`/`is_kind` failed for every app
class; the older crash at `fault_addr=0xe3d92dc0` was the same truncation reading `class_t.cache` from an unmapped page.
Fixed by looking the exact address up first and only retrying the low word when that fails (the 32-bit clobbered-isa
recovery is still needed for armv7). `rc_of_class_exact` now answers registered classes from the address table before
touching memory, and rejects an address with no mapped page (`mincore`) instead of faulting.

**What that bought (observed).**

- `storyboard initial view controller: _TtC20andyworks_calculator20NavigationController`
- `setRootViewController: ... view=0x5001b1f8 window=0x5001b1d8 subviews-before=0` → `window subviews now 1`
- `410 guest classes, 410 with Swift metadata`, `3071 selectors`; the app classes resolve by name
  (`ReadoutView`, `ButtonView`, `KeypadView`, `PrimaryView`, `NavigationController`, all `swift`).

**The next wall: `Goods.swift` fatalErrors.** With the root view controller attached, the first main-queue block the app
runs calls `_assertionFailure`, which is now decoded instead of silently swallowed:

```
assertionFailure args: 0x709d0f8210 0xb 0x2 0xd000000000000025 0x800000709d1184b0 0x9d1184b0
Swift assertionFailure swallowed: "Fatal error": SimpleCore/Goods.swift at :<line word>
```

`Goods.swift` is the app's product catalogue. It runs `fatalError`/`try!` on state that StoreKit would have provided
(`Product.products(for:)`, `Transaction.currentEntitlements`, ...) — those imports are stubbed, so the app cannot get
past its own launch block. Swallowing the trap does not help: the function is `-> Never`, so returning runs the caller
into `swift_retain(0xc)` and a SIGSEGV (now reported: `pc -> libswiftCore!swift_retain+0x2c`, called from image+0x732990).
`SIGTRAP` was added to the crash handler so a Swift trap reports where it happened instead of vanishing.

**Also fixed / added this pass:** `SIGTRAP` crash reporting; `_assertionFailure` decoded as
(`"Fatal error"`, message StaticString including the indirect bit-63 form, file, line) so a Swift precondition names its
source file; a launch-time log of the `Info.plist` key count and `UIMainStoryboardFile` value (44 keys, `Main`, every
run — the earlier "storyboard sometimes missing" was the class truncation, not the plist).

**Regression check:** `/data/local/tmp/glview` (32-bit armv7 app) still logs `storyboard initial view controller:
OEVTabBarController` and runs to the timeout with no crash after the `rc_of_class` change.

**Still no pixels, and why.** `painted 0 px` comes from the app dying before the first composed frame: the launch block
traps in `Goods.swift` within milliseconds of `dispatch: main queue drain ready`. Even with that solved, the keypad and
readout are SwiftUI (`UIHostingController` views), which this project does not implement. Two independent blockers, in
order: (1) StoreKit-shaped data the app force-unwraps in `Goods.swift`; (2) SwiftUI/SceneKit.

## 2026-11-22 (fourth pass): the fatalError names itself, and the bridge is the last blocker

The trap decoded to a source location and a message. Disassembling the call site (`image+0x727418`, which is `brk #1`
at `image+0x72745c`) gives the whole argument setup:

```
100727430: adrp x0, 0x1008e7000 ; add x0, x0, #0x210      -> "Fatal error"
100727448: mov  w1, #0xb                                  -> message length
10072744c: mov  w2, #0x2
100727450: mov  w6, #0x16                                 -> line 22
100727454: mov  w7, #0x2
100727458: bl   _assertionFailure   ; then brk #1
```

and the strings it points at are `SimpleCore/Goods.swift` and `Missing value for REVENUECAT_APP...` (the full literal
continues into `REVENUECAT_APPGROUP`, which **is** present in the app's `Info.plist`). So:

> `Goods.swift:22` guards the RevenueCat app-group key out of the app's `Info.plist` dictionary and calls
> `fatalError` when the lookup fails.

The lookup fails because the dictionary it got was empty: `Dictionary<String, Any>` is `guaranteedNative`, so the app
bridges `-[NSBundle infoDictionary]` through `Dictionary.unconditionallyBridgeFromObjectiveC(_:result:)`, and our shim
for it answers with `__RawDictionaryStorage.empty`.

**ABI facts established for that shim:** the result comes back in **x0**; the pointer in x1 is *not* a writable result
buffer (writing through it faults inside a mapped read-only page), so a shim that writes through `result:` and returns
nothing crashes before the app ever reads the dictionary. The `line`/`flags` of a Swift 6.2 `_assertionFailure` are in
x6/w7 (args: message StaticString, String, file StaticString, line, flags), which the shim now reads.

**Also established:** `LOADER_DICT_BRIDGE=cocoa` hands over the cocoa bridge word (`pointer | 1 << 62`, what
`_BridgeStorage(objC:)` builds) instead of the empty singleton. The app then faults inside its own inlined subscript
(`image+0x39334`), which confirms there is no cocoa path left in that code: the bridge must produce genuine native
storage, entries and hashes included. The env knob is kept for the next attempt.

**What a real bridge needs** (the next piece of work, in order): a `__RawDictionaryStorage` whose `_count`,
`_capacity`, `_scale`, `_seed`, `_rawKeys` and `_rawValue` match the runtime's `_HashTable` layout, String keys written
in the app's String layout, and bucket positions from Swift's SipHash-1-3 with that storage's own seed -- or, the safer
route, calling the side-loaded runtime's generic `Dictionary` subscript (`$sSDyq_Sgxcis`) with the metadata and
conformance witnesses that the app already passes to the bridging thunk. Until that exists, every `Info.plist` /
`UserDefaults` / JSON dictionary the app bridges is empty, and `Goods.swift:22` ends the launch.

**State:** `./build_cli.sh` green; the app still reaches the run loop, attaches the storyboard root view controller, and
traps at `Goods.swift:22` (now reported as `Signal 5` at the `brk`, with its file and line) before the first composed
frame. No pixels, no touch.

## 2026-11-22 (fifth pass): the dictionary bridge exists and is searched -- the key encoding is the last gap

`Dictionary.unconditionallyBridgeFromObjectiveC` now builds a real `_RawDictionaryStorage` instead of the empty
singleton. Layout taken from the app's own inlined `_NativeDictionary.find` at `image+0x39308`:

```
scale   = storage[0x20]                        bucket index = hash & ~(~0 << scale)
buckets = storage + 0x40 (inline bitmap)        occupied = _buckets[bucket/64] >> (bucket%64) & 1
keys    = *(storage + 0x30)  16-byte String slots, stride 16
values  = *(storage + 0x38)  32-byte Any,  stride 32
count   = *(storage + 0x10)
```

Built: `_count = N`, `_capacity = buckets-1`, `_scale = log2(buckets)`, `_seed = 0`, an inline bitmap with slots `0..N-1`
occupied and `N..` empty, String keys in the app's ABI, `Any` values typed with String's metadata (`$sSSN`), and the
isa from `$ss22__RawDictionaryStorageCMa` with the refcount pinned so one release never deallocates it.

Two hooks make the table usable without ever computing a hash:

- `Hasher._finalize` (`$ss6HasherV9_finalizeSiyF`, `$ss6HasherV8finalizeSiyF`) returns **0**, so every lookup starts at
  bucket 0 and walks 0, 1, 2, ... — exactly the order the entries were written in, and a miss stops at the first empty
  bucket, bucket `N`.
- `_DictionaryStorage.resize(original:capacity:moving:)` answers our storages with themselves (a copy of an immutable
  table is the table); everything else goes to the runtime's implementation.

Verified on device: `bridge: native Dictionary 44 entries, 64 buckets, scale 6` and, with `LOADER_TRACE_DICT=1`,
`dict probe: "UIRequiredDeviceCapabilities" ... vs "r REVENUECAT_APPGRO"` — the search really does start at bucket 0 and
compare our stored keys, so the mechanism works.

**The remaining gap is the query key's own encoding.** The app looks up a 19-character key whose words are
`(0xD000000000000013, 0x800000…4e0)`, and the bytes at that pointer are `r REVENUECAT_APPGROUP` — i.e. the pointer lands
two bytes into `Missing value for REVENUECAT_APPGROUP` (the same literal pool), so our stored
`REVENUECAT_APPGROUP` never compares equal and `Goods.swift:22` still takes its `fatalError`. Both operands use the same
`0xD0` count-and-flags nibble, and another key (`ICLOUD_KEY_PREFIX`) decodes exactly, so the rule that turns that word
pair into a UTF-8 range is not the plain "count in word 0, pointer in word 1" this loader assumes. That is the next thing
to pin down -- with the probe in place, one run shows the bytes around the pointer.

**State:** build green; app reaches the run loop, attaches the storyboard root view controller, bridges its Info.plist
into a real native dictionary, and still traps at `Goods.swift:22`. No pixels, no touch.

## 2026-11-22 (sixth pass): the immortal-string bias, and Goods.swift:22 is passed

The 2-byte-looking offset was the **`-0x20` pointer bias**: a Darwin immortal string stores `utf8_start - 0x20` in its
object word (`0x8000... | addr`), so the runtime can reach heap storage (32-byte object header) and literals through the
same `+0x20`. With the pointer at `...4e0`, the bytes of the real key `REVENUECAT_APPGROUP` sit at `...500` -- the second
occurrence visible in the byte dump. Decoding now adds `0x20` for the immortal and the heap form alike, and the bridge
packs its own keys the same way (text at `buffer + 0x20`, stored `0x8000... | buffer`).

Result on device: the probe shows `"REVENUECAT_APPGROUP" [0xd000000000000013 0x800000767b2e34e0]`, the table matches it,
and **no `Goods.swift:22` assertion fires any more**. The app now walks past the RevenueCat group lookup and dies later,
on the next missing Foundation API.

Also fixed: the `_DictionaryStorage.resize` trigger. `_capacity` is three quarters of the bucket count, so the table is
sized so `_count < _capacity` (44 entries in 64 buckets, capacity 48); the import-level resize hook stays as a backstop
for copies the app itself starts. (A copy started inside `libswiftCore` bypasses an import hook, which is why the shape
has to be right rather than merely intercepted.)

Two crash sources found in the diagnostics themselves, both now guarded: the byte dump must only follow object words
(a small string packs its bytes, so `0x...DTCompiler` was dereferenced as a pointer), and the compare must reject
unmapped pointers before reading.

**State:** Info.plist bridges into a real native dictionary whose keys answer correctly; the app survives the RevenueCat
group guard and stops at `[STUB] _$s10Foundation6LocaleV7currentACvgZ` (a struct-returning Foundation stub) followed by a
bionic abort. No pixels, no touch yet.

## 2026-11-22 (seventh pass): the framework value getters, answered by name

`shim_app_nil` used to answer every unresolved import with zero. Zero is a legal nil for an object but garbage for a
value-type getter -- the app reads a `String` out of two zeroed words and dereferences the result. It now asks the app
module first (`app::swift_value_answer`), which recognises the getters by mangled-name fragment:

| fragment | answer |
| --- | --- |
| `6LocaleV10identifierSSvg` | `"en_US"` |
| `6LocaleV12languageCodeSSSgvg` / `10regionCode` | `"en"` / `"US"` |
| `6LocaleV12currencyCodeSSSgvg` | `"USD"` |
| `6LocaleV16decimalSeparator` / `18groupingSeparator` | `"."` / `","` |
| `6LocaleV7currentACvgZ`, `8CalendarV7current`, `8TimeZoneV7current` | a one-word wrapper holding a fake `NSString` (every property is answered above, retain/release work on it) |
| any other `SSvg` / `SSSgvg` | a valid **empty** String, never a zeroed pair |

Strings handed across the boundary use the immortal reference form only (`app_dict::make_string_ref`), never the `0xEx`
small-string tagging, because the value goes on into libswiftCore and only the Darwin `0xD0`/bit-63 layout decodes the
same way on both sides. `Date` (one Double) and `UUID` (sixteen opaque bytes) are written through a sret register this
frame does not carry, and both leave the caller's buffer already usable -- a zeroed Date is a real instant and any
sixteen bytes are a real UUID -- so they are deliberately left to the zero answer.

On device the run now walks through `Locale.current`, `Locale.region` -> `Locale.Region.identifier`, `URL(string:)` and
`URL.absoluteString`, and stops deeper in the guest: `image+0x3bb000` calls into `libswiftCore+0x23d6fc`, which faults
on `0x3ffffffffffffff8` -- the same stdlib helper (`_HashTable`'s storage copy, the address seen when a fabricated
`_RawDictionaryStorage` was copied earlier). That call site follows a dictionary read (`ldr x8, [x21, #0x10]` = `_count`),
so the next question is which stdlib entry the guest reaches there, and whether the copy must be answered from the
loader itself rather than from an import hook.

## 2026-11-22 (eighth pass): what `image+0x78b0cc` really is, and why a C shim could never forward it

`llvm-objdump` names the stub: `image+0x78b0cc` is the symbol stub for
`_$ss18_DictionaryStorageC6resize8original8capacity4moveAByxq_Gs05__RawaB0C_SiSbtFZ`, i.e. `_DictionaryStorage.resize`,
which the loader already registers. `libswiftCore+0x23d6fc` is `_$ss18_DictionaryStorageC8allocate5scale3age4seed...`:

```
23d6f4  ldp  x10, x9, [x20, #0x90]      ; two generic-argument metadata pointers
23d6fc  ldur x10, [x10, #-0x8]          ; metadata[-1] = its value witness table  <-- fault
```

`x10` is `0x4000000000000000`, so `x10 - 8` is the reported `0x3ffffffffffffff8`. The conclusion is worth recording: the
fault is **not** a resize argument, it is a *type metadata pointer* read out of the generic context in `x20`, i.e. the
caller's `DictionaryStorage<Key, Value>` instantiation passed metadata that is not metadata.

The registered shim had been a plain C function, which cannot forward this call at all: `resize` is generic, so
`Key`/`Value` metadata travel in `x20`/`x21` (swiftcall), and an ordinary C call leaves arbitrary values in them -- the
callee then dereferences one, exactly as above. It is now a **naked thunk** that touches only `x9`: our own table answers
through a C growth path, and everything else branches to the runtime implementation with every register intact.

That growth path is new too. Returning our 44-slot storage for a resize lets a later insert run past the end of the
table, which showed up as wild-address crashes in two different loader functions (`base+0x14d698`, `base+0x1ca5b8`,
fault addresses that looked like ASCII). A resize of our table now builds a wider table of the same shape -- entries from
bucket 0, everything above them empty, hashes still forced to 0 -- and copies the existing key/value arrays into it.

**State after this pass:** the crash moved back to the same stdlib `allocate` site and is now deterministic, with the
caller at `image+0x3bb000` supplying the bad metadata in `x20`. So the next question is which type metadata accessor that
caller used -- the loader answers unknown `/Ma/` symbols with one shared eight-byte value-layout metadata, which is not a
usable `Dictionary` generic argument. Still no pixels, no touch.

## 2026-11-22 (ninth pass): the storage class gets real metadata, and the runtime allocator aborts next

Sequel to `[x20 + 0x90]`. `_$ss18_DictionaryStorageCMa` is now answered by the app module: a 0xB0-byte class metadata
block (`[-0x10]` destructor slot, `[-0x08]` value witness table taken from `$ss22__RawDictionaryStorageCMa`, kind `0x1F`,
generic arguments at `+0x90`/`+0x98`). The accessor returns `(metadata, state = Complete)`, and its Key/Value slots take
the real arguments when they validate as metadata, else String metadata.

Two things the diagnostics settled:

- The `/Ma/` wildcard block is an eight-byte *struct* metadata (kind `0x201`, `{dtor, vwt, meta[8]}`, about 0x50 bytes),
  so `+0x90` read neighbouring data — the `0x4000000000000000` in the fault. That is exactly the reported mechanism.
- `$sypN` (Any) does not hand back a metadata record here: its first word is a pointer (`0x...10c0`) and `[-8]` is
  `0x100000030007`, so validation now requires a plausible kind *and* a value witness table behind the record, and the
  value slot falls back to a two-word metadata when Any's is unusable.

Because no synthesized metadata can be trusted for `allocate`'s size/alignment math, `resize` no longer calls it at all.
The new table is built here from the storage's *own* isa: generic arguments at `isa+0x90`/`isa+0x98`, size at `vwt+0x48`
and the alignment mask at `vwt+0x50` -- the words `allocate` reads -- falling back to 16/32 bytes for String/Any, which is
what this app's bridged dictionaries hold. Entries keep the bucket-0 order the forced zero hash depends on, and the
capacity/scale/seed bytes carry over.

Result on device: the SIGSEGV at `libswiftCore+0x23d6fc/0x23d710` is **gone** (first run that reaches the resize and
answers it: `resized dictionary to 8 buckets x 16/32 bytes (0 entries)`). What surfaces next is SIGABRT, and its stack is
not ours:

```
swift_allocObject -> swift_slowAlloc -> swift_reportError -> abort
guest image+0x3f589c
```

That is the stdlib's allocation trap, i.e. a `swift_allocObject(metadata, size, align)` whose size/alignment came out
unusable -- the same synthesized-metadata problem one level down: any `/Ma/` symbol answered with the eight-byte struct
metadata hands back a VWT that cannot describe the type being allocated. Still no pixels, no touch.
