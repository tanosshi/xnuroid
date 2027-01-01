# 32-bit (armv7) iOS bundles on a 64-bit-only phone

## Current status (2027-01-01)

The iOS 9.3 Calculator (`Calculator.app.ipa`, armv7, Swift 2) runs from an installed APK on the emulator. 8x6, AC, and
8/0 were checked with real taps.

- The loader parses a 32-bit Mach-O, maps it below 4 GB, and applies classic rebases and binds with 4-byte slots.
- ARM, Thumb-2, and VFP/NEON code runs in an interpreter. Plain instructions use a fast loop (`armv7_fast.hpp`); tracing
  switches select the slower instrumented step. There is no block translator (JIT).
- The app's own 32-bit Swift libraries are found in its `Frameworks` folder and run as guest code. No IPSW is needed when
  the app bundles them.
- Messages and C calls are marshalled from their C++ signatures, including out parameters, to the same `src/app`
  frameworks that arm64 apps use.
- Guest memory windows are relocatable. They are placed wherever the Android runtime leaves room below 4 GB.

Known gaps: only this one armv7 app has a recorded working result, the instruction fuzz suite has not been rerun since the
latest changes, and `tools/ipa_preflight.py` and the helper still report armv7 bundles as unsupported. Chained fixups are
not used by armv7 images and are not handled here.

**The rest of this document is the design and the investigation log that led here.** Entries describe the state when they
were written. Where they report traps, blank frames, or open blockers for the Calculator, this section supersedes them.

## Earlier status: first half of the bridge

Current reach on the sample (device, SM-S926B):

- Swift global initialiser runs (`_swift_once`); `NSStringFromClass` and `_UIApplicationMain` are intercepted and the
guest's own class list (16 entries) is parsed, including method lists.
- The guest classes and their methods are registered in the host runtime, so the host `send()` path dispatches IMPs
  that live in guest code back into the interpreter (`src/loader/armv7_bridge.hpp`).
- Host objects and classes are allocated below 4 GB (`low_alloc` in `app_runtime.cpp`) and their blocks are declared
  as guest memory, so a guest `self`/ivar pointer survives the 32-bit truncation.
- `objc_msgSend`, `objc_msgSendSuper2`, `objc_msgSend_stret`, `objc_retain`/`objc_release` and the autorelease
  family are answered by the shim; messages for host objects are forwarded to the host runtime and back.
- A VFP/NEON register file (d0-d31 with s0-s31 aliases) and the instruction subset the launch path uses:
  `vldr`/`vstr`, `vldm`/`vstm`, `vld1`/`vst1`, `vmov` between core and single/double registers, and the
  `vorr d,d,d` initialiser idiom. A missing `pc + 4` advance in that handler used to skip the instruction after
  every VFP op; fixed.
- `_OBJC_CLASS_$_…` import stubs and Swift `class_t` metadata pointers resolve to the host class objects, and a
  `CGRect` argument is decoded from its four 32-bit floats (two registers plus two stack words).
- The delegate's `init` and most of `application:didFinishLaunchingWithOptions:` now execute: the guest obtains
  `UIApplication`/`UIScreen`, allocates its window class and reads `bounds` through the stret path.

**Dispatch through metadata slots.** Swift 2 reaches a class method through its metadata (`ldr r2, [metadata, #0x34]`
then `blx r2`) and a protocol requirement through a witness table (`ldr r5, [witness, #4]` then `blx r5`). Those slots
belong to blocks that only the Swift runtime constructs, so a slot that reads 0 sends the guest into the null page.
Three things now cover that path:

- **Every bundled overlay loads.** `LOADER_ARMV7_DYLIBS` images used to be placed at a fixed `0x10000000` stride from
  `0x21000000`, so the third overlay asked for `0x41000000` (inside the 64 MB guest heap at `0x40000000`), the fourth for
  `0x51000000` (the host object arena), and later ones fell through to a plain `mmap`, which answers above 4 GB and
  fails. In a Calculator run that silently dropped `libswiftObjectiveC`, `libswiftDarwin`, `libswiftDispatch` and
  **`libswiftCoreGraphics`** - so `__TMdV12CoreGraphics7CGFloat` and `__TWPV12CoreGraphics7CGFloatSs10ComparableS_`
  (CGFloat's type metadata and its `Comparable` witness table) never resolved, and the keypad's comparison at app
  va `0xc2f9c..0xc2fc4` read a zero slot. `map_side_span` now places each image at its exact candidate address, skipping
  everything already mapped (images, stub page, heap, stack, host arena).
- **Swift data imports get real blocks.** `synthesized_data_target` answers an unresolved `__TMd/__TMV/__TMf/__TMP/__TMm`
  type metadata and `__TWV/__TWP/__TWl/__TWa/__TWB` witness table with a guest block instead of a loader *code* stub
  (which made `[table + n]` read instructions). Witness tables get a named stub in every slot, so a dispatch through a
  table no image defines is reported and answered rather than jumping to 0.
- **Class metadata is audited, not rewritten.** `scan_classes` reports every Swift class whose `classSize` (`+0x24`) runs
  past mapped memory, and every class whose vtable slots from `+0x34` (immediately after `ivarDestroyer` at `+0x30`) read
  zero; the summary line is `[armv7] swift metadata: N classes, M with the whole classSize mapped, K with a zero +0x34
  slot`. The image's own record is used verbatim - only the modelled generic path allocates a copy, and that copy now
  extends to the template's `classSize` instead of stopping at `MetadataSize`, so vtable slots are no longer truncated
  away. Superclass patching touches `+0x4` (`ClassMetadata::SuperClass`) and, for a generic prefix, `+0x24`/`+0x28`
  only - never the slots at `+0x30`/`+0x34`.

**Null-page trap.** A `bx`/`blx` (ARM or Thumb) whose target is below `0x1000` now prints the branch, the full register
file, `lr`, `pc`, the stack words, and - when the branch register came out of a load - the exact slot with its base and
offset, each resolved to `image!(symbol+offset)`. The last word is what identifies `ldr r2, [r1, #0x34]; blx r2` as a
specific table. The call is still answered with nil by default so a run keeps making progress; `LOADER_ARMV7_NULL_TRAP=1`
stops the guest call at the branch instead. `LOADER_ARMV7_CALC_TRACE=1` logs the private Calculate.framework calls;
`LOADER_ARMV7_META_DUMP=<hex,...>` still dumps raw metadata words.

For the sample it reports 6651 rebases, 1068
binds and 512 import stubs, then Apple's `main` runs 22 instructions and calls `_swift_once` with
`_globalinit_33_1BDF70FFC18749BAB495A73B459ED2F0_token5`/`_func5`, the Swift global-initializer pair.
`tools/ipa_preflight.py` still reports armv7 bundles as `unsupported` (exit 5), which is the honest verdict for the
loader at that time. The tool has not been updated since, although the loader now runs this app.

## Why this is not a build flag

The loader runs guest code natively: the iOS binary's instructions execute on the device CPU inside the host
process. That works for arm64 because the guest ABI and the host ABI are the same. For armv7 there is no host ABI
to borrow: a 64-bit Linux process cannot drop to AArch32 at EL0, and the phone in question has no 32-bit userland
at all.

Measured on the test device (SM-S926B, Android SDK 37, ARMv9 SoC):

```
ro.zygote               = zygote64
ro.product.cpu.abilist  = arm64-v8a
ro.product.cpu.abilist32= (empty)
/system/bin/linker      = missing
/system/lib             = missing
/proc/cpuinfo           = no "aarch32"
```

A trivial 32-bit ELF built with the NDK is rejected by the kernel before `main`:

```
$ /data/local/tmp/t32
/system/bin/sh: /data/local/tmp/t32: not executable: 32-bit ELF file
```

So on this device "32-bit support" can only mean **executing armv7 instructions through a translator inside the
existing arm64 process**. Shipping an `armeabi-v7a` build (the cheaper option for older phones) is impossible here,
because the OS has no 32-bit linker or libraries to load it.

## What does work: the low address space

A 32-bit guest pointer is 32 bits wide, so all guest-visible memory must be reachable below 4 GB. Android does not
provide `MAP_32BIT`, but fixed mappings in the low range are allowed. Measured on the device:

```
fixed 0x10000000 -> 0x10000000 (OK)
fixed 0x20000000 -> 0x20000000 (OK)
fixed 0x40000000 -> 0x40000000 (OK)
fixed 0x70000000 -> 0x70000000 (OK)
```

That is the foundation of the design: **one reserved arena below 4 GB holds every guest object, image and stack**,
so a guest `uint32_t` pointer is a valid host pointer and the existing shim code can keep using real addresses.
No handle table, no pointer translation on every dereference.

## Architecture

```
+-------------------------------------------------------------------+
| libxnuroid.so (arm64 process)                                      |
|                                                                    |
|  app shims (src/app)      guest dylibs (libswiftCore, ...)         |
|  arm64 host code          armv7 code, run by the translator        |
|         \                        /                                 |
|          \                      /                                  |
|        +------------------------------+                            |
|        | ABI bridge (armv7 <-> host)   |                           |
|        +------------------------------+                            |
|                     |                                              |
|        +------------------------------+       +-----------------+  |
|        | AArch32 translator            |<----->| low arena       |  |
|        | (interp, later block JIT)     |       | < 4 GB          |  |
|        +------------------------------+       +-----------------+  |
|                     |                                              |
|        +------------------------------+                            |
|        | 32-bit image loader           |                            |
|        | Mach-O 32, dyld opcodes       |                            |
|        +------------------------------+                            |
+-------------------------------------------------------------------+
```

### 1. 32-bit image loader

New sibling of the existing 64-bit path (`android_loader.cpp`, `chained_fixups.hpp`), selected by
`MH_MAGIC` (`0xfeedface`):

- `LC_SEGMENT` (0x1) instead of `LC_SEGMENT_64`; segments reserved in the low arena.
- `LC_ENCRYPTION_INFO` (0x21); `cryptid` check as today.
- `LC_DYLD_INFO(_ONLY)` rebase/bind with **4-byte pointer slots**. The current loops hardcode 8-byte strides and
  `uint64_t` stores; they need a pointer-size parameter.
- Bind streams decode cleanly for this sample: regular bind (259 symbols, 458 binds) and lazy bind
  (254 symbols) contain no `BIND_OPCODE_THREADED` (0xD0) opcodes, so no ordinal table is involved. The slots are
  4 bytes; the existing loops are hardcoded to 8.
- `LC_MAIN` and `LC_UNIXTHREAD` entry points; iOS 9 images often use the latter.
- ObjC 2 metadata fixups (selrefs, classrefs, classlist, categorylist, protocolrefs), 4-byte slots.

### 2. Translator

The guest CPU model is ARMv7-A + Thumb-2 + VFPv3/NEON, which is what iOS 9 armv7 apps were built for.

- **Phase A: interpreter.** Decode and execute one instruction at a time against the guest register file.
  Simple to make correct, roughly 10-50 MIPS on a modern phone — enough to boot a UI and prove the stack.
- **Phase B: block translator.** Cache decoded basic blocks as arm64 code. Needed for anything interactive;
  optional for the calculator.
- Interrupt point: a per-block instruction counter so the host can service timers, audio callbacks and the run
  loop. Guest code is otherwise run to a yield.
- Guest exceptions (ObjC `@throw`, Swift traps) unwind through translator frames; every host->guest call
  records a recoverable frame.

### 3. ABI bridge

Two directions, described in detail in [`armv7-abi.md`](armv7-abi.md):

- **guest -> host shim**: the guest's `__got`/`__la_symbol_ptr` entries point at a stub in the translator's
  address range. The translator recognises the target as a host function, marshals r0-r3/stack and s0-s15/d0-d7
  into a `CallFrame`, calls the C++ shim, and writes the result back.
- **host -> guest**: an IMP is a guest address. `call_guest()` pushes a translator frame, sets r0/r1, runs until
  the return address, and hands back r0/r1 or s0/d0. `objc_msgSend` is a host function that dispatches with the
  guest's register file and calls the guest IMP through this route.

### 4. 32-bit Objective-C runtime

Apple's 32-bit metadata layouts differ from arm64 in every structure that embeds a pointer:
`class_t`, `class_ro_t`, `method_t`, `ivar_t`, `category_t`, `protocol_t`. The runtime walks the guest's own
metadata; it does not convert it. Tagged pointers use the 32-bit encoding. `objc_msgSend` is implemented in C++
against the guest register file rather than in assembly, because a C function can read the armv7 argument
registers from the frame the translator saved.

### 5. Guest system libraries

Shims cannot reimplement Swift. The sample imports 73 `_swift_*` runtime entry points
(`swift_allocObject`, `swift_getGenericMetadata1`, `swift_dynamicCast`, the value-witness helpers, the weak
reference family). Those semantics — metadata allocation, generic instantiation, existential layout, refcounting —
are not something to clone by hand.

Instead, run **Apple's own 32-bit dylibs** through the translator:

- extract `dyld_shared_cache_armv7` from an iOS 9.x IPSW for an armv7 device;
- split out `libswiftCore.dylib`, `libswiftFoundation.dylib`, the other `libswift*` overlays, and
  `libobjc.A.dylib` if the guest needs its internals;
- load them as guest images at fixed low addresses, with the cache's shared-cache fixups converted to normal
  binds.

This is the same technique as running the app's own code: the translator does not care whether the armv7
instructions came from the app or from Apple's runtime. It does require an IPSW, which is a public download.

UIKit/Foundation/CoreGraphics stay shimmed (as today) because they must ultimately drive Android's surface,
audio and text stack.

### 6. Shim ABI for 32-bit

The shim sources compile once, for arm64, but must read guest structures with 32-bit layouts: `CGFloat` is
`float`, `CGRect` is 16 bytes, `NSRange` is 8, `NSUInteger` is 4. Two rules keep this tractable:

- every geometry type derives from `CGFloat` (`app.hpp` currently hardcodes `double` in `CGPoint`, `CGSize`,
  `CGRect`, `CGAffineTransform`);
- every shim that takes or returns a guest struct goes through a reader/writer that knows the guest word size,
  instead of casting a host pointer.

## Private frameworks: Calculate.framework

Calculator's arithmetic lives in Apple's private `Calculate.framework`, which is not in the bundle (it shipped inside
the iOS 9.3 `dyld_shared_cache`). Measured on `Calculator.app.ipa`:

- the Mach-O links `/System/Library/PrivateFrameworks/Calculate.framework/Calculate` as an LC_LOAD_DYLIB, but its
  symbol table has **no** undefined symbol from it (512 undefined symbols: 73 `_swift_*`, 56 `_OBJC_CLASS_$_`, ...);
- the only occurrence of the name is the `__cstring` `CalculatePerformExpression` at vm `0xf54e2`, next to the framework
  path, and no pointer to that string exists anywhere in the file - so the address is materialised by code (dlopen +
  dlsym), not by a bind.

That makes a plain import stub useless. `handle_guest_cg` therefore answers both halves: `_dlopen` returns a handle, and
`_dlsym` returns a loader stub for `_<name>`, so a later call lands back in the dispatcher under the import name.
`_CalculatePerformExpression` is implemented there with a small recursive-descent evaluator (`+ - * / %`, parentheses,
unary sign, decimals): `r0` = expression, `r1` = flags, `r2`/`r3` = the caller's result buffer and its size, return
`r0` = 0 when evaluated, `-1` when the text does not parse. The text of the result is written into the guest buffer
when it is a guest address. `LOADER_ARMV7_CALC_TRACE=1` logs every call with its arguments so the real ABI can be
confirmed on a device run.

## Bundled Swift 2 runtime (verified in the bundle)

Because it is an iOS 9.3 Swift 2 app, Apple shipped the runtime inside `Calculator.app/Frameworks/`. All ten are thin
armv7 (`feedface`, subtype 9) and load as side images:

| dylib | size | span | what the app needs from it |
| :--- | ---: | ---: | :--- |
| libswiftCore.dylib | 3.4 MB | 0x34c000 | runtime, metadata allocation, String/Array/Dictionary |
| libswiftFoundation.dylib | 415 KB | 0x68000 | `NSString`/`NSArray`/`NSDictionary` bridging |
| libswiftUIKit.dylib | 62 KB | 0x14000 | `UIColor`/`UIFont`/`UIView` value bridges |
| libswiftCoreGraphics.dylib | 97 KB | 0x1c000 | `CGFloat` metadata + its `Comparable` witness table |
| libswiftObjectiveC.dylib | 72 KB | 0x14000 | `ObjCBool`, `ObjCClass` |
| libswiftDarwin.dylib | 89 KB | 0x1c000 | `errno`, Darwin types |
| libswiftDispatch.dylib | 45 KB | 0x10000 | `DispatchQueue` value bridges |
| libswiftCoreAudio.dylib | 71 KB | 0x14000 | key sounds |
| libswiftCoreImage.dylib | 34 KB | 0xc000 | `CIImage` bridges |
| libswiftSecurity.dylib | 36 KB | 0xc000 | `OSStatus` |

`LOADER_ARMV7_SWIFTCORE` loads the first, `LOADER_ARMV7_DYLIBS` the rest (`run_goal1_swift.sh` lists all of them).
Every one of them must appear as a `runtime image ... at 0x...` line: the loader's own exports are what resolve the
app's `__T*` data binds, and a missing overlay shows up later as a null metadata/witness slot.

## The sample bundle, measured

`Calculator.app.ipa` (the 32-bit one):

| property | value |
| --- | --- |
| magic / cpu | `feedface`, cputype 12 subtype 9 → **armv7** |
| min OS | 9.3.0 (32-bit iOS ends at 10.3.3) |
| encryption | no `LC_ENCRYPTION_INFO`; code readable |
| executable | 1,233,120 bytes, entry `0x5204` |
| dylibs | 22, including `Calculate.framework`, `libswiftCore`, `libswiftUIKit`, `AppSupport`, `MobileGestalt` |
| imports | 512 bound symbols (255 of them indirect/GOT slots): 73 `_swift_*`, 67 `_OBJC_CLASS_$_`, 22 dylibs |
| bind format | classic dyld: rebase + regular bind + lazy bind, no threaded opcodes |

Two consequences:

1. It is a **Swift 2 app**, so the guest Swift runtime is mandatory; it cannot be shimmed the way UIKit is.
2. It is a system app using private frameworks (`Calculate`, `AppSupport`, `MobileGestalt`). Those are not on
   Android and are not in the loader's tables; each symbol has to be provided by a shim or by loading the
   framework from the IPSW cache.

## Investigation log: the iOS 9.3 Calculator app (device log `run_calc_ios9_final.log`)

Run: SM-S926B over adb, `Calculator.app` staged at `/data/local/tmp/calc8`, `LOADER_APP=1 LOADER_KEEP_ALIVE=1
LOADER_ARMV7_CALC_TRACE=1`, `LOADER_ARMV7_SWIFTCORE=Frameworks/libswiftCore.dylib`, `LOADER_ARMV7_DYLIBS=` the other
nine, `timeout 40 ./xnuroid_loader Calculator.app/Calculator`.

Working, from that log:

- all ten overlays load at their own windows (`0x20000000`, then `0x22000000` .. `0x2a000000`) and each prints
  `0 unresolved` (10 of 10), including `libswiftCoreGraphics` - the import whose absence produced the null `CGFloat`
  witness slot;
- `swift metadata: 24 classes, 24 with the whole classSize mapped, 16 with a zero +0x34 slot` for the app image - the
  slots are reported, no class has its metadata truncated any more;
- `didFinishLaunchingWithOptions:` builds `CalculatorWindow` (`[mint] ... handle=0x50019a18 isa=0x10105078`), then
  `[APP] setRootViewController: vc=0x50019a68`, `window subviews now 1`, and `objc_msgSend(0x50019a18,
  makeKeyAndVisible)` - a live non-zero window;
- three traps, no `drawRect:`, no `viewDidAppear:`, `CalculatePerformExpression` never called: **still 0 px**.

### The three traps, with the evidence each leaves

1. `pc=0x100db2a4` (trap block of the function ending at vm `0xdf2a0`), `lr=0x100da72c`, reached from
   `-[Calculator.ExpressionTextStorage processEditing]`. Immediately before it the log shows
   `_swift_allocObject(meta=0x4000ee40, size=20) -> 0x40014158` followed by
   `[APP] bad isa 0x4000ee40 for object 0x40014158`, then `insertAttributedString:atIndex:` and `editedMask`. The
   attributes object is a guest Swift allocation whose metadata the host bridge cannot name as a class.
2. `pc=0x1008b528` in `libswiftFoundation` with `lr` equal to `pc` - the trap inside the trap: a runtime entry that
   re-enters itself.
3. `pc=0x1009ad18` from `lr=0x1009a26c`, i.e. the bounds check at vm `0x9e27c` (`cmp r5,r0; bhs trap`) in
   `CalculatorKeypadView.layoutSubviews`, repeated for every layout pass (1345 steps each). Registers from the trap
   dump: `r4=0x40024c88` (the collection), `r5=0x00000001` (the index), and the object reads
   `40023c60 00000004 00000002 00000001 00000007 5001bed8`. `LOADER_ARMV7_WATCH=40024c88` names the writers:
   `store 40024c90 = 00000002 from pc=201941b6` (libswiftCore sets capacity, and its class-name store at
   `0x40024c60` spells `_tCSs23_ContiguousArrayStorage...`), then `store 40024c94 = 00000001 from pc=100aaa4c`
   (`strd r8, sb, [r4, #0xc]` at vm `0xaea4c`, the app writing count = 1) and `store 40024c9c = 5001bed8 from
   pc=100aacec` (element 0). So the storage is a real `_ContiguousArrayStorage` with capacity 2, the app itself set
   the count to 1, and the layout loop then indexes element 1. The array is genuinely short by one element; the
   interpreter is not mis-executing the check.

### Where the bad data comes from

`[odd-store]` lines (282 of them in the final log) record the guest storing host-looking pointers into its own heap,
for example `40010e60 <- d0907db3 ... base=d0907db0 (unmapped)` and `400140a8 <- d090c003 ... base=d090c000
(unmapped)`, written from inside libswiftCore. Combined with `bad isa` on freshly allocated Swift objects, the
pattern is a bridge leak: a host pointer (or a host object) is handed back where the guest expects a 32-bit guest
handle, it gets stored into a Swift object/dictionary, and later reads of it produce the wrong class, the wrong
count, and finally a bounds trap. The fix therefore belongs in the bridge - register guest Swift metadata such as
`0x4000ee40` as a class the host side can dispatch and name, and never return a host address across the guest
boundary - not in the app's storyboard or view code, and not by skipping `layoutSubviews`.

### `[leak]`: shim returns checked, and what the check found

`return_to_caller` now reports any handler that hands the guest a value no guest region contains (`[leak] <shim>
returned 0x…, which is not guest memory`), so a single run enumerates leaking shims instead of leaving the damage to be
dug out of `[odd-store]` later. On a full run the only hits are `_time` (a timestamp) and `_arc4random` (hash seed
material) - values, not pointers - so **no shim returns a host pointer**. The `[odd-store]` lines are likewise mostly
benign: the first ones are the sentinel return address `0xfffffffe` written to the guest stack during startup.

The corruption is therefore not a leaked host address (this corrects the earlier reading of the `[odd-store]` lines). `[APP] bad isa 0x4000ee40` names a **guest heap** address
(`0x40000000`+), i.e. Swift class metadata that libswiftCore instantiated at run time and that the host bridge never
registered as a class - so a message sent to an object of that class from a host-implemented method (here
`NSMutableAttributedString`'s attributes dictionary) cannot be dispatched. That is the next repair: register heap Swift
metadata on first sight (`class name` from the metadata's description, `armv7bridge::register_class`) the same way
`__objc_classlist` classes are registered, then re-check the one-short `_ContiguousArrayStorage` at `0x40024c88`.

### Dynamic Swift heap metadata is now registered (`run_calc_ios9_final.log` predates this)

`register_dynamic_swift_class(meta)` (armv7.cpp, right before `scan_classes`) does for a heap metadata what
`__objc_classlist` scanning does for an image class: name from the rodata name field at `data+16` (mangled name from the
nominal descriptor at `+0x2c` for a Swift-only class), superclass, instance size from `+0x1c` when larger than rodata,
and the method lists; then `armv7bridge::register_class`. It is called from `host_class_for_guest`, from the
`_swift_allocObject` shim, and it never copies or rewrites the block, so the Swift vtable at `+0x30`/`+0x34` stays as
the image wrote it. On the host side `app_armv7_register_class` used to *queue* classes for the one flush at
`UIApplicationMain`; a class announced later was never defined, which is exactly why an instance of a heap metadata was
`bad isa` forever. It now flushes immediately once startup has happened (`g_guest_classes_live`), and a class whose
superclass is not yet defined stays queued instead of being dropped.

Device result: `dynamic swift class ... registered` for `Calculator.Stack` and
`_TtCSs29_NativeDictionaryStorageOwner` (and its `_NativeSetStorageOwner` sibling), and **`bad isa` went from 9 to 0**.
The three traps are unchanged, and the keypad collection is still one element short, so the `bad isa` path was a real
defect but not the one that loses the element.

Next fault, now named and measured: the `processEditing` trap is `beq` to its trap block at vm `0xde744` (`cmp r5,#0`)
after `ldr r5,[fp,r0]` where the GOT slot at vm `0x10bac4` supplies the *offset* `0x28` and `fp` is the receiver - so it
is a force-unwrap of a **nil Swift stored property at +0x28 of the `Calculator.ExpressionTextStorage` instance**, not a
bounds check and not a bad binding. The 16-word instance dump at the trap (`run9.log`) reads
`10105ae8 0 0 5001a1a8 201c7a78 100f34e0 1 0 00000100 0 0 0 0 0 0 0`, i.e. only the backing store at `+0xc` and three
words at `+0x10/+0x14/+0x20` are set and everything from `+0x24` on is zero. The creation sequence for that instance is
`[mint] class=Calculator.ExpressionTextStorage size=108 handle=0x…` then
`objc_msgSendSuper2(0x… : 0x10105ae8, init) -> 0x…`, then `_swift_once`, `length`, `enumerateAttribute:inRange:options:
usingBlock:`, `addLayoutManager:`, and finally `insertAttributedString:atIndex:` -> `editedMask` -> `processEditing` ->
trap. So the subclass's `init` body runs, but the property at `+0x28` is still nil when TextKit sends `processEditing`
from inside that same construction path. The next step is that property: name it from the class's 29 registered methods
and ivar offsets, and either the host `-init`/`insertAttributedString:` must not send `processEditing` while the
subclass is mid-construction (the coalescing rule in app_text.cpp already exists for this class of bug), or the guest's
designated initializer that assigns it is not being reached.

### Ordering fix landed; the unwrap is not a reentrancy (log `/tmp/run10.log`, `/tmp/run11.log`)

The bridge-side ordering fix is in: `app_text.cpp` no longer sends `processEditing` from inside a mutation or a closing
`endEditing`. It queues the storage (`g_deferred_process`) and the armv7 loader delivers the queue at the outermost
host->guest boundary (`maybe_flush_text_notifications()`, called from `send_preserving_sp` and after every
`g_guest_calls.pop_back()`, i.e. when no guest call or construction path is still on the stack), through
`armv7bridge::flush_text_notifications`. Nothing is stubbed, no vm address is special-cased, and the guest override still
runs - just later.

That changed the call path and proved the earlier hypothesis wrong: the unwrap is **not** reached from
`processEditing`. In `run10.log` the guest sends `editedMask` and traps one line later, with two host->guest frames in
flight:

```
[armv7] guest calls in flight: 2
[armv7]   #0 imp=0x10004294 self=0x500199a8 Calculator.AppDelegate -application:didFinishLaunchingWithOptions:
[armv7]   #1 imp=0x10007064 self=0x50019a68 Calculator.CalculatorController -viewDidLoad
[armv7] objc_msgSend(0x50019a18, makeKeyAndVisible)
[armv7] objc_msgSend(0x5001a118, editedMask)
[armv7] UDF trap 0xdefe at pc=0x100db2a4 ... r0=0x00000028 r4=0x5001a118 r5=0x00000000
```

So the nil read happens in `CalculatorController.viewDidLoad`, not from a TextKit notification. A store watch on the
instance (`LOADER_ARMV7_WATCH=5001a140`, `run11.log`) shows why it is nil: **nothing ever writes a non-zero value to
`+0x28`**. Every store into the block comes from the class's own initializer (pc `0x100d47d0`-`0x100d48d4`) and the field
is explicitly written zero there (`store 5001a140 = 00000000 from pc=100d4828 word=e7864000`), while the neighbouring
fields do receive values (`+0xc = 0x5001a1a8` the backing store, `+0x14 = 0x100f34e0`, `+0x18 = 1`, `+0x20 = 1`). The
writer of `+0x28` is therefore a value the initializer gets back from a call this runtime answers - most likely nil - not
a late Swift store, and not an ordering problem.



### Host nil-reply instrumentation (`LOADER_TRACE_NIL`, log `/tmp/run12.log`)

Every host selector that answers a nil object now prints `[nil-reply] <sel> on <receiver> cls=<class> lr=<sender>
depth=<guest calls in flight>` at the message-send reply point. Running it showed that **no object-returning factory
answers nil** on the construction path: in the window between mint and the trap the only nil replies are void setters
(`setLineFragmentPadding:`, `setBackgroundColor:`, `setTextContainerInset:`, `setDelegate:`, `setRootViewController:`) and
`hash` on `_TtCSs19_NSContiguousString` (which legitimately answers 0), e.g.

```
[nil-reply] setDelegate: on 0x5001b8b8 cls= lr=0x10077724 depth=2
[nil-reply] hash on 0x4001e0b8 cls=_TtCSs19_NSContiguousString lr=0x2019f421 depth=2
```

So the missing `+0x28` value is not produced by a host call that returned nil; combined with the store watch (nothing
ever writes a non-zero word at `+0x28`, only the class's own zeroing loop at pc `0x100d4828`), the value is stored
through some path the guest takes that this bridge never reaches - the next thing to instrument, not the trap site.



### Corrected trap addresses: guest->vm is `vm = guest - 0x10000000 + 0x4000` (`run12.log`)

Every address quoted earlier in this document for this trap was the guest pc, not the vm: `pc=0x100db2a4` is vm
`0xdf2a4`, and `lr=0x100da72c` is vm `0xde72c`. With the mapping applied the failing code is:

```
vm 0xde718  movw r1,#0xa550 ; mov r0,fp ; ldr r1,[pc,r1] ; bl 0xffcb8   ; message `fp` with the selector from that slot
vm 0xde72c  mov r6, r0
vm 0xde730  ldr r0, [GOT]                ; -> 0x28
vm 0xde73c  ldr r5, [fp, r0]             ; fp + 0x28
vm 0xde740  cmp r5, #0
vm 0xde744  beq 0xdf2a4                  ; the trap for the nil case
vm 0xdf29c  pop {r8, sl, fp}             ; ... function epilogue
vm 0xdf2a4  trap                         ; Swift's unreachable block after the epilogue
```

So the trap is the compiler's unreachable block at the end of that function, reached by the `beq` for a nil
`*(fp + 0x28)`, and `fp` is an object the same function messages four instructions earlier. That is the register whose
identity the next pass must establish (the trap dump prints `r11`, which is `fp`); `r4` in the dump is the text storage
`0x5001a118`, but `r4` is not the base of the nil read.



### (b) selected: the base is the live storage object, `+0x28` is nil there (`run13.log`)

The trap dump now prints r6-r12, which settles the base register: **`r11` (= `fp`) is `0x5001a118`**, the live
`Calculator.ExpressionTextStorage`, and `r4` is the same object. So the failing load is `*(instance + 0x28)` - a stored
property of this instance, not a class-metadata field - and it is zero:

```
[armv7] UDF trap 0xdefe at pc=0x100db2a4 lr=0x100da72c r0=0x28 r1=0x100f9b10 r2=0 r3=0x400005d8 r4=0x5001a118
        r5=0x00000000 r6=0x5001b298 r7=0x71bfffac r8=0 r9=0 r10=0 r11=0x5001a118 r12=0 sp=0x71bffd98
```

Case (a) is therefore excluded for this trap: the base is not a metadata block, so `classSize`/`classAddressPoint`
realisation is not what the branch tests. Case (b) holds - a stored property the guest never writes (store watch: only
the class's own zeroing store at vm `0xd8828`) and that no host factory answers nil for (`LOADER_TRACE_NIL` run: only
void setters and a `hash` zero). The remaining question is which guest selector is supposed to write it, which needs a
per-instance selector trace rather than another register dump.



### Selector trace of the storage (`run13.log`): no setter is ever sent

The loader already prints every guest message, so the per-instance selector trace is the `objc_msgSend(<storage>, ...)`
lines for the two `ExpressionTextStorage` instances in the run (`0x5001a118`, `0x5001b4f8`). The complete set is five
selectors, for both instances:

```
objc_msgSend(0x5001a118, length)                                   x3
objc_msgSend(0x5001a118, enumerateAttribute:inRange:options:usingBlock:)  x2
objc_msgSend(0x5001a118, insertAttributedString:atIndex:)
objc_msgSend(0x5001a118, editedMask)
objc_msgSend(0x5001a118, addLayoutManager:)
```

No `set...:` message of any kind reaches the storage, and no message resolves to a thunk or a placeholder (every one of
them is dispatched to a real host or guest implementation and logged with its result). That excludes the
"setter registered on the wrong class / IMP resolved to a thunk" form of (b) as well: the property at `+0x28` is not
written through a message at all, so its writer is straight-line guest code that the run never reaches - and the two
later traps (`pc=0x1008b528`, vm `0x9e27c`) are downstream of that same construction.



### `processEditing` now consumes the edit info like NSTextStorage (`run14.log`)

`NSTextStorage` clears `editedMask`/`editedRange`/`changeInLength` when it delivers the notification; this host kept
them set forever, so any later `[storage editedMask]` saw a stale mask. The host `-processEditing` now zeroes the three
fields after walking the layout managers. Build exit 0, ran on the device: the trap is unchanged, so this was a real
fidelity gap but not the divergence that gates the frame:

```
[armv7] UDF trap 0xdefe at pc=0x100db2a4 lr=0x100da72c r0=0x28 r4=0x5001a118 r5=0x0 r6=0x5001b298
        r11=0x5001a118 sp=0x71bffd98
```

`r6` is `0x5001b298`, an object pointer, not a mask - so the message at vm `0xde718` returns an object and `+0x28` is
read on the same receiver afterwards; the identity of that call is still the open question.



### Grounded in the bytes: what the trap really is (`run15.log`)

The trap now prints its own instruction word, so nothing here depends on an external disassembler:

```
[armv7] UDF trap 0xdefe at pc=0x100db2a4 lr=0x100da72c r0=0x28 ... r4=0x5001a118 r5=0
        r6=0x5001b298 r11=0x5001a118 sp=0x71bffd98
[armv7]   raw pc[0x100db2a4]=e7ffdefe lr[0x100da72c]=e1a06000
```

- guest `0x100db2a4` is vm `0xdf2a4`, file offset `0xdb2a4`, bytes `fe de ef e7` = `udf #0xdefe`. The file's own
  bytes at vm `0xdf2a4` are `fedeffe7`, so the dump and the image agree.
- That word is the Swift unreachable block that closes the function ending at vm `0xdf2a0` (`pop {r8, sl, fp}` /
  `pop {r4, r5, r6, r7, pc}`). Five conditional branches target it: `beq` at `0xde744`, `bne` at `0xde8b0`, `0xde9cc`,
  `0xdebf8`, and one more.
- The `beq` at `0xde744` is the one taken: `r0 = 0x28` is the word at __DATA vm `0x10bac4` (`pc 0xde740 + 0x2d384`), and
  `r5 = *(r11 + 0x28)` with `r11 = 0x5001a118` is zero.
- **The earlier "messages `self` with a selector from the GOT" reading is wrong and is withdrawn.** The load at vm
  `0xde724` (`ldr r1,[pc,r1]`, `r1 = 0x2a550`, pc `0xde72c`) computes vm `0x388c78`, which maps to file offset `0x384c78`
  - past the end of a 1,233,120-byte binary and outside every segment (`__TEXT` ends `0x100000`, `__DATA` `0x110000`,
  `__LINKEDIT` `0x134000`). There is no such slot in this image, so the call at `0xde728` is not `objc_msgSend` with a
  selector from that address; `r1` reaches it from somewhere else.



### Executed bytes at the trap (`LOADER_ARMV7_PC_TRACE`, `run16.log`)

`LOADER_ARMV7_PC_TRACE=0x100da700-0x100da7a0` shows the real instruction stream, and it corrects the GOT claim for good:

```
[pc] A 100da724 r1=0002a550           ; ldr r1,[pc,r1]
[pc] A 100da728 r0=5001a118 r1=100f9b10
[ldr-pc] 300001b0 -> stub _objc_msgSend lr=100da72c
[armv7] objc_msgSend(0x5001a118, editedMask)
[pc] A 100da72c r0=5001b298           ; <- the reply the guest receives
[pc] A 100da73c r0=00000028           ; ldr r0,[pc,r0] from __DATA vm 0x10bac4
[pc] A 100da740 r0=00000028 r5=00000000
```

- The selector pointer `0x100f9b10` is guest vm `0xfdb10`, and the bytes there are `editedMask\0`. So the misread
  "vm 0x388c78" was arithmetic of mine, not a mapping defect: the load lands inside the image and yields the cstring.
- The callee is this loader's own `_objc_msgSend` stub, not a missing dylib symbol or a fabricated entry.
- `[storage editedMask]` answers **`0x5001b298`**, an `_XNHostObjectProxy` (isa `0x50019fc8`), where NSTextStorage returns
  an integer bitmask. That is a real bridge divergence on the construction path and the next thing to fix.



### The 0xde744 trap is gone after the scalar-reply fix (`run_calc_ios9_maskfix.log`)

`armv7bridge::scalar_reply` answers `editedMask`, `changeInLength` and `length` from the storage model before the generic
host dispatch (which was returning an `_XNHostObjectProxy` for a bitmask). With that in place the run executes **no
`udf #0xdefe` at all** - `grep -c "UDF trap"` is 0, where every previous run had 3 - so the branch at vm `0xde744` no
longer reaches the unreachable block. The guest now continues past it and the loader itself dies natively:

```
[CRASH] > 0x5cc418b098: a97f5108 ...
[CRASH] insn=0xa97f5108 base register (Rn, bits 9:5) = x8 value=0xb40001c8d35efc08
[CRASH] lr -> [loader] xnuroid_loader base+0x2e68ac
```

That native fault is the new blocker (host code, not a guest `udf`), and it is distinct from both the trap and
vm 0x388c78.



### Three host-side faults fixed in sequence (`run18` -> `run20`)

1. `editedMask` answered an `_XNHostObjectProxy` instead of a bitmask (generic host dispatch boxing an integer). Fix:
   `armv7bridge::scalar_reply` answers `editedMask`/`changeInLength`/`length` from the storage model first. Result: the
   `udf #0xdefe` at guest `0x100db2a4` is **no longer executed at all** (0 hits, previously 3), and the `beq` at vm
   `0xde744` is passed.
2. Native SIGSEGV inside libc++abi `__dynamic_cast` (`pc +0x47f098`, x8 = `0xb40001c8d35efc08`). Cause: a guest/tagged
   word in an object's Ext slot reached `dynamic_cast`. Fix: `Ext* ext_checked(id)` validates the pointer (aligned,
   `0x10000..2^48`) and `ext_as`/`ext_get`/`vx`/`ax` use it.
3. Native SIGSEGV at `+0x2c3740`, `define_window_vc_app()` line 3390 (`cx(self)->nib_name` with `x0 = 0`). Fix:
   `-[UIViewController initWithNibName:bundle:]` returns `self` when there is no VCExt rather than writing through null.

Current blocker (`run20.log`, `run_calc_ios9_extguard.log`): SIGSEGV at loader `+0x2c5e9c`,
`std::vector<AppObj*>::push_back` with `x21 = 0` - a null container target in the UI bridge - with 0 `drawRect:` /
`viewDidAppear:` and 0 painted pixels.



### Controller/view ext split attempt, still crashing (`run21.log` = `run_calc_ios9_vcrouting.log`)

`vx()` now routes UIView selectors on a `UIViewController` to the controller's own view (a controller's state lives in
`VCExt`, which derives from `Ext`, not from `ViewExt`), so a controller can no longer be left holding a plain `ViewExt`
that makes `cx()` answer null. Build exit 0, device run: no `udf` trap (0 hits), but the same null-container
`std::vector<AppObj*>::push_back` fault remains, now at loader `+0x2c5e30` instead of `+0x2c5e9c` - so at least one such
call site still receives a null ext, and it was not isolated in this pass. 0 `drawRect:`/`viewDidAppear:`, 0 pixels.



### The null-vector fault: owner named, fixed (`run22` -> `run23`)

Instrumentation at the parent/child sites named the receiver: `[ext-diag] addChild need=VCExt owner=0x50019a68 isa=0x10104e28
hdr=1 ext=other` - the guest `Calculator.CalculatorController` has our header, but its Ext slot belongs to another
subsystem, so `ext_get<VCExt>` answered null and `cx(self)->children.push_back(...)` dereferenced it. `cx()` now keeps
that foreign ext and gives the controller its own `VCExt` in a side map, so no controller or child is dropped. Result:
the `push_back` fault is gone and the run advances to `app::view_set_frame(AppObj*, CGRect)` at `app_uikit.cpp:250`
with `x0 = 0` (a null view), 0 `drawRect:`/`viewDidAppear:`, 0 pixels, and still 0 executions of the `udf` trap.



### First run with no crash and no trap at all (`run24.log` = `run_calc_ios9_alive.log`)

`UIViewController -view` now creates the default `UIView` *before* sending `loadView`, so a re-entrant `self.view` inside
the guest's own `loadView` is never nil - the null `x0` of `app::view_set_frame` (app_uikit.cpp:250). Result on device:
`grep -c CRASH` = 0, `grep -c "UDF trap"` = 0, and the loader survives the whole 25 s window (exit 124 = timeout):
`setRootViewController:` and `makeKeyAndVisible` on window `0x50019a18`, 10/10 frameworks `0 unresolved`.

Not yet painting. Two blockers are named in that log:

```
[armv7] no free call stack slot for imp=0x10008734 (depth 9, all 8 slots live)
[armv7] no free call stack slot for imp=0x100bf2a4 (depth 9, all 8 slots live)
[APP] guest callback (frame hook) faulted; run loop continues
```

so guest entries nest deeper than the 8 reserved stack slots (each 4 MiB at `kStackHint + slot*4 MiB`), and the frame
hook itself faults. No `drawRect:`/`viewDidAppear:` yet, 0 pixels.



### Call-stack slots and the frame-hook fault (`run25`/`run27` -> `run_calc_ios9_slots24.log`)

Slot exhaustion was structural: `kStackSlots = 8` with `kCallStackBytes = 4 MiB` filled exactly the 32 MB nested window
(`kStackSize = 64 MiB`, `kNestedStackLimit = 32 MiB`). Raised coherently: window 128 MB, nested window 96 MB, 24 slots
(24 * 4 MiB = 96 MiB). `grep -c "no free call stack slot"` goes 2 -> 0.

The frame-hook fault is now named instead of swallowed: `segv_handler` records the pc and `si_addr` through
`app::note_fault`, and the keep-alive recovery logs them. Result: `guest callback (frame hook) faulted at pc=0x... fault=0x18
module+0x2d3ffc`; `llvm-addr2line -i` on `+0x2d3ffc` resolves to `std::vector<AppObj*>::begin` inlined into
`app::init_text()::$_17` (app_text.cpp), i.e. a null container reached from the TextKit notification path - a null
`vector::begin()` at offset 0x18. Still 0 `drawRect:`/`viewDidAppear:`, 0 pixels.



### Frame-hook fault: three Ext accessors that never minted (`run_calc_ios9_textmint.log`)

The frame-hook fault was not one bug but a chain of "lookup answered null" accessors, each pinned by `note_fault` +
`llvm-addr2line` on the logged `module+0x...` offset:

| fault | site | fix |
|---|---|---|
| `fault=0x18`, `module+0x2d3ffc` | `app_text.cpp` `addTextContainer:` -> `lmx(self)->containers` | `lmx`/`ctn` mint through `text_ext<T>` (slot, else beside a foreign ext) |
| `fault=0x8`, `module+0x2c41e0` | `app_uikit.cpp:3318` `AttrExt` component store | `atx()` mint for `AttrExt` (8 call sites) |
| `fault=0x8`, `module+0x2cd0f0` | `app_uikit.cpp:4118` `ColorExt` component store | `clx()` mint for `ColorExt` (7 call sites) |

A global change to `ext_get<T>` was tried first (`run_calc_ios9_textmint_global.log`) and reverted: minting a *second*
record for guest objects whose slot already belonged to the guest's own storage made the guest read stale text state and
execute its `udf` at 0x100db2a4. The minting is therefore limited to records that have no guest-side counterpart.

Post-fix run (`run_calc_ios9_textmint.log`): `grep -c "frame hook) faulted"` = 0, `grep -c CRASH` = 0, no "no free call
stack slot" lines, `drawRect:`/`viewDidAppear:` still 0, 0 px. The same run now executes the guest's own `udf #0xdefe`
twice, which is the next blocker: `pc=0x100db2a4 lr=0x100da72c r0=0x28 r1=0x100f9b10 r11=0x5001a218` - the guest's
`ExpressionTextStorage.processEditing` force-unwrapping its stored property at +0x28, which is nil because that storage
was built by the host path and never ran the guest's Swift stored-property initialisation; the second is
`pc=0x100bf2a0` inside `Calculator.KeypadViewController -viewWillLayoutSubviews`. Gating the deferred TextKit flush to
host boundaries (`g_in_guest_step`) did not change either count, so the delivery ordering is not what makes +0x28 nil.

The remaining two traps (`pc=0x1008b528` with `lr==pc`, and the keypad index check at vm `0x9e27c`) come after it.

Still open: reaching `drawRect:`/`viewDidAppear:` and a non-zero painted frame, and exercising
`_CalculatePerformExpression` from the running app (the app has not reached its expression evaluation path, so
`LOADER_ARMV7_CALC_TRACE=1` printed nothing).

## Working rule for this app (no UI edits on a guess)

Zero edits to rendering or UI code until a run log prints a **non-zero** `UIWindow` in `setRootViewController` /
`makeKeyAndVisible` (equivalently the compositor's `ui compositor: top ... root ...` line). `painted 0 px` is not a
renderer defect to chase: it means the app's own Swift code stopped before it drew, and the fix belongs in this loader -
the metadata/witness slot that read zero, the import that resolved to nothing, or the instruction the interpreter
stopped on. A renderer change made before that evidence exists is a regression waiting to happen.

## What stays shared with arm64

- The arm64 loader path is untouched: the 32-bit path is selected by the Mach-O magic, and all new code is
  reachable only for `MH_MAGIC` images.
- The shim implementations are shared; only their struct readers and the `CGFloat` typedef are word-size aware.
- The preflight tool keeps classifying both bitnesses; arm64 verdicts must not change.

## Testing

| level | test |
| --- | --- |
| unit (host) | translator decodes/executes known armv7 sequences against a reference model |
| unit (host) | 32-bit rebase/bind writes 4-byte slots |
| device | a hand-written armv7 Mach-O that returns 42 through the translator |
| device | the sample loads, runs `main`, installs its first UIWindow, draws one frame |
| regression | every existing arm64 bundle still boots; `tools/ipa_preflight.py` output for arm64 unchanged |

## Risks

| risk | impact | mitigation |
| --- | --- | --- |
| Thumb-2 decoder gaps | wrong execution, hard-to-find crashes | cover instructions by frequency; trap unknown encodings with PC + opcode |
| Swift 2 runtime needs cache-era dylibs | app cannot start | validate with the IPSW cache early (phase 4 gate) |
| private frameworks (`Calculate`, `AppSupport`) | missing classes/selectors | stub the small surface the app actually calls; log every miss |
| shim struct ABI (CGFloat=float) | geometry garbage, silent misbehaviour | word-size readers + a CGRect round-trip test per shim family |
| interpreter speed | unusable UI | block JIT in phase 6; measure with a frame-time budget |
| scope | months of work | milestones below are independently useful; stop points are explicit |

## Non-goals

- Running 32-bit *Android* apps (the OS handles that, or cannot).
- ARMv7 games with heavy NEON/JIT workloads; the interpreter targets UI-class apps first.
- 32-bit binaries on the APK path: the shipped app remains arm64-only; armv7 support lives in the same
  arm64 binary via the translator.

## Pass: the two remaining `udf #0xdefe` traps (Calculator, iOS 9.3)

Both traps are force-unwraps of stored properties that guest builders never assigned. The builders are the three
controllers' `-loadView`/`-viewDidLoad` overrides, and the reason none of them ran is one gate in the host
`UIViewController -view` getter.

### What the traps actually read

The loader's `[ro]` dumps name the ivars; both nil fields are listed there:

```
[ro] class=0x10105ae8 ... name=_TtC10Calculator21ExpressionTextStorage
[ro]     ivar[5] off=0x28 name=editedString type=
...
[ro] class=0x10105998 ... name=_TtC10Calculator20KeypadViewController
[ro]     ivar[6] off=0x2c name=initialLayout type=
```

The compiler reaches those ivars through `__DATA` field-offset globals (`ldr rX,[pc,rX]` after `movw`/`movt`), which the
Swift runtime fills at class-metadata instantiation. Reading them out of the binary (file offset = vm - 0x4000):

```
vm 0x10bac4 = 0x28   editedString
vm 0x10bac8 = 0x2c   initialLayout
vm 0x10b7f0 = 0x0c   KeypadViewController.basicKeypad
vm 0x10b7f4 = 0x10   KeypadViewController.scientificKeypad
```

An xref scan of `__TEXT` for every site that loads those globals gives the complete list of methods that touch them:

```
site 0xc15a0 ... 0xc5c14  -> basicKeypad / scientificKeypad   (initWithNibName:bundle:, activeKeypad, keypadSize..., loadView)
site 0xd8dc8              -> editedString  (in -init:  str r5(=0), [r4, 0x28]  - the initialiser zeroes it)
site 0xdb2f4              -> editedString  (in -updateWithTokens:precomputedDisplayString: - the only producer)
site 0xde730              -> editedString  (in -processEditing - the force-unwrap)
```

Trap 1, `pc=0x100db2a4 lr=0x100da72c r0=0x28 r11=0x5001a218`, is the tail of `-processEditing` (real body vm 0xde694,
entered through its thunk at 0xdb2a8):

```
de718: ldr r1,[pc,r1]        ; selector "editedMask" (r1=0x100f9b10 at the trap)
de728: bl  0xffcb8           ; objc_msgSend(self, editedMask)
de72c: mov r6, r0
de73c: ldr r5,[r11,r0]       ; r5 = *(self + 0x28)  = editedString
de740: cmp r5, #0
de744: beq 0xdf2a4           ; udf 0xdefe
```

and the object dump at the trap shows `+0x28` zero while `+0x0c` (`impl`, assigned before `super.init()`) holds the
allocated `NSMutableAttributedString`:

```
heap 0x5001a218: 10105ae8 00000000 00000000 5001a2a8 201c7a78 100f34e0 00000001 00000000 00000100 ...
                 ^isa     +4       +8       +0xcimpl +0x10tok +0x14 ph  +0x18     +0x20      ...
```

Trap 2, `pc=0x100bf2a0 lr=0x100bf194`, is inside `-viewWillLayoutSubviews` (real body ends at 0xc32a0, entered through
the thunk at 0xc32a4):

```
c3234: ldr r0,[pc,r0] / c3240: ldrb r0,[r10,r0]   ; showingScientificKeypad
c3244: cmp r0,#1 / c3248: bne 0xc325c
c324c: (scientificKeypad 0x10)   c325c: (basicKeypad 0x0c)
c3268: ldr r4,[r10,r0]           ; r4 = self.basicKeypad / self.scientificKeypad
c3274: cmp r4,#0
c3278: beq 0xc32a0               ; udf 0xdefe
c327c: ldr r0,[r4] / c3280: ldr r1,[r0,#0xa0] / c3288: blx r1
```

and the receiver dump confirms both keypad slots and `initialLayout` are zero:

```
heap 0x50019d08: 10105998 00000000 00000000 00000000 ... 50019a68 ... (all ivars 0xc..0x2c)
```

### Why the builders never ran

`_TtC10Calculator20CalculatorController loadView=0xa5fc viewDidLoad=0xb064`,
`_TtC10Calculator21DisplayViewController loadView=0xb2c48`, `_TtC10Calculator20KeypadViewController loadView=0xc2a88`
all exist in the binary's method lists, and none of them appears anywhere in `run_calc_ios9_textmint.log`. The host
getter pre-creates a placeholder view so a re-entrant `self.view` inside `loadView` is not nil, then used
`if (!e->view && !e->loading)` as the load gate - which the placeholder had just made false. So `-loadView` and
`-viewDidLoad` were unreachable for every controller: `DisplayViewController` never built the ExpressionView tree, so
no `updateWithTokens:precomputedDisplayString:` ever ran (that selector is absent from the log) and `editedString`
stayed at the nil that `-init` stores; `KeypadViewController` never built its keypads or `initialLayout`, so
`-viewWillLayoutSubviews` force-unwrapped nil.

The fix is the gate's condition, in `app_uikit.cpp`:

```c
-        if (!e->view && !e->loading) {
+        if (!e->did_load && !e->loading) {
```

The placeholder is still created first (that is what makes the re-entrant getter safe), `loading` still suppresses the
recursive load, and `viewDidLoad` is still sent once from the load path (`setView:` during the load also still guards
on `loading`/`did_load`).

### Diagnostic added

`LOADER_TRACE_RECV=<hex>` prints `[recv-trace] sel=... self=... lr=... pc=... sp=...` for every message sent to one
receiver, which is what shows the construction path of a single instance (the `[mint]` line already names the
allocation; this names the caller of each message after it).

### Verification status

`./build_cli.sh` -> exit 0. No post-fix device log was produced: `adb devices -l` lists nothing and
`adb mdns services` discovers nothing, so the phone that earlier runs used (wireless adb, `adb-R5CX32HFAPV-JGeAPq`) is
not reachable from this machine right now. The run to execute and what to read:

```
adb -s <serial> shell 'B=/data/local/tmp/calc8/Calculator.app && RT=$B/Frameworks && \
  LOADER_APP=1 LOADER_KEEP_ALIVE=1 LOADER_GAME_DIR=$B LOADER_APP_EXECUTABLE=Calculator \
  LOADER_ARMV7_SWIFTCORE=$RT/libswiftCore.dylib LOADER_ARMV7_DYLIBS=... \
  LOADER_TRACE_VC=1 timeout 25 /data/local/tmp/xnuroid_loader $B/Calculator'
```

Expected in that log: `objc_msgSend(<vc>, loadView)` for `CalculatorController`, `DisplayViewController` and
`KeypadViewController`, `updateWithTokens:precomputedDisplayString:` reaching the storage, `grep -c "UDF trap"` = 0, and
then `drawRect:`/`viewDidAppear:` with a non-zero painted pixel count. Still unverified, and still open: the null-page
branch seen once at `Calculator!(__TMaC10Calculator15CalculationView+0x24)` (`run_calc_ios9_textmint.log:2388`), which
stops one guest construction call with a zero vtable slot (`blx r6` at vm 0xe86b4, `r6 = *(metadata + 0x90)`).

## Emulator target (x86_64 host, API 37 image, ARM translation)

The physical phone is not reachable from this machine (`adb devices` empty, `adb mdns services` empty), so Calculator is
now run on the Android emulator that ships with this SDK. Two facts decide how:

* `xnuroid_loader` is `ELF64 / AArch64`, and the emulator refuses an arm64 *system image* on an x86_64 host
  (`FATAL | Avd's CPU Architecture 'arm64' is not supported by the QEMU2 emulator on x86_64 host`), so
  `system-images;android-31;default;arm64-v8a` cannot boot here even though `qemu-system-aarch64.exe` is installed.
* The installed x86_64 image advertises `ro.product.cpu.abilist = x86_64,arm64-v8a` and translates AArch64 code, so
  the aarch64 loader itself runs on it. What it does not do is translate `/system/lib64/libc++.so` (that file is
  `EM_X86_64`); the translated copy lives at `/system/lib64/arm64/libc++.so`, which `LOADER_LIBCXX` must name.

Working setup (AVD `calc_x86`, `system-images;android-37.0;google_apis_playstore;x86_64`, WHPX):

```
emulator -avd calc_x86 -no-window -no-audio -no-boot-anim -no-snapshot -gpu swiftshader_indirect -memory 2048 -port 5556
adb push xnuroid_loader /data/local/tmp/ && adb push <Calculator.app> /data/local/tmp/calc8/
adb shell 'B=/data/local/tmp/calc8/Calculator.app; RT=$B/Frameworks; \
  LOADER_APP=1 LOADER_KEEP_ALIVE=1 LOADER_GAME_DIR=$B LOADER_APP_EXECUTABLE=Calculator \
  LOADER_LIBCXX=/system/lib64/arm64/libc++.so \
  LOADER_ARMV7_SWIFTCORE=$RT/libswiftCore.dylib LOADER_ARMV7_DYLIBS=<RT>/libswift*.dylib \
  timeout -k 5 120 /data/local/tmp/xnuroid_loader $B/Calculator'
```

The loader's signal handlers make it survive plain `timeout`'s SIGTERM, so the run must be ended with
`timeout -k`/`pkill -9`; a run that reaches its window is left running by `LOADER_KEEP_ALIVE`.

### What the emulator run proved, and the two crashes fixed on it

`run_emu_01.log` -> `run_emu_03.log` (device-side, pulled to the repo root).

1. `UIWindow setRootViewController:` runs with the real controller, then `-[UIView init]` faulted at `fault_addr=0x18`
   inside `view_set_frame` (`app_uikit.cpp:254`, `ViewExt::bounds`). The new one-shot `[frame-diag]` named the cause:

   ```
   [frame-diag] v=0x50019e68 hdr=1 ext=other isa=0x500082b8 cls=UIView kindVC=0 kindView=1
   ```

   A view whose Ext slot already belongs to another subsystem made `vx()` answer null. Fixed by applying the same rule
   `cx()` already uses for controllers: keep the foreign Ext and mint the view record beside it (`ext_side`, now with a
   lookup-only `ext_side_find` so readers such as `al_solve`, hit-testing and the `ViewExt`/`VCExt` destructors see it).

2. With that fixed, `CalculatorController -loadView`, `DisplayViewController -loadView` and
   `KeypadViewController -loadView` execute (the `-view` gate fix from the previous pass), `-[... viewDidLoad]` is
   reached, and the run reaches `grep -c "UDF trap"` = **0** with **no** host `CRASH`. The two `udf #0xdefe` sites are
   gone.

### Remaining blocker on this target

`DisplayViewController -loadView` stops after 10332 guest steps because a guest call returns with a corrupted stack:

```
[call-ledger] enter depth=4 imp=0x100e8448 sp=0x703fffc0 slot=0x70000000
[call-ledger] exit  depth=4 imp=0x100e8448 sp=0xfffffff8 slot=0x70000000
...
stopped (push ... overlaps the live frame ...) ... imp=0x100aec48 self=0x50019c78 sel=loadView (sp=0x00000001)
```

`0x100e8448` is `__TMaC10Calculator15CalculationView` (the Swift type-metadata accessor; the same address that logged
`_swift_once -> running initializer 0x100e8448` and the null-page branch at `__TMa...+0x24` in
`run_calc_ios9_textmint.log:2385-2389`). It returns with `sp=0xfffffff8`, so the next frames run on a bogus stack and no
frame is ever drawn (`drawRect:` 0, painted 0). The owning layer is the loader's `_swift_once`/metadata-accessor
handling: the once-initializer address it runs is inside the accessor itself, which is why the accessor recurses and
unwinds through a stack it never had.

## The `swift_once` crash: a 32-byte host struct written into a 16-byte guest aggregate

The `[call-ledger] exit imp=0x100e8448 sp=0xfffffff8` stop was not a metadata-accessor recursion. The address is a
normal function start (its two preceding words are `mov r0,#1/#2; bx lr` thunks), and the loader's own symbol ladder
names the *crashing* pc inside it `__TMaC10Calculator15CalculationView+0x24`. What actually happened, from
`run_emu_04.log` (`LOADER_ARMV7_TRACE_PC=100e83c0`):

```
A100e8448  e92d40b0  r7=00000000 sp=703fffc0 lr=fffffff0   push {r4,r5,r7,lr}
A100e844c  e28d7008  ...                                    add  r7, sp, #8
...
A100e8470  eb004e10  ...                                    bl   _objc_msgSend(mainScreen)
A100e8494  eb004e0a  ...                                    bl   _objc_msgSend_stret(_referenceBounds) -> 0x703fffa0
A100e849c  eb004dec  ...                                    bl   _CGRectGetHeight
A100e84c8  e247d008  r7=703fffb8 sp=703fffa0                sub  sp, r7, #8
A100e84cc  e8bd80b0  ...                                    pop  {r4,r5,r7,pc}   -> loaded 0,0,0,0
NULL-PAGE BRANCH pc loaded -> 0x00000000 at pc=0x100e84cc
```

The saved `{r4,r5,r7,lr}` at `0x703fffb0` was zero when the epilogue popped it, so `pc` came back 0 (which the null-page
trap reported correctly instead of executing it). The writer is the stret fallback in `app_uikit.cpp`:

```cpp
} else {
    std::memset(out, 0, 32);      // host sizeof(CGRect); the guest aggregate is 4 floats = 16 bytes
}
```

`UIScreen._referenceBounds` was not in the selector list, so it took that fallback: a 16-byte guest `CGRect` at
`out = 0x703fffa0` followed by this frame's saved registers at `out + 0x10`. Zeroing 32 bytes therefore erased the
call's own return address — a stack corruption produced by the host data model, exactly where
`docs/armv7-abi.md` says a `CGFloat`/`CGRect` must be converted to 32-bit shape.

Fixed in `app_uikit.cpp` (bridge glue, no rendering/geometry change):

* `_referenceBounds` is answered as a `CGRect` from the same screen's `bounds` (the host model has no implementation
  of that private selector), so the guest gets a real rectangle rather than a zero one.
* The unknown-shape fallback no longer writes a guessed size into a guest buffer at all. It logs
  `armv7 stret <sel> on <class>: unknown struct shape, guest buffer 0x… left untouched` and leaves the caller's memory
  alone. A wrong size is corruption; "write 32 zero bytes" was never a safe answer for an unknown aggregate.

`run_emu_05.log` (live, emulator-5556) proves it:

```
[call-ledger] enter depth=4 imp=0x100e8448 sp=0x703fffc0 slot=0x70000000
[call-ledger] exit  depth=4 imp=0x100e8448 sp=0x703fffc0 slot=0x70000000     <- was 0xfffffff8
```

* `_swift_once` now exits with the sp it entered with, so each once token does guard its initializer and the accessor
  leaves its caller's stack intact.
* `NULL-PAGE BRANCH` count **0** (was firing with the full r0-r12/lr/pc + `Calculator!(__TMaC10Calculator15CalculationView+0x24)`
  dump, which is how the cause above was named); the `bx/blx < 0x1000` trap is present and now fires zero times.
* `UDF trap` count **0**, no host `CRASH`, `CalculatorController -loadView`, `DisplayViewController -loadView`,
  `KeypadViewController -loadView` all execute and `-[… viewDidLoad]` is reached.

### Still open after that: `DisplayViewController -loadView` stops in libswiftCore

`run_emu_05.log:2484` still stops the display controller's `loadView` after 10332 steps, but the reason is now a
*different* defect from the one above:

```
stopped (push at pc=0x737fff68 writing 0x00000001-0x737ffd6c overlaps the live frame entered at 0x737ffd70
         (low 0x737ffd64, entered from pc=0x20197c30)) ... imp=0x100aec48 sel=loadView (sp=0x00000001)
```

The instruction ring shows the guest *executing stack words* (`A737ffd88 737ffdd4`, `A737ffd8c 20195899`, …): a return
address popped out of a libswiftCore frame was a stack pointer, so the decoder walked the stack until one of those
words wrote sp = 1. The frame that breaks is libswiftCore's `swift_allocateGenericValueMetadata` caller
(`0x120164`: `push {r4,r7,lr}; vpush {d8}; … blx _swift_allocateGenericValueMetadata; vstr d8,[r0]; str r4,[r0,#0x18];
vpop {d8}; pop {r4,r7,pc}`), which caches the returned metadata at r0 - so the corruption is either that call's return
value or the VFP/NEON instructions around it (`ed2d8b02` vpush, `ed808b04` vstr, `ecbd8b02` vpop, and the
`f422878d` load at `0x120174`, all decoded `<unknown>` by llvm-objdump), not UIKit and not the once-handling above.
That is the next item; it is the only thing between this stop and a painted frame.

### `objc_setProperty*` / `objc_getProperty` now answered (loader)

A second live stop in the same launch path was a pure loader gap: nothing implemented the out-of-line property
accessors, so every guest synthesized setter aborted its call and left the property unset.

```
run_emu_05.log:1378 [armv7] stopped (_objc_setProperty_nonatomic_copy) guest call after 9 steps:
                         imp=0x10003381 sel=setSoundPreferenceChangeHandler: -> answering nil
```

`handle_process_stub` now answers `_objc_setProperty`, `_objc_setProperty_atomic`, `_objc_setProperty_nonatomic`,
`_objc_setProperty_atomic_copy`, `_objc_setProperty_nonatomic_copy` (store `r2` at `self + r3`) and
`_objc_getProperty` (`self`, `_cmd`, `offset` in `r2`). Ownership is identity in this runtime, so the reference the
caller passes is the value the getter must answer.

`run_emu_06.log`: `stopped (` appears exactly once, and it is the libswiftCore `loadView` stop below - the
`setSoundPreferenceChangeHandler:` abort is gone. `NULL-PAGE BRANCH` 0, `UDF trap` 0, host `CRASH` 0.

## `vpush`/`vpop` on ARM: the frame that leaked 8 bytes per spilled double

The `loadView` abort (`stopped (push at pc=0x737fff68 ... imp=0x100aec48 sel=loadView)`) was not the metadata
allocator and not UIKit. Two measurements settled it:

* `LOADER_ARMV7_TRACE_PC=20120140` showed the call into `_swift_allocateGenericValueMetadata` returning
  `r0 = 0x44014464` - a real arena pointer, so the metadata cache was never on the stack.
* `LOADER_WATCH_RANGE=737ffd40-737ffd90` showed the actual frame words:

```
[wmem] store addr=0x737ffd58 r4  from_pc=0x20120164      push {r4,r7,lr}   -> sp = 0x737ffd58
[wmem] store addr=0x737ffd5c r7  from_pc=0x20120164
[wmem] store addr=0x737ffd60 lr=0x20197c43 from_pc=0x20120164
[wmem] load  addr=0x737ffd60 r4  from_pc=0x2012018c      pop  {r4,r7,pc}  -> read one word too high
[wmem] load  addr=0x737ffd68 pc  from_pc=0x2012018c
```

Between them the code runs `vpush {d8}` ... `vpop {d8}`. The push moved sp by 12 and the vpush by **0**, while the
vpop moved sp by 8 - so the epilogue popped its return address from the slot above its frame and control left for a
stack word (which is what the "push overlaps the live frame" report was seeing).

Two decoder defects in `src/loader/armv7.cpp`, both in the ARM VFP path:

1. The `VLDR/VSTR` guard (`(instr & 0x0F000F00) == 0x0D000B00/0x0D000A00`) did not require `W` (bit 21) to be 0, so
   `vpush {d8}` (`ed2d8b02`, W=1) was taken as a single-register store to `sp-8` with no writeback. Fixed by
   requiring `W == 0`, which lets the VLDM/VSTM forms fall through.
2. The VLDM/VSTM class guard matched only `bits 27-24 == 1100`, which is the *load* half of the class; `vpush`
   (`ed2d8b02`) is `1101` and was dropped. Widened to `bits 27-25 == 110` (`0x0E000000`), keeping the existing
   `bit 4 == 0` constraint and the VLDR/VSTR branch ahead of it.

Verified in `run_emu_11.log` (fresh emulator run, hard-killed stale loader first):

```
[APP] setRootViewController: Calculator.CalculatorController view=0x50019e68 window=0x50019a18 subviews-before=0
[APP] setRootViewController: window subviews now 1 (view superview=0x50019a18)
[armv7] objc_msgSend(0x50019a18, makeKeyAndVisible)
[armv7] objc_msgSendSuper2(0x50019a68 : 0x10104e28, viewDidLoad)
```

* The window (non-zero, `0x50019a18`) takes the root view, and `makeKeyAndVisible` is reached with it.
* `CalculatorController -viewDidLoad` runs; the previous `sp=0xfffffff8` / stack-walk abort is gone.
* `NULL-PAGE BRANCH` 0, host `CRASH` 0, all 10 framework images `0 unresolved`.

### What is left

Every remaining abort is now the guest's own Swift trap, not ours: `stopped (swift trap)` 220 times and `UDF trap`
3 times, at `0x1008ae94` (lr == pc), `0x100db2a4` and `0x1009ad18` - `udf #0xdefe` is Swift 2's `_Trap`
(fatalError / unexpected-error path). The first fires inside `DisplayViewController -loadView` after 14294 steps and
the second inside `-updateExpressionViewWithNewDisplayValue:animated:`, so the app is now running layout code and
failing a Swift condition, rather than the loader corrupting its stack. `application:didFinishLaunchingWithOptions:`
still does not return and no frame is painted yet; the next layer is those three traps.

## The `image+0x8ae94` trap: a nil collection read, not the object allocator

The `_swift_allocObject(meta=0x201c0568, size=24)` -> `objc_msgSend(_, hash)` hypothesis is **refuted**. The log shows
both allocations returning real arena pointers (`-> 0x4401c748`, `-> 0x4401c768`) and both `-hash` sends running to
completion; nothing collides, and the trap happens later with a different subject.

The trap site is a shared `_Trap` trampoline (`image+0x8ee4c..+0x8ee98`, a run of `e7ffdefe`), and the only two
branches into it are guards:

```
8ebbc: ldr r5, [r11, #0x10]      ; capacity/count field of the object in r11
8ebc0: cmp r5, #0
8ebc4: blt 0x8ee4c               ; negative -> other exit
...
8ebfc: adds r0, r0, r2, lsl #3
8ec00: adc  r1, r1, r2, lsr #29
8ec04: cmp r5, #0
8ec08: beq 0x8ee98               ; r5 == 0 -> udf #0xdefe
```

The trap context from `run_emu_11.log` supplies the values:

```
UDF trap 0xdefe at pc=0x1008ae94 r0=0 r1=0x2302e370(_TtPSs9AnyObject_) r3=0xdaebe008 r4=3 r6=0x4401c6d8 r9=4 r11=0x00000000
trap stack sp+08 = 0x4401b638  sp+0c = 2  sp+10 = 1  sp+1c = 0x2302e370
```

`r11` is 0, so the `ldr r5, [r11, #0x10]` read the null page (which answers 0), and `r5 == 0` took the trap branch.
Registers are not cleared on the trap path (r1/r3/r6/r10 all hold live values), so this is the real state: a
collection-typed value in `r11` is **nil** where `-loadView` treats it as non-nil - the force-unwrap class of trap, not
an allocator, decoding or hashing bug. The loader is executing the instruction correctly; the guest's own property is
unset at that point.

That moves the remaining work from the interpreter to the property: identify which stored property this method reads
through `r11` and which builder/setter never ran for it in the `CalculatorController` -> `DisplayViewController`
`-loadView` path (the same shape as the earlier `objc_setProperty*` gap, which is already fixed).

## The branch ledger: naming the trampoline's entry from recorded state

The `+0x8ae94` trap is the shared fatal path's tail (`mov r0,r8/r6/r11; bl _swift_unknownRelease/_swift_retain; udf`),
so the instruction before the trap is the trampoline's own `bl`, never the guard. `src/loader/armv7.cpp` now keeps a
32-entry branch ledger: `note_fetch`, the one place every executed instruction passes, records `(src, target, word)`
whenever the new pc is not the previous instruction's fall-through, and the UDF report prints the last 12 entries.
Diagnostics only: no guest state changes.

`run_emu_13.log` (branch ledger enabled, otherwise the standard launch) names the entry into the trampoline:

```
[armv7]     1008ad4c (Calculator!(__TF10Calculator34postfixNotationStringForExpressionFPS_10Expression_SS+0x888))
          -> 1008ae7c (Calculator!(__TTWV10Calculator14ExpressionNodeSs23CustomStringConvertibleS_FS1_g11descriptionSS+0x44))
          word=ea00004a          ; `b +0x128`, an unconditional branch into the trap epilogue
[armv7]     1008ae80 -> 100fbfd0 word=eb01c452   ; bl _swift_unknownRelease
[armv7]     1008ae88 -> 100fbfa0 word=eb01c444   ; bl _swift_retain
[armv7]     1008ae90 -> 100fbfd0 word=eb01c44e   ; bl _swift_unknownRelease   (r0 = r11 = 0)
[armv7]     100fbfd0 -> 1008ae94 word=e59ff3f4   ; return lands on the trap word
[armv7] UDF trap 0xdefe at pc=0x1008ae94 lr=0x1008ae94 r11=0x00000000 r6=0x4401c6d8 r9=0x4
```

So the guard's failure is reached from `postfixNotationStringForExpression+0x888` by an unconditional `b` into the
trampoline, not by the conditional branch that reads `[r11,#0x10]`. That branch target is the fact the ledger adds;
which conditional produced it (and where its zero came from) is still open, so this section records only what the
log shows.

## `_swift_bufferAllocate` was unmodelled (fixed), and the fatal branch after it

The trampoline entry at `+0x8ad4c` is reached through a nil test the app applies to a Swift buffer. The producer is
named by the stub ledger, using the correct vm->guest mapping (guest = vm + 0x0FFFC000, so the call at vm `+0x8eaa0`
returns to guest `0x1008aaa4` and its stub is guest `0x100fbefc`, not `0x100ffefc`):

```
run_emu_12a.log:4905
[image stub] _swift_bufferAllocate at 100fbefc lr=1008aaa4 r0=4401b6a4 insn=e59ff3f4 slot=100fc2f8 val=201941bd
```

`_swift_bufferAllocate` appeared nowhere in this loader, so the guest ran the bundled runtime's own copy, whose slow
allocator answers 0 here; the caller then did `mov r11, r0` (vm `+0x8eaac`) with r11 = 0, and its second buffer test
(vm `+0x8ed38` `mov r5, r0` / `+0x8ed44` `cmp r5, #0` / `+0x8ed48` `bne` / `+0x8ed4c` `b +0x8ee7c`) took the shared
fatal epilogue, which releases r8/r6/r11 and executes the trap word.

Fix: `_swift_bufferAllocate(metadata, size, align)` is now modelled beside `_swift_allocObject` — a zeroed arena block
whose word 0 is the requested metadata (isa) and whose word 4 is `refCount = 1`, recorded in `g_malloc_sizes` so
`malloc_size` sizes the buffer — and the name is listed in `kModelledNames` so the app's binding to the bundled
runtime's export is answered by the loader instead of the runtime's allocator. `run_emu_14.log` shows 79 real
allocations (`[armv7] _swift_bufferAllocate(meta=…, size=…) -> 0x4401…`) and none returning 0.

That did not move the trap, so the buffer was not the value the fatal branch tests. The branch-comparison ledger for
that window (`run_emu_14.log`, trap at line 2890) shows the tested operand comes from the call at vm `+0x8ed34`:

```
[armv7]     1008ad34 (…postfixNotationStringForExpression…+0x870) -> 100fbd7c (…+0x1ac) word=eb01c416
[armv7]     100fbd7c -> 1008ad38 (…+0x874) word=e59ff3f4
[armv7] UDF trap 0xdefe at pc=0x1008ae94 r5=0x00000000 r11=0x00000000 r6=0x4401c6d8 r9=0x4
```

Guest `0x100fbd7c` is the `_memcmp` stub, and `_memcmp` is implemented in this loader, so the equality that selects
the fatal continuation is a real byte comparison — which operands compared equal is the next measurement
(`LOADER_ARMV7_CALL_TRACE=1` prints `[memcmp] lr=… a=… b=… len=… "…" vs "…" -> …`; the call's `lr` is `0x1008ad38`).
This section deliberately stops there: the buffer gap is closed and proven, the fatal predicate is not yet explained.

## The fatal predicate's operands (`[memcmp]` trace, run_emu_15a.log)

`LOADER_ARMV7_CALL_TRACE=1` on the standard launch prints the existing operand trace for the call whose return selects
the fatal branch. Every occurrence of it in the run is the same comparison, and it is always empty against empty:

```
run_emu_15a.log:3707
[stub] _memcmp lr=1008ad38 r0=2302e370 r1=2302e370 r2=00000000 sp=737ffdc0
run_emu_15a.log:3708
[memcmp] lr=0x1008ad38 a=0x2302e370 b=0x2302e370 len=0 "" vs "" -> 0
```

and again at lines 5642, 6539, 7508 and 9135 with the same three values (identical pointers, `len = 0`). The call site
is vm `+0x8ed30` `mov r0, r10` / `+0x8ed34` `bl _memcmp`, whose length operand is the word loaded at `+0x8ed1c`
`ldr r2, [sp, #0x14]` and whose second pointer is `ldr r1, [sp, #0x1c]`; both slots hold the same address, `0x2302e370`
(the constant block whose `+0x10` word starts `_TtPSs9AnyObject_`), and the length word is 0.

So the equality is **not** a `memcmp` model bug: `memcmp(p, p, 0)` is 0 on a device as well, and this loader's
`_memcmp` returns the same answer. The two operands are the *same empty string*, which means the guest is comparing a
string against itself because the two spilled slots it read (`sp+0x1c` and `sp+0x14`, in the frame at `sp=0x737ffdc0`)
were filled with one value and a zero length — i.e. the divergence is upstream of this instruction, in whatever
produced those two slots, not in the comparison.

That is where this document stops: the operand evidence is complete and quoted above, and it rules out the memcmp
model, a `n == 0` sign bug and a wrong-length pointer argument. It does not yet name the producer of the two identical
empty-string slots, so the fatal branch is still unexplained and the app still does not paint.

## The zero-length operand's writer chain (store trace, run_emu_16a.log)

The store trace windowed to the function (`LOADER_STORE_PC_LO=1008a900 LOADER_STORE_PC_HI=1008aeff`) names every
instruction that writes the two slots the `_memcmp` reads, for the call whose `sp` is `0x737ffdc0`:

```
run_emu_16a.log:3706
[spc] store 737ffddc = 2302e370 pc=1008abc8 word=e58d601c   ; str r6, [sp, #0x1c]   the "pointer" operand
run_emu_16a.log:3708
[spc] store 737ffdd4 = 00000000 pc=1008acac word=e58d1014   ; str r1, [sp, #0x14]   the length operand
```

Both slots are copies of ivars of the *same* receiver, `r5`, loaded at vm `+0x8eb38`/`+0x8eb3c`:

```
8eb38: ldr r6, [r5, #0x14]      ; -> sp+0x1c, the pointer
8eb3c: ldr r4, [r5, #0x18]      ; -> r4 -> sp+0x18 -> r1 -> sp+0x14, the length
```

and the length operand is copied from `sp+0x18` (`+0x8ec9c` `ldr r0, [sp, #0x18]` / `+0x8eca0` `mov r1, r0` /
`+0x8ecac` `str r1, [sp, #0x14]`), whose writer is `+0x8eb7c` `str r4, [sp, #0x18]`. So the length is `[self+0x18]`
and the pointer is `[self+0x14]` — a Swift `_StringCore`'s (start, count) pair — and both operands of the comparison
are read from that one receiver, with count 0 and start pointing at `0x2302e370`.

So the guest is comparing the receiver's own string against itself, and that string is empty. This is not a `memcmp`
model defect and not a wrong-spill in the armv7 model: the two slots are written by the two instructions quoted above
from ivars of a single object. The divergence is therefore upstream again — in whatever produced that object's
`+0x14`/`+0x18` as (empty, 0). That is the next link, and it is not yet named.

## What the receiver actually is (run_emu_17.log)

New diagnostic `LOADER_ARMV7_AT_PC=<hex>` dumps the register file and, for every register pointing at mapped memory, the
object identity and its first 16 words. With it set to the `ldr r6, [r5, #0x14]` site:

```
run_emu_17.log:2884
[atpc] pc=1008ab38 r0=00000000 r1=00000000 r2=00000001 r3=00000004 r4=00000004 r5=4401b638 r6=00000000
       r7=737ffdfc r8=00000000 r9=00000004 r10=44018538 r11=4401c6d8 r12=201aff6c sp=737ffdc0 lr=1008aaa4
run_emu_17.log:2885
[atpc]   r5=0x4401b638 _TtCSs23_ContiguousArrayStorage (guest class metadata as isa)
run_emu_17.log:2886
[atpc]   obj: 4401a610 00000001 00000000 00000002 00000004 2302e370 00000000 00000000 00000006 2302e370 …
run_emu_17.log:2891
[atpc]   r11=0x4401c6d8 _TtCSs28_NativeDictionaryStorageImpl (guest class metadata as isa)
run_emu_17.log:2892
[atpc]   obj: 4401b6a4 00000001 00000000 00000000 00000004 00000000 55555555 3ff55555 …
```

So the receiver is not a `_StringCore` and not a bridged `NSString`: it is a Swift 2 **`_ContiguousArrayStorage`**
(isa `_TtCSs23_ContiguousArrayStorage`), whose header reads `count = 0` at `+0x08` and `capacityAndFlags = 2` at
`+0x0c`, with element storage beginning at `+0x10` (`4`, `0x2302e370`, `0`, …). The words the comparison reads
(`+0x14 = 0x2302e370`, `+0x18 = 0`) are therefore element slots of that array, not string fields, and `r11` beside it
is a `_NativeDictionaryStorageImpl` whose `+0x10` is 0 — the word the earlier guard at `+0x8ebbc` reads.

That re-frames the open question: the guest is running a Dictionary/Array algorithm (`+0x8ebb4` computes
`r11 + index*20` bucket offsets), the array it indexes has `count = 0` while its capacity is 2, and the comparison
therefore lands on uninitialised element storage rather than on a missing string. Whether the `count = 0` is a device
value (an empty collection genuinely being probed) or a loader-side defect in how that storage's header was built is
the next link, and this run does not settle it.

## The once-primitives and the metadata-cache entry path (run_emu_18.log watch, run_emu_19.log run)

The watch tracer now prints the store PC *and* the instruction before it, each resolved to a symbol, plus the symbol
the store belongs to. `LOADER_ARMV7_WATCH=0x4401b638` (±64 bytes, so it covers `+0x04/+0x08/+0x0c/+0x14/+0x18`) on the
standard launch yields, quoted with their line numbers:

```
run_emu_18.log:3539
[watch] store 4401b630 = 00000000 from pc=201aff64 word=e59ff2d0 prev=2019c678 libswiftCore.dylib!(_swift_slowAlloc+0x3)
run_emu_18.log:3540
[watch] store 4401b634 = 00000000 from pc=201aff64 word=e59ff2d0 prev=2019c678 libswiftCore.dylib!(_swift_slowAlloc+0x3)
run_emu_18.log:3582
[watch] store 4401b630 = 00000034 from pc=201affc4 word=e59ff2d0 prev=2019efc8 libswiftCore.dylib!(_swift_getGenericClassObjCName+0x37)
run_emu_18.log:3612
[watch] store 4401b638 = 00000000 from pc=201afe74 prev=20197b84 libswiftCore.dylib!(
    __ZN13MetadataCacheIN12_GLOBAL__N_117GenericCacheEntryEE16addMetadataEntryE8EntryRefIS…)
run_emu_18.log:3634
[watch] store 4401b638 = d4913593 from pc=20197b88 word=00006005 prev=20197b84 libswiftCore.dylib!(GCC_except_table23+0x514)
```

That closes the watch-trace open item: `0x4401b638` is not an app object, it is libswiftCore `_swift_slowAlloc` storage
with a class-name string written around it by `_swift_getGenericClassObjCName`, and its word is written by
`MetadataCache<GenericCacheEntry>::addMetadataEntry`. The earlier `_TtCSs23_ContiguousArrayStorage` / `_StringCore`
claims are withdrawn.

### Code diff this turn (`src/loader/armv7.cpp`)

Both once-primitives now implement Darwin's three-state flag (0 = untried, `0xFFFFFFFE` while the initializer runs,
`0xFFFFFFFF` only after it returns) instead of marking the flag done before the call:

```cpp
static constexpr uint32_t kOnceInProgress = 0xFFFFFFFEu, kOnceDone = 0xFFFFFFFFu;
const uint32_t flag = cpu.r[0], arg = cpu.r[1], fn = cpu.r[2];
if (flag && fn) {
    const uint32_t state = mem32(flag, &ok);
    if (state == 0) {
        store32(flag, kOnceInProgress, &ok);
        call_guest_method(fn, arg, 0, nullptr, 0);
        store32(flag, kOnceDone, &ok);
    }
}
```

```cpp
static std::unordered_set<uint32_t> running, done;
if (token && fn && running.insert(token).second) {
    call_guest_method(fn, 0, 0, nullptr, 0);
    running.erase(token);
    done.insert(token);
}
```

Marking the flag done first made a re-entrant instantiation (a generic-metadata cache whose initializer lazily builds
another entry) see "done" and skip its own initializer, leaving that entry's metadata unbuilt.

### Result of that change (`run_emu_19.log`)

`didFinishLaunching` 5 (entered) and `makeKeyAndVisible` 1; `UDF trap` 3; `NULL-PAGE BRANCH` 0; host `CRASH` 0;
ten ` 0 unresolved` lines (all ten framework images clean); `drawRect` 0, `painted` 0. The trap did not relocate:

```
run_emu_19.log:3841
[armv7] UDF trap 0xdefe at pc=0x1008ae94 lr=0x1008ae94 r0=0x00000000 r1=0x2302e370 r2=0x00000000 r3=0xdaebe008 r4=0x00000003 r5=0x00000000 r6=0x4401c6e8
```

So the once-protocol fix was necessary but not sufficient; the open item is still the entry add/return convention.

## run_emu_43 attempt: self-verifying trap dumps (blocked on host build OOM)

Source change (`src/loader/armv7.cpp`, UDF trap site ~2228): the trap line now also prints the fetch history and the
three control transfers that led to the trap, so a trap states its own instruction and its own entry branch:

```
... sp=0x%08x lastpc=0x%08x lastword=%08x prevpc=0x%08x prevword=%08x
[armv7]   branch ledger, last 3 transfers:
```

together with the pre-existing `raw pc[..]=.. lr[..]=..` readback. The slide is `vm = pc - 0x0FFFC000`
(`0x100db2a4 - 0x0FFFC000 = 0xdf2a4`), which is why `0xdf2a4` reads back as `e7ffdefe`.

### Verified trap sites (armv7 slice, `--arch=armv7 --mcpu=cortex-a9`)

vm `0xdf2a4` (reported `pc=0x100db2a4 lr=0x100da72c`): `e7ffdefe  trap`, a standalone `udf` placed immediately
after the function epilogue `sub sp,r7,#24; pop {r8,r10,r11}; pop {r4,r5,r6,r7,pc}` (0xdf298-0xdf2a0). A cold-path
trap target, not reachable by fall-through.

vm `0x8ee94` (reported `pc=0x1008ae94 lr=0x1008ae94`, `r1=r10=0x2302e370` empty string):

```
8ee7c: mov r0,r8
8ee80: bl  0xfffd0        ; release
8ee84: mov r0,r6
8ee88: bl  0xfffa0        ; release
8ee8c: mov r0,r11
8ee90: bl  0xfffd0        ; final release; falls through only if this noreturn path returns
8ee94: e7ffdefe  trap
```

The same block has two other traps: `0x8ee4c` after the conditional `blo` at `0x8ee48`, and `0x8ee78` directly after
`pop {r4,r5,r6,r7,pc}` at `0x8ee74` (dead trap after epilogue).

Third site from `run_emu_42.log:6516`: `pc=0x1009ad18 lr=0x1009a26c` (vm `0x9ed18`), not yet disassembled.

### Blocker

`./build_cli.sh` fails in this environment before any run: `LLVM ERROR: out of memory` while generating IR for
`src/loader/android_loader.cpp` (`src/loader/guest_fde.hpp:116 guest_fde::put_sleb`), three consecutive attempts
(`build_43.log`, `build_43b.log`, `build_43c.log`, all exit 1, `clang frontend command failed due to signal`). The
monolithic clang invocation compiles ~25 TUs in one process. No `run_emu_43` log was produced and the device binary
was not replaced, so `run_emu_17`-`run_emu_42` and the IPA remain byte-identical.
