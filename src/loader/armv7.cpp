#include <execinfo.h>
// armv7: the first stage of 32-bit support. Loads a classic-dyld armv7 Mach-O into a reserved low arena, applies
// rebases and binds with 4-byte slots, then executes the ARM entry point under a small interpreter until guest code
// calls an imported symbol. Imports are trampolines in their own page, so a call is observable even though no iOS
// framework code exists yet.
#include "armv7.hpp"

#include <sys/mman.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <ctime>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>
#include <execinfo.h>

#include "../objc/objc_runtime.hpp"
#include "armv7_bridge.hpp"
#include "../app/app.hpp"
#include <deque>
#include <string>
#include <unordered_map>
#include <vector>

namespace armv7 {

// Diagnostics helper, defined with the class tables: names a guest-visible object by its isa.
std::string describe_guest_object(uint32_t addr);
bool register_dynamic_swift_class(uint32_t meta);
// True when an address is inside a guest image's __TEXT (defined with the class tables, used by the null-page trap).
bool is_guest_imp(uint64_t imp);
namespace {

constexpr uint32_t kImageHint = 0x10000000;
constexpr uint32_t kStubHint = 0x30000000;
constexpr uint32_t kHeapDefault = 0x40000000;
// Where the guest heap actually landed. The fixed address is only a preference; every heap address the guest sees comes
// from g_heap_base, so the window can move when this process already holds 0x40000000.
uint32_t g_heap_base = kHeapDefault;
constexpr uint32_t kStackHint = 0x70000000;
// The guest's main stack grows down from the top of this window; nested host-to-guest calls get slots at the bottom of
// it (call_guest_method), below anything the main run reaches. They used to share the top megabyte, and a deep
// libswiftCore frame (this launch reaches ~192 KB) then wrote over a nested call's saved return address: the guest
// returned into whatever word had landed in that slot, which is how a `swift_conformsToProtocol` epilogue jumped into
// host object memory. The two areas are separate windows now, and each nested call gets half a megabyte of its own.
constexpr uint32_t kStackSize = 128u << 20;        // the whole mapped window (sized for the slots below)
constexpr uint32_t kNestedStackLimit = 96u << 20;  // bottom 96 MB: nested-call slots only
// Each nested call gets its own slot, large enough for the deepest frame the app's Swift code reaches. A slot that is
// too small does not fail where it overflows: the frame keeps pushing downward into the *neighbouring* slot and the
// next return pops whatever the other frame left there - observed as `swift_conformsToProtocol` returning into a
// Calculator object (its saved lr slot, -0x10 from the frame top, had been overwritten by another call's local).
constexpr uint32_t kCallStackBytes = 4u << 20;
// The guest's malloc/operator new window, sized like the address space a device app actually gets rather than a token
// arena. libswiftCore builds its metadata caches (Lazy<MetadataCache<TupleCacheEntry>> and friends) with operator new
// and recycles them throughout a launch, so a small arena that never reuses blocks runs dry mid-launch; when it did,
// operator new answered 0, the guest stored through the null it got back and branched to it, which is how a run ended
// up executing app __DATA. The window sits below the UI arena and the side images, so 64 MB stays clear of all of them.
constexpr uint32_t kHeapSize = 64u << 20;
constexpr uint32_t kGuestStringMagic = 0x47535452;   // 'RTSG'
uint32_t g_heap_used = 0;
constexpr uint32_t kStubStride = 8;
constexpr uint32_t kMaxStubs = 4096;
constexpr uint32_t kPage = 4096;

struct Segment {
    std::string name;
    uint32_t vmaddr = 0, vmsize = 0, fileoff = 0, filesize = 0;
};

struct Section {
    std::string name, seg;
    uint32_t addr = 0, size = 0;
    uint32_t flags = 0, reserved1 = 0, reserved2 = 0;
};

struct Image {
    uint8_t* base = nullptr;
    uint32_t base_addr = 0;
    std::string path;   // as it was loaded, so a trap can name the image a guest pc belongs to
    uint32_t span = 0;
    uint32_t min_vm = 0;
    uint32_t entry = 0;
    bool entry_thumb = false;
    std::vector<Segment> segments;
    std::vector<Section> sections;
    // Symbols defined in this image. A bind to one of these is not an import: it resolves to guest code or data.
    std::unordered_map<std::string, uint32_t> defined;
    // (vmaddr, import name) for every entry of a __symbolstub1/__stubs section: the image's own stubs, which the guest
    // reaches directly (a dylib calling its own import jumps to one of these, not to the loader's stub page).
    std::vector<std::pair<uint32_t, std::string>> stub_names;
    // Weak-bind opcodes (dyld_info weak_bind_off/weak_bind_size). Swift dylibs reference several metadata patterns
    // this way, and skipping the stream leaves those pointers at their zero file value.
    uint32_t weak_off = 0, weak_size = 0;
};

struct Stub {
    uint32_t addr = 0;
    std::string name;
};

std::vector<Stub> g_stubs;
std::unordered_map<std::string, uint32_t> g_stub_by_name;

struct Region {
    uint32_t lo = 0, hi = 0;
    const char* what = "";
};
std::vector<Region> g_regions;

// Ring of the most recent guest calls, with the callee-saved register that carries an object across them. When a value
// shows up in a callee-saved register at the entry of a function that never assigns it, this is what names the frame it
// was inherited from.
struct FrameEnt { uint32_t pc, target, r6, r4; };
static FrameEnt g_frames[64];
static unsigned g_frame_at = 0;
static void frame_note(uint32_t pc, uint32_t target, uint32_t r6, uint32_t r4) {
    g_frames[g_frame_at++ & 63] = {pc, target, r6, r4};
}

// Ring of every write to r6 by the interpreter: which instruction, and the value before/after. A callee-saved register
// carries an object across calls, so the producing instruction is the one that changed it, not the one that saves it.
struct R6Ent { uint32_t pc, word, before, after; };
static R6Ent g_r6_ring[32];
static unsigned g_r6_at = 0;
static const Region* region_at(uint32_t a);
bool in_regions(uint32_t addr, uint32_t len);

static void r6_note(uint32_t pc, uint32_t word, uint32_t before, uint32_t after) {
    g_r6_ring[g_r6_at++ & 31] = {pc, word, before, after};
    // A register that takes a value whose low bits no address can use is worth naming at the write: the rolling ring only
    // keeps 32 entries, and by the time the value is used the producing instruction has usually been overwritten. Only
    // values that point into mapped memory are reported, so the budget goes to real handles instead of arithmetic
    // intermediates: any id this runtime hands out lives in a mapped region.
    const uint32_t base = after & ~15u;
    if ((after & 3u) && after >= 0x40000000u && in_regions(base, 4)) {
        static std::atomic<int> shown{0};
        if (shown.fetch_add(1) < 20) {
            const Region* r = region_at(pc);
            std::printf("[r6-write] pc=%08x (%s+0x%x) word=%08x before=%08x after=%08x base=%08x\n", pc,
                        r ? r->what : "no-region", r ? static_cast<unsigned>(pc - r->lo) : 0, word, before, after, base);
        }
    }
}
// Absolute addresses of symbols exported by side images (the bundled Swift runtime), and the byte ranges of every
// loaded image, so a guest call may cross from the app into the runtime.
std::unordered_map<std::string, uint32_t> g_extern;
std::vector<std::pair<uint32_t, uint32_t>> g_code_ranges;

// Every image the guest can see, in load order: the app first, then each runtime dylib. dyld answers
// _dyld_register_func_for_add_image with this list (see the shim), and the Swift runtime hangs its per-image
// registration off that callback.
std::vector<Image> g_loaded_images;

// Only __TEXT is executable in these images. Treating the whole mapping as code let a call whose IMP came out as a data
// address (a Swift vtable or witness slot the guest read as a function pointer) run object memory as instructions and
// stop somewhere unrelated; with the true code ranges such a call is reported at its own address instead.
static void add_code_segments(const Image& img) {
    // Only instruction sections are code. __TEXT also covers the Mach-O header and its load commands, and a branch
    // into that region decodes header bytes as instructions - the header even contains a word that decodes as
    // `udf #0xdefe`, so such a jump was reported as a Swift trap. The section's own attribute bits
    // (S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS) say which sections hold instructions, so no section
    // name is assumed here.
    for (const Section& s : img.sections) {
        if (!s.size || !(s.flags & 0x80000400u)) continue;
        const uint32_t lo = img.base_addr + (s.addr - img.min_vm);
        g_code_ranges.push_back({lo, lo + s.size});
    }
}

bool pc_is_code(uint32_t pc) {
    pc &= ~1u;
    for (const auto& r : g_code_ranges)
        if (pc >= r.first && pc < r.second) return true;
    return false;
}

// The last instruction the interpreter fetched. A stop whose pc is not code is only half the story: the load or branch
// that produced that pc is what has to be named, and it is one instruction back.
static uint32_t g_last_pc = 0, g_last_word = 0, g_last_prev_pc = 0, g_last_prev_word = 0;
// A Swift trap (`udf #0xdefe`) cannot be returned from when its link register is not a call site. Track the last trap
// pc and how often it repeated inside the current guest call, so a trap that keeps re-entering itself ends the call
// instead of spinning until the step budget runs out.
static uint32_t g_trap_spin_pc = 0, g_trap_spin_hits = 0;

// Branch ledger. Swift's trap trampolines are shared: the `udf` sits at the end of a release sequence
// (`mov r0,r11; bl _swift_unknownRelease; udf`), so the instruction before the trap is the trampoline's own `bl`,
// not the guard that jumped in. Recording every control transfer names the branch whose target is the trampoline,
// and with it the guarded function whose register the failed check read.
std::string describe_guest_address(uint32_t addr);
struct BrEnt { uint32_t src, target, word; };
static BrEnt g_br[32];
static unsigned g_br_at = 0;
void br_note(uint32_t src, uint32_t target, uint32_t word) {
    BrEnt& e = g_br[g_br_at & 31];
    e.src = src;
    e.target = target;
    e.word = word;
    ++g_br_at;
}
void br_dump(unsigned n) {
    if (!n) return;
    const unsigned have = g_br_at < 32 ? g_br_at : 32;
    if (n > have) n = have;
    std::printf("[armv7]   branch ledger, last %u transfers:\n", n);
    for (unsigned i = 0; i < n; ++i) {
        const BrEnt& e = g_br[(g_br_at - n + i) & 31];
        std::printf("[armv7]     %08x (%s) -> %08x (%s) word=%08x\n", e.src,
                    describe_guest_address(e.src).c_str(), e.target,
                    describe_guest_address(e.target).c_str(), e.word);
    }
}

// A jump into a mapped image region that is not __TEXT (typically the zero-filled __bss) runs data as instructions and
// then stops somewhere unrelated, which hides the instruction that made the jump. Name that instruction instead.
bool in_regions(uint32_t addr, uint32_t len);
static void note_executing_data(uint32_t pc, uint32_t lr, uint32_t sp) {
    if (pc_is_code(pc) || !in_regions(pc, 4)) return;
    static std::unordered_set<uint32_t> said;
    if (said.size() >= 24 || !said.insert(pc).second) return;
    std::printf("[armv7] executing data at 0x%08x (not __TEXT); came from 0x%08x (insn 0x%08x, before that 0x%08x/0x%08x), "
                "lr=0x%08x sp=0x%08x\n",
                pc, g_last_pc, g_last_word, g_last_prev_pc, g_last_prev_word, lr, sp);
}
static void note_fetch(uint32_t pc, uint32_t word) {
    // A pc that is not the fall-through of the previous instruction is a control transfer. Recording it at the one
    // place every executed instruction passes is what lets a trap inside a shared trampoline name its entry branch.
    if (g_last_pc && pc != g_last_pc + 4u && pc != g_last_pc + 2u) br_note(g_last_pc, pc, g_last_word);
    g_last_prev_pc = g_last_pc;
    g_last_prev_word = g_last_word;
    g_last_pc = pc;
    g_last_word = word;
}

// The bump allocator does not store block sizes, and Swift's buffers ask for them (`malloc_size`) to size their storage.
static std::unordered_map<uint32_t, uint32_t> g_malloc_sizes;

// LOADER_ARMV7_STUB_SURVEY: answer an unhandled C stub with 0 and keep going, printing each name once, so a single run
// enumerates every entry point the guest still needs instead of stopping at the first one.
static bool stub_survey() {
    static const bool on = std::getenv("LOADER_ARMV7_STUB_SURVEY") != nullptr;
    return on;
}

// Host -> guest calls in flight. A stop inside loadView has to say which method chain it happened under.
struct GuestCall {
    uint32_t imp, self, sel;
};
static std::vector<GuestCall> g_guest_calls;

extern "C" const char* app_armv7_describe_imp(uint32_t addr) __attribute__((weak));
extern "C" void app_set_guest_alloc(uint32_t (*fn)(uint32_t)) __attribute__((weak));

// Which method an implementation address belongs to, as the host runtime names it ("Class -selector:..."). A guest call
// can arrive with an unreadable selector (the caller passed 0), and the stop policy has to know whether the method is an
// initializer before it can decide what a cut-short call answers, so ask the registry instead of guessing.
static std::string method_name_for_imp(uint64_t imp) {
    const char* d = app_armv7_describe_imp ? app_armv7_describe_imp(static_cast<uint32_t>(imp) & ~1u) : nullptr;
    if (!d) return std::string();
    const std::string s = d;
    const size_t dash = s.find(" -");
    if (dash == std::string::npos) return std::string();
    const size_t end = s.find_first_of(" [", dash + 2);
    return s.substr(dash + 2, end == std::string::npos ? std::string::npos : end - dash - 2);
}


std::unordered_map<std::string, uint32_t> g_classes;   // guest Objective-C classes: name -> class_t host address
std::unordered_map<uint32_t, std::string> g_class_names;   // class_t host address -> name
std::unordered_map<uint32_t, std::string> g_class_import_names;   // _OBJC_CLASS_$_ bind stub -> class name
uint32_t g_swift_once = 0;
// The app binds its Swift imports to the addresses of the bundled runtime's own exports, so its retain/release/alloc
// calls never reach the import stubs this loader answers by name: they run the real libswiftCore code, which expects
// to find a Swift metadata pointer at object+0. Our objects (host UIKit objects, arena objects) are not Swift heap
// objects, and the app also passes sentinels like -1 through these calls. Route the exported entry points to the
// loader's faithful answers instead: retain/release are identity (nothing is ever freed here), tryRetain is true,
// retainCount is one, allocObject comes from the guest arena.
std::unordered_map<uint32_t, const char*> g_runtime_entries;   // (export address & ~1) -> import name
// Swift runtime entry points answered in host code; the stdlib cache behind them is a Lazy<MetadataCache<...>>
// full of atomics and function_ref callbacks that only exist to keep the map unique.
uint32_t g_swift_generic_meta[5] = {0, 0, 0, 0, 0};   // [0] = base, [1..4] = the small-argument entry points
uint32_t g_swift_alloc_generic_value = 0;
uint32_t g_swift_alloc_generic_class = 0;
std::unordered_map<std::string, uint32_t> g_generic_metadata;   // resolved _swift_once, bit 0 set when the runtime exports it as Thumb

// Real allocators never hand out 12 bytes: a 12-byte request gets a 16-byte block, so the last dword of a Swift
// 2 object header (which is 16 bytes on armv7) always fits. Our arena records the *requested* size, which made a
// guest store at <object>+0xc look like an out-of-memory access even though the host block has room for it. Allow
// that tail slack (allocator granularity) for every region so the model matches the host heap.
constexpr uint32_t kRegionSlack = 8;
bool in_regions(uint32_t addr, uint32_t len) {
    if (addr + len < addr) return false;
    // The start address must itself be inside the region: the end of a region is the first byte past its mapping, and
    // accepting it (through the slack allowance for accesses that straddle the end) made a read of exactly r.hi fault
    // inside mem8 (runs 144-156: `_memmove` with src 0x2034c000 = the end of the swiftCore mapping).
    for (const Region& r : g_regions)
        if (addr >= r.lo && addr < r.hi && addr + len <= r.hi + kRegionSlack) return true;
    return false;
}

uint32_t rd32(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}

uint16_t rd16(const uint8_t* p) {
    uint16_t v;
    std::memcpy(&v, p, 2);
    return v;
}

// A guest access outside every region stops the guest method. Print where the address sits relative to the map so the
// next run says whether it is a gap between two host blocks or just past the end of one (the two need different fixes).
void report_region_miss(uint32_t addr, uint32_t len) {
    static int misses = 0;
    if (misses >= 6) return;
    ++misses;
    const Region* below = nullptr;
    const Region* above = nullptr;
    for (const Region& r : g_regions) {
        if (r.hi <= addr && (!below || r.hi > below->hi)) below = &r;
        if (r.lo > addr && (!above || r.lo < above->lo)) above = &r;
    }
    std::printf("[armv7] miss %08x+%u: below=%s[%08x..%08x] above=%s[%08x..%08x]\n", addr, len,
                below ? below->what : "-", below ? below->lo : 0, below ? below->hi : 0,
                above ? above->what : "-", above ? above->lo : 0, above ? above->hi : 0);
}

// A guest that reads or writes through a nil pointer is saying "no object": Objective-C sends messages to nil and Swift
// reads through nil slots as ordinary control flow. The first page answers with zero and drops stores (it cannot be
// mapped: mmap_min_addr forbids it), instead of ending the run at the first such access.
static bool g_nil_page_seen[4] = {false, false, false, false};
static bool nil_page(uint32_t addr) {
    if (addr >= 0x1000) return false;
    const int bucket = addr < 4 ? 0 : addr < 0x40 ? 1 : addr < 0x400 ? 2 : 3;
    if (!g_nil_page_seen[bucket]) {
        g_nil_page_seen[bucket] = true;
        std::printf("[armv7] nil access at 0x%08x: answered with zero\n", addr);
    }
    return true;
}

// Every conformance range handed to the runtime. A lookup can then be checked against the bytes that were registered,
// and against the words the runtime actually reads while it runs, instead of against what a record is assumed to be.
static std::vector<std::pair<uint32_t, uint32_t>> g_conformance_ranges;

// Reads of the registered conformance ranges while a lookup is in flight, carried by LOADER_ARMV7_CALL_TRACE. Which
// record addresses the runtime visits decides between a stride/layout defect and a type-comparison defect.
static bool g_conforms_tracking = false;
static uint32_t g_conforms_reads[8192];
static unsigned g_conforms_read_at = 0;

static void note_conforms_read(uint32_t addr) {
    bool inside = false;
    for (const auto& rg : g_conformance_ranges)
        if (addr >= rg.first && addr < rg.second) { inside = true; break; }
    if (!inside) return;
    for (unsigned k = 0; k < g_conforms_read_at; ++k)
        if (g_conforms_reads[k] == addr) return;
    if (g_conforms_read_at < 8192) g_conforms_reads[g_conforms_read_at++] = addr;
}

// One policy for accesses that do not land in guest memory: the loader's own mapping table is the test. Anything
// outside every guest mapping - the host region the loader owns (arena, object headers, a record backing storage) or a
// truncated/invented pointer - is a missing facility: reads answer 0 with ok=true, writes are dropped with ok=true, and
// the guest call continues. Addresses inside a guest mapping are untouched and keep their exact current semantics.
static bool outside_guest_mapping(uint32_t addr) { return !in_regions(addr, 1); }

uint32_t mem32(uint32_t addr, bool* ok) {
    if (nil_page(addr)) { *ok = true; return 0; }
    if (!in_regions(addr, 4)) {
        // A word read through a pointer that lives in this process's own heap (a host object field the guest was handed)
        // is the same class of request as a missing import: the rest of this loader answers those with "nothing
        // happened" so the guest's caller keeps running instead of having its whole call truncated. Answer 0 and let it
        // continue; real guest-memory faults still stop through the branch and transfer checks elsewhere.
        // This process's own arena and object headers live below the first guest image, which starts at 0x10000000;
        // every guest mapping (images, stack, heap, side libraries) is at or above it, so the split is the loader's
        // memory model, not a per-app constant.
        if (outside_guest_mapping(addr)) {   // outside every guest mapping: missing facility, answer and continue
            if (std::getenv("LOADER_HOSTREAD")) {
                static std::atomic<int> said{0};
                if (said.fetch_add(1) < 20) std::printf("[hostread] 0x%08x -> 0 (host region)\n", addr);
            }
            *ok = true;
            return 0;
        }
        *ok = false;
        report_region_miss(addr, 4);
        return 0;
    }
    if (g_conforms_tracking) note_conforms_read(addr);
    return rd32(reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(addr)));
}

uint8_t mem8(uint32_t addr, bool* ok) {
    if (nil_page(addr)) { *ok = true; return 0; }
    if (!in_regions(addr, 1)) {
        // Same policy as mem32: a read through a pointer into this process's own heap answers 0 and lets the guest
        // caller continue instead of truncating its whole call. Guest mappings all live at or above 0x10000000.
        if (outside_guest_mapping(addr)) {   // outside every guest mapping: missing facility, answer and continue
            *ok = true;
            return 0;
        }
        *ok = false;
        return 0;
    }
    return *reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(addr));
}

uint16_t mem16(uint32_t addr, bool* ok) {
    if (nil_page(addr)) { *ok = true; return 0; }
    if (!in_regions(addr, 2)) {
        if (outside_guest_mapping(addr)) {   // outside every guest mapping: missing facility, answer and continue
            *ok = true;
            return 0;
        }
        *ok = false;
        return 0;
    }
    return rd16(reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(addr)));
}

// LOADER_ARMV7_WATCH=<hex>: report guest stores near one address, to catch a corrupted global.
// LOADER_ARMV7_WATCH_VALUE=<hex>: report every guest store of that exact word, which names the instruction that
// materialised a bad value without depending on a stack address that shifts between runs.
uint32_t g_watch = 0;
uint32_t g_watch_value = 0;
// The register file of the instruction currently executing. A store watch prints it so the instruction that writes a
// field is reported with the source operand's *value* and not just its pc.
static uint32_t g_step_r[16];
void watch_note(uint32_t addr, uint32_t v) {
    if (g_watch_value && v == g_watch_value)
        std::printf("[watchv] store %08x = %08x from pc=%08x word=%08x\n", addr, v, g_last_pc, g_last_word);
    if (!g_watch) return;
    if (addr + 64 < g_watch || addr > g_watch + 64) return;
    // The store PC alone names the instruction but not the caller frame: printing the instruction before it, and
    // resolving both to a symbol, is what names the call whose return built this word.
    std::printf("[watch] store %08x = %08x from pc=%08x word=%08x prev=%08x %s call=%s\n", addr, v, g_last_pc,
                g_last_word, g_last_prev_pc, describe_guest_address(g_last_prev_pc).c_str(),
                describe_guest_address(g_last_pc).c_str());
    std::printf("[watch]   regs r0=%08x r1=%08x r2=%08x r3=%08x r4=%08x r5=%08x r6=%08x r7=%08x r8=%08x r9=%08x "
                "r10=%08x r11=%08x r12=%08x\n",
                g_step_r[0], g_step_r[1], g_step_r[2], g_step_r[3], g_step_r[4], g_step_r[5], g_step_r[6],
                g_step_r[7], g_step_r[8], g_step_r[9], g_step_r[10], g_step_r[11], g_step_r[12]);
}

// A bounded ring of the last executed instructions with the state each ran in: pc, the word at that pc, whether it ran
// as ARM or Thumb, and lr/sp. When control leaves the loaded image's text, dumping this names the branch mechanism
// (the word at each recorded pc) instead of guessing at it. LOADER_ARMV7_RING=1 prints it at the boundary.
struct RingEnt { uint32_t pc, word, lr, sp; uint8_t thumb; };
RingEnt g_ring[64];
unsigned g_ring_count = 0;
void ring_note(uint32_t pc, uint32_t word, bool thumb, uint32_t lr, uint32_t sp) {
    RingEnt& e = g_ring[g_ring_count % 64];
    e.pc = pc; e.word = word; e.lr = lr; e.sp = sp; e.thumb = thumb ? 1 : 0;
    ++g_ring_count;
}
void ring_dump() {
    if (!std::getenv("LOADER_ARMV7_RING")) return;
    const unsigned n = g_ring_count < 64 ? g_ring_count : 64;
    std::printf("[ring] %u transfers, oldest first:\n", n);
    for (unsigned i = 0; i < n; ++i) {
        const RingEnt& e = g_ring[(g_ring_count - n + i) % 64];
        std::printf("[ring]   pc=%08x word=%08x %s lr=%08x sp=%08x\n", e.pc, e.word, e.thumb ? "T" : "A", e.lr, e.sp);
    }
}

// LOADER_ARMV7_STACK_TRACE=1 reports every block push/pop so a mismatched frame shows up as a sp delta.
void stack_note(const char* what, uint32_t before, uint32_t after, uint32_t list) {
    static const bool on = std::getenv("LOADER_ARMV7_STACK_TRACE") != nullptr;
    if (!on) return;
    std::printf("[stk] %s sp %08x -> %08x list=%08x\n", what, before, after, list);
}

void store16(uint32_t addr, uint16_t v, bool* ok) {
    if (nil_page(addr)) { *ok = true; return; }
    if (!in_regions(addr, 2)) { *ok = false; return; }
    watch_note(addr, v);
    std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(addr)), &v, 2);
}

void odd_store_note(uint32_t addr, uint32_t v);

// A bounded ledger of host-to-guest call entries and exits: depth, imp, the stack slot's base and the sp the call
// started with. Two live entries at one depth is the situation that lets a second call's frames overwrite the first
// call's saved return address, so the stop report can show whether it happened instead of inferring it.
struct CallEvent { uint32_t imp, sp, slot; uint16_t depth; uint8_t enter; };
static CallEvent g_call_events[64];
static unsigned g_call_event_at = 0;

static void note_call_event(uint32_t imp, uint32_t sp, uint32_t slot, uint32_t depth, bool enter) {
    g_call_events[g_call_event_at & 63] = {imp, sp, slot, static_cast<uint16_t>(depth), static_cast<uint8_t>(enter ? 1 : 0)};
    ++g_call_event_at;
}

static void dump_call_events() {
    const unsigned n = g_call_event_at < 64 ? g_call_event_at : 64;
    std::printf("[call-ledger] %u events:\n", g_call_event_at);
    for (unsigned k = 0; k < n; ++k) {
        const CallEvent& e = g_call_events[(g_call_event_at - n + k) & 63];
        std::printf("[call-ledger] %s depth=%u imp=0x%08x sp=0x%08x slot=0x%08x\n", e.enter ? "enter" : "exit ", e.depth,
                    e.imp, e.sp, e.slot);
    }
}

// A ring of the last stores into the guest stack, with the instruction that made each one. A saved return address that
// comes back as an object is written by some frame's push; naming that push (and the frames around it) is the only way to
// tell a re-entered call from a stack the guest itself shifted.
struct StackStore { uint32_t addr, val, pc; };
static StackStore g_stack_stores[65536];
static unsigned g_stack_store_at = 0;

// Prints the recorded stack stores whose address is in the window around the caller's sp: the frame a bad return address
// came from, and the pushes that built it.
// Host object blocks, kept separately from g_regions because the interpreter tests them on every instruction: no string
// comparison, and no chance of a stale name matching.
static std::vector<std::pair<uint32_t, uint32_t>> g_host_ranges;

// True when the address is inside a block that holds host objects. Those are data: an isa, a boxed handle, a table slot
// or a vtable word can name one, but no instruction ever lives there.
static bool in_host_object_block(uint32_t pc) {
    for (const auto& r : g_host_ranges)
        if (pc >= r.first && pc < r.second) return true;
    return false;
}

// Every instruction after which the stack pointer moved *up* (a pop, `add sp`, or a frame restore), with the pc that did
// it. Guest frames only unwind in that direction, so this ledger shows which returns put sp where: an sp that climbs
// above the entry of a still-live frame is the transfer that lets two frames share one region.
struct SpEvent { uint32_t pc, lr, from, to; unsigned call; };
static SpEvent g_sp_events[1024];
static unsigned g_sp_event_at = 0;
// Identity of the guest execution that is running: a new number for every host-to-guest call, so two chains that share
// one stack region can be told apart in the ledger instead of looking like one impossible chain.
static unsigned g_call_serial = 0;
static unsigned g_current_call = 0;

// The sp an instruction sees must be the sp the previous instruction left. Anything in between - a stub handler, a
// message-send answer, a nested guest call returning, a bridge entry - that changes it moves a live frame, and the frame
// it lands in then has its saved registers overwritten. Name the handoff rather than letting the next pop read them.
static uint32_t g_sp_seen = 0;
static uint32_t g_sp_seen_pc = 0;

static void note_sp_step(uint32_t pc, uint32_t lr, uint32_t from, uint32_t to) {
    if (g_sp_seen && from != g_sp_seen) {
        static std::atomic<int> said{0};
        if (said.fetch_add(1) < 12)
            std::printf("[sp-moved] after pc=0x%08x sp was 0x%08x, next instruction pc=0x%08x sees 0x%08x (call=%u)\n",
                        g_sp_seen_pc, g_sp_seen, pc, from, g_current_call);
    }
    g_sp_seen = to;
    g_sp_seen_pc = pc;
    if (to == from) return;
    g_sp_events[g_sp_event_at & 1023] = {pc, lr, from, to, g_current_call};
    ++g_sp_event_at;
}

// Live frames of the guest execution that is running. A frame owns the words from its entry sp down to the lowest sp it
// has used; a push whose written range meets a different live frame's words is two live frames on one region, which is
// the state that lets a return address be replaced by a local. Each push/pop's range comes from the instruction's own
// decoded stack delta (sp before and after), never from an accumulated count.
struct LiveFrame { uint32_t entry, low, pc; };
static LiveFrame g_live_frames[64];
static unsigned g_frame_count = 0;

// True when the instruction that just ran stored its own return address into the words it reserved: that is what makes a
// range of stack a call frame (a scratch `sub sp` reserves words but saves no return address). The stored value is a code
// address, which a saved register holding a pointer to data is not.
static bool step_saved_return_address(uint32_t pc, uint32_t sp_after, uint32_t sp_before) {
    if (!pc_is_code(pc)) return false;   // only a guest instruction can enter a guest frame
    const unsigned n = g_stack_store_at < 65536 ? g_stack_store_at : 65536;
    for (unsigned k = 0; k < n && k < 8; ++k) {
        const StackStore& st = g_stack_stores[(g_stack_store_at - 1 - k) & 65535];
        if (st.pc != pc) continue;
        if (st.addr < sp_after || st.addr >= sp_before) continue;
        if (pc_is_code(st.val)) return true;
    }
    return false;
}

static bool note_frame_step(uint32_t pc, uint32_t sp_before, uint32_t sp_after, std::string& why) {
    if (sp_after == sp_before) return true;
    if (sp_after < sp_before) {
        // The words this instruction wrote are [sp_after, sp_before).
        for (unsigned i = 0; i < g_frame_count; ++i) {
            const LiveFrame& f = g_live_frames[i];
            if (sp_after < f.entry && f.low < sp_before && sp_before != f.low) {
                char buf[256];
                std::snprintf(buf, sizeof buf,
                              "push at pc=0x%08x writing 0x%08x-0x%08x overlaps the live frame entered at 0x%08x "
                              "(low 0x%08x, entered from pc=0x%08x)",
                              pc, sp_after, sp_before, f.entry, f.low, f.pc);
                why = buf;
                return false;
            }
        }
        // A new frame starts only where a return address was saved; anything else is scratch inside the frame that is
        // already running, so it extends that frame's words instead of inventing a frame boundary.
        if (step_saved_return_address(pc, sp_after, sp_before) && g_frame_count < 64)
            g_live_frames[g_frame_count++] = {sp_before, sp_after, pc};
        else if (g_frame_count && sp_after < g_live_frames[g_frame_count - 1].low)
            g_live_frames[g_frame_count - 1].low = sp_after;
        return true;
    }
    // Unwinding. A frame whose return address was saved is closed by the pop that lands on its entry; a rise that passes
    // an entry while still inside an ancestor's words is that frame being left by a longer sequence (a saved-lr push at a
    // scratch boundary, a vpush/vpop pair), so close it and keep the remaining chain rather than treating it as broken:
    // the word maps of real closure and of this model differ at the boundaries, and a wrong abort here stops view setup
    // before any content exists. The chain is only reset when nothing live contains the new sp.
    while (g_frame_count && sp_after > g_live_frames[g_frame_count - 1].entry) --g_frame_count;
    if (g_frame_count && sp_after == g_live_frames[g_frame_count - 1].entry) --g_frame_count;
    if (!g_frame_count) why.clear();
    return true;
}

// Only the moves that touch the window around the stop: how sp reached a frame is a local question, and the whole
// history of a launch fills any ring.
// The last moves of the current call, shown regardless of where they are: how the frame that is about to be popped was
// built is a question about the order of the chain, not about one address window.
static void dump_sp_events(uint32_t sp) {
    const unsigned n = g_sp_event_at < 1024 ? g_sp_event_at : 1024;
    unsigned shown = 0;
    std::printf("[sp-ledger] %u stack moves, last 44 of call %u (stop sp=0x%08x):\n", g_sp_event_at, g_current_call, sp);
    for (unsigned k = n; k-- > 0 && shown < 44;) {
        const SpEvent& e = g_sp_events[(g_sp_event_at - n + k) & 1023];
        if (e.call != g_current_call) continue;
        std::printf("[sp-ledger] call=%u pc=0x%08x lr=0x%08x sp 0x%08x -> 0x%08x\n", e.call, e.pc, e.lr, e.from,
                    e.to);
        ++shown;
    }
}

// Entry sp of every guest call and return, recorded only with LOADER_SP_BOUNDARY=1. A handoff that arrives on the wrong
// sp is invisible in a stack-move ledger that only shows deltas; what a boundary needs is the sp the callee was entered
// with and the site and lr that produced it, so a mismatch can be named as the transition that carried it.
// Paired log for the Swift conformance lookup, carried by LOADER_ARMV7_CALL_TRACE. Instrumentation only: it records what
// the guest asks _swift_conformsToProtocol and what comes back, so a miss can be read as "request and registered record
// disagree in this field" instead of inferred from section bytes. It changes no state and stops nothing.
struct ConformsRequest { unsigned call; uint32_t ret, metadata, protocol; };
static ConformsRequest g_conforms_requests[8];
static unsigned g_conforms_request_n = 0;
static uint32_t g_conforms_fn = 0;   // _swift_conformsToProtocol, from the export table

// Every conformance range handed to the runtime, so a lookup request can be checked against the bytes that were actually
// registered instead of assumed. Diagnostic only (LOADER_ARMV7_CALL_TRACE).

static void note_conforms_request(uint32_t pc, uint32_t r0, uint32_t r1, uint32_t lr) {
    static const bool on = std::getenv("LOADER_ARMV7_CALL_TRACE") != nullptr;
    if (!on || !g_conforms_fn || (pc & ~1u) != (g_conforms_fn & ~1u)) return;
    g_conforms_tracking = true;
    g_conforms_read_at = 0;
    if (const bool scan = std::getenv("LOADER_ARMV7_CALL_TRACE") != nullptr) {
        (void)scan;
        unsigned hits = 0, words = 0;
        for (const auto& rg : g_conformance_ranges) {
            for (uint32_t a = rg.first; a + 4 <= rg.second; a += 4) {
                bool sok = true;
                const uint32_t w = mem32(a, &sok);
                if (!sok) break;
                ++words;
                if (w != r1) continue;
                ++hits;
                if (hits <= 4)
                    std::printf("[conforms] scan protocol=0x%08x present at 0x%08x (range 0x%08x..0x%08x)%c", r1, a,
                                rg.first, rg.second, 10);
            }
        }
        std::printf("[conforms] scan protocol=0x%08x: %u word hits in %zu ranges (%u words scanned)%c", r1, hits,
                    g_conformance_ranges.size(), words, 10);
    }
    if (g_conforms_request_n < 8)
        g_conforms_requests[g_conforms_request_n++] = {g_current_call, lr, r0, r1};
    std::printf("[conforms] request metadata=0x%08x protocol=0x%08x lr=0x%08x call=%u%c", r0, r1, lr,
                g_current_call, 10);
}

static void note_conforms_return(uint32_t pc, uint32_t r0) {
    for (unsigned k = 0; k < g_conforms_request_n; ++k) {
        const ConformsRequest q = g_conforms_requests[k];
        if (q.call != g_current_call || (pc & ~1u) != (q.ret & ~1u)) continue;
        g_conforms_tracking = false;
        {
            unsigned probe_hits = 0, probe_seen = 0;
            for (const auto& rg : g_conformance_ranges) {
                for (uint32_t a = rg.first; a + 4 <= rg.second; a += 4) {
                    bool pok = true;
                    if (mem32(a, &pok) != q.protocol) continue;
                    ++probe_hits;
                    bool visited = false;
                    for (unsigned k = 0; k < g_conforms_read_at; ++k)
                        if (g_conforms_reads[k] == a) { visited = true; break; }
                    if (visited) ++probe_seen;
                    if (probe_hits <= 6)
                        std::printf("[conforms] record 0x%08x carries the protocol: visited=%d off=0x%x mod12=%u mod16=%u%c", a,
                                    visited ? 1 : 0, a - rg.first, (a - rg.first) % 12u, (a - rg.first) % 16u, 10);
                }
            }
            {
        // The two components the runtime's cache key is built from, derived exactly as the runtime derives them
        // (Metadata::getClassObject / Metadata::getGenericPattern read only metadata words), plus the metadata header,
        // so a miss can be attributed to one of the two instead of guessed.
        bool mok = true;
        const uint32_t kind = mem32(q.metadata, &mok);
        const uint32_t class_object = (kind > 0x41u) ? 0u : (kind == 0x0eu ? mem32(q.metadata + 4, &mok) : (kind == 0u ? q.metadata : 0u));
        uint32_t pattern = 0;
        if (kind == 1u || kind == 2u) {
            const uint32_t d = mem32(q.metadata + 4, &mok);
            if (d) pattern = mem32(d + 0x18, &mok);
        } else if (kind == 0u && (mem8(q.metadata + 0x10, &mok) & 1u)) {
            const uint32_t d = mem32(q.metadata + 0x2c, &mok);
            if (d) pattern = mem32(d + 0x18, &mok);
        }
        std::printf("[conforms] key metadata=0x%08x kind=0x%x class_object=0x%08x pattern=0x%08x words=%08x %08x %08x %08x %08x %08x%c",
                    q.metadata, kind, class_object, pattern, mem32(q.metadata, &mok), mem32(q.metadata + 4, &mok),
                    mem32(q.metadata + 8, &mok), mem32(q.metadata + 0xc, &mok), mem32(q.metadata + 0x10, &mok),
                    mem32(q.metadata + 0x14, &mok), 10);
    }
    std::printf("[conforms] walk: %u distinct words read in the registered ranges, %u of %u protocol records visited%c",
                        g_conforms_read_at, probe_seen, probe_hits, 10);
            for (unsigned k = 0; k < g_conforms_read_at && k < 10; ++k)
                std::printf("[conforms] visited 0x%08x%c", g_conforms_reads[k], 10);
        }
        std::printf("[conforms] answer=0x%08x metadata=0x%08x protocol=0x%08x call=%u%c", r0, q.metadata, q.protocol, q.call,
                    10);
        g_conforms_requests[k] = g_conforms_requests[--g_conforms_request_n];
        return;
    }
}

struct BoundaryEvent { uint32_t site, target, lr, sp_from, sp_to; unsigned call; };
static BoundaryEvent g_boundaries[4096];
static unsigned g_boundary_at = 0;

static void note_boundary(uint32_t site, uint32_t pc_after, uint32_t lr, uint32_t sp_from, uint32_t sp_to) {
    static const bool on = std::getenv("LOADER_SP_BOUNDARY") != nullptr;
    if (!on) return;
    const uint32_t n = site & ~1u, t = pc_after & ~1u;
    if (t == n + 2 || t == n + 4) return;   // straight-line: the step did not leave this instruction's path
    g_boundaries[g_boundary_at & 4095] = {site, t, lr, sp_from, sp_to, g_current_call};
    ++g_boundary_at;
}

static void dump_boundaries() {
    if (!g_boundary_at) return;
    const unsigned n = g_boundary_at < 4096 ? g_boundary_at : 4096;
    unsigned shown = 0;
    std::printf("[boundary] %u call/return transitions, last 48:%c", g_boundary_at, 10);
    for (unsigned k = n; k-- > 0 && shown < 48;) {
        const BoundaryEvent& b = g_boundaries[(g_boundary_at - n + k) & 4095];
        std::printf("[boundary] call=%u site=0x%08x -> 0x%08x lr=0x%08x sp 0x%08x -> 0x%08x%c", b.call, b.site, b.target,
                    b.lr, b.sp_from, b.sp_to, 10);
        ++shown;
    }
}

static void dump_recent_stack_stores(uint32_t sp) {
    const uint32_t lo = sp - 8u, hi = sp + 9u;
    const unsigned n = g_stack_store_at < 65536 ? g_stack_store_at : 65536;
    int shown = 0;
    // Newest first, only the exact slot: the question is which write replaced the saved return address, and that is the
    // last one before the pop.
    for (unsigned k = n; k-- > 0 && shown < 10;) {
        const StackStore& s = g_stack_stores[(g_stack_store_at - n + k) & 65535];
        if (s.addr < lo || s.addr >= hi) continue;
        std::printf("[stack-store] %08x <- %08x from pc=%08x\n", s.addr, s.val, s.pc);
        ++shown;
    }
}

// Set only while the interpreter is executing one guest instruction: store attribution follows the guest pc.
static bool g_in_guest_step = false;

// The guest's single exclusive monitor. ARMv7 resets it on every exclusive access, and a plain store to the monitored
// address clears it, so a STREX only succeeds while the monitor still names the address that LDREX read. Reporting every
// STREX as success let a read-modify-write that had already lost the monitor overwrite the newer value of the same word.
static uint32_t g_excl_addr = 0;
static bool g_excl_valid = false;

// Logging only: LOADER_STORE_PC_LO/HI and LOADER_STORE_PC2_LO/HI name guest pc ranges whose stores are printed, so a
// slot written by guest code can be attributed to the instruction that wrote it without changing any behaviour.
static uint32_t env_pc(const char* name, uint32_t fallback) {
    const char* e = std::getenv(name);
    return e ? static_cast<uint32_t>(std::strtoul(e, nullptr, 16)) : fallback;
}
static void store_pc_note(uint32_t addr, uint32_t v) {
    if (!g_in_guest_step) return;
    static const uint32_t a1 = env_pc("LOADER_STORE_PC_LO", 0xffffffffu), b1 = env_pc("LOADER_STORE_PC_HI", 0);
    static const uint32_t a2 = env_pc("LOADER_STORE_PC2_LO", 0xffffffffu), b2 = env_pc("LOADER_STORE_PC2_HI", 0);
    const bool hit = (g_last_pc >= a1 && g_last_pc <= b1) || (g_last_pc >= a2 && g_last_pc <= b2);
    if (!hit) return;
    static int n = 0;
    if (n++ < 600) std::printf("[spc] store %08x = %08x pc=%08x word=%08x\n", addr, v, g_last_pc, g_last_word);
}

void store32(uint32_t addr, uint32_t v, bool* ok) {
    if (nil_page(addr)) { *ok = true; return; }
    store_pc_note(addr, v);
    // Value-equality store watch, inline at the single store funnel: names every store that *writes* a given 32-bit
    // value (an arena/mirror pointer), with the executing guest pc and this process's caller, so a value that reaches
    // guest-visible state through the interpreter is attributed to the instruction that put it there.
    if (const char* vw = std::getenv("LOADER_WATCH_VAL")) {
        const uint32_t want = static_cast<uint32_t>(std::strtoul(vw, nullptr, 16));
        if (v == want)
            std::printf("[wval] dest=0x%08x value=0x%08x pc=0x%08x host_ra=%p\n", addr, v, g_last_pc,
                        __builtin_return_address(0));
    }
    if (!in_regions(addr, 4)) {
        // Missing-facility policy for writes, mirroring the read funnels: a store through a pointer this process owns
        // outside guest memory (loader arena, object headers, a record backing storage) is dropped and the guest caller
        // continues instead of having its call truncated. Guest mappings all live at or above 0x10000000, so stores into
        // real guest memory keep their existing semantics.
        if (outside_guest_mapping(addr)) {   // outside every guest mapping: missing facility, answer and continue
            *ok = true;
            return;
        }
        *ok = false;
        report_region_miss(addr, 4);
        return;
    }
    if (g_excl_valid && g_excl_addr == addr) g_excl_valid = false;
    // Only stores the interpreter executes are attributed to guest code. Host code writes into guest objects (and into
    // the guest stack, for trampolines) while a guest call is live, and recording those under the current guest pc made
    // a host address look like the site that built a stack frame.
    if (g_in_guest_step && addr >= kStackHint && addr < kStackHint + kStackSize) {
        g_stack_stores[g_stack_store_at & 65535] = {addr, v, g_last_pc};
        ++g_stack_store_at;
    }
    // A word written into a slot that carries bits an address cannot use (or that lands where an id is expected) is worth
    // naming at the store: this is where a value that later shows up as a broken handle actually enters guest memory.
    // The pc of the store is taken from the interpreter state (the guest pc actually executing) as well as the fetched-pc
    // history, and both the instruction words at that pc and the word at the value's base are printed, so the recorder
    // cannot mistake a host return address for the code that performed the store.
    if ((v & 3u) && v >= 0x40000000u) odd_store_note(addr, v);
    watch_note(addr, v);
    std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(addr)), &v, 4);
}

void store8(uint32_t addr, uint8_t v, bool* ok) {
    if (nil_page(addr)) { *ok = true; return; }
    if (!in_regions(addr, 1)) { *ok = false; return; }
    watch_note(addr, v);
    *reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(addr)) = v;
}

bool map_fixed(uint32_t hint, uint32_t size, void** out) {
    void* p = mmap(reinterpret_cast<void*>(static_cast<uintptr_t>(hint)), size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (p != MAP_FAILED && reinterpret_cast<uintptr_t>(p) == hint) { *out = p; return true; }
    if (p != MAP_FAILED) munmap(p, size);
    p = mmap(reinterpret_cast<void*>(static_cast<uintptr_t>(hint)), size, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return false;
    if (reinterpret_cast<uintptr_t>(p) + size > 0x100000000ull) { munmap(p, size); return false; }
    *out = p;
    return true;
}

uint32_t add_stub(const std::string& name) {
    auto it = g_stub_by_name.find(name);
    if (it != g_stub_by_name.end()) return it->second;
    if (g_stubs.size() >= kMaxStubs) return 0;
    uint32_t addr = kStubHint + static_cast<uint32_t>(g_stubs.size()) * kStubStride;
    if (std::getenv("LOADER_ARMV7_STUB_LOG") && g_stubs.size() < 8)
        std::printf("[add-stub] #%zu %s -> %08x\n", g_stubs.size(), name.c_str(), addr);
    g_stubs.push_back({addr, name});
    g_stub_by_name[name] = addr;
    return addr;
}

std::string transfer_reason(uint32_t addr, uint32_t pc, uint32_t instr) {
    char buf[96];
    std::snprintf(buf, sizeof buf, "transfer outside guest memory: 0x%08x (pc=0x%08x op=0x%08x)", addr, pc, instr);
    return buf;
}

const char* stub_name(uint32_t addr) {
    if (addr < kStubHint) return nullptr;
    uint32_t idx = (addr - kStubHint) / kStubStride;
    return idx < g_stubs.size() ? g_stubs[idx].name.c_str() : nullptr;
}

// Import stubs that belong to a loaded image (its own __symbolstub1). A dylib calling one of its own imports jumps
// here, and the stub reads a lazily bound slot, so the interpreter answers the call by import name instead.
std::unordered_map<uint32_t, std::string> g_image_stubs;

void register_image_stubs(const Image& img) {
    // Classic lazy binding: an unbound stub jumps to a __stub_helper entry, which pushes a lazy offset and calls
    // dyld_stub_binder. This loader has no binder, so a slot that still names the helper is treated as unbound.
    uint32_t helper_lo = 0, helper_hi = 0;
    for (const Section& sec : img.sections)
        if (sec.name == "__stub_helper") {
            helper_lo = img.base_addr + (sec.addr - img.min_vm);
            helper_hi = helper_lo + sec.size;
        }
    for (const auto& s : img.stub_names) {
        const uint32_t addr = img.base_addr + (s.first - img.min_vm);
        g_image_stubs[addr] = s.second;
        // Each stub is `ldr pc, [pc, #imm]` (ARM) over a lazy pointer. Classic `__stub_helper` images leave those slots
        // zero until dyld's lazy binder fills them, and this loader only applies the LC_DYLD_INFO lazy stream, so a
        // call to such a stub jumped to 0 ("call through null"). Point the empty slot at the loader's own stub for the
        // same import, which answers it by name.
        bool ok = true;
        const uint32_t insn = mem32(addr, &ok);
        if (!ok || (insn & 0xFFFFF000u) != 0xE59FF000u) continue;
        const uint32_t slot = addr + 8u + (insn & 0xFFFu);
        const uint32_t cur = mem32(slot, &ok);
        const bool unbound = cur == 0 || (helper_lo && cur >= helper_lo && cur < helper_hi);
        static const bool stub_log = std::getenv("LOADER_ARMV7_STUB_LOG") != nullptr;
        static int stub_logged = 0;
        if (stub_log && stub_logged++ < 400)
            std::printf("[image stub] %s stub=%08x insn=%08x slot=%08x cur=%08x helper=%08x-%08x unbound=%d\n",
                        s.second.c_str(), addr, insn, slot, cur, helper_lo, helper_hi, unbound ? 1 : 0);
        if (!ok || !unbound) continue;
        if (const uint32_t page = add_stub(s.second)) store32(slot, page, &ok);
    }
}

const char* image_stub_name(uint32_t addr) {
    auto it = g_image_stubs.find(addr);
    return it == g_image_stubs.end() ? nullptr : it->second.c_str();
}

// ---------------------------------------------------------------------------------------------------------------
// Rebase and bind opcodes (classic dyld), pointer size 4.
// ---------------------------------------------------------------------------------------------------------------

// dyld stores offsets as unsigned 64-bit values, so a negative delta arrives as a wrapped ULEB (an ADD_ADDR of
// -124 is 0xFFFFFFFFFFFFFF84). Keep 64 bits here and wrap the 32-bit offset at the use site.
uint64_t read_uleb(const uint8_t*& p) {
    uint64_t v = 0;
    int shift = 0;
    while (true) {
        uint8_t b = *p++;
        if (shift < 64) v |= static_cast<uint64_t>(b & 0x7f) << shift;
        shift += 7;
        if (!(b & 0x80)) break;
    }
    return v;
}

int32_t read_sleb(const uint8_t*& p) {
    int32_t v = 0;
    int shift = 0;
    uint8_t b;
    do {
        b = *p++;
        v |= static_cast<int32_t>(b & 0x7f) << shift;
        shift += 7;
    } while (b & 0x80);
    if (shift < 32 && (b & 0x40)) v |= -(1 << shift);
    return v;
}

// A stripped app keeps almost nothing in LC_SYMTAB; the export trie is where its own globals (the Swift
// global-initializer function and its token, for one) are named. Self-binds must resolve against it.
void parse_exports(const uint8_t* d, size_t size, uint32_t off, uint32_t len, Image& img) {
    if (!len || off > size || len > size - off) return;
    const uint8_t* const base = d + off;
    const uint8_t* const end = base + len;
    struct Frame { uint32_t node; std::string prefix; };
    std::vector<Frame> stack;
    stack.push_back({0, {}});
    size_t visited = 0;
    while (!stack.empty() && visited++ < 200000) {
        Frame f = std::move(stack.back());
        stack.pop_back();
        if (f.node >= len) continue;
        const uint8_t* p = base + f.node;
        const uint64_t terminal = read_uleb(p);
        if (terminal && p < end) {
            const uint64_t flags = read_uleb(p);
            if (!(flags & 0x08) && p < end) {   // 0x08: a re-export has an ordinal, not an address
                const uint32_t addr = static_cast<uint32_t>(read_uleb(p));
                // The export trie keeps bit 0 for Thumb functions; LC_SYMTAB clears it. Prefer the trie.
                if (addr) img.defined[f.prefix] = addr;
            }
        }
        if (p >= end) continue;
        const uint64_t children = read_uleb(p);
        for (uint64_t c = 0; c < children && p < end; ++c) {
            const char* edge = reinterpret_cast<const char*>(p);
            const size_t n = strnlen(edge, static_cast<size_t>(end - p));
            p += n + 1;
            if (p > end) break;
            const uint64_t child = read_uleb(p);
            stack.push_back({static_cast<uint32_t>(child), f.prefix + std::string(edge, n)});
        }
    }
}

bool apply_rebases(const Image& img, const uint8_t* data, uint32_t off, uint32_t size, uint32_t slide,
                   size_t* count) {
    if (!size) return true;
    const uint8_t* p = data + off;
    const uint8_t* end = p + size;
    uint32_t seg = 0, seg_off = 0;
    while (p < end) {
        uint8_t b = *p++;
        uint8_t op = b & 0xf0, imm = b & 0x0f;
        if (op == 0x00) break;
        if (op == 0x10) continue;  // SET_TYPE_IMM
        if (op == 0x20) { seg = imm; seg_off = static_cast<uint32_t>(read_uleb(p)); continue; }
        if (op == 0x30) { seg_off += static_cast<uint32_t>(read_uleb(p)); continue; }
        if (op == 0x40) { seg_off += imm * 4; continue; }
        auto rebase_one = [&](uint32_t at) -> bool {
            if (seg >= img.segments.size()) { std::fprintf(stderr, "[armv7] rebase segment %u out of range\n", seg); return false; }
            uint32_t loc = img.base_addr + (img.segments[seg].vmaddr - img.min_vm) + at;
            bool ok = true;
            uint32_t v = mem32(loc, &ok);
            if (!ok) { std::fprintf(stderr, "[armv7] rebase outside guest memory: seg %u off 0x%x loc 0x%08x\n", seg, at, loc); return false; }
            store32(loc, v + slide, &ok);
            if (!ok) { std::fprintf(stderr, "[armv7] rebase store failed at 0x%08x\n", loc); return false; }
            ++*count;
            return true;
        };
        if (op == 0x50) {  // DO_REBASE_IMM_TIMES
            for (uint8_t i = 0; i < imm; ++i) { if (!rebase_one(seg_off)) return false; seg_off += 4; }
        } else if (op == 0x60) {  // DO_REBASE_ULEB_TIMES
            uint32_t n = static_cast<uint32_t>(read_uleb(p));
            for (uint32_t i = 0; i < n; ++i) { if (!rebase_one(seg_off)) return false; seg_off += 4; }
        } else if (op == 0x70) {  // DO_REBASE_ADD_ADDR_ULEB
            if (!rebase_one(seg_off)) return false;
            seg_off += 4 + static_cast<uint32_t>(read_uleb(p));
        } else if (op == 0x80) {  // DO_REBASE_ULEB_TIMES_SKIPPING_ULEB
            uint32_t n = static_cast<uint32_t>(read_uleb(p)), skip = static_cast<uint32_t>(read_uleb(p));
            for (uint32_t i = 0; i < n; ++i) { if (!rebase_one(seg_off)) return false; seg_off += 4 + skip; }
        } else {
            std::fprintf(stderr, "[armv7] unknown rebase opcode 0x%02x\n", b);
            return false;
        }
    }
    return true;
}

// Guest heap is zeroed, so a data symbol that must read as NULL/empty only needs a reserved range.
static uint32_t zeroed_block(uint32_t bytes) {
    struct Zlog { uint32_t bytes; Zlog(uint32_t b) : bytes(b) {} };
    static const bool zon = std::getenv("LOADER_ZBLK") != nullptr;
    if (g_heap_used + bytes > kHeapSize) return 0;
    const uint32_t addr = g_heap_base + g_heap_used;
    g_heap_used += (bytes + 7u) & ~7u;
    return addr;
}

// The host model's `NSString *const` data constants, by import symbol (implemented in app_uikit.cpp).
extern "C" uint32_t app_armv7_data_const_string(const char* symbol);

// Swift's `String : _ObjectiveCBridgeable` conformance lives in the Foundation overlay, which a 32-bit app never
// carries. The only witness anything asks for is `_bridgeToObjectiveC`, so a table of thunks that all bridge a String
// satisfies the call and leaves the conformance descriptor slots holding a harmless address.
uint32_t synthesized_data_target(const std::string& symbol) {
    // The bundled Swift runtime reads these as data, never calls them: a code stub as the value makes class-cache
    // walks read instruction words, and a zero answer crashes the runtime's first isa access.
    // (Root cause dump: build/g1/swiftcore_binds.txt — 104 empty-cache, 90 empty-vtable, 31 metaclass binds, ...)
    if (symbol == "__objc_empty_cache") {
        static uint32_t b = zeroed_block(128);
        if (std::getenv("LOADER_ZBLK")) std::printf("[zblk] __objc_empty_cache -> 0x%08x (128)\n", b);
        return b;
    }
    if (symbol == "__objc_empty_vtable") {
        static uint32_t b = zeroed_block(64);
        if (std::getenv("LOADER_ZBLK")) std::printf("[zblk] __objc_empty_vtable -> 0x%08x (64)\n", b);
        return b;
    }
    // A data import naming an NSString constant. The bind writes the symbol's *address* into the image's slot, so this
    // answer has to be a guest-readable cell holding the object, never a code stub: a stub address read as an NSString
    // is what made `[NSFontAttributeName: …, NSForegroundColorAttributeName: …, NSParagraphStyleAttributeName: …]`
    // arrive with three equal (empty) String keys at the app's keypad label, and the dictionary literal trapped on the
    // duplicate. The guest's own Swift overlay bridges whichever object it finds here.
    if (const uint32_t object = app_armv7_data_const_string(symbol.c_str())) {
        const uint32_t cell = zeroed_block(4);
        bool ok = true;
        if (cell) store32(cell, object, &ok);
        if (!ok) return 0;
        static std::unordered_set<std::string> said;
        if (std::getenv("LOADER_ARMV7_BIND_TRACE") && said.size() < 48 && said.insert(symbol).second)
            std::printf("[armv7] data constant %s -> cell 0x%08x holding 0x%08x\n", symbol.c_str(), cell, object);
        return cell;
    }
    if (symbol == "__DefaultRuneLocale") { static uint32_t b = zeroed_block(1024); return b; }
    if (symbol == "___stdoutp" || symbol == "___stdinp" || symbol == "___stderrp") {
        static uint32_t f[3] = {0, 0, 0};
        if (!f[0]) { f[0] = zeroed_block(4); f[1] = zeroed_block(4); f[2] = zeroed_block(4); }
        return symbol == "___stdinp" ? f[0] : symbol == "___stdoutp" ? f[1] : f[2];
    }
    if (symbol == "__NSConcreteGlobalBlock")
        return armv7bridge::class_object ? static_cast<uint32_t>(armv7bridge::class_object("__NSGlobalBlock__")) : 0;
    if (symbol == "___CFConstantStringClassReference")
        return armv7bridge::class_object ? static_cast<uint32_t>(armv7bridge::class_object("NSString")) : 0;
    if (symbol.rfind("_OBJC_CLASS_$_", 0) == 0)
        return armv7bridge::class_object
                   ? static_cast<uint32_t>(armv7bridge::class_object(symbol.c_str() + 14))
                   : 0;
    if (symbol.rfind("_OBJC_METACLASS_$_", 0) == 0) {
        // stub_class_object answers metaclass imports with the host class object as well; stay consistent so the
        // guest's metaclass isa reads match what a stub-resolved import yields.
        return armv7bridge::class_object
                   ? static_cast<uint32_t>(armv7bridge::class_object(symbol.c_str() + 17))
                   : 0;
    }
    // Swift type metadata and protocol witness/conformance tables are *data*: the app binds their address, then reads
    // a slot out of the block - `ldr r2, [metadata, #0x34]` for a class vtable, `ldr r5, [witness, #4]` for a protocol
    // requirement - and branches to it. An unresolved one used to bind to a loader *code* stub, so the slot read
    // instruction bytes; a plain zeroed block reads as 0 and sends the guest into the null page. Answer with a real
    // guest block instead, and give a witness table a named stub in every slot so a dispatch through it is reported
    // (and answered) instead of jumping to zero. Definitions from a loaded overlay still win: this only runs for the
    // imports no image defines (libswiftCoreGraphics owns `__TMdV12CoreGraphics7CGFloat` and its Comparable table).
    static const char* const kSwiftDataPrefixes[] = {"__TMd", "__TMV", "__TMf", "__TMP", "__TMm",
                                                     "__TWV", "__TWP", "__TWl", "__TWa", "__TWB"};
    for (const char* prefix : kSwiftDataPrefixes) {
        if (symbol.rfind(prefix, 0) != 0) continue;
        const uint32_t block = zeroed_block(0x100);
        if (!block) return 0;
        const bool witness = symbol.size() > 3 && symbol[3] == 'W';
        if (witness) {
            const uint32_t thunk = add_stub(symbol + ":missing-witness");
            for (uint32_t i = 0; thunk && i < 0x40; ++i) {
                bool ok = true;
                store32(block + i * 4u, thunk, &ok);
                if (!ok) break;
            }
        }
        static std::unordered_set<std::string> said;
        if (said.size() < 40 && said.insert(symbol).second)
            std::printf("[armv7] synthesized Swift %s %s at 0x%08x%s\n", witness ? "witness table" : "type metadata",
                        symbol.c_str(), block, witness ? " (every slot -> a named stub)" : "");
        return block;
    }
    if (symbol != "__TWPSSSs21_ObjectiveCBridgeable10Foundation") return 0;
    static uint32_t table = 0;
    if (table) return table;
    const uint32_t thunk = add_stub("__TFE10FoundationSS19_bridgeToObjectiveCfSSFT_CSo8NSString");
    if (!thunk) return 0;
    if (g_heap_used + 0x100 > kHeapSize) return 0;
    const uint32_t addr = g_heap_base + g_heap_used;
    g_heap_used += 0x100;
    for (uint32_t i = 0; i < 0x40; ++i) {
        bool ok = true;
        store32(addr + i * 4, thunk, &ok);
        if (!ok) return 0;
    }
    std::printf("[armv7] synthesized String : _ObjectiveCBridgeable witness table at 0x%08x\n", addr);
    table = addr;
    return table;
}

bool apply_binds(const Image& img, const uint8_t* data, uint32_t off, uint32_t size, bool lazy, size_t* count,
                 size_t* missing) {
    if (!size) return true;
    const uint8_t* p = data + off;
    const uint8_t* end = p + size;
    uint32_t seg = 0, seg_off = 0, ordinal = 0;
    int32_t addend = 0;
    std::string symbol;
    while (p < end) {
        uint8_t b = *p++;
        uint8_t op = b & 0xf0, imm = b & 0x0f;
        if (op == 0x00) {  // DONE terminates each lazy entry, and the regular stream
            if (!lazy) break;
            continue;
        }
        if (op == 0x10) { ordinal = imm; continue; }
        if (op == 0x20) { ordinal = static_cast<uint32_t>(read_uleb(p)); continue; }
        if (op == 0x30) { ordinal = imm ? 0u - (16u - imm) : 0; continue; }
        if (op == 0x40) { symbol.assign(reinterpret_cast<const char*>(p)); p += symbol.size() + 1; continue; }
        if (op == 0x50) continue;  // SET_TYPE_IMM
        if (op == 0x60) { addend = read_sleb(p); continue; }
        if (op == 0x70) { seg = imm; seg_off = static_cast<uint32_t>(read_uleb(p)); continue; }
        if (op == 0x80) { seg_off += static_cast<uint32_t>(read_uleb(p)); continue; }
        auto bind_one = [&](uint32_t at) -> bool {
            if (seg >= img.segments.size()) { std::fprintf(stderr, "[armv7] bind segment %u out of range\n", seg); return false; }
            if (symbol.empty()) return true;
            uint32_t target = 0;
            auto def = img.defined.find(symbol);
            auto ext = g_extern.find(symbol);
            if (def != img.defined.end()) {
                target = img.base_addr + (def->second - img.min_vm);   // self-bind: guest code or data
            } else if (ext != g_extern.end()) {
                target = ext->second;   // a side image (the bundled Swift runtime) defines it
            } else if (uint32_t data_target = synthesized_data_target(symbol)) {
                target = data_target;
            } else {
                target = add_stub(symbol);
                if (!target) { ++*missing; return true; }
                if (std::getenv("LOADER_ARMV7_BIND_TRACE"))
                    std::fprintf(stderr, "[armv7] unmatched import %s -> stub 0x%08x\n", symbol.c_str(), target);
            }
            const uint32_t stub = target;
            if (symbol.compare(0, 14, "_OBJC_CLASS_$_") == 0 && symbol.size() > 14)
                g_class_import_names.emplace(stub, symbol.substr(14));
            uint32_t loc = img.base_addr + (img.segments[seg].vmaddr - img.min_vm) + at;
            if (std::getenv("LOADER_ARMV7_BIND_TRACE"))
                std::fprintf(stderr, "[armv7] bind 0x%08x %s -> 0x%08x\n", loc, symbol.c_str(), stub);
            bool ok = true;
            store32(loc, stub + static_cast<uint32_t>(addend), &ok);
            if (!ok) { std::fprintf(stderr, "[armv7] bind outside guest memory: %s seg %u off 0x%x loc 0x%08x\n", symbol.c_str(), seg, at, loc); return false; }
            ++*count;
            return true;
        };
        if (op == 0x90) { if (!bind_one(seg_off)) return false; seg_off += 4; }
        else if (op == 0xa0) { if (!bind_one(seg_off)) return false; seg_off += 4 + static_cast<uint32_t>(read_uleb(p)); }
        else if (op == 0xb0) { if (!bind_one(seg_off)) return false; seg_off += 4 + imm * 4; }
        else if (op == 0xc0) {
            uint32_t n = static_cast<uint32_t>(read_uleb(p)), skip = static_cast<uint32_t>(read_uleb(p));
            for (uint32_t i = 0; i < n; ++i) { if (!bind_one(seg_off)) return false; seg_off += 4 + skip; }
        } else {
            std::fprintf(stderr, "[armv7] unknown bind opcode 0x%02x\n", b);
            return false;
        }
    }
    (void)ordinal;
    return true;
}

// ---------------------------------------------------------------------------------------------------------------
// ARM interpreter (ARMv7-A state, enough to run an entry point and reach an import).
// ---------------------------------------------------------------------------------------------------------------

struct Cpu {
    uint32_t r[16] = {};
    uint32_t cpsr = 0x10;
    bool thumb = false;
    uint8_t it_count = 0, it_index = 0;   // pending IT block (Thumb only)
    uint8_t it_cond[4] = {};
    uint64_t d[32] = {};                  // VFP/NEON doubleword registers (s0-s31 alias d0-d15)
    uint32_t fpscr = 0;                   // only the N/Z/C/V overflow condition bits are tracked
};

uint32_t vfp_s(const Cpu& c, int n) { return static_cast<uint32_t>(c.d[(n >> 1) & 15] >> (32 * (n & 1))); }
// A single-precision VFP operand is encoded as two pieces: the 4-bit register field holds number/2 and a separate
// instruction bit holds the low bit (D=bit22 for Vd, N=bit7 for Vn, M=bit5 for Vm). `five` is the (low-bit << 4) |
// field form the VFP decoders build, so the s-register is (field << 1) | low-bit. Clang reference encodings:
// `vldr s9,[r0]` = 0xEDD04A00, `vstr s18,[sp]` = 0xED8D9A00, `vdiv.f32 s0,s0,s18` = 0xEE800A09.
static inline int vfp_s_index(int five) { return ((five & 0xF) << 1) | ((five >> 4) & 1); }
void vfp_set_s(Cpu& c, int n, uint32_t v) {
    uint64_t& d = c.d[(n >> 1) & 15];
    const int sh = 32 * (n & 1);
    d = (d & ~(0xFFFFFFFFull << sh)) | (static_cast<uint64_t>(v) << sh);
}
float vfp_f32(const Cpu& c, int n) {
    const uint32_t bits = vfp_s(c, n);
    float f;
    std::memcpy(&f, &bits, 4);
    return f;
}
void vfp_set_f32(Cpu& c, int n, float f) {
    uint32_t bits;
    std::memcpy(&bits, &f, 4);
    vfp_set_s(c, n, bits);
}

double vfp_f64(const Cpu& c, int n) {
    const uint64_t bits = c.d[n & 31];
    double v;
    std::memcpy(&v, &bits, 8);
    return v;
}
void vfp_set_f64(Cpu& c, int n, double v) {
    uint64_t bits;
    std::memcpy(&bits, &v, 8);
    c.d[n & 31] = bits;
}

// VFPExpandImm: the encoding VMOV (immediate) uses to turn an 8-bit field into an IEEE value.
uint64_t vfp_expand_imm64(uint32_t imm8) {
    const uint32_t sign = (imm8 >> 7) & 1, b6 = (imm8 >> 6) & 1;
    const uint32_t exp = ((b6 ? 0u : 1u) << 10) | ((b6 ? 0xFFu : 0u) << 2) | ((imm8 >> 4) & 3u);
    const uint64_t frac = static_cast<uint64_t>(imm8 & 0xF) << 48;
    return (static_cast<uint64_t>(sign) << 63) | (static_cast<uint64_t>(exp) << 52) | frac;
}
uint32_t vfp_expand_imm32(uint32_t imm8) {
    const uint32_t sign = (imm8 >> 7) & 1, b6 = (imm8 >> 6) & 1;
    const uint32_t exp = ((b6 ? 0u : 1u) << 7) | ((b6 ? 0x1Fu : 0u) << 2) | ((imm8 >> 4) & 3u);
    const uint32_t frac = (imm8 & 0xF) << 19;
    return (sign << 31) | (exp << 23) | frac;
}

constexpr uint32_t kN = 1u << 31, kZ = 1u << 30, kC = 1u << 29, kV = 1u << 28;

bool cond_ok(uint32_t cond, uint32_t cpsr) {
    const bool n = cpsr & kN, z = cpsr & kZ, c = cpsr & kC, v = cpsr & kV;
    switch (cond) {
        case 0x0: return z;
        case 0x1: return !z;
        case 0x2: return c;
        case 0x3: return !c;
        case 0x4: return n;
        case 0x5: return !n;
        case 0x6: return v;
        case 0x7: return !v;
        case 0x8: return c && !z;
        case 0x9: return !c || z;
        case 0xa: return n == v;
        case 0xb: return n != v;
        case 0xc: return !z && n == v;
        case 0xd: return z || n != v;
        default: return true;
    }
}

// LOADER_ARMV7_COND_TRACE=<lo>-<hi> (in guest addresses): report every ARM conditional instruction executed inside the
// range with its condition code and the NZCV it was judged on, so a wrong branch direction can be read off directly
// instead of inferred. It changes no semantics; it only reports what the interpreter decided.
struct CondTraceRange {
    uint64_t lo = 1, hi = 0;
    CondTraceRange() {
        const char* e = std::getenv("LOADER_ARMV7_COND_TRACE");
        if (!e) return;
        char* end = nullptr;
        const unsigned long long a = std::strtoull(e, &end, 16);
        if (!end) return;
        lo = a;
        hi = (*end == '-') ? std::strtoull(end + 1, nullptr, 16) : a;
        std::printf("[condtrace] watching 0x%08llx-0x%08llx\n", (unsigned long long)lo, (unsigned long long)hi);
    }
};
static CondTraceRange g_cond_trace;

// LOADER_ARMV7_INDIRECT=<guest pc>: set once, reported once (see the BLX-register handler).
static uint32_t g_indirect_pc = [] {
    const char* e = std::getenv("LOADER_ARMV7_INDIRECT");
    return e ? static_cast<uint32_t>(std::strtoul(e, nullptr, 16)) : 0u;
}();
static uint32_t g_indirect_ret = 0;

template <typename CpuT>
void cond_trace(uint32_t pc, uint32_t instr, uint32_t cond, bool taken, const CpuT& c) {
    if (pc < g_cond_trace.lo || pc > g_cond_trace.hi) return;
    if (cond == 0xE) return;
    static const char* kNm[16] = {"eq", "ne", "cs", "cc", "mi", "pl", "vs", "vc",
                                  "hi", "ls", "ge", "lt", "gt", "le", "", ""};
    std::printf("[cond] pc=%08x cond=%s nzcv=%c%c%c%c -> %s instr=%08x r0=%08x r1=%08x r2=%08x r3=%08x lr=%08x\n", pc,
                kNm[cond & 0xF], (c.cpsr & kN) ? 'N' : 'n', (c.cpsr & kZ) ? 'Z' : 'z', (c.cpsr & kC) ? 'C' : 'c',
                (c.cpsr & kV) ? 'V' : 'v', taken ? "exec" : "skip", instr, c.r[0], c.r[1], c.r[2], c.r[3], c.r[14]);
    // Decisive check for the reported +0x4000 discrepancy: dump the words the guest can actually see around this pc, so
    // they can be compared against the file at pc-0x4000 / pc / pc+0x4000 offline. Bounded, so a long run stays readable.
    static int dumped = 0;
    if (dumped < 12) {
        ++dumped;
        bool a = false, b2 = false, c2 = false;
        const uint32_t lo = mem32(pc - 0x4000, &a), mid = mem32(pc, &b2), hi = mem32(pc + 0x4000, &c2);
        std::printf("[condmem] pc=%08x  pc-4000=%08x(%c)  pc=%08x(%c)  pc+4000=%08x(%c)\n", pc, lo, a ? 'y' : 'n', mid,
                    b2 ? 'y' : 'n', hi, c2 ? 'y' : 'n');
    }
}

struct Stop {


    bool hit = false;
    std::string reason;
};

Cpu* g_cpu = nullptr;   // interpreter state, for calls that arrive from the host runtime
// Stack slots are handed out per call, not per depth: a slot stays owned for the whole call and is only reused once that
// call has finished, so two live calls can never share one region even when a call is abandoned and a new one starts at
// the same nesting depth. `g_slot_cursor` rotates the search so a freed slot is not immediately handed out again.
static constexpr uint32_t kStackSlots = 24;   // 24 * kCallStackBytes must stay <= kNestedStackLimit
static bool g_stack_slot_busy[kStackSlots] = {};
static uint32_t g_stack_slot_cursor = 0;

static uint32_t acquire_stack_slot() {
    for (uint32_t i = 0; i < kStackSlots; ++i) {
        const uint32_t s = (g_stack_slot_cursor + i) % kStackSlots;
        if (!g_stack_slot_busy[s]) {
            g_stack_slot_busy[s] = true;
            g_stack_slot_cursor = (s + 1) % kStackSlots;
            return s;
        }
    }
    return 0xFFFFFFFFu;
}

static void release_stack_slot(uint32_t s) {
    if (s < kStackSlots) g_stack_slot_busy[s] = false;
}

// Every guest entry owns one of these for exactly as long as it runs: the identity it entered as, the stack region it was
// given, the sp it entered with, and the context it has to resume. A resume reads the record for its *own* identity, so it
// can never pick up a snapshot that a deeper or shallower entry left behind, and a resume onto a region another live entry
// owns is refused rather than performed.
static constexpr unsigned kMaxLiveCalls = 16;
struct LiveCall {
    unsigned id = 0;
    uint32_t slot = 0xFFFFFFFFu, slot_base = 0, entry_sp = 0;
    uint64_t imp = 0;
    Cpu saved{};
};
static LiveCall g_live_calls[kMaxLiveCalls];
static unsigned g_live_call_count = 0;

// True when an address is a stack region another live entry is still running in.
static const LiveCall* live_call_owning(uint32_t sp) {
    for (unsigned i = 0; i < g_live_call_count; ++i)
        if (sp >= g_live_calls[i].slot_base && sp < g_live_calls[i].slot_base + kCallStackBytes) return &g_live_calls[i];
    return nullptr;
}

// Base address of the stack slot the innermost host-to-guest call was given; 0 while the main run owns the top window.
// Every frame of that call has to stay at or above it (see call_guest_method).
uint32_t g_call_slot_base = 0;
// The sp a host-to-guest call started with. A call's frames only ever grow downward from it, so an sp above this value
// means some path restored the stack past the call's own entry - the caller's epilogue then runs with the caller's sp and
// pops a live frame's locals as a return address.
uint32_t g_call_entry_sp = 0;

// Names a store of a word carrying bits an address cannot use. The pc is taken from the interpreter state (the guest pc
// that is actually executing) as well as from the fetched-pc history, together with the instruction words at that pc, so a
// host return address or a stale recorded pc cannot be mistaken for the code that performed the store.
static const Region* region_at(uint32_t a) {
    for (const Region& r : g_regions)
        if (a >= r.lo && a < r.hi) return &r;
    return nullptr;
}

void odd_store_note(uint32_t addr, uint32_t v) {
    static std::unordered_set<uint32_t> told;
    if (told.size() >= 400 || !told.insert(v).second) return;
    const uint32_t base = v & ~15u;
    uint32_t base_word = 0, w0 = 0, w1 = 0;
    const bool base_ok = in_regions(base, 4);
    if (base_ok) std::memcpy(&base_word, reinterpret_cast<void*>(static_cast<uintptr_t>(base)), 4);
    const Cpu* c = g_cpu;
    const uint32_t gpc = c ? static_cast<uint32_t>(c->r[15]) : 0;
    const uint32_t glr = c ? static_cast<uint32_t>(c->r[14]) : 0;
    const uint32_t gsp = c ? static_cast<uint32_t>(c->r[13]) : 0;
    const bool code_ok = in_regions(gpc, 8);
    if (code_ok) {
        std::memcpy(&w0, reinterpret_cast<void*>(static_cast<uintptr_t>(gpc)), 4);
        std::memcpy(&w1, reinterpret_cast<void*>(static_cast<uintptr_t>(gpc + 4)), 4);
    }
    // The store did not necessarily execute at the guest pc: when the guest is parked inside an image and the host is the
    // one writing into its memory, the guest pc is just where it was suspended. Print the host call stack as well, so the
    // writing function is named rather than inferred.
    {
        std::printf("[odd-store] host stack: %p %p %p %p %p %p\n", __builtin_return_address(0),
                    __builtin_return_address(1), __builtin_return_address(2), __builtin_return_address(3),
                    __builtin_return_address(4), __builtin_return_address(5));
    }
    // The frame ring: which calls led here and what the object-carrying registers held at each one. A value that arrives in
    // a callee-saved register is named by the frame that set it, not by the frame that saves it.
    {
        const unsigned n = g_frame_at < 64 ? g_frame_at : 64;
        const unsigned shown_n = n < 10 ? n : 10;
        for (unsigned k = 0; k < shown_n; ++k) {
            const FrameEnt& f = g_frames[(g_frame_at - shown_n + k) & 63];
            const Region* fa = region_at(f.pc);
            const Region* fb = region_at(f.target);
            std::printf("[frame] pc=%08x (%s+0x%x) -> target=%08x (%s+0x%x) r6=%08x r4=%08x\n", f.pc,
                        fa ? fa->what : "no-region", fa ? static_cast<unsigned>(f.pc - fa->lo) : 0, f.target,
                        fb ? fb->what : "no-region", fb ? static_cast<unsigned>(f.target - fb->lo) : 0, f.r6, f.r4);
        }
    }
    // The r6 write ring: the instruction that produced the value in the saved register, with every hop's raw bits.
    {
        for (unsigned k = 0; k < 32; ++k) {
            const R6Ent& e = g_r6_ring[k];
            if (!e.word && !e.after) continue;
            if (e.after != v && e.before != v) continue;
            const Region* ra = region_at(e.pc);
            std::printf("[r6] pc=%08x (%s+0x%x) word=%08x before=%08x after=%08x\n", e.pc, ra ? ra->what : "no-region",
                        ra ? static_cast<unsigned>(e.pc - ra->lo) : 0, e.word, e.before, e.after);
        }
        const unsigned n = g_r6_at < 32 ? g_r6_at : 32;
        const unsigned shown = n < 6 ? n : 6;
        for (unsigned k = 0; k < shown; ++k) {
            const R6Ent& e = g_r6_ring[(g_r6_at - shown + k) & 31];
            const Region* ra = region_at(e.pc);
            std::printf("[r6-tail] pc=%08x (%s+0x%x) word=%08x before=%08x after=%08x\n", e.pc,
                        ra ? ra->what : "no-region", ra ? static_cast<unsigned>(e.pc - ra->lo) : 0, e.word, e.before,
                        e.after);
        }
    }
    const Region* rp = region_at(gpc);
    const Region* rv = region_at(g_last_pc);
    char where[96] = "no region";
    char where_prev[96] = "no region";
    if (rp) std::snprintf(where, sizeof where, "%s [%08x..%08x)", rp->what, rp->lo, rp->hi);
    if (rv) std::snprintf(where_prev, sizeof where_prev, "%s [%08x..%08x)", rv->what, rv->lo, rv->hi);
    std::printf("[odd-store] %08x <- %08x pc=%08x prev=%08x guestpc=%08x in=%s lr=%08x sp=%08x thumb=%d "
                "base=%08x base-word=%08x%s code=%08x %08x%s prev-in=%s\n",
                addr, v, g_last_pc, g_last_prev_pc, gpc, where, glr, gsp, c && c->thumb ? 1 : 0, base, base_word,
                base_ok ? "" : " (unmapped)", w0, w1, code_ok ? "" : " (pc unmapped)", where_prev);
}

void set_nz(Cpu& c, uint32_t v) {
    c.cpsr &= ~(kN | kZ);
    if (v & 0x80000000u) c.cpsr |= kN;
    if (!v) c.cpsr |= kZ;
}

// VFP/NEON subset: the register transfers and structure loads/stores that Swift's generated code uses for framing.
// Anything else stops with the opcode in the reason, so the next needed instruction is easy to add.
bool vfp_exec(Cpu& c, uint32_t instr, Stop& stop) {
    static const bool vfp_in_trace = std::getenv("LOADER_VFP_TRACE") != nullptr;
    if (vfp_in_trace) std::printf("[vfp-in] pc=0x%08x instr=%08x sp=0x%08x\n", c.r[15], instr, c.r[13]);
    // Scalar VFP VCVT between floating point and integer (A8.8.362). The field layout was read off the image and then
    // confirmed to reproduce objdump's operands exactly for every occurrence: the destination is bits 15-12 with bit 22
    // as its fifth bit, the source is bits 3-0 with bit 5 as its fifth bit. Mask 0xFFBF0FD0 was validated over all
    // 244,109 decoded words: 52 matches, every one `vcvt.s32.f64 s0, d16`; and 47 matches, every one
    // `vcvt.f64.s32 d16, s0`. Zero collisions, zero false positives.
    //
    // This pair is what makes the Array capacity in the keypad path real: without it `vcvt.s32.f64 s0, d16` was a no-op,
    // so `vmov r1, s0` at vmaddr 0x19394 copied a stale float slot and the capacity arrived as 0x36A00000.
    if ((instr & 0xFFBF0FD0u) == 0xEEBD0BC0u) {   // vcvt.s32.f64 sD, dM  (round toward zero, as fptosi does)
        const int vd = static_cast<int>((((instr >> 22) & 1u) << 4) | ((instr >> 12) & 0xFu));
        const int vm = static_cast<int>((((instr >> 5) & 1u) << 4) | (instr & 0xFu));
        const double x = c.d[vm & 31];
        int32_t r = 0;
        if (x != x) r = 0;                                             // NaN
        else if (x >= 2147483648.0) r = 2147483647;                    // saturate, like the hardware
        else if (x <= -2147483649.0) r = (-2147483647 - 1);
        else r = static_cast<int32_t>(x);                              // truncation toward zero
        vfp_set_s(c, vd, static_cast<uint32_t>(r));
        if (vfp_in_trace)
            std::printf("[vfp] pc=0x%08x vcvt.s32.f64 s%d = d%d -> %d (in=%g)\n", c.r[15], vd, vm, r, x);
        return true;
    }
    if ((instr & 0xFFBF0FD0u) == 0xEEB80BC0u) {   // vcvt.f64.s32 dD, sM
        const int vd = static_cast<int>((((instr >> 22) & 1u) << 4) | ((instr >> 12) & 0xFu));
        const int vm = static_cast<int>((((instr >> 5) & 1u) << 4) | (instr & 0xFu));
        const int32_t x = static_cast<int32_t>(vfp_s(c, vm));
        c.d[vd & 31] = static_cast<double>(x);
        if (vfp_in_trace)
            std::printf("[vfp] pc=0x%08x vcvt.f64.s32 d%d = s%d -> %g (in=%d)\n", c.r[15], vd, vm,
                        static_cast<double>(x), x);
        return true;
    }
    // Advanced SIMD VCVT between floating point and signed integer (A8.8.339): `vcvt.f32.s32 dVd, dVm`, two 32-bit
    // lanes. Field layout taken from the image itself: D is bit 22 (`f3fb0620` = d16,d16 vs `f3bb0620` = d0,d16) and
    // M is bit 5 and must stay free (`f3bb0622` = d0,d18 has it set, `f3bb060d` = d0,d13 does not); the rest is fixed.
    // Verified against the whole image - 244,109 decoded words, 163 matches (147 before the M bit was freed, which is
    // exactly the ones above d15), every one of them `vcvt.f32.s32` and nothing else.
    if ((instr & 0x0F3F0FD0u) == 0x033B0600u) {
        const int vd = static_cast<int>((((instr >> 22) & 1u) << 4) | ((instr >> 12) & 0xFu));
        const int vm = static_cast<int>((((instr >> 5) & 1u) << 4) | (instr & 0xFu));
        uint32_t lanes[2] = {0, 0};
        for (int i = 0; i < 2; ++i) {
            const int32_t iv = static_cast<int32_t>(c.d[vm & 31] >> (i * 32));
            const float f = static_cast<float>(iv);
            std::memcpy(&lanes[i], &f, 4);
        }
        c.d[vd & 31] = (static_cast<uint64_t>(lanes[1]) << 32) | lanes[0];
        if (vfp_in_trace) {
            float in0 = 0.0f, out0 = 0.0f;
            const uint32_t iw = static_cast<uint32_t>(c.d[vm & 31]);
            std::memcpy(&in0, &iw, 4);
            std::memcpy(&out0, &lanes[0], 4);
            std::printf("[vfp-simd] pc=0x%08x vcvt.f32.s32 d%d = d%d -> lane0 in=%d out=%g\n", c.r[15], vd, vm,
                        static_cast<int32_t>(iw), static_cast<double>(out0));
        }
        return true;
    }
    // Advanced SIMD three registers of the same length, floating point (A8.8.316 VADD/VSUB):
    // `1111 0010 0D0 op Vn Vd 1101 NQM0 Vm`, op = 00 VADD.F32, 01 VSUB.F32, Q selects 2 lanes in d[v] or 4 across
    // d[v]/d[v+1]. This is the layout arithmetic inside -[CalculatorKeypadView layoutSubviews]; without it that method
    // died on `vadd.f32 d12, d10, d10` (f20acd0a) before it could create its buttons.
    // The three opcodes in this group are told apart by U (bit 24) and bit 21: U = 1 is VMUL.F32, U = 0 with bit 21 = 1
    // is VSUB.F32, U = 0 with bit 21 = 0 is VADD.F32. Mask 0xFE900F40 == 0xF2000D00 matches 811 words in this image and
    // every one of them disassembles to one of those three (254 vadd, 332 vsub, 225 vmul), so the accepted set has no
    // collisions and no false positives.
    if ((instr & 0xFE900F40u) == 0xF2000D00u) {
        const uint32_t op = ((instr >> 24) & 1u) ? 2u : (((instr >> 21) & 1u) ? 1u : 0u);
        const int vd = static_cast<int>((((instr >> 22) & 1u) << 4) | ((instr >> 12) & 0xFu));
        const int vn = static_cast<int>((((instr >> 7) & 1u) << 4) | ((instr >> 16) & 0xFu));
        const int vm = static_cast<int>((((instr >> 5) & 1u) << 4) | (instr & 0xFu));
        const bool q = ((instr >> 6) & 1u) != 0;
        uint32_t lanes[4] = {0, 0, 0, 0};
        for (int i = 0; i < (q ? 4 : 2); ++i) {
            const int half = i >> 1;                 // d[vn]/d[vn+1] once Q is set
            const int lane = i & 1;
            const uint32_t ab = static_cast<uint32_t>(c.d[(vn + half) & 31] >> (lane * 32));
            const uint32_t bb = static_cast<uint32_t>(c.d[(vm + half) & 31] >> (lane * 32));
            float x = 0.0f, y = 0.0f;
            std::memcpy(&x, &ab, 4);
            std::memcpy(&y, &bb, 4);
            const float r = op == 0 ? x + y : (op == 1 ? x - y : x * y);
            std::memcpy(&lanes[i], &r, 4);
        }
        c.d[vd & 31] = (static_cast<uint64_t>(lanes[1]) << 32) | lanes[0];
        if (q) c.d[(vd + 1) & 31] = (static_cast<uint64_t>(lanes[3]) << 32) | lanes[2];
        if (vfp_in_trace) {
            float r = 0.0f;
            std::memcpy(&r, &lanes[0], 4);
            std::printf("[vfp-simd] pc=0x%08x %s.f32 d%d = d%d, d%d -> lane0=%g\n", c.r[15],
                        op == 0 ? "vadd" : (op == 1 ? "vsub" : "vmul"), vd, vn, vm, static_cast<double>(r));
        }
        return true;
    }
    // Advanced SIMD "modified immediate" (A32): `1111 001i 1 D 0 0 imm3 Vd cmode 0 Q 1 imm4`, i.e. vmov.i32/i16/i8
    // and vmov.f32. The fixed bits are 27-25 = 001, 23 = 1, 21-20 = 00, 19 = 0, 7 = 0, 5 = 0, 4 = 1, leaving i (24),
    // D (22), imm3 (18-16), Vd (15-12), cmode (11-8), Q (6) and imm4 (3-0) variable - the mask below is exactly that.
    // Checked against every vmov immediate in this image (240 of them): 135 vmov.f32 cmode 0xf, 91 vmov.i32 cmode
    // 0x0 and 2 vmov.i32 cmode 0x6 all match; only the 12 vmov.f64 forms (cmode 0xb) fall outside, as intended.
    // Reaching this without the branch made `vmov.f32 d0, #1.0` (f2870f10, guest 0x10095c20, inside
    // -[CalculatorKeypadView layoutSubviews]) an unsupported instruction, so layout aborted before creating buttons.
    if ((instr & 0x0EB800B0u) == 0x02800010u) {
        const uint32_t imm8 = (((instr >> 24) & 1u) << 7) | (((instr >> 16) & 7u) << 4) | (instr & 0xFu);
        const int vd = static_cast<int>((((instr >> 22) & 1u) << 4) | ((instr >> 12) & 0xFu));
        const uint32_t cmode = (instr >> 8) & 0xFu;
        const bool q = ((instr >> 6) & 1u) != 0;
        uint64_t value = 0;
        const char* what = "vmov";
        if (cmode <= 0x7 && (cmode & 1u) == 0) {         // 32-bit integer: imm8 shifted left by 8 * (cmode / 2)
            const uint32_t w = imm8 << ((cmode >> 1) * 8);
            value = (static_cast<uint64_t>(w) << 32) | w;
            what = "vmov.i32";
        } else if (cmode == 0x8 || cmode == 0xA) {       // 16-bit integer, four times
            const uint32_t h = imm8;
            value = (static_cast<uint64_t>(h) * 0x0001000100010001ull);
            what = "vmov.i16";
        } else if (cmode == 0xC || cmode == 0xE) {       // 8-bit integer, eight times
            value = 0x0101010101010101ull * imm8;
            what = "vmov.i8";
        } else if (cmode == 0xF) {                       // single-precision float, both lanes
            const uint32_t f = vfp_expand_imm32(imm8);
            value = (static_cast<uint64_t>(f) << 32) | f;
            what = "vmov.f32";
        } else {
            // `unsupported` is a later lambda in this function; answer the same way it does.
            stop.reason = "VMOV/VMVN (immediate) cmode";
            return false;
        }
        c.d[vd & 31] = value;
        if (q) c.d[(vd + 1) & 31] = value;
        if (vfp_in_trace || std::getenv("LOADER_VFP_TRACE")) {
            float lane = 0.0f;
            const uint32_t lo = static_cast<uint32_t>(value);
            std::memcpy(&lane, &lo, 4);
            std::printf("[vfp-imm] pc=0x%08x %s d%d, #imm8=0x%02x -> 0x%016llx (f32=%g)%s\n", c.r[15], what, vd, imm8,
                        static_cast<unsigned long long>(value), static_cast<double>(lane), q ? " q" : "");
        }
        return true;
    }
    auto unsupported = [&](const char* what) {
        char buf[64];
        std::snprintf(buf, sizeof buf, "%s (opcode 0x%08x)", what, instr);
        stop.hit = true;
        stop.reason = buf;
        return false;
    };
    // VMOV (core register <-> single-precision register). A32 field layout for MCR/MRC p10 is
    // bits 19-16 = Vn (the single register), bits 15-12 = Rt (the core register), bit 7 = N (Vn bit 4).
    // These two fields were swapped here, so `vmov r0, s22` (`ee1b0a10`, vmaddr 0x9a438 / guest 0x10096438) was
    // executed as `c.r[11] = s0`: Vn = 0xb became the destination, clobbering the callee-saved r11 that the enclosing
    // Swift setter keeps its ivar offset (0x38) in. The later `str r0, [r4, r11]` then wrote the font over self+0, i.e.
    // over the object's isa. Both directions are corrected here.
    if ((instr & 0x0FF00F7Fu) == 0x0E000A10u) {
        const int rt = (instr >> 12) & 0xF;
        const int sn = ((instr >> 16) & 0xF) | (((instr >> 7) & 1) << 4);
        vfp_set_s(c, sn, c.r[rt]);
        return true;
    }
    if ((instr & 0x0FF00F7Fu) == 0x0E100A10u) {
        const int rt = (instr >> 12) & 0xF;
        const int sn = ((instr >> 16) & 0xF) | (((instr >> 7) & 1) << 4);
        c.r[rt] = vfp_s(c, sn);
        return true;
    }
    // VMOV between a core register and one lane of an Advanced SIMD doubleword register (the NEON form, bits 11-8 =
    // 1011). It is distinct from the VFP single-precision form above (1010) and appears whenever the compiler moves a
    // value out of a vector, which the Swift String/Array copies do: `vmov.32 r6, d11[0]` ended the run with
    // "VFP/NEON instruction" before this was decoded. bit23 selects the unsigned element forms (u8/u16).
    if ((instr & 0x0F000F1Fu) == 0x0E000B10u) {
        const bool to_core = (instr & 0x00100000u) != 0;
        const bool unsigned_elem = (instr & 0x00800000u) != 0;
        const bool is8 = (instr & 0x00400000u) != 0;
        const bool is16 = !is8 && (instr & 0x00000020u) != 0;
        const int rt = (instr >> 12) & 0xF;
        const int vm = ((instr >> 16) & 0xF) | (((instr >> 7) & 1) << 4);
        const int lane = is8   ? ((((instr >> 21) & 1) << 2) | (((instr >> 6) & 1) << 1) | ((instr >> 5) & 1))
                         : is16 ? ((((instr >> 21) & 1) << 1) | ((instr >> 6) & 1))
                                : static_cast<int>((instr >> 21) & 1);
        const int bits = is8 ? 8 : is16 ? 16 : 32;
        const uint64_t mask = (1ull << bits) - 1ull;
        const unsigned shift = static_cast<unsigned>(bits * lane);
        if (to_core) {
            uint64_t v = (c.d[vm & 31] >> shift) & mask;
            if (bits < 32 && !unsigned_elem && (v & (1ull << (bits - 1)))) v |= ~mask;
            c.r[rt] = static_cast<uint32_t>(v);
        } else {
            c.d[vm & 31] = (c.d[vm & 31] & ~(mask << shift)) |
                           ((static_cast<uint64_t>(c.r[rt]) & mask) << shift);
        }
        return true;
    }
    // VMOV (two core registers <-> doubleword register).
    if ((instr & 0x0FF00F10u) == 0x0C400B10u || (instr & 0x0FF00F10u) == 0x0C500B10u) {
        const bool to_core = (instr & 0x00100000u) != 0;
        const int rt2 = (instr >> 16) & 0xF, rt = (instr >> 12) & 0xF;
        const int dn = (instr & 0xF) | (((instr >> 5) & 1) << 4);
        if (to_core) {
            c.r[rt] = static_cast<uint32_t>(c.d[dn]);
            c.r[rt2] = static_cast<uint32_t>(c.d[dn] >> 32);
        } else {
            c.d[dn] = (static_cast<uint64_t>(c.r[rt2]) << 32) | c.r[rt];
        }
        return true;
    }
    // Advanced SIMD single-structure load/store (VLD1/VST1 with one to four registers).
    // Logical move idiom `vorr dX, dX, dX` (and its aliases) used to materialise a register.
    if ((instr & 0x0F200F10u) == 0x02200110u) {   // VORR (register), same-length
        const int vd = (((instr >> 22) & 1) << 4) | ((instr >> 12) & 0xF);
        const int vn = (((instr >> 7) & 1) << 4) | ((instr >> 16) & 0xF);
        const int vm = (((instr >> 5) & 1) << 4) | (instr & 0xF);
        if (vd == vn && vd == vm) return true;   // d = d | d: no bits change
        return unsupported("VORR");
    }
    // Advanced SIMD structure load/store: VLD1/VST1 (multiple single elements) and VLD2/3/4 (multi-element
    // structures). Two things here are easy to get wrong and both were wrong:
    //   * the writeback amount. Rm = 15 means no writeback, Rm = 13 (`[r6]!`) means writeback by the transfer size,
    //     and any other register is a post-index by that register. Adding r[Rm] unconditionally made
    //     `vst1.32 {d8,d9}, [r6]!` compute r6 += sp, so the very next store went to 0xe01ffb38.
    //   * the register list and interleave. Type 0x2/0x6/0x7/0xA are the sequential VLD1/VST1 forms (one full
    //     doubleword per register); 0x0/0x3/0x4/0x8 store a structure of 2-4 registers interleaved element by
    //     element, with 0x1/0x5/0x9 walking every other doubleword.
    if ((instr & 0x0E000000u) == 0x04000000u && (instr & 0x00800000u) == 0) {
        const int rn = (instr >> 16) & 0xF;
        const int dn = (((instr >> 22) & 1) << 4) | ((instr >> 12) & 0xF);
        const uint32_t type = (instr >> 8) & 0xF, size = (instr >> 6) & 3, rm = instr & 0xF;
        const bool load = (instr & 0x00200000u) != 0;
        int nregs = 0, stride = 1;
        bool structure = false;
        switch (type) {
            case 0x0: nregs = 4; structure = true; break;              // VST4, consecutive registers
            case 0x1: nregs = 4; stride = 2; structure = true; break;  // VST4, every other register
            case 0x2: nregs = 4; break;                                // VST1, four registers
            case 0x3: nregs = 2; structure = true; break;              // VST2
            case 0x4: nregs = 3; structure = true; break;              // VST3
            case 0x5: nregs = 3; stride = 2; structure = true; break;  // VST3, every other register
            case 0x6: nregs = 3; break;
            case 0x7: nregs = 1; break;
            case 0x8: nregs = 2; structure = true; break;              // VST2
            case 0x9: nregs = 2; stride = 2; structure = true; break;  // VST2, every other register
            case 0xA: nregs = 2; break;
            default: return unsupported("SIMD structure type");
        }
        const int elem_bytes = 1 << size;
        const int lanes = 8 / elem_bytes;
        uint32_t addr = c.r[rn];
        bool ok = true;
        auto ld = [&](uint32_t at, int n) -> uint64_t {
            uint64_t v = 0;
            for (int b = 0; b < n; ++b) v |= static_cast<uint64_t>(mem8(at + static_cast<uint32_t>(b), &ok)) << (8 * b);
            return v;
        };
        auto st = [&](uint32_t at, int n, uint64_t v) {
            for (int b = 0; b < n; ++b)
                store8(at + static_cast<uint32_t>(b), static_cast<uint8_t>(v >> (8 * b)), &ok);
        };
        if (!structure) {
            for (int r = 0; r < nregs && ok; ++r) {
                if (load) c.d[(dn + r) & 31] = ld(addr, 8);
                else st(addr, 8, c.d[(dn + r) & 31]);
                addr += 8;
            }
        } else {
            const uint64_t mask = elem_bytes == 8 ? ~0ull : ((1ull << (8 * elem_bytes)) - 1ull);
            for (int lane = 0; lane < lanes && ok; ++lane)
                for (int r = 0; r < nregs && ok; ++r) {
                    const int reg = (dn + r * stride) & 31;
                    const unsigned shift = static_cast<unsigned>(8 * elem_bytes * lane);
                    if (load) {
                        const uint64_t v = ld(addr, elem_bytes);
                        if (elem_bytes == 8) c.d[reg] = v;
                        else c.d[reg] = (c.d[reg] & ~(mask << shift)) | ((v & mask) << shift);
                    } else {
                        st(addr, elem_bytes, (c.d[reg] & (mask << shift)) >> shift);
                    }
                    addr += static_cast<uint32_t>(elem_bytes);
                }
        }
        if (!ok) return unsupported(load ? "SIMD structure load outside guest memory" : "SIMD structure store outside guest memory");
        if (rm == 0xD) c.r[rn] = c.r[rn] + static_cast<uint32_t>(nregs * 8);
        else if (rm != 0xF) c.r[rn] = c.r[rn] + c.r[rm];
        return true;
    }
    // Single element to one lane (VLD1/VST1 lane forms): not generated by the Swift overlays here, so name it
    // rather than let a later decoder read it as a VFP load/store.
    if ((instr & 0x0E000000u) == 0x04000000u && (instr & 0x00800000u) != 0)
        return unsupported("SIMD single-element lane transfer");
    // VLDR/VSTR (immediate offset, double or single precision).
    // W (bit 21) must be 0 here: the VLDM/VSTM forms share these bits and set it, and without this test `vpush {d8}`
    // (`ed2d8b02`, W=1) was read as a single-register store to sp-8 with no writeback, so sp never moved while the
    // matching `vpop {d8}` still added 8. A frame that spills a double then returned one word above its own entry.
    if (((instr & 0x0F000F00u) == 0x0D000B00u || (instr & 0x0F000F00u) == 0x0D000A00u) &&
        (instr & 0x00200000u) == 0) {
        const bool is_double = (instr & 0x00000F00u) == 0x00000B00u;
        const bool load = (instr & 0x00100000u) != 0;
        const bool up = (instr & 0x00800000u) != 0;
        const int rn = (instr >> 16) & 0xF;
        const int d = (((instr >> 22) & 1) << 4) | ((instr >> 12) & 0xF);
        const uint32_t off = (instr & 0xFF) * 4;
        const uint32_t addr = up ? c.r[rn] + off : c.r[rn] - off;
        bool ok = true;
        if (is_double) {
            if (load) c.d[d] = static_cast<uint64_t>(mem32(addr, &ok)) | (static_cast<uint64_t>(mem32(addr + 4, &ok)) << 32);
            else {
                store32(addr, static_cast<uint32_t>(c.d[d]), &ok);
                store32(addr + 4, static_cast<uint32_t>(c.d[d] >> 32), &ok);
            }
        } else {
            // Single precision: the 4-bit field holds s-register/2 and bit 22 holds its low bit, so the s-register is
            // (field << 1) | D. Verified against clang: `vldr s9,[r0]` = 0xEDD04A00 (field 4, D=1) and
            // `vstr s18,[sp]` = 0xED8D9A00 (field 9, D=0). Reading the field as the register number put the window
            // size (320x568, built with `vmov d9,r2,r2` / `vmov d8,r3,r3`) in s18/s16 while the stores wrote s9/s8,
            // so every frame the app computed arrived at the host as 0x0.
            const int s = vfp_s_index(d);
            if (load) vfp_set_s(c, s, mem32(addr, &ok));
            else store32(addr, vfp_s(c, s), &ok);
        }
        if (!ok) return unsupported("vldr/vstr outside guest memory");
        return true;
    }
    // VLDM/VSTM (including the VFP push/pop forms). Bits 7-4 are always 0 in this class; without that constraint the
    // `vmov d16, r2, r2` form (`ec422b30`, bits 7-4 = 0011) was read as a 48-register load from rn = r2 and quietly
    // overwrote a large slice of VFP state with stack data.
    // Bits 27-25 = 110 is the whole coprocessor load/store class: 1100 holds the VLDM forms and 1101 the VSTM ones.
    // Matching only 1100 left `vpush {d8}` (`ed2d8b02`, 1101 + P=1/U=0 = DB) unhandled while `vpop {d8}` (`ecbd8b02`)
    // ran, so a function that spilled a double register gave 8 bytes of stack back that it never took: the epilogue
    // popped its return address one slot too high and control left for a stack word (run_emu_08: the push at
    // 0x20120164 wrote sp=0x737ffd58, the vpush moved nothing, the vpop added 8, and the pop at 0x2012018c read from
    // 0x737ffd60). Bit 4 must stay 0 (the `vmov d16,r2,r2` form is not a transfer) and VLDR/VSTR is matched above.
    if ((instr & 0x0E000010u) == 0x0C000000u) {
        const bool is_double = (instr & 0x00000F00u) == 0x00000B00u;
        const bool load = (instr & 0x00100000u) != 0;
        const bool wb = (instr & 0x00200000u) != 0;
        const bool up = (instr & 0x00800000u) != 0;
        const bool pre = (instr & 0x01000000u) != 0;
        const int rn = (instr >> 16) & 0xF;
        const int first = (((instr >> 22) & 1) << 4) | ((instr >> 12) & 0xF);
        // imm8 counts 32-bit words, so a double-precision list holds half as many registers: `vpop {d8}` is imm8 = 2 for
        // ONE register. Reading imm8 as the register count made it move sp by 16 and clobber d9 as well as d8, which is
        // why every function that spilled a double register returned to a stack address instead of its caller.
        const int count = is_double ? ((instr & 0xFF) >> 1) : (instr & 0xFF);
        const int stride = is_double ? 8 : 4;
        uint32_t addr = c.r[rn];
        if (!up) addr -= static_cast<uint32_t>(count * stride);
        if (!pre && up) addr = c.r[rn];
        bool ok = true;
        for (int i = 0; i < count && ok; ++i) {
            if (is_double) {
                if (load) c.d[(first + i) & 31] = static_cast<uint64_t>(mem32(addr, &ok)) | (static_cast<uint64_t>(mem32(addr + 4, &ok)) << 32);
                else {
                    store32(addr, static_cast<uint32_t>(c.d[(first + i) & 31]), &ok);
                    store32(addr + 4, static_cast<uint32_t>(c.d[(first + i) & 31] >> 32), &ok);
                }
            } else {
                const int s = vfp_s_index(first) + i;
                if (load) vfp_set_s(c, s, mem32(addr, &ok));
                else store32(addr, vfp_s(c, s), &ok);
            }
            addr += stride;
        }
        if (!ok) return unsupported("vldm/vstm outside guest memory");
        if (wb) c.r[rn] = up ? addr : c.r[rn] - static_cast<uint32_t>(count * stride);
        return true;
    }
    // VMRS/VMSR: move the FP condition flags into (or out of) the core flags.
    if ((instr & 0x0FFF0FFFu) == 0x0EF10A10u) {
        c.cpsr = (c.cpsr & ~(kN | kZ | kC | kV)) | (c.fpscr & (kN | kZ | kC | kV));
        return true;
    }
    if ((instr & 0x0FFF0FFFu) == 0x0EE10A10u) {
        c.fpscr = (c.fpscr & ~(kN | kZ | kC | kV)) | ((instr >> 12) & 0xF ? c.r[(instr >> 12) & 0xF] & (kN | kZ | kC | kV) : 0);
        return true;
    }
    // VFP data processing, register form: bits 23, 21, 20 pick the operation, bit 22 is the destination's high bit
    // and bit 6 turns add/multiply into subtract/multiply-negate. Verified against the Swift overlays' encodings.
    if (std::getenv("LOADER_VFP_TRACE")) {
        const int op_dbg = (((instr >> 23) & 1) << 3) | (((instr >> 21) & 1) << 1) | ((instr >> 20) & 1);
        std::printf("[vfp] %08x op=%x size=%x src=%x b6=%d b4=%d\n", instr, op_dbg, (instr >> 8) & 0xF,
                    (instr >> 16) & 0xF, (instr >> 6) & 1, (instr >> 4) & 1);
    }
    if ((instr & 0x0E000000u) == 0x0E000000u && (instr & 0x00000010u) == 0 && ((instr >> 8) & 0x0F) >= 0x0A) {
        const int vd = (((instr >> 22) & 1) << 4) | ((instr >> 12) & 0xF);
        const int vn = (((instr >> 7) & 1) << 4) | ((instr >> 16) & 0xF);
        const int vm = (((instr >> 5) & 1) << 4) | (instr & 0xF);
        const int size = (instr >> 8) & 0xF;   // 0xA single precision, 0xB double precision
        const int op = (((instr >> 23) & 1) << 3) | (((instr >> 21) & 1) << 1) | ((instr >> 20) & 1);
        const bool neg = (instr & 0x40u) != 0;
        const bool is_d = size == 0xB;
        // `reg` arrives as the 5-bit D:field form (bit 4 is the separate low bit for singles), so a single-precision
        // register number is recovered as (field << 1) | low-bit.
        auto get = [&](int reg) -> double {
            return is_d ? vfp_f64(c, reg) : static_cast<double>(vfp_f32(c, vfp_s_index(reg)));
        };
        auto put = [&](int reg, double v) {
            if (is_d) vfp_set_f64(c, reg, v);
            else vfp_set_f32(c, vfp_s_index(reg), static_cast<float>(v));
        };
        switch (op) {
            case 0x0: put(vd, neg ? get(vd) - get(vn) * get(vm) : get(vd) + get(vn) * get(vm)); return true;   // VMLA/VMLS
            case 0x1: put(vd, neg ? -(get(vd) + get(vn) * get(vm)) : get(vd) - get(vn) * get(vm)); return true; // VNMLS/VNMLA
            case 0x2: { const double p = get(vn) * get(vm); put(vd, neg ? -p : p); return true; }               // VMUL/VNMUL
            case 0x3: put(vd, neg ? get(vn) - get(vm) : get(vn) + get(vm)); return true;                       // VADD/VSUB
            case 0x8: {                                                                                        // VDIV
                const double num = get(vn), den = get(vm);
                static int told = 0;
                if ((den == 0.0 || den != den || num != num) && told < 8) {
                    ++told;
                    std::printf("[vdiv] pc=%08x insn=%08x num=%g den=%g -> %g\n", c.r[15], instr, num, den, num / den);
                }
                put(vd, num / den);
                return true;
            }
            default: break;
        }
        // Everything below lives in the VCVT/VMOV/VCMP part of the space (op 0xB or 0xF); there bit 6 belongs to
        // the opcode rather than meaning "negate".
        const int src = (instr >> 16) & 0xF;
        const bool cvt_class = op == 0xB || op == 0xF;
        // VCMP / VCMPE. ARM encodes the compare class with bits 7:5 = 110 (0xC0) for VCMP and 111 (0xE0) for VCMPE;
        // the 0xC0 form is what the Swift overlays use for a plain `vcmp.f32 sN, sM` (0xeeb42ac0).
        if (cvt_class && src == 0x4 && ((instr & 0xF0u) == 0xC0u || (instr & 0xF0u) == 0xE0u || (instr & 0xF0u) == 0xA0u)) {
            const double a = get(vd), b = get(vm);
            uint32_t flags = 0;
            if (a != a || b != b) flags = kV | kC;
            else if (a < b) flags = kN;
            else if (a == b) flags = kZ | kC;
            else flags = kC;
            c.fpscr = (c.fpscr & ~(kN | kZ | kC | kV)) | flags;
            return true;
        }
        if (cvt_class && (src == 0x8 || src == 0x9 || src == 0xC || src == 0xD)) {
            if (is_d) {   // VCVT.<f64|s32|u32> 
                const int sm = vfp_s_index(vm);
                const double v = (src == 0xC || src == 0xD) ? static_cast<double>(vfp_f32(c, sm))
                                 : src == 0x8 ? static_cast<double>(static_cast<int32_t>(vfp_s(c, sm)))
                                              : static_cast<double>(static_cast<uint32_t>(vfp_s(c, sm)));
                vfp_set_f64(c, vd, v);
                return true;
            }
            if (src == 0xD) {   // F64 -> F32
                vfp_set_f32(c, vfp_s_index(vd), static_cast<float>(vfp_f64(c, vm)));
                return true;
            }
            return unsupported("VCVT");
        }
        if (cvt_class && src <= 0x1 && (instr & 0xF0u) == 0xD0u) {   // VCVT between float and integer
            const int sm = vfp_s_index(vm);
            const double v = is_d ? vfp_f64(c, sm) : static_cast<double>(vfp_f32(c, sm));
            vfp_set_s(c, vfp_s_index(vd), src == 0x0 ? static_cast<uint32_t>(static_cast<int32_t>(v)) : static_cast<uint32_t>(v));
            return true;
        }
        if (cvt_class && src == 0x0 && (instr & 0xF0u) == 0x00u) {   // VMOV (immediate)
            const uint32_t imm8 = (((instr >> 16) & 0xF) << 4) | (instr & 0xF);
            if (is_d) c.d[vd & 31] = vfp_expand_imm64(imm8);
            else vfp_set_s(c, vfp_s_index(vd), vfp_expand_imm32(imm8));
            return true;
        }
    }
    return unsupported("VFP/NEON instruction");
}

// A handled VFP/NEON instruction is one word long, so execution continues at pc + 4 (step() has already put the
// architectural pc + 8 into r15).
bool vfp_step(Cpu& c, uint32_t instr, uint32_t pc, Stop& stop) {
    if (!vfp_exec(c, instr, stop)) return false;
    c.r[15] = pc + 4;
    return true;
}

// ---------------------------------------------------------------------------------------------------------------
// Null-page branch trap.
//
// A 32-bit Swift app dispatches a class method through its metadata - `ldr r2, [r1, #0x34]` then `blx r2` - and a
// protocol requirement through its witness table the same way (`ldr r5, [r1, #4]`). If the table was never built (a
// data import the loader answered with a zeroed block, or a witness table that belongs to an overlay image that failed
// to map) the slot reads 0 and the guest branches into the null page. On a device that is a fault; here it used to be
// answered with nil, which hides the producer and lets the caller continue with a fabricated result.
//
// This names the branch, the whole register file, and - when the branch register was loaded from memory - the exact
// slot it came from, resolved against the Mach-O symbol of the image it belongs to. LOADER_ARMV7_NULL_TRAP=1 stops the
// guest call at the branch; without it the call is answered nil exactly as before, so a run keeps making progress.
struct LoadSite {
    uint32_t site = 0, rbase = 0, base = 0, off = 0, value = 0;
    bool valid = false;
};
LoadSite g_last_load[16];
// Register an indirect branch went through, so the trap above can report the slot the pointer came from.
int g_branch_reg = -1;

void note_load(int rd, uint32_t site, int rbase, uint32_t base, uint32_t off, uint32_t value) {
    if (rd < 0 || rd > 15) return;
    LoadSite& s = g_last_load[rd];
    s.site = site;
    s.rbase = static_cast<uint32_t>(rbase);
    s.base = base;
    s.off = off;
    s.value = value;
    s.valid = true;
}

const char* image_leaf_name(const std::string& path) {
    const size_t at = path.find_last_of("/\\");
    return at == std::string::npos ? path.c_str() : path.c_str() + at + 1;
}

// "Calculator!(sym+0x4)", "libswiftCore.dylib+0x1f320" or "heap+0x120" for a guest address.
std::string describe_guest_address(uint32_t addr) {
    for (const Image& im : g_loaded_images) {
        if (addr < im.base_addr || addr - im.base_addr >= im.span) continue;
        const char* best = nullptr;
        uint32_t best_at = 0;
        for (const auto& kv : im.defined) {
            if (kv.second < im.min_vm) continue;
            const uint32_t at = im.base_addr + (kv.second - im.min_vm);
            if (at > addr) continue;
            if (!best || at > best_at) { best = kv.first.c_str(); best_at = at; }
        }
        char buf[288];
        if (best)
            std::snprintf(buf, sizeof buf, "%s!(%s+0x%x)", image_leaf_name(im.path), best, addr - best_at);
        else
            std::snprintf(buf, sizeof buf, "%s+0x%x", image_leaf_name(im.path), addr - im.base_addr);
        return buf;
    }
    if (const char* stub = stub_name(addr)) return std::string("stub:") + stub;
    if (const char* istub = image_stub_name(addr)) return std::string("image-stub:") + istub;
    if (const Region* r = region_at(addr)) {
        char buf[96];
        std::snprintf(buf, sizeof buf, "%s+0x%x", r->what && *r->what ? r->what : "region",
                      static_cast<unsigned>(addr - r->lo));
        return buf;
    }
    return "unmapped";
}

bool null_branch_trap(Cpu& c, uint32_t target, int reg, Stop& stop) {
    static std::unordered_set<uint64_t> reported;
    static const bool fatal = std::getenv("LOADER_ARMV7_NULL_TRAP") != nullptr;
    const uint64_t key = (static_cast<uint64_t>(target) << 8) | static_cast<uint32_t>(reg < 0 ? 15 : reg);
    if (reported.size() < 32 && reported.insert(key).second) {
        std::printf("[armv7] NULL-PAGE BRANCH %s%s -> 0x%08x\n", reg >= 0 ? (c.thumb ? "blx/bx" : "bx") : "pc",
                    reg >= 0 ? "" : " loaded", target);
        std::printf("[armv7]   at pc=0x%08x %s  lr=0x%08x %s\n", g_last_pc, describe_guest_address(g_last_pc).c_str(),
                    c.r[14], describe_guest_address(c.r[14]).c_str());
        if (reg >= 0 && reg < 16 && g_last_load[reg].valid) {
            const LoadSite& l = g_last_load[reg];
            std::printf("[armv7]   slot: ldr r%d, [r%u, #0x%x] at pc=0x%08x %s  base=0x%08x -> value=0x%08x\n", reg,
                        l.rbase, l.off, l.site, describe_guest_address(l.site).c_str(), l.base, l.value);
            if (l.base && l.off && in_regions(l.base + l.off, 4))
                std::printf("[armv7]   table: 0x%08x %s (+0x%x of its block)  word=0x%08x\n", l.base,
                            describe_guest_address(l.base).c_str(), l.off, l.value);
        }
        std::printf("[armv7]   r0=%08x r1=%08x r2=%08x r3=%08x r4=%08x r5=%08x r6=%08x r7=%08x\n", c.r[0], c.r[1],
                    c.r[2], c.r[3], c.r[4], c.r[5], c.r[6], c.r[7]);
        std::printf("[armv7]   r8=%08x r9=%08x r10=%08x r11=%08x r12=%08x sp=%08x lr=%08x pc=%08x cpsr=%08x\n",
                    c.r[8], c.r[9], c.r[10], c.r[11], c.r[12], c.r[13], c.r[14], g_last_pc, c.cpsr);
        bool sok = true;
        for (int i = 0; i < 8; ++i) {
            const uint32_t w = mem32(c.r[13] + 4u * static_cast<uint32_t>(i), &sok);
            std::printf("[armv7]   stack sp+%02x = 0x%08x %s\n", 4 * i, sok ? w : 0u,
                        sok && is_guest_imp(w) ? "(guest code)" : "");
        }
        ring_dump();
    }
    if (fatal) {
        char buf[128];
        std::snprintf(buf, sizeof buf, "null-page branch to 0x%08x from pc=0x%08x", target, g_last_pc);
        stop.hit = true;
        stop.reason = buf;
        return false;
    }
    c.r[0] = 0;
    c.r[15] = c.r[14];
    return true;
}

// LOADER_ARMV7_AT_PC=<hex>: at that guest pc, print the register file once and, for every register that points at
// mapped guest memory, the object's identity and its first 16 words. An ivar whose contents decide a guest branch has
// to be named by the object that holds it, not by the register number in a later dump.
// LOADER_ARMV7_ENTRY_PC=<hex>: at the caller just before the guard, log the entry pointer, its first four words and
// the return registers, so the entry add/return convention is read from machine state instead of inferred. Also reports
// the symbol of lr (the addMetadataEntry return address) and of the instruction before it.
void entry_pc_dump(Cpu& c, uint32_t pc) {
    static const uint32_t want = env_pc("LOADER_ARMV7_ENTRY_PC", 0);
    // The cache store executes in the bundled libswiftCore side image, not in the app image: the running pc is a side
    // image address, so compare it in either image's own addressing rather than a Calculator-image offset.
    if (!want || pc != want) return;
    static int n = 0;
    if (n++ >= 8) return;
    const uint32_t ep = c.r[11];
    bool ok = true;
    std::printf("[entry] pc=%08x add=%s prev=%s r11=0x%08x r0=0x%08x r1=0x%08x r2=0x%08x r3=0x%08x "
                "lr=0x%08x %s\n",
                pc, describe_guest_address(c.r[14]).c_str(), describe_guest_address(g_last_prev_pc).c_str(), ep,
                c.r[0], c.r[1], c.r[2], c.r[3], c.r[14], describe_guest_address(c.r[14]).c_str());
    if (ep >= 0x1000 && in_regions(ep, 16)) {
        std::printf("[entry]   words:");
        for (int k = 0; k < 4; ++k) std::printf(" %08x", mem32(ep + 4u * static_cast<uint32_t>(k), &ok));
        std::printf("\n[entry]   [r11,#0x10]=%08x\n", mem32(ep + 0x10, &ok));
    }
}

void at_pc_dump(Cpu& c, uint32_t pc) {
    static const uint32_t want = env_pc("LOADER_ARMV7_AT_PC", 0);
    if (!want || pc != want) return;
    static int n = 0;
    if (n++ >= 6) return;
    std::printf("[atpc] pc=%08x r0=%08x r1=%08x r2=%08x r3=%08x r4=%08x r5=%08x r6=%08x r7=%08x "
                "r8=%08x r9=%08x r10=%08x r11=%08x r12=%08x sp=%08x lr=%08x\n",
                pc, c.r[0], c.r[1], c.r[2], c.r[3], c.r[4], c.r[5], c.r[6], c.r[7], c.r[8], c.r[9],
                c.r[10], c.r[11], c.r[12], c.r[13], c.r[14]);
    {
        // Name the import this instruction calls, from the loader's own image-stub table (never from the args).
        bool ok = true;
        const uint32_t w = mem32(pc, &ok);
        if (ok && (w & 0xFF000000u) == 0xEB000000u) {
            const uint32_t tgt = pc + 8u + static_cast<uint32_t>(static_cast<int32_t>(w << 8) >> 6);
            const char* sym = image_stub_name(tgt);
            std::printf("[atpc]   bl insn=%08x target=%08x image_stub=%s\n", w, tgt, sym ? sym : "(none)");
        }
    }
    for (int i = 0; i < 13; ++i) {
        const uint32_t v = c.r[i];
        if (v < 0x1000 || !in_regions(v, 4)) continue;
        std::printf("[atpc]   r%d=0x%08x %s\n", i, v, describe_guest_object(v).c_str());
        bool ok = true;
        std::printf("[atpc]   obj:");
        for (int k = 0; k < 16; ++k) std::printf(" %08x", mem32(v + 4u * static_cast<uint32_t>(k), &ok));
        std::printf("\n");
    }
}

// Executes one ARM-state instruction. Returns false when the interpreter must stop (and fills stop).
bool step_inner(Cpu& c, Stop& stop) {
    const uint32_t pc = c.r[15];
    for (int i = 0; i < 16; ++i) g_step_r[i] = c.r[i];
    at_pc_dump(c, pc);
    entry_pc_dump(c, pc);
    // The register the *previous* instruction branched through is what names a null-page target's producer.
    const int branch_reg = g_branch_reg;
    g_branch_reg = -1;
    // Report the object an instrumented indirect call returned, with its isa and the fields a Swift layout body reads.
    if (g_indirect_ret && pc == g_indirect_ret) {
        g_indirect_ret = 0;
        bool okr = false;
        const uint32_t obj = c.r[0] & ~3u;
        std::printf("[indirect-ret] pc=%08x obj=%08x isa=%08x field_0x8=%08x field_0xc=%08x\n", pc, c.r[0],
                    mem32(obj, &okr), mem32(obj + 8, &okr), mem32(obj + 0xc, &okr));
    }
    {
        bool rok = true;
        const uint32_t w = mem32(pc & ~3u, &rok);
        ring_note(pc, rok ? w : 0u, c.thumb, c.r[14], c.r[13]);
    }
    static uint32_t trace_lo = 0, trace_hi = 0;
    static bool trace_ready = false;
    if (!trace_ready) {
        trace_ready = true;
        if (const char* spec = std::getenv("LOADER_ARMV7_PC_TRACE")) {
            unsigned lo = 0, hi = 0;
            if (std::sscanf(spec, "%x-%x", &lo, &hi) == 2) { trace_lo = lo; trace_hi = hi; }
        }
    }
    if (trace_lo && pc >= trace_lo && pc < trace_hi)
        std::printf("[pc] A %08x r0=%08x r1=%08x r2=%08x r3=%08x r4=%08x r5=%08x r6=%08x r7=%08x r11=%08x "
                    "sp=%08x lr=%08x\n",
                    pc, c.r[0], c.r[1], c.r[2], c.r[3], c.r[4], c.r[5], c.r[6], c.r[7], c.r[11], c.r[13],
                    c.r[14]);
    // LOADER_ARMV7_ENTRY=<hex>: an unconditional hook on one guest address. A PC-range trace misses the call when the
    // path is only taken on some runs, so this names the receiver and the caller's link register for every arrival.
    // Gated by the environment variable, so it cannot change semantics.
    {
        static const uint32_t entry_hook = [] {
            const char* e = std::getenv("LOADER_ARMV7_ENTRY");
            return e ? static_cast<uint32_t>(std::strtoul(e, nullptr, 16)) : 0u;
        }();
        if (entry_hook && pc == entry_hook)
            std::printf("[entry] pc=%08x self=%08x r1=%08x r2=%08x r3=%08x r4=%08x r5=%08x r7=%08x r11=%08x "
                        "sp=%08x lr=%08x from=%08x word=%08x\n",
                        pc, c.r[0], c.r[1], c.r[2], c.r[3], c.r[4], c.r[5], c.r[7], c.r[11], c.r[13], c.r[14],
                        g_last_pc, g_last_word);
    }
    if (pc == 0x30000018u) {
        static int dbg = 0;
        if (dbg++ < 4)
            std::printf("[dbg] step A reached the __Znwm stub lr=%08x thumb=%d name=%s\n", c.r[14], c.thumb ? 1 : 0,
                        stub_name(pc) ? stub_name(pc) : "(none)");
    }
    if (!pc_is_code(pc) && !stub_name(pc) && !image_stub_name(pc) && pc != 0 && pc != 0xFFFFFFFEu) {
        static std::unordered_set<uint32_t> said;
        if (said.insert(pc).second && said.size() <= 24) {
            // Name the object when the target is one: a jump into a host-allocated instance or class object means a
            // dispatch slot answered with an object where a function pointer belongs.
            const std::string what = describe_guest_object(pc);
            std::printf("[armv7] pc=0x%08x is outside every image's __TEXT; it was reached from A%08x  %08x%s%s\n", pc,
                        g_last_pc, g_last_word, what.empty() ? "" : " -> ", what.c_str());
            ring_dump();   // evidence: the 64 instructions that led here, with ARM/Thumb state and lr/sp
        }
    }
    if (const char* called = stub_name(pc)) {
        stop.hit = true;
        stop.reason = called;
        return false;
    }
    if (pc < 0x1000u) {
        // A branch into the null page: a Swift vtable or witness slot the loader never filled. Dump everything that
        // identifies the producer; see null_branch_trap above.
        return null_branch_trap(c, pc, branch_reg, stop);
    }
    if (pc == 0xFFFFFFFEu) {
        stop.reason = "guest returned";
        return false;
    }
    if (pc & 1) {
        // A branch that carried the Thumb bit into a word-aligned pc: enter Thumb instead of faulting on it, which is
        // what the hardware would do after `bx`/`blx`/`ldr pc` set the mode from bit 0.
        c.thumb = true;
        c.r[15] = pc & ~1u;
        return true;
    }
    if (pc & 3) {
        // A 2-mod-4 target with bit 0 clear is a Thumb function pointer whose low bit was lost - `_imp` stored in a
        // field typed as a plain pointer, or a vtable slot written by a host that does not keep the bit. ARM code
        // never starts at 2-mod-4, so the address can only be the first halfword of a Thumb function; entering Thumb
        // there reproduces what the stripped pointer meant. Only do it when the caller itself was in Thumb state,
        // because in ARM state a misaligned target really is a fault.
        stop.reason = "unaligned pc";
        return false;
    }
    bool ok = true;
    const uint32_t instr = mem32(pc, &ok);
    if (!ok) {
        stop.reason = "pc outside mapped guest memory";
        return false;
    }
    note_fetch(pc, instr);
    // UDF has to be recognised before the group dispatch: 0xe7ffdefe (Swift's trap) has bits 27-26 set and would
    // otherwise be reported as an undecodable "media" instruction, which sends a reader looking for a missing encoding.
    if ((instr & 0x0FF000F0u) == 0x07F000F0u) {
        // `e7ffdefe` is Swift's trap (`Builtin.int_trap`): a bounds check, overflow check or `fatalError`. Returning to
        // the caller - which is what this did - turned a real guest failure into a silent retry: `-[CalculatorKeypadView
        // layoutSubviews]` re-entered the same call and burned the whole 400000-step budget (68 truncations per run)
        // with no anchor in the log. A trap ends the call as a failure, with the state that tripped it.
        static std::unordered_set<uint32_t> traps;
        if (traps.insert(pc).second && traps.size() <= 24) {
            // r6-r12 too: a Swift trap is often a nil check on a callee-saved register (r11 is the base the guest
            // loaded from), and without those the dump cannot say which object the failing load used.
            std::printf("[armv7] UDF trap 0x%04x at pc=0x%08x lr=0x%08x r0=0x%08x r1=0x%08x r2=0x%08x r3=0x%08x "
                        "r4=0x%08x r5=0x%08x r6=0x%08x r7=0x%08x r8=0x%08x r9=0x%08x r10=0x%08x r11=0x%08x "
                        "r12=0x%08x sp=0x%08x lastpc=0x%08x lastword=%08x prevpc=0x%08x prevword=%08x\n",
                        instr & 0xFFFF, pc, c.r[14], c.r[0], c.r[1], c.r[2], c.r[3], c.r[4], c.r[5], c.r[6],
                        c.r[7], c.r[8], c.r[9], c.r[10], c.r[11], c.r[12], c.r[13], g_last_pc, g_last_word,
                        g_last_prev_pc, g_last_prev_word);
            // The three control transfers that led here: a Swift trap is entered by a branch, so these name the guard's
            // caller without needing a separate disassembly of the pc.
            br_dump(3);
            {
                // The raw word, so the trap states its own instruction instead of relying on a separate disassembler:
                // a decode printed later in this document is only as good as the bytes it was handed. pc must read back
                // as 0xe7ffdefe for the trap site to be trusted; `vm = pc - 0x0FFFC000` is the slide, not pc - 0x10000000.
                bool wok = true;
                const uint32_t pword = mem32(pc, &wok);
                const bool wok2 = wok;
                const uint32_t lword = mem32(c.r[14], &wok);
                std::printf("[armv7]   raw pc[0x%08x]=%08x%s lr[0x%08x]=%08x%s\n", pc, pword,
                            wok2 ? "" : " (unreadable)", c.r[14], lword, wok ? "" : " (unreadable)");
            }
            // Name the trap site itself. A trap inside a dylib is only actionable once you know whether the pc is real
            // code, an image's own import stub, this loader's named stub, or memory that is not code at all - and the
            // same for the link register, since a trap whose lr is an import stub is a stub that answered with a trap.
            auto site = [](uint32_t a, char* out, size_t n) {
                const Region* r = region_at(a);
                std::snprintf(out, n, "%s+0x%x code=%d stub=%s imgstub=%s", r ? r->what : "unmapped",
                              r ? static_cast<unsigned>(a - r->lo) : 0u, pc_is_code(a) ? 1 : 0,
                              stub_name(a) ? stub_name(a) : "-", image_stub_name(a) ? image_stub_name(a) : "-");
            };
            char spc[192], slr[192];
            site(pc, spc, sizeof spc);
            site(c.r[14], slr, sizeof slr);
            std::printf("[armv7]   trap pc[%s] lr[%s]\n", spc, slr);
            // The exclusive monitor as it stands when the trap fires: a reservation that survives an intervening
            // guest call lets a STREX win or lose against a stale address, and the CAS then hands the caller an
            // observed value that is not what memory holds. Printed wherever the trap fires, so the caller capture
            // does not depend on guessing a side-image address.
            std::printf("[armv7]   trap excl_valid=%d excl_addr=%08x trap_r11=%08x trap_sp=%08x\n",
                        g_excl_valid ? 1 : 0, g_excl_addr, c.r[11], c.r[13]);
            // Name the caller that transferred into this trampoline from the recorded branch ledger instead of from a
            // guessed address, and print the callee-saved registers that boundary must preserve.
            {
                const unsigned have = g_br_at < 32 ? g_br_at : 32;
                for (unsigned i = 0; i < have; ++i) {
                    const BrEnt& e = g_br[(g_br_at - have + i) & 31];
                    if (e.target < 0x1008ae4cu || e.target >= 0x1008ae98u) continue;
                    std::printf("[armv7]   trap caller %08x (%s) -> %08x word=%08x r4=%08x r5=%08x r6=%08x r7=%08x "
                                "r8=%08x r9=%08x r10=%08x r11=%08x\n",
                                e.src, describe_guest_address(e.src).c_str(), e.target, e.word, c.r[4], c.r[5], c.r[6],
                                c.r[7], c.r[8], c.r[9], c.r[10], c.r[11]);
                }
            }
            bool sok = true;
            for (int i = 0; i < 8; ++i) {
                const uint32_t w = mem32(c.r[13] + 4u * static_cast<uint32_t>(i), &sok);
                std::printf("[armv7]   trap stack sp+%02x = 0x%08x\n", 4 * i, sok ? w : 0u);
            }
            br_dump(12);
            // A conditional trap is a bounds/overflow check that failed, and the object it checked is the evidence a
            // reader needs: which collection, which header words (isa / refcount / count / capacity) and whether those
            // words came out of the binary or out of this loader's own allocation. Dump every register that points at
            // mapped guest memory, with its object identity and its first header words.
            for (int i = 0; i < 13; ++i) {
                const uint32_t v = c.r[i];
                if (v < 0x1000 || !in_regions(v, 4)) continue;
                std::printf("[armv7]   trap r%d=0x%08x %s\n", i, v, describe_guest_object(v).c_str());
                bool wok = true;
                std::printf("[armv7]   heap 0x%08x:", v);
                // 16 words: a Swift instance's stored properties start after the NSTextStorage header, and a trap that
                // force-unwraps one of them is only readable when the whole block is shown ("+0x28 is 0" needs the
                // neighbours to tell an unassigned property from a wrong field offset).
                for (int k = 0; k < 16; ++k) std::printf(" %08x", mem32(v + 4u * static_cast<uint32_t>(k), &wok));
                std::printf("\n");
            }
        }
        // A trap on a real device ends the process: `udf` raises an exception and no instruction after it runs. Moving pc
        // to lr instead fabricated a return to an address that is not a call site - Swift places the trap inline after a
        // call that never returns, so lr still holds the *caller's* return address - and the guest then resumed in the
        // middle of an unrelated function whose epilogue popped a word no prologue had pushed. Run 303 shows it: the trap
        // at pc=0x8100ac8c (libswiftFoundation's `trap` guarding a failed bridge) continued to 0x2018393c, the epilogue of
        // _swift_conformsToProtocol, and its `pop {r4-r7,pc}` read the app's saved r6. The call ends here with the state
        // that trapped; nothing else may run after a trap.
        // A trap block must not be stepped over: run 375 did exactly that and walked from the trapping word into the next
        // trap (0x1008b528 -> 0x1008b52c -> ...) and then into pc=0x28, raising a bad isa (0x4400ed40). A trap ends the
        // call with the state that trapped, which is what the rest of this loader's diagnostics assume.
        stop.reason = "swift trap";
        return false;
    }
    const uint32_t cond = instr >> 28;
    c.r[15] = pc + 8;

    if (cond == 0xF) {
        // BLX immediate (unconditional): cond=1111, bits 27:25=101, H=bit24.
        if (((instr >> 25) & 7) == 5) {
            uint32_t off = ((instr & 0x00FFFFFF) << 2) | ((instr >> 24) & 1) << 1;
            if (off & 0x02000000) off |= 0xFC000000;
            c.r[14] = pc + 4;
            const uint32_t target = pc + 8 + off;
            frame_note(pc, target, static_cast<uint32_t>(c.r[6]), static_cast<uint32_t>(c.r[4]));
            c.thumb = true;   // BLX immediate always switches to Thumb
            if (std::getenv("LOADER_ARMV7_PC_TRACE")) std::printf("[blx-imm] %08x lr=%08x\n", target, c.r[14]);
            c.r[15] = target & ~1u;
            return true;
        }
        // Advanced SIMD loads/stores and data processing live in the unconditional encoding space.
        if ((instr & 0x0E000000u) == 0x04000000u || (instr & 0x0E000000u) == 0x02000000u)
            return vfp_step(c, instr, pc, stop);
        stop.reason = "unconditional instruction";
        return false;
    }
    if (!cond_ok(cond, c.cpsr)) {
        cond_trace(pc, instr, cond, false, c);
        c.r[15] = pc + 4;
        return true;
    }
    cond_trace(pc, instr, cond, true, c);

    // Multiply and multiply-long (MUL, MLA, UMULL, UMLAL, SMULL, SMLAL). They share the data-processing group's top
    // bits - `umull r9, r3, r1, r6` (e0839691) has bits 27-25 = 000 and 24-21 = 0100, exactly like `add` - so without
    // this check they were executed as `add r9, r3, r1, ror r6` and every 64-bit product in Swift's SipHash came out
    // wrong (a 0xeb382d69 seed multiplied into garbage pointers). Bit 7 of a register-shifted operand is always 0 in
    // the data-processing encoding, so bits 7-4 = 1001 can only be this family.
    if ((instr & 0x0F800000u) == 0x00800000u && !(instr & (1u << 20)) && ((instr >> 4) & 0xFu) == 9u) {
        const uint32_t cls = (instr >> 21) & 7;              // 0 MUL, 1 MLA, 4 UMULL, 5 UMLAL, 6 SMULL, 7 SMLAL
        const uint32_t rdhi = (instr >> 16) & 0xF, rdlo = (instr >> 12) & 0xF;
        const uint32_t rs = (instr >> 8) & 0xF, rm = instr & 0xF;
        const uint32_t a = c.r[rm], b = c.r[rs];
        if (cls <= 1) {                                     // MUL / MLA: Rd is in the RdHi field, Ra in RdLo
            c.r[rdhi] = a * b + (cls ? c.r[rdlo] : 0u);
        } else {
            uint64_t acc = 0;
            if (cls & 1) acc = (static_cast<uint64_t>(c.r[rdhi]) << 32) | c.r[rdlo];   // UMLAL / SMLAL
            const uint64_t prod =
                (cls & 2) ? static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(a)) *
                                                  static_cast<int64_t>(static_cast<int32_t>(b)))
                          : static_cast<uint64_t>(a) * static_cast<uint64_t>(b);
            const uint64_t res = prod + acc;
            if (rdlo != 15) c.r[rdlo] = static_cast<uint32_t>(res);
            if (rdhi != 15) c.r[rdhi] = static_cast<uint32_t>(res >> 32);
        }
        c.r[15] = pc + 4;
        return true;
    }

    // VFP/NEON load and store (vldr/vstr, vldm/vstm, vpush/vpop) ahead of the general group dispatch: the writeback of
    // the decrementing forms must be the block start, and a `vpop {d8}` must raise sp by the encoding's word count (8
    // for two words), otherwise the epilogue that restores a spilled double pops its return address one slot too high.
    // Dispatching here keeps every one of them on the single implementation instead of a per-opcode special case.
    if ((instr & 0x0E000000u) == 0x0C000000u && (instr & 0x000F0000u) != 0x000F0000u) {
        if (!vfp_exec(c, instr, stop)) return false;
        c.r[15] = pc + 4;
        return true;
    }

    const uint32_t group = (instr >> 25) & 7;

    // MOVW / MOVT
    if ((instr & 0x0FF00000) == 0x03000000 || (instr & 0x0FF00000) == 0x03400000) {
        const uint32_t rd = (instr >> 12) & 0xF;
        const uint32_t imm16 = ((instr >> 4) & 0xF000) | (instr & 0xFFF);
        if ((instr & 0x0FF00000) == 0x03000000) c.r[rd] = imm16;
        else c.r[rd] = (c.r[rd] & 0xFFFF) | (imm16 << 16);
        c.r[15] = pc + 4;
        return true;
    }

    // BX / BLX register
    if ((instr & 0x0FFFFFF0) == 0x012FFF10 || (instr & 0x0FFFFFF0) == 0x012FFF30) {
        const uint32_t rm = instr & 0xF;
        const uint32_t target = c.r[rm];
        g_branch_reg = static_cast<int>(rm);
        // LOADER_ARMV7_INDIRECT=<guest pc>: name one indirect call site - the registers it passes, the target it calls -
        // and, at the return address, the object it produced with its isa and the word at +0xc. Instrumentation only.
        if (g_indirect_pc && pc == g_indirect_pc) {
            std::printf("[indirect] pc=%08x rm=r%u target=%08x r0=%08x r1=%08x r2=%08x r3=%08x r11=%08x lr=%08x sp=%08x\n",
                        pc, rm, target, c.r[0], c.r[1], c.r[2], c.r[3], c.r[11], c.r[14], c.r[13]);
            g_indirect_ret = pc + 4;
        }
        if ((instr & 0x0FFFFFF0) == 0x012FFF30) c.r[14] = pc + 4;
        if (std::getenv("LOADER_ARMV7_PC_TRACE")) std::printf("[bx] %08x lr=%08x\n", target, c.r[14]);
        c.thumb = (target & 1) != 0;
        c.r[15] = target & ~1u;
        if (target < 0x1000u) return null_branch_trap(c, target, static_cast<int>(rm), stop);
        return true;
    }

    if (group == 0 || group == 1) {
        // MRS / MSR (flags only).
        if ((instr & 0x0FBF0FFF) == 0x010F0000) {
            c.r[(instr >> 12) & 0xF] = c.cpsr;
            c.r[15] = pc + 4;
            return true;
        }
        if ((instr & 0x0FB0FFF0) == 0x0120F000) {
            c.cpsr = (c.cpsr & 0x0FFFFFFF) | (c.r[instr & 0xF] & 0xF0000000);
            c.r[15] = pc + 4;
            return true;
        }
        // MUL / MLA
        if ((instr & 0x0FC000F0) == 0x00000090) {
            const uint32_t rd = (instr >> 16) & 0xF, rn = (instr >> 12) & 0xF, rs = (instr >> 8) & 0xF,
                           rm = instr & 0xF;
            uint32_t v = c.r[rm] * c.r[rs];
            if (instr & (1 << 21)) v += c.r[rn];
            c.r[rd] = v;
            if (instr & (1 << 20)) set_nz(c, v);
            c.r[15] = pc + 4;
            return true;
        }
        // Halfword and signed byte/halfword transfers (immediate and register offset).
        if ((instr & 0x0E000090) == 0x00000090) {
            const bool pre = (instr & (1u << 24)) != 0, up = (instr & (1u << 23)) != 0;
            const bool imm_form = (instr & (1u << 22)) != 0, wb = (instr & (1u << 21)) != 0;
            const bool load = (instr & (1u << 20)) != 0;
            const int rn = (instr >> 16) & 0xF, rt = (instr >> 12) & 0xF;
            const uint32_t sh = (instr >> 5) & 3;
            const uint32_t offset = imm_form ? (((instr >> 4) & 0xF0) | (instr & 0xF)) : c.r[instr & 0xF];
            const uint32_t base = c.r[rn];
            const uint32_t addr = pre ? (up ? base + offset : base - offset) : base;
            bool ok = true;
            if (sh == 1) {
                if (load) c.r[rt] = mem16(addr, &ok);
                else store16(addr, static_cast<uint16_t>(c.r[rt]), &ok);
            } else if (sh == 2) {
                // 1101: LDRSB when loading, LDRD when storing (the doubleword form keeps L clear). The two doubleword
                // cases were swapped here, so `strd r8, r9, [r4, #0xc]` - how Swift writes an array buffer's
                // {count, capacity} pair - was executed as a load: the fresh buffer's header stayed zero and the load
                // clobbered r8/r9 instead. Every append then computed a capacity of 0 and a trailing count of -1 (the
                // `_memmove(len=0xfffffffc)` at vmaddr 0xaec44), so only one keypad cell was ever built. Reference
                // encodings (armv7 clang/capstone): 0xE1C480D8 = ldrd r8, sb, [r4, #8]; 0xE1C480FC = strd r8, sb, [r4, #0xc].
                if (load) c.r[rt] = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(mem8(addr, &ok))));
                else {
                    const uint32_t lo = mem32(addr, &ok);
                    const uint32_t hi = mem32(addr + 4, &ok);
                    c.r[rt] = lo;
                    if (rt + 1 < 15) c.r[rt + 1] = hi;
                }
            } else {
                // 1111: LDRSH when loading, STRD when storing.
                if (load) c.r[rt] = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(mem16(addr, &ok))));
                else {
                    store32(addr, c.r[rt], &ok);
                    if (rt + 1 < 15) store32(addr + 4, c.r[rt + 1], &ok);
                }
            }
            if (!ok) { stop.reason = transfer_reason(addr, pc, instr); return false; }
            if (!pre || wb) c.r[rn] = up ? base + offset : base - offset;
            c.r[15] = pc + 4;
            return true;
        }
        // Data processing
        const uint32_t op = (instr >> 21) & 0xF;
        const bool s = instr & (1 << 20);
        const uint32_t rn = (instr >> 16) & 0xF, rd = (instr >> 12) & 0xF;
        uint32_t op2 = 0;
        bool shcarry = c.cpsr & kC;
        if (instr & (1 << 25)) {
            const uint32_t imm = instr & 0xFF, rot = ((instr >> 8) & 0xF) * 2;
            op2 = (imm >> rot) | (imm << (32 - rot));
            if (rot) shcarry = op2 >> 31;
        } else {
            const uint32_t rm = instr & 0xF;
            const uint32_t type = (instr >> 5) & 3;
            uint32_t amount = (instr & (1 << 4)) ? c.r[(instr >> 8) & 0xF] & 0xFF : (instr >> 7) & 0x1F;
            uint32_t v = c.r[rm];
            if (amount == 0 && (instr & (1 << 4))) {
                op2 = v;
            } else if (type == 0) {
                if (amount == 0) op2 = v;
                else if (amount < 32) { shcarry = (v >> (32 - amount)) & 1; op2 = v << amount; }
                else { shcarry = amount == 32 ? (v & 1) : 0; op2 = 0; }
            } else if (type == 1) {
                if (amount == 0) amount = 32;
                if (amount < 32) { shcarry = (v >> (amount - 1)) & 1; op2 = v >> amount; }
                else { shcarry = amount == 32 ? (v >> 31) & 1 : 0; op2 = 0; }
            } else if (type == 2) {
                if (amount == 0) amount = 32;
                if (amount < 32) { shcarry = (v >> (amount - 1)) & 1; op2 = static_cast<uint32_t>(static_cast<int32_t>(v) >> amount); }
                else { shcarry = (v >> 31) & 1; op2 = (v & 0x80000000u) ? 0xFFFFFFFFu : 0; }
            } else {
                if (amount == 0) { const uint32_t cin = (c.cpsr & kC) ? 0x80000000u : 0; op2 = (cin | (v >> 1)); shcarry = v & 1; }
                else { const uint32_t a = amount & 31; op2 = a ? ((v >> a) | (v << (32 - a))) : v; shcarry = op2 >> 31; }
            }
        }
        const uint32_t a = c.r[rn];
        uint32_t res = 0;
        const uint32_t flags_before = c.cpsr;
        // Only the carry-writing forms (ADC/SBC/RSC) read the carry flag; plain ADD/SUB/RSB ignore it even when C is
        // set. The S bit controls flag writeback, not whether the carry is consumed.
        const bool carry_op = op == 0x5 || op == 0x6 || op == 0x7;
        const uint32_t carry_in = (carry_op && (c.cpsr & kC)) ? 1u : 0u;
        switch (op) {
            case 0x0: res = a & op2; c.cpsr = (c.cpsr & ~(kN | kZ | kC)) | (shcarry ? kC : 0); set_nz(c, res); break;
            case 0x1: res = a ^ op2; c.cpsr = (c.cpsr & ~(kN | kZ | kC)) | (shcarry ? kC : 0); set_nz(c, res); break;
            case 0x2: {
                res = a - op2;
                const bool cy = a >= op2;
                const bool ov = ((a ^ op2) & (a ^ res)) >> 31;
                c.cpsr = (c.cpsr & ~(kN | kZ | kC | kV)) | (cy ? kC : 0) | (ov ? kV : 0);
                set_nz(c, res);
                break;
            }
            case 0x3: {
                res = op2 - a;
                const bool cy = op2 >= a;
                const bool ov = ((op2 ^ a) & (op2 ^ res)) >> 31;
                c.cpsr = (c.cpsr & ~(kN | kZ | kC | kV)) | (cy ? kC : 0) | (ov ? kV : 0);
                set_nz(c, res);
                break;
            }
            case 0x4: {
                const uint64_t wide = static_cast<uint64_t>(a) + op2 + carry_in;
                res = static_cast<uint32_t>(wide);
                const bool ov = (~(a ^ op2) & (a ^ res)) >> 31;
                c.cpsr = (c.cpsr & ~(kN | kZ | kC | kV)) | ((wide >> 32) ? kC : 0) | (ov ? kV : 0);
                set_nz(c, res);
                break;
            }
            case 0x5: {
                const uint64_t wide = static_cast<uint64_t>(a) - op2 - (carry_in ? 0 : 1);
                res = static_cast<uint32_t>(wide);
                const bool cy = static_cast<uint64_t>(a) >= static_cast<uint64_t>(op2) + (carry_in ? 0 : 1);
                const bool ov = ((a ^ op2) & (a ^ res)) >> 31;
                c.cpsr = (c.cpsr & ~(kN | kZ | kC | kV)) | (cy ? kC : 0) | (ov ? kV : 0);
                set_nz(c, res);
                break;
            }
            case 0x6: {
                const uint64_t wide = static_cast<uint64_t>(op2) - a - (carry_in ? 0 : 1);
                res = static_cast<uint32_t>(wide);
                const bool cy = static_cast<uint64_t>(op2) >= static_cast<uint64_t>(a) + (carry_in ? 0 : 1);
                const bool ov = ((op2 ^ a) & (op2 ^ res)) >> 31;
                c.cpsr = (c.cpsr & ~(kN | kZ | kC | kV)) | (cy ? kC : 0) | (ov ? kV : 0);
                set_nz(c, res);
                break;
            }
            case 0x7: {
                res = op2 - a - (carry_in ? 0 : 1);
                const bool cy = static_cast<uint64_t>(op2) >= static_cast<uint64_t>(a) + (carry_in ? 0 : 1);
                const bool ov = ((op2 ^ a) & (op2 ^ res)) >> 31;
                c.cpsr = (c.cpsr & ~(kN | kZ | kC | kV)) | (cy ? kC : 0) | (ov ? kV : 0);
                set_nz(c, res);
                break;
            }
            case 0x8: res = a & op2; c.cpsr = (c.cpsr & ~(kN | kZ | kC)) | (shcarry ? kC : 0); set_nz(c, res); break;
            case 0x9: res = a ^ op2; c.cpsr = (c.cpsr & ~(kN | kZ | kC)) | (shcarry ? kC : 0); set_nz(c, res); break;
            case 0xa: {
                res = a - op2;
                const bool cy = a >= op2;
                const bool ov = ((a ^ op2) & (a ^ res)) >> 31;
                c.cpsr = (c.cpsr & ~(kN | kZ | kC | kV)) | (cy ? kC : 0) | (ov ? kV : 0);
                set_nz(c, res);
                break;
            }
            case 0xb: {
                const uint64_t wide = static_cast<uint64_t>(a) + op2;
                res = static_cast<uint32_t>(wide);
                const bool ov = (~(a ^ op2) & (a ^ res)) >> 31;
                c.cpsr = (c.cpsr & ~(kN | kZ | kC | kV)) | ((wide >> 32) ? kC : 0) | (ov ? kV : 0);
                set_nz(c, res);
                break;
            }
            case 0xc: res = a | op2; c.cpsr = (c.cpsr & ~(kN | kZ | kC)) | (shcarry ? kC : 0); set_nz(c, res); break;
            case 0xd: res = op2; c.cpsr = (c.cpsr & ~(kN | kZ | kC)) | (shcarry ? kC : 0); set_nz(c, res); break;
            case 0xe: res = a & ~op2; c.cpsr = (c.cpsr & ~(kN | kZ | kC)) | (shcarry ? kC : 0); set_nz(c, res); break;
            case 0xf: res = ~op2; c.cpsr = (c.cpsr & ~(kN | kZ | kC)) | (shcarry ? kC : 0); set_nz(c, res); break;
        }
        if (!s) c.cpsr = flags_before;   // only the S forms update flags (test forms always have S)
        const bool test_only = (op >= 8 && op <= 0xb);
        if (!test_only && rd != 15) c.r[rd] = res;
        if (!test_only && rd == 15) {
            if (std::getenv("LOADER_ARMV7_PC_TRACE")) std::printf("[dp-pc] %08x lr=%08x\n", res, c.r[14]);
            c.thumb = (res & 1) != 0;
            c.r[15] = res & ~1u;
            return true;
        }
        c.r[15] = pc + 4;
        return true;
    }

    if (group == 3 && (instr & 0x10u)) {
        // ARM media space (bit 4 set): bitfield instructions, which Swift uses for optionals and packing.
        if ((instr & 0x0FE00070u) == 0x07C00010u) {   // BFC (Rm = 1111) / BFI
            const uint32_t rd = (instr >> 12) & 0xF, lsb = (instr >> 7) & 0x1F, rm = instr & 0xF;
            const uint32_t msb = (instr >> 16) & 0x1F;
            const uint32_t width = msb >= lsb ? msb - lsb + 1 : 0;
            const uint32_t mask = width >= 32 ? 0xFFFFFFFFu
                                              : (width ? (((1u << width) - 1u) << lsb) : 0u);
            uint32_t v = c.r[rd];
            if (rm == 15) v &= ~mask;
            else v = (v & ~mask) | ((c.r[rm] << lsb) & mask);
            c.r[rd] = v;
            c.r[15] = pc + 4;
            return true;
        }
        // SMMUL Rd, Rn, Rm: the high 32 bits of the signed 64-bit product. Swift emits it for the size-overflow
        // check every Array allocation carries (`smmul r1, r4, r1` compared against the count shifted left), and the
        // instruction aborted `loadView` in both view controllers: nothing was added to their views afterwards.
        if ((instr & 0x0FF0F0F0u) == 0x0750F010u) {
            const uint32_t rd = (instr >> 16) & 0xF, rn = instr & 0xF, rm = (instr >> 8) & 0xF;
            const int64_t product = static_cast<int64_t>(static_cast<int32_t>(c.r[rn])) *
                                    static_cast<int64_t>(static_cast<int32_t>(c.r[rm]));
            c.r[rd] = static_cast<uint32_t>(static_cast<uint64_t>(product) >> 32);
            c.r[15] = pc + 4;
            return true;
        }
        if ((instr & 0x0FE00070u) == 0x07A00050u || (instr & 0x0FE00070u) == 0x07E00050u) {   // SBFX / UBFX
            const uint32_t rd = (instr >> 12) & 0xF, rn = instr & 0xF, lsb = (instr >> 7) & 0x1F;
            const uint32_t width = ((instr >> 16) & 0x1F) + 1;
            uint32_t v = lsb < 32 ? c.r[rn] >> lsb : 0;
            uint32_t frac = width >= 32 ? 0xFFFFFFFFu : (1u << width) - 1u;
            v &= frac;
            if ((instr & 0x0FE00070u) == 0x07A00050u && width < 32 && (v & (1u << (width - 1)))) v |= ~frac;
            c.r[rd] = v;
            c.r[15] = pc + 4;
            return true;
        }
        // Extend and add: SXTB/SXTH/SXTB16/UXTB/UXTH/UXTB16, plus their accumulating forms when Rn != 1111.
        // bits 27-20 = 0110 1 U H 0, bit 22 unsigned, bit 21 the split-halfword variant, bit 20 halfword.
        if ((instr & 0x0F8000F0u) == 0x06800070u) {
            const bool uns = (instr & 0x00400000u) != 0;
            const bool halves = (instr & 0x00200000u) != 0;
            const bool half = (instr & 0x00100000u) != 0;
            const uint32_t rn = (instr >> 16) & 0xF, rd = (instr >> 12) & 0xF, rm = instr & 0xF;
            const uint32_t rot = ((instr >> 10) & 3) * 8;
            uint32_t v = c.r[rm];
            if (rot) v = (v >> rot) | (v << (32 - rot));
            uint32_t ext;
            if (halves) {
                const uint32_t lo = v & 0xFFFFu, hi = v >> 16;
                const uint32_t elo = uns ? lo : static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(lo)));
                const uint32_t ehi = uns ? hi : static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(hi)));
                ext = ((ehi & 0xFFFFu) << 16) | (elo & 0xFFFFu);
            } else if (half) {
                ext = uns ? (v & 0xFFFFu) : static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(v)));
            } else {
                ext = uns ? (v & 0xFFu) : static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(v)));
            }
            c.r[rd] = (rn == 15 ? 0u : c.r[rn]) + ext;
            c.r[15] = pc + 4;
            return true;
        }
        char buf[80];
        std::snprintf(buf, sizeof buf, "ARM media instruction 0x%08x at pc=0x%08x", instr, pc);
        stop.reason = buf;
        return false;
    }

    if (group == 2 || group == 3) {
        // LDR / STR (word or byte)
        const bool reg_off = instr & (1 << 25);
        const bool pre = instr & (1 << 24);
        const bool up = instr & (1 << 23);
        const bool byte = instr & (1 << 22);
        const bool wb = instr & (1 << 21);
        const bool load = instr & (1 << 20);
        const uint32_t rn = (instr >> 16) & 0xF, rd = (instr >> 12) & 0xF;
        uint32_t off;
        if (reg_off) {
            const uint32_t rm = instr & 0xF;
            const uint32_t type = (instr >> 5) & 3, amount = (instr >> 7) & 0x1F;
            uint32_t v = c.r[rm];
            if (amount == 0) off = v;
            else if (type == 0) off = v << amount;
            else if (type == 1) off = v >> amount;
            else if (type == 2) off = static_cast<uint32_t>(static_cast<int32_t>(v) >> amount);
            else off = (v >> amount) | (v << (32 - amount));
        } else {
            off = instr & 0xFFF;
        }
        // Rn = 1111 is a literal-pool access whose ARM base is the instruction address + 8. Reading it as the
        // instruction address loaded every `ldr rX, [pc, #imm]` (and every import stub's `ldr pc, [pc, #imm]`) from 8
        // bytes early, which is where the lazily bound slots in __lazy_symbol read as zero or as a neighbour's value.
        const uint32_t base = (rn == 15) ? pc + 8 : c.r[rn];
        const uint32_t addr = pre ? (up ? base + off : base - off) : base;
        bool mem_ok = true;
        if (load) {
            uint32_t v = byte ? mem8(addr, &mem_ok) : mem32(addr, &mem_ok);
            if (!mem_ok) { stop.reason = transfer_reason(addr, pc, instr); return false; }
            if (rd == 15) {
                if (std::getenv("LOADER_ARMV7_PC_TRACE")) {
                    const char* target = stub_name(v);
                    std::printf("[ldr-pc] %08x%s%s%s lr=%08x\n", v, target ? " -> stub " : "", target ? target : "",
                                target ? "" : "", c.r[14]);
                }
                if (std::getenv("LOADER_ARMV7_STUB_LOG") && v >= kStubHint && v < kStubHint + kPage) {
                    const char* hit = stub_name(v);
                    std::printf("[ldr-pc] %08x name=%s (from %08x lr=%08x)\n", v, hit ? hit : "(none)", pc, c.r[14]);
                }
                c.thumb = (v & 1) != 0;
                c.r[15] = v & ~1u;
            } else {
                // Remember which slot produced this word: a later `blx rN` to the null page is traceable to it.
                note_load(static_cast<int>(rd), pc, static_cast<int>(rn), base, off, v);
                c.r[rd] = v;
                c.r[15] = pc + 4;
            }
        } else {
            const uint32_t v = rd == 15 ? pc + 8 : c.r[rd];
            if (byte) store8(addr, static_cast<uint8_t>(v), &mem_ok);
            else store32(addr & ~3u, v, &mem_ok);
            if (!mem_ok) { stop.reason = transfer_reason(addr, pc, instr); return false; }
            c.r[15] = pc + 4;
        }
        if (!pre) c.r[rn] = up ? base + off : base - off;
        else if (wb) c.r[rn] = addr;
        return true;
    }

    if (group == 4) {
        // LDM / STM
        const bool pre = instr & (1 << 24);
        const bool up = instr & (1 << 23);
        const bool wb = instr & (1 << 21);
        const bool load = instr & (1 << 20);
        const uint32_t rn = (instr >> 16) & 0xF;
        uint32_t list = instr & 0xFFFF;
        uint32_t count = 0;
        for (uint32_t i = 0; i < 16; ++i) if (list & (1u << i)) ++count;
        uint32_t base = c.r[rn];
        uint32_t addr = up ? base + (pre ? 4 : 0) : base - 4 * count + (pre ? 0 : 4);
        bool mem_ok = true;
        for (uint32_t i = 0; i < 16; ++i) {
            if (!(list & (1u << i))) continue;
            // Read-only frame recorder: name every word a block transfer touches in a chosen window, with the register it
            // carries, so a saved-pc slot can be followed through the pop that consumes it as well as the push that wrote it.
            static const char* const wr = std::getenv("LOADER_WATCH_RANGE");
            if (wr) {
                unsigned lo = 0, hi = 0;
                if (std::sscanf(wr, "%x-%x", &lo, &hi) == 2 && addr >= lo && addr <= hi)
                    std::printf("[wmem] %s addr=0x%08x idx=%u r%u=0x%08x from_pc=0x%08x\n",
                                load ? "load " : "store", addr, i, i, c.r[i], pc);
            }
            if (load) c.r[i] = mem32(addr, &mem_ok);
            else store32(addr, c.r[i], &mem_ok);
            if (!mem_ok) { stop.reason = "block transfer outside guest memory"; return false; }
            addr += 4;
        }
        if (wb) c.r[rn] = up ? base + 4 * count : base - 4 * count;
        if (load && (list & 0x8000)) {
            const uint32_t target = c.r[15];
            if (std::getenv("LOADER_ARMV7_PC_TRACE")) std::printf("[ldm-pc] %08x lr=%08x\n", target, c.r[14]);
            c.thumb = (target & 1) != 0;
            c.r[15] = target & ~1u;
        } else {
            c.r[15] = pc + 4;
        }
        return true;
    }

    if (group == 5) {
        // B / BL
        uint32_t off = (instr & 0x00FFFFFF) << 2;
        if (off & 0x02000000) off |= 0xFC000000;
        if (instr & (1 << 24)) {
            frame_note(pc, pc + 8 + off, static_cast<uint32_t>(c.r[6]), static_cast<uint32_t>(c.r[4]));
            c.r[14] = pc + 4;  // BL
        }
        c.r[15] = pc + 8 + off;
        return true;
    }

    if ((instr & 0x0F000000) == 0x0F000000) {
        // An SVC in guest code is the Swift runtime reaching for a kernel service (or a trap the app bundles). There is no
        // kernel behind it, and every other missing facility here answers "nothing happened", so resume after it once and
        // report the site so a real misdecode can still be identified.
        static std::unordered_set<uint32_t> swis;
        if (swis.size() < 16 && swis.insert(pc).second)
            std::printf("[armv7] svc at pc=0x%08x lr=0x%08x: ignored\n", pc, c.r[14]);
        c.r[0] = 0;
        return true;
    }
    // UDF is what Swift emits for a trap (a failed force-unwrap, fatalError, an unreachable branch). A trap is a
    // diagnostic, not a state transition: the guest asked to abort a path we cannot model. Log where it happened once and
    // return to the caller with its registers as they are, which is how the rest of this loader handles a value it cannot
    // supply (a missing import answers nil and the app carries on).
    if ((instr & 0x0FF000F0u) == 0x07F000F0u) {
        // Thumb side of the same trap: report and fail, never fabricate a return.
        static std::unordered_set<uint32_t> traps;
        if (traps.insert(pc).second && traps.size() <= 24)
            std::printf("[armv7] UDF trap (thumb) 0x%04x at pc=0x%08x lr=0x%08x r0=0x%08x r1=0x%08x r2=0x%08x r3=0x%08x "
                        "sp=0x%08x\n",
                        instr & 0xFFFF, pc, c.r[14], c.r[0], c.r[1], c.r[2], c.r[3], c.r[13]);
        // Same rule as the ARM side: a trap is not a call, so a link register that holds the trap itself cannot
        // progress and ends the call; anything else still returns to its caller.
        const uint32_t lra = c.r[14] & ~1u;
        if (lra == pc) {
            stop.reason = "swift trap (thumb)";
            return false;
        }
        c.r[15] = c.r[14];
        return true;
    }
    if ((instr & 0x0F000000u) == 0x0E000000u || (instr & 0x0F000000u) == 0x0D000000u ||
        (instr & 0x0F000000u) == 0x0C000000u)
        return vfp_step(c, instr, pc, stop);
    stop.reason = "coprocessor or unsupported instruction";
    return false;
}

bool step(Cpu& c, Stop& stop) {
    const uint32_t at = c.r[15] & ~1u;
    const uint32_t before = static_cast<uint32_t>(c.r[6]);
    bool rok = true;
    const uint32_t word = mem32(at, &rok);
    const bool executed = step_inner(c, stop);
    const uint32_t after = static_cast<uint32_t>(c.r[6]);
    if (after != before) r6_note(at, rok ? word : 0u, before, after);
    return executed;
}

// ---------------------------------------------------------------------------------------------------------------

bool parse(const uint8_t* d, size_t size, const char* path, Image& img, uint32_t& rebase_off, uint32_t& rebase_size,
           uint32_t& bind_off, uint32_t& bind_size, uint32_t& lazy_off, uint32_t& lazy_size) {
    img.path = path ? path : "";
    if (size < 28 || rd32(d) != 0xFEEDFACE) {
        std::fprintf(stderr, "[armv7] %s is not a 32-bit Mach-O\n", path);
        return false;
    }
    const uint32_t ncmds = rd32(d + 16);
    uint32_t off = 28;
    uint32_t text_vm = 0;
    bool have_text = false;
    uint32_t max_vm = 0;
    rebase_off = rebase_size = bind_off = bind_size = lazy_off = lazy_size = 0;
    uint64_t entryoff = 0;
    bool have_main = false;
    uint32_t symoff = 0, nsyms = 0, stroff = 0, strsize = 0;
    bool have_symtab = false;
    uint32_t indoff = 0, nindirect = 0;
    uint32_t export_off = 0, export_size = 0;
    for (uint32_t i = 0; i < ncmds && off + 8 <= size; ++i) {
        const uint32_t cmd = rd32(d + off), cmdsize = rd32(d + off + 4);
        if (cmdsize < 8 || off + cmdsize > size) { std::fprintf(stderr, "[armv7] malformed load command\n"); return false; }
        if (cmd == 0x1) {  // LC_SEGMENT
            Segment s;
            s.name.assign(reinterpret_cast<const char*>(d + off + 8), strnlen(reinterpret_cast<const char*>(d + off + 8), 16));
            s.vmaddr = rd32(d + off + 24);
            s.vmsize = rd32(d + off + 28);
            s.fileoff = rd32(d + off + 32);
            s.filesize = rd32(d + off + 36);
            // Keep every segment, including __PAGEZERO: dyld opcodes index the original load-command order.
            if (s.name == "__TEXT" || (!have_text && s.name != "__PAGEZERO")) { text_vm = s.vmaddr; have_text = true; }
            if (s.name != "__PAGEZERO" && s.vmaddr + s.vmsize > max_vm) max_vm = s.vmaddr + s.vmsize;
            img.segments.push_back(std::move(s));
            const uint32_t nsects = rd32(d + off + 48);
            for (uint32_t k = 0; k < nsects && off + 56 + (k + 1) * 68 <= size; ++k) {
                const uint32_t so = off + 56 + k * 68;
                Section sec;
                sec.name.assign(reinterpret_cast<const char*>(d + so), strnlen(reinterpret_cast<const char*>(d + so), 16));
                sec.seg.assign(reinterpret_cast<const char*>(d + so + 16), strnlen(reinterpret_cast<const char*>(d + so + 16), 16));
                sec.addr = rd32(d + so + 32);
                sec.size = rd32(d + so + 36);
                sec.flags = rd32(d + so + 56);
                sec.reserved1 = rd32(d + so + 60);
                sec.reserved2 = rd32(d + so + 64);
                img.sections.push_back(std::move(sec));
            }
        } else if (cmd == 0x22 || cmd == 0x80000022) {
            rebase_off = rd32(d + off + 8);
            rebase_size = rd32(d + off + 12);
            bind_off = rd32(d + off + 16);
            bind_size = rd32(d + off + 20);
            lazy_off = rd32(d + off + 32);
            lazy_size = rd32(d + off + 36);
            export_off = rd32(d + off + 40);
            export_size = rd32(d + off + 44);
            img.weak_off = rd32(d + off + 24);
            img.weak_size = rd32(d + off + 28);
        } else if (cmd == 0x2) {  // LC_SYMTAB
            symoff = rd32(d + off + 8);
            nsyms = rd32(d + off + 12);
            stroff = rd32(d + off + 16);
            strsize = rd32(d + off + 20);
            have_symtab = true;
        } else if (cmd == 0xb) {  // LC_DYSYMTAB: the indirect table names each stub-section entry
            indoff = rd32(d + off + 56);
            nindirect = rd32(d + off + 60);
        } else if (cmd == 0x28 || cmd == 0x80000028) {
            entryoff = rd32(d + off + 8) | (static_cast<uint64_t>(rd32(d + off + 12)) << 32);
            have_main = true;
        } else if (cmd == 0x5 && !have_main) {  // LC_UNIXTHREAD fallback
            // ARM_THREAD_STATE: r0-r12, sp, lr, pc, cpsr
            if (cmdsize >= 16 + 17 * 4 && rd32(d + off + 8) == 1) {
                img.entry = rd32(d + off + 16 + 15 * 4);
            }
        }
        off += cmdsize;
    }
    if (have_symtab && symoff + static_cast<uint64_t>(nsyms) * 12 <= size && stroff + strsize <= size) {
        for (uint32_t i = 0; i < nsyms; ++i) {
            const uint8_t* sym = d + symoff + i * 12;
            const uint32_t n_strx = rd32(sym);
            const uint8_t n_type = sym[4];
            const uint32_t n_value = rd32(sym + 8);
            if (n_strx >= strsize) continue;
            const uint8_t kind = n_type & 0x0e;
            if (kind != 0x0e && kind != 0x02) continue;   // N_SECT or N_ABS
            if (!n_value) continue;
            const char* name = reinterpret_cast<const char*>(d + stroff + n_strx);
            if (!*name) continue;
            img.defined.emplace(name, n_value);   // first definition wins
        }
    }
    // Stub sections (S_SYMBOL_STUBS = 0x8, or 0x80000008 for the arm64 pointer-authenticated form) name their import
    // through the indirect symbol table. Recording the names lets the interpreter answer a call that lands on an
    // image's own stub instead of executing its `ldr pc, [pc, #imm]` into a lazily bound slot.
    if (have_symtab && nindirect && indoff + static_cast<uint64_t>(nindirect) * 4 <= size) {
        for (const Section& sec : img.sections) {
            const uint32_t kind = sec.flags & 0xffu;
            if (kind != 0x8 || !sec.reserved2 || !sec.size) continue;
            const uint32_t count = sec.size / sec.reserved2;
            for (uint32_t i = 0; i < count; ++i) {
                const uint32_t slot = sec.reserved1 + i;
                if (slot >= nindirect) break;
                const uint32_t idx = rd32(d + indoff + slot * 4);
                if (idx == 0x80000000u || idx >= nsyms) continue;
                const uint8_t* sym = d + symoff + idx * 12;
                const uint32_t n_strx = rd32(sym);
                if (n_strx >= strsize) continue;
                const char* sname = reinterpret_cast<const char*>(d + stroff + n_strx);
                if (!*sname) continue;
                img.stub_names.emplace_back(sec.addr + i * sec.reserved2, sname);
            }
        }
    }
    if (img.segments.empty()) { std::fprintf(stderr, "[armv7] no segments\n"); return false; }
    img.min_vm = text_vm;
    img.span = max_vm - img.min_vm;
    parse_exports(d, size, export_off, export_size, img);
    if (have_main && entryoff < img.span) img.entry = img.min_vm + static_cast<uint32_t>(entryoff);
    img.entry_thumb = (img.entry & 1) != 0;
    return true;
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------------
// Thumb / T32 decoder. libswiftCore is built Thumb-2, so every runtime entry point arrives here. The subset below is
// driven by what the runtime actually executes: 16-bit data processing, loads and stores, branches, push/pop and the
// 32-bit BL, MOVW/MOVT, load/store forms and IT blocks that clang emits.
// ---------------------------------------------------------------------------------------------------------------

void thumb_set_pc(Cpu& c, uint32_t v) {
    c.thumb = (v & 1) != 0;
    if (std::getenv("LOADER_ARMV7_PC_TRACE"))
        std::printf("[tpc] %08x -> thumb=%d (lr=%08x)\n", v, c.thumb ? 1 : 0, c.r[14]);
    c.r[15] = v & ~1u;
}

bool step_thumb(Cpu& c, Stop& stop) {
    static uint32_t trace_lo = 0, trace_hi = 0;
    static bool trace_ready = false;
    if (!trace_ready) {
        trace_ready = true;
        if (const char* spec = std::getenv("LOADER_ARMV7_PC_TRACE")) {
            unsigned lo = 0, hi = 0;
            if (std::sscanf(spec, "%x-%x", &lo, &hi) == 2) { trace_lo = lo; trace_hi = hi; }
        }
    }
    // Thumb state: bit 0 of a code address is state metadata, never part of the address. A return through `lr` (or any
    // other path that keeps the Thumb bit) must not fetch from the odd address, which decodes as garbage and can make
    // the interpreter store to a nonsensical address.
    if (c.r[15] & 1u) c.r[15] &= ~1u;
    const uint32_t pc = c.r[15];
    if (pc < 0x1000u) {
        const int branch_reg = g_branch_reg;
        g_branch_reg = -1;
        return null_branch_trap(c, pc, branch_reg, stop);
    }
    // LOADER_ARMV7_ENTRY also has to fire for Thumb, which is where libswiftCore's entry points live; without this a
    // Thumb address never matches and the hook silently reports nothing.
    {
        static const uint32_t entry_hook_t = [] {
            const char* e = std::getenv("LOADER_ARMV7_ENTRY");
            return e ? static_cast<uint32_t>(std::strtoul(e, nullptr, 16)) : 0u;
        }();
        if (entry_hook_t && pc == entry_hook_t)
            std::printf("[entryT] pc=%08x self=%08x r1=%08x r2=%08x r3=%08x r4=%08x r5=%08x r7=%08x r11=%08x "
                        "sp=%08x lr=%08x from=%08x word=%08x\n",
                        pc, c.r[0], c.r[1], c.r[2], c.r[3], c.r[4], c.r[5], c.r[7], c.r[11], c.r[13], c.r[14],
                        g_last_pc, g_last_word);
    }
    if (pc == 0x30000018u) {
        static int dbg = 0;
        if (dbg++ < 4)
            std::printf("[dbg] step T reached the __Znwm stub lr=%08x name=%s\n", c.r[14],
                        stub_name(pc) ? stub_name(pc) : "(none)");
    }
    if (trace_lo && pc >= trace_lo && pc < trace_hi)
        std::printf("[pc] T %08x r0=%08x r1=%08x r2=%08x r3=%08x r4=%08x r6=%08x lr=%08x\n",
                    pc, c.r[0], c.r[1], c.r[2], c.r[3], c.r[4], c.r[6], c.r[14]);
    if (!pc_is_code(pc) && !stub_name(pc) && !image_stub_name(pc) && pc != 0 && pc != 0xFFFFFFFEu) {
        static std::unordered_set<uint32_t> said;
        if (said.insert(pc).second && said.size() <= 24) {
            // Name the object when the target is one: a jump into a host-allocated instance or class object means a
            // dispatch slot answered with an object where a function pointer belongs.
            const std::string what = describe_guest_object(pc);
            std::printf("[armv7] pc=0x%08x is outside every image's __TEXT; it was reached from A%08x  %08x%s%s\n", pc,
                        g_last_pc, g_last_word, what.empty() ? "" : " -> ", what.c_str());
            ring_dump();   // evidence: the 64 instructions that led here, with ARM/Thumb state and lr/sp
        }
    }
    if (const char* called = stub_name(pc)) {
        stop.hit = true;
        stop.reason = called;
        return false;
    }
    if (pc == 0) {
        static std::unordered_set<uint32_t> reported;
        if (reported.size() < 32 && reported.insert(c.r[14]).second)
            {
                bool sok = true;
                std::printf("[null-frame] sp=%08x %08x %08x %08x %08x %08x\n", c.r[13], mem32(c.r[13], &sok),
                            mem32(c.r[13] + 4, &sok), mem32(c.r[13] + 8, &sok), mem32(c.r[13] + 12, &sok),
                            mem32(c.r[13] + 16, &sok));
            }
            std::printf("[armv7] call through null from lr=%08x (last %08x %08x, before that %08x %08x, r0=%08x r1=%08x "
                        "r2=%08x r3=%08x sp=%08x): returning nil\n",
                        c.r[14], g_last_pc, g_last_word, g_last_prev_pc, g_last_prev_word, c.r[0], c.r[1], c.r[2],
                        c.r[3], c.r[13]);
        c.r[0] = 0;
        c.r[15] = c.r[14];
        return true;
    }
    if (pc == 0xFFFFFFFEu) { stop.reason = "guest returned"; return false; }
    bool ok = true;
    const uint32_t hw = mem16(pc, &ok);
    if (!ok) { stop.reason = "pc outside mapped guest memory"; return false; }
    note_fetch(pc, hw);

    uint32_t cond = 0xE;
    if (c.it_count) {
        cond = c.it_cond[c.it_index++];
        if (c.it_index >= c.it_count) { c.it_count = 0; c.it_index = 0; }
    }
    const bool is32 = ((hw >> 11) >= 0x1D);   // 11101 / 11110 / 11111 prefixes
    c.r[15] = pc + (is32 ? 4 : 2);
    if (cond != 0xE && !cond_ok(cond, c.cpsr)) return true;

    auto write = [&](uint32_t rd, uint32_t v) {
        if (rd == 15) thumb_set_pc(c, v);   // bx-mov to pc selects the state from bit 0
        else c.r[rd] = v;
    };
    auto addf = [&](uint32_t a, uint32_t b, uint32_t carry) -> uint32_t {
        const uint64_t wide = static_cast<uint64_t>(a) + b + carry;
        const uint32_t res = static_cast<uint32_t>(wide);
        c.cpsr &= ~(kN | kZ | kC | kV);
        if (res & 0x80000000u) c.cpsr |= kN;
        if (!res) c.cpsr |= kZ;
        if (wide >> 32) c.cpsr |= kC;
        if ((~(a ^ b) & (a ^ res)) & 0x80000000u) c.cpsr |= kV;
        return res;
    };
    auto subf = [&](uint32_t a, uint32_t b, uint32_t borrow) -> uint32_t {
        const uint64_t wide = static_cast<uint64_t>(a) - b - borrow;
        const uint32_t res = static_cast<uint32_t>(wide);
        c.cpsr &= ~(kN | kZ | kC | kV);
        if (res & 0x80000000u) c.cpsr |= kN;
        if (!res) c.cpsr |= kZ;
        if (static_cast<uint64_t>(a) >= static_cast<uint64_t>(b) + borrow) c.cpsr |= kC;
        if (((a ^ b) & (a ^ res)) & 0x80000000u) c.cpsr |= kV;
        return res;
    };
    auto branch = [&](uint32_t target, bool link) {
        if (link) c.r[14] = (pc + (is32 ? 4 : 2)) | 1u;
        c.thumb = true;
        c.r[15] = target & ~1u;
    };
    // LOADER_ARMV7_SURVEY skips an encoding the decoder does not know instead of ending the run and prints it once, so a
    // single guest run enumerates every missing form in the code it actually executes (the state after a skip is garbage,
    // so this is a diagnostic mode only, never a fallback for a real run).
    static const bool survey = std::getenv("LOADER_ARMV7_SURVEY") != nullptr;
    static std::unordered_set<uint32_t> survey_seen;
    auto unhandled = [&](const char* what) {
        if (survey) {
            uint32_t w2 = 0;
            if (is32) {
                bool ok2 = true;
                w2 = mem16(pc + 2, &ok2);
            }
            if (survey_seen.size() < 600 && survey_seen.insert((hw << 16) | w2).second)
                std::printf("[armv7] survey %s pc=0x%08x hw=0x%04x hw2=0x%04x\n", what, pc, hw, w2);
            c.r[15] = pc + (is32 ? 4 : 2);
            return true;
        }
        char buf[112];
        if (is32) {
            bool ok2 = true;
            const uint32_t w2 = mem16(pc + 2, &ok2);
            std::snprintf(buf, sizeof buf, "%s at pc=0x%08x (hw=0x%04x hw2=0x%04x)", what, pc, hw, w2);
        } else {
            std::snprintf(buf, sizeof buf, "%s at pc=0x%08x (hw=0x%04x)", what, pc, hw);
        }
        stop.reason = buf;
        return false;
    };
    auto vfp_xfer = [&](uint32_t hw1, uint32_t w2) -> bool {
        // VFP load/store family (vldr/vstr, vldm/vstm, vpush/vpop). A32 bits 11..9 = 110 and hw2 bits 11..9 = 101.
        if ((hw1 & 0x0E00) != 0x0C00 || (w2 & 0x0A00) != 0x0A00) return false;
        const bool pre = (hw1 & 0x0100) != 0, up = (hw1 & 0x0080) != 0, dbit = (hw1 & 0x0040) != 0;
        const bool wb = (hw1 & 0x0020) != 0, load = (hw1 & 0x0010) != 0;
        const uint32_t rn = hw1 & 0xF;
        const bool dbl = (w2 & 0x0100) != 0;
        const uint32_t vd = ((w2 >> 12) & 0xF) | (dbit ? 16u : 0u);
        const uint32_t imm8 = w2 & 0xFF;
        const uint32_t base = c.r[rn];
        if (std::getenv("LOADER_VFP_TRACE"))
            std::printf("[xfer] pc=0x%08x insn=%08x%04x rn=%u base=0x%08x pre=%d up=%d wb=%d load=%d dbl=%d imm8=%u\n",
                        c.r[15], hw1, w2, rn, base, pre ? 1 : 0, up ? 1 : 0, wb ? 1 : 0, load ? 1 : 0, dbl ? 1 : 0,
                        imm8);
        bool ok = true;
        if (!wb) {   // vldr / vstr: one register, offset imm8 * 4
            const uint32_t addr = up ? base + imm8 * 4 : base - imm8 * 4;
            if (dbl) {
                if (load) {
                    const uint32_t lo = mem32(addr, &ok), hi = mem32(addr + 4, &ok);
                    c.d[vd & 31] = (static_cast<uint64_t>(hi) << 32) | lo;
                } else {
                    store32(addr, static_cast<uint32_t>(c.d[vd & 31]), &ok);
                    store32(addr + 4, static_cast<uint32_t>(c.d[vd & 31] >> 32), &ok);
                }
            } else {
                if (load) vfp_set_s(c, static_cast<int>(vd & 31), mem32(addr, &ok));
                else store32(addr, vfp_s(c, static_cast<int>(vd & 31)), &ok);
            }
            if (!ok) { stop.reason = transfer_reason(addr, pc, hw1); return true; }
            return true;
        }
        // vldm/vstm (and vpush/vpop, which are the db/writeback form on sp): imm8 counts 32-bit words.
        const uint32_t regs = dbl ? imm8 / 2 : imm8;
        uint32_t addr = (pre && !up) ? base - regs * (dbl ? 8u : 4u) : base;
        // Writeback of a decrementing form is the address the block starts at, not where the loop ended. Reporting the
        // end made `vpush {d8}` a no-op on sp while the matching `vpop {d8}` still added 8, so the epilogue of every
        // function that spills a double register popped its return address 8 bytes too high (ConcurrentMap's
        // findOrAllocateNode returned to a heap pointer and the runtime cache died there).
        const uint32_t block_start = addr;
        for (uint32_t i = 0; i < regs; ++i) {
            const uint32_t n = (vd + i) & 31;
            if (dbl) {
                if (load) {
                    const uint32_t lo = mem32(addr, &ok), hi = mem32(addr + 4, &ok);
                    c.d[n] = (static_cast<uint64_t>(hi) << 32) | lo;
                } else {
                    store32(addr, static_cast<uint32_t>(c.d[n]), &ok);
                    store32(addr + 4, static_cast<uint32_t>(c.d[n] >> 32), &ok);
                }
                addr += 8;
            } else {
                if (load) vfp_set_s(c, static_cast<int>(n), mem32(addr, &ok));
                else store32(addr, vfp_s(c, static_cast<int>(n)), &ok);
                addr += 4;
            }
        }
        if (!ok) {
            if (std::getenv("LOADER_VFP_TRACE")) std::printf("[xfer] transfer failed at 0x%08x\n", addr);
            stop.reason = transfer_reason(addr, pc, hw1);
            return true;
        }
        if (wb && rn != 15) {
            c.r[rn] = up ? (base + regs * (dbl ? 8u : 4u)) : block_start;
            if (std::getenv("LOADER_VFP_TRACE"))
                std::printf("[vfp] pc=0x%08x insn=%08x%04x rn=%u base=0x%08x imm8=%u dbl=%d regs=%u up=%d pre=%d load=%d -> "
                            "r%u=0x%08x\n",
                            pc, hw1, w2, rn, base, imm8, dbl ? 1 : 0, regs, up ? 1 : 0, pre ? 1 : 0, load ? 1 : 0,
                            rn, c.r[rn]);
        }
        return true;
    };

    if (!is32) {
        if (hw < 0x2000) {
            const uint32_t kind = (hw >> 11) & 3;
            const uint32_t rd = hw & 7, rm = (hw >> 3) & 7;
            if (kind < 3) {
                uint32_t shift = (hw >> 6) & 0x1F;
                uint32_t v = c.r[rm];
                if (kind == 0) v = shift ? (v << shift) : v;
                else if (kind == 1) v = shift ? (v >> shift) : 0;
                else v = shift ? static_cast<uint32_t>(static_cast<int32_t>(v) >> shift) : v;
                write(rd, v);
                set_nz(c, v);
                return true;
            }
            // ADD/SUB (immediate, T1) is 00011 op imm3 Rn Rd: bits 8:6 are imm3, bits 6:3 are Rn and bits 2:0 are Rd.
            // Reading bits 5:3 as the source register swapped Rn and Rd, so `subs r4, r7, #4` (the frame restore in front
            // of `mov sp, r4`) computed r4-4 instead of r7-4: the pop then read the scratch frame, found zeros where the
            // saved lr belonged, and returned to pc=0.
            const uint32_t imm3 = (hw >> 6) & 7, rn = (hw >> 3) & 7, rd_i = hw & 7;
            const uint32_t base = (rn == 15) ? ((pc + 4) & ~3u) : c.r[rn];   // PC-relative ADR form aligns its base
            const uint32_t v = ((hw >> 11) & 1) ? subf(base, imm3, 0) : addf(base, imm3, 0);
            write(rd_i, v);
            return true;
        }
        if (hw < 0x4000) {
            const uint32_t sub = (hw >> 11) & 3;
            const uint32_t rd = (hw >> 8) & 7, imm = hw & 0xFF;
            if (sub == 0) { write(rd, imm); set_nz(c, imm); }
            else if (sub == 1) subf(c.r[rd], imm, 0);
            else if (sub == 2) write(rd, addf(c.r[rd], imm, 0));
            else write(rd, subf(c.r[rd], imm, 0));
            return true;
        }
        if (hw < 0x4400) {   // data processing, register
            const uint32_t op = (hw >> 6) & 0xF, rd = hw & 7, rm = (hw >> 3) & 7;
            const uint32_t a = c.r[rd], b = c.r[rm];
            switch (op) {
                case 0x0: write(rd, a & b); set_nz(c, c.r[rd]); break;
                case 0x1: write(rd, a ^ b); set_nz(c, c.r[rd]); break;
                case 0x2: { uint32_t s = b & 0xFF; write(rd, s >= 32 ? 0 : a << s); set_nz(c, c.r[rd]); break; }
                case 0x3: { uint32_t s = b & 0xFF; write(rd, s >= 32 ? 0 : a >> s); set_nz(c, c.r[rd]); break; }
                case 0x4: { uint32_t s = b & 0xFF; write(rd, s >= 32 ? (a >> 31) : static_cast<uint32_t>(static_cast<int32_t>(a) >> s)); set_nz(c, c.r[rd]); break; }
                case 0x5: write(rd, addf(a, b, (c.cpsr & kC) ? 1 : 0)); break;
                case 0x6: write(rd, subf(a, b, (c.cpsr & kC) ? 1 : 0)); break;
                case 0x7: { uint32_t s = b & 0xFF; s &= 31; write(rd, s ? ((a >> s) | (a << (32 - s))) : a); set_nz(c, c.r[rd]); break; }
                case 0x8: subf(a, b, 0); break;
                case 0x9: write(rd, subf(0, b, 0)); break;
                case 0xA: subf(a, b, 0); break;
                case 0xB: addf(a, b, 0); break;
                case 0xC: write(rd, a | b); set_nz(c, c.r[rd]); break;
                case 0xD: write(rd, a * b); set_nz(c, c.r[rd]); break;
                case 0xE: write(rd, a & ~b); set_nz(c, c.r[rd]); break;
                default: write(rd, ~b); set_nz(c, c.r[rd]); break;
            }
            return true;
        }
        if (hw < 0x4800) {   // high register operations, bx/blx
            const uint32_t op = (hw >> 8) & 3;
            const uint32_t rd = (hw & 7) | ((hw >> 4) & 8), rm = (hw >> 3) & 0xF;
            // `add rd, pc` supplies the instruction address + 4 verbatim: clang's selector-reference sequences add
            // exactly that offset so the sum lands on a 4-byte-aligned slot, and masking bit 1 here reads 2 bytes early.
            const uint32_t pc_val = pc + 4;
            const uint32_t rm_val = rm == 15 ? pc_val : c.r[rm];
            const uint32_t rd_val = rd == 15 ? pc_val : c.r[rd];
            if (op == 0) { const uint32_t v = rd_val + rm_val; if (rd == 15) thumb_set_pc(c, v); else c.r[rd] = v; }
            else if (op == 1) subf(rd_val, rm_val, 0);
            else if (op == 2) { if (rd == 15) thumb_set_pc(c, rm_val); else c.r[rd] = rm_val; }
            else {
                if (hw & 0x80) c.r[14] = (pc + 2) | 1u;
                thumb_set_pc(c, rm_val);
                if ((rm_val & ~1u) < 0x1000u) return null_branch_trap(c, rm_val, static_cast<int>(rm), stop);
            }
            return true;
        }
        if (hw < 0x5000) {   // ldr literal
            const uint32_t rt = (hw >> 8) & 7, imm = (hw & 0xFF) << 2;
            const uint32_t v = mem32(((pc + 4) & ~3u) + imm, &ok);
            if (!ok) { stop.reason = "thumb literal outside memory"; return false; }
            write(rt, v);
            return true;
        }
        if (hw < 0x6000) {   // load/store, register offset
            const uint32_t op = (hw >> 9) & 7, rm = (hw >> 6) & 7, rn = (hw >> 3) & 7, rt = hw & 7;
            const uint32_t addr = c.r[rn] + c.r[rm];
            uint32_t v = 0;
            switch (op) {
                case 0: store32(addr, c.r[rt], &ok); break;
                case 1: store16(addr, static_cast<uint16_t>(c.r[rt]), &ok); break;
                case 2: store8(addr, static_cast<uint8_t>(c.r[rt]), &ok); break;
                case 3: v = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(mem8(addr, &ok)))); write(rt, v); break;
                case 4: v = mem32(addr, &ok); note_load(static_cast<int>(rt), pc, static_cast<int>(rn), c.r[rn], c.r[rm], v); write(rt, v); break;
                case 5: v = mem16(addr, &ok); write(rt, v); break;
                case 6: v = mem8(addr, &ok); write(rt, v); break;
                default: v = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(mem16(addr, &ok)))); write(rt, v); break;
            }
            if (!ok) { stop.reason = transfer_reason(addr, c.r[15], hw); return false; }
            return true;
        }
        if (hw < 0x7000) {   // load/store, immediate
            const uint32_t op = (hw >> 11) & 3, imm = (hw >> 6) & 0x1F, rn = (hw >> 3) & 7, rt = hw & 7;
            const uint32_t addr = c.r[rn] + ((op <= 1) ? imm << 2 : imm);   // word forms scale by 4
            if (op == 0) store32(addr, c.r[rt], &ok);
            else if (op == 1) {
                const uint32_t v = mem32(addr, &ok);
                note_load(static_cast<int>(rt), pc, static_cast<int>(rn), c.r[rn], imm << 2, v);
                write(rt, v);
            } else if (op == 2) store8(addr, static_cast<uint8_t>(c.r[rt]), &ok);
            else write(rt, mem8(addr, &ok));
            if (!ok) { stop.reason = transfer_reason(addr, c.r[15], hw); return false; }
            return true;
        }
        if (hw < 0x8000) {   // load/store byte, immediate offset (0x7000 STRB / 0x7800 LDRB)
            const bool load = (hw & 0x800) != 0;
            const uint32_t imm = (hw >> 6) & 0x1F, rn = (hw >> 3) & 7, rt = hw & 7;
            const uint32_t addr = c.r[rn] + imm;
            if (load) write(rt, mem8(addr, &ok));
            else store8(addr, static_cast<uint8_t>(c.r[rt]), &ok);
            if (!ok) { stop.reason = transfer_reason(addr, c.r[15], hw); return false; }
            return true;
        }
        if (hw < 0x9000) {   // load/store halfword, immediate
            const uint32_t imm = ((hw >> 6) & 0x1F) << 1, rn = (hw >> 3) & 7, rt = hw & 7;
            const uint32_t addr = c.r[rn] + imm;
            if (hw & 0x800) write(rt, mem16(addr, &ok));
            else store16(addr, static_cast<uint16_t>(c.r[rt]), &ok);
            if (!ok) { stop.reason = transfer_reason(addr, c.r[15], hw); return false; }
            return true;
        }
        if (hw < 0xA000) {   // sp-relative load/store
            const uint32_t rt = (hw >> 8) & 7, imm = (hw & 0xFF) << 2, addr = c.r[13] + imm;
            if (hw & 0x800) write(rt, mem32(addr, &ok));
            else store32(addr, c.r[rt], &ok);
            if (!ok) { stop.reason = transfer_reason(addr, c.r[15], hw); return false; }
            return true;
        }
        if (hw < 0xB000) {   // 0xA000-0xA7FF ADR, 0xA800-0xAFFF ADD Rd, SP, #imm8*4
            const uint32_t rd = (hw >> 8) & 7, imm = (hw & 0xFF) << 2;
            // These are two different instructions. ADR forms its address from Align(pc, 4); ADD (SP plus immediate)
            // uses the **exact** SP, so masking it to a word boundary is wrong for every `add rX, sp, #imm`.
            if (hw & 0x800) {
                write(rd, c.r[13] + imm);
                return true;
            }
            write(rd, ((pc + 4) & ~3u) + imm);
            return true;
        }
        if (hw < 0xC000) {   // misc: IT, sp adjust, push/pop, cbz, extend
            if ((hw & 0xFF00) == 0xBF00) {
                const uint32_t mask = hw & 0xF;
                if (!mask) return true;   // nop / yield / wfe
                const uint8_t base = static_cast<uint8_t>((hw >> 4) & 0xF);
                // Bit 3 of the mask always describes the first following instruction; each further bit is T (same
                // condition) or E (inverted), and trailing zero bits end the block.
                int count = 1;
                while (count < 4 && !(mask & (1 << (4 - count)))) ++count;
                c.it_count = static_cast<uint8_t>(count);
                c.it_index = 0;
                // The first instruction of an IT block always carries the block's own condition; only the following
                // instructions take their T/E polarity from the mask. Reading the mask for instruction 0 as well
                // inverted it, so `itt eq { strexeq; cmpeq }` (libswiftCore's MetadataCache push loop) skipped the
                // store-exclusive and re-entered the CAS retry forever, which is exactly the 10,000,000-step stall.
                c.it_cond[0] = base;
                for (int i = 1; i < count; ++i)
                    c.it_cond[i] = (mask & (1 << (3 - i))) ? static_cast<uint8_t>(base ^ 1) : base;
                return true;
            }
            if ((hw & 0xFF80) == 0xB000) { c.r[13] += (hw & 0x7F) << 2; return true; }
            if ((hw & 0xFF80) == 0xB080) { c.r[13] -= (hw & 0x7F) << 2; return true; }
            if ((hw & 0xFE00) == 0xB400) {   // push
                uint32_t list = hw & 0xFF, count = 0;
                for (uint32_t i = 0; i < 8; ++i) if (list & (1u << i)) ++count;
                if (hw & 0x100) ++count;
                uint32_t addr = c.r[13] - 4 * count;
                c.r[13] = addr;
                for (uint32_t i = 0; i < 8; ++i) if (list & (1u << i)) { store32(addr, c.r[i], &ok); addr += 4; }
                if (hw & 0x100) store32(addr, c.r[14], &ok);
                stack_note("push16", c.r[13], c.r[13], list | ((hw & 0x100) ? 0x8000u : 0u));
                if (!ok) { stop.reason = "thumb push outside memory"; return false; }
                return true;
            }
            if ((hw & 0xFE00) == 0xBC00) {   // pop
                uint32_t list = hw & 0xFF, addr = c.r[13];
                for (uint32_t i = 0; i < 8; ++i) if (list & (1u << i)) { c.r[i] = mem32(addr, &ok); addr += 4; }
                if (hw & 0x100) {
                    const uint32_t slot = addr;
                    const uint32_t v = mem32(addr, &ok);
                    addr += 4;
                    stack_note("pop16pc", c.r[13], addr, list | 0x8000u);
                    c.r[13] = addr;
                    if (!ok) { stop.reason = "thumb pop outside memory"; return false; }
                    if (in_host_object_block(v & ~1u)) {
                        static std::atomic<int> noted{0};
                        if (noted.fetch_add(1) < 8) {
                            std::printf("[pc-source] pop at pc=0x%08x loaded 0x%08x from 0x%08x (sp at the pop was 0x%08x)\n",
                                        pc, v, slot, slot);
                            dump_recent_stack_stores(slot);
                        }
                    }
                    thumb_set_pc(c, v);
                    return true;
                }
                stack_note("pop16", c.r[13], addr, list);
                c.r[13] = addr;
                if (!ok) { stop.reason = "thumb pop outside memory"; return false; }
                return true;
            }
            if ((hw & 0xF500) == 0xB100) {   // cbz / cbnz
                const uint32_t rn = hw & 7;
                const uint32_t off = ((hw >> 9) & 1) << 6 | ((hw >> 3) & 0x1F) << 1;
                const bool zero = c.r[rn] == 0;
                if (zero == ((hw & 0x800) == 0)) branch(pc + 4 + off, false);
                return true;
            }
            if ((hw & 0xFF00) == 0xB200) {   // sxth/sxtb/uxth/uxtb
                const uint32_t op = (hw >> 6) & 3, rm = (hw >> 3) & 7, rd = hw & 7;
                const uint32_t v = c.r[rm];
                if (op == 0) write(rd, static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(v))));
                else if (op == 1) write(rd, static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(v))));
                else if (op == 2) write(rd, v & 0xFFFF);
                else write(rd, v & 0xFF);
                return true;
            }
            return unhandled("thumb misc");
        }
        if (hw >= 0xC000 && hw < 0xD000) {   // ldm/stm
            const bool load = (hw & 0x800) != 0;
            const uint32_t rn = (hw >> 8) & 7;
            const uint32_t list = hw & 0xFF;
            uint32_t addr = c.r[rn];
            bool wrote_base = false;
            for (uint32_t i = 0; i < 8; ++i) {
                if (!(list & (1u << i))) continue;
                if (load) c.r[i] = mem32(addr, &ok);
                else store32(addr, c.r[i], &ok);
                addr += 4;
                if (i == rn) wrote_base = true;
            }
            if (!ok) { stop.reason = "thumb block transfer outside memory"; return false; }
            if (!load || !wrote_base) c.r[rn] = addr;
            return true;
        }
        if (hw < 0xE000) {   // conditional branch
            const uint32_t cc = (hw >> 8) & 0xF;
            if (cc == 0xF) return unhandled("svc");
            if (cc == 0xE) return unhandled("udf");
            if (cond_ok(cc, c.cpsr)) {
                uint32_t off = (hw & 0xFF) << 1;
                if (off & 0x100) off |= 0xFFFFFE00u;
                branch(pc + 4 + off, false);
            }
            return true;
        }
        uint32_t off = (hw & 0x7FF) << 1;
        if (off & 0x800) off |= 0xFFFFF000u;
        branch(pc + 4 + off, false);
        return true;
    }

    // ---------------- 32-bit encodings ----------------
    const uint32_t hw2 = mem16(pc + 2, &ok);
    if (!ok) { stop.reason = "pc outside mapped guest memory"; return false; }
    const uint32_t instr = (hw << 16) | hw2;

    if ((hw & 0xFFF0) == 0xF3B0) return true;   // dmb / dsb / isb: nothing to order in a single thread
    if ((hw & 0xF800) == 0xF000 && (hw2 & 0xD000) == 0xC000) {   // BLX immediate: call into ARM code
        const uint32_t s = (hw >> 10) & 1, j1 = (hw2 >> 13) & 1, j2 = (hw2 >> 11) & 1;
        const uint32_t i1 = (~(j1 ^ s)) & 1, i2 = (~(j2 ^ s)) & 1;
        uint32_t off = (s << 24) | (i1 << 23) | (i2 << 22) | ((hw & 0x3FF) << 12) | ((hw2 & 0x7FF) << 1);
        if (off & 0x01000000u) off -= 0x02000000u;
        c.r[14] = (pc + 4) | 1u;
        c.thumb = false;
        c.r[15] = (((pc + 4) & ~3u) + off) & ~3u;
        return true;
    }
    if ((instr & 0xF800D000) == 0xF000D000) {   // BL immediate
        const uint32_t s = (hw >> 10) & 1, j1 = (hw2 >> 13) & 1, j2 = (hw2 >> 11) & 1;
        const uint32_t i1 = (~(j1 ^ s)) & 1, i2 = (~(j2 ^ s)) & 1;
        uint32_t off = (s << 24) | (i1 << 23) | (i2 << 22) | ((hw & 0x3FF) << 12) | ((hw2 & 0x7FF) << 1);
        if (off & 0x01000000u) off -= 0x02000000u;   // bit 24 is the sign of the 25-bit offset
        branch(pc + 4 + off, true);
        return true;
    }
    if ((hw & 0xF800) == 0xF000 && (hw2 & 0x8000)) {   // B.W (T4) and B<c>.W (T3)
        const uint32_t s = (hw >> 10) & 1, j1 = (hw2 >> 13) & 1, j2 = (hw2 >> 11) & 1;
        const uint32_t i1 = (~(j1 ^ s)) & 1, i2 = (~(j2 ^ s)) & 1;
        uint32_t off;
        bool take = true;
        if (hw2 & 0x1000) {   // B.W: 25-bit offset S:I1:I2:imm10:imm11:0
            off = (s << 24) | (i1 << 23) | (i2 << 22) | ((hw & 0x3FF) << 12) | ((hw2 & 0x7FF) << 1);
            if (off & 0x01000000u) off -= 0x02000000u;
        } else {              // B<c>.W: 21-bit offset S:J2:J1:imm6:imm11:0, J bits not inverted
            const uint32_t cond = (hw >> 6) & 0xF;
            if (cond > 0xD) return unhandled("thumb32 conditional branch");   // 0xE/0xF are B.W and the misc space
            off = (s << 20) | (j2 << 19) | (j1 << 18) | ((hw & 0x3F) << 12) | ((hw2 & 0x7FF) << 1);
            if (off & 0x00100000u) off -= 0x00200000u;
            take = cond_ok(cond, c.cpsr);
        }
        if (take) branch(pc + 4 + off, false);
        return true;
    }
    const uint32_t mov_op = (hw >> 4) & 0x3F;   // bits 9:4: 0x24 MOVW, 0x2C MOVT (bit 10 is the i bit)
    if ((hw & 0xF800) == 0xF000 && (mov_op == 0x24 || mov_op == 0x2C)) {   // MOVW / MOVT
        const uint32_t rd = (hw2 >> 8) & 0xF;
        const uint32_t imm16 = ((hw & 0xF) << 12) | (((hw >> 10) & 1) << 11) | (((hw2 >> 12) & 7) << 8) |
                               (hw2 & 0xFF);
        if (mov_op == 0x2C) c.r[rd] = (c.r[rd] & 0xFFFF) | (imm16 << 16);
        else c.r[rd] = imm16;
        return true;
    }
    const uint32_t hw1op = hw & 0xFFF0;
    if (hw1op == 0xF8C0 || hw1op == 0xF8D0 || hw1op == 0xF880 || hw1op == 0xF890 || hw1op == 0xF8A0 ||
        hw1op == 0xF8B0) {   // load/store, imm12
        const uint32_t rn = hw & 0xF, rt = (instr >> 12) & 0xF, imm = instr & 0xFFF;
        const uint32_t addr = c.r[rn] + imm;
        if (hw1op == 0xF8D0) write(rt, mem32(addr, &ok));
        else if (hw1op == 0xF8C0) store32(addr, c.r[rt], &ok);
        else if (hw1op == 0xF890) write(rt, mem8(addr, &ok));
        else if (hw1op == 0xF880) store8(addr, static_cast<uint8_t>(c.r[rt]), &ok);
        else if (hw1op == 0xF8B0) write(rt, mem16(addr, &ok));
        else store16(addr, static_cast<uint16_t>(c.r[rt]), &ok);
        if (!ok) { stop.reason = transfer_reason(addr, c.r[15], hw); return false; }
        return true;
    }
    // Load/store with imm8 (P/U/W addressing) or register offset: LDR/STR, LDRB/STRB, LDRH/STRH, LDRSB/LDRSH.
    if (hw1op == 0xF800 || hw1op == 0xF810 || hw1op == 0xF820 || hw1op == 0xF830 || hw1op == 0xF840 ||
        hw1op == 0xF850 || hw1op == 0xF910 || hw1op == 0xF930) {
        const uint32_t rn = hw & 0xF, rt = (instr >> 12) & 0xF;
        const bool load = (hw & 0x10) != 0;
        const uint32_t width = (hw1op == 0xF800 || hw1op == 0xF810 || hw1op == 0xF910)
                                   ? 1u
                                   : ((hw1op == 0xF820 || hw1op == 0xF830 || hw1op == 0xF930) ? 2u : 4u);
        const bool sign = hw1op == 0xF910 || hw1op == 0xF930;
        uint32_t addr = c.r[rn], wb_addr = c.r[rn];
        bool wb = false;
        if (hw2 & 0x0800) {   // second halfword: Rt, 1, P, U, W, imm8
            const bool pre = (hw2 >> 10) & 1, up = (hw2 >> 9) & 1, writeback = (hw2 >> 8) & 1;
            const uint32_t imm = hw2 & 0xFF;
            const uint32_t off_addr = up ? c.r[rn] + imm : c.r[rn] - imm;
            addr = (pre || writeback) ? off_addr : c.r[rn];
            wb_addr = off_addr;
            wb = writeback || !pre;
        } else {   // register offset with an optional shift
            const uint32_t shift = (hw2 >> 4) & 3;
            addr = c.r[rn] + (c.r[instr & 0xF] << shift);
        }
        if (width == 4) {
            if (load) write(rt, mem32(addr, &ok));
            else store32(addr, c.r[rt], &ok);
        } else if (width == 2) {
            if (load) {
                const uint16_t v = static_cast<uint16_t>(mem16(addr, &ok));
                write(rt, sign ? static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(v))) : v);
            } else store16(addr, static_cast<uint16_t>(c.r[rt]), &ok);
        } else {
            if (load) {
                const uint8_t v = mem8(addr, &ok);
                write(rt, sign ? static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(v))) : v);
            } else store8(addr, static_cast<uint8_t>(c.r[rt]), &ok);
        }
        if (!ok) { stop.reason = transfer_reason(addr, c.r[15], hw); return false; }
        if (wb) c.r[rn] = wb_addr;
        return true;
    }
    // 1110 1000 1101 Rn is TBB/TBH, not a multiple transfer, even though it overlaps the LDM/STM mask below.
    if (((hw & 0xFF80) == 0xE880 || (hw & 0xFF80) == 0xE900) && (hw & 0x00F0) != 0x00D0) {   // load/store multiple (32-bit), includes push.w/pop.w
        const bool load = (hw & 0x10) != 0;             // L
        const bool decrement = (hw & 0x0100) != 0;      // DB form
        const bool writeback = (hw & 0x20) != 0;        // W
        const uint32_t rn = hw & 0xF;
        uint32_t list = hw2 & 0x3FFF;
        if (hw2 & 0x4000) list |= 1u << 14;             // M adds lr
        if (hw2 & 0x8000) list |= 1u << 15;             // bit 15 adds pc
        uint32_t count = 0;
        for (uint32_t i = 0; i < 16; ++i) if (list & (1u << i)) ++count;
        const uint32_t base = c.r[rn];
        uint32_t addr = decrement ? base - 4 * count : base;
        for (uint32_t i = 0; i < 16; ++i) {
            if (!(list & (1u << i))) continue;
            if (load) c.r[i] = mem32(addr, &ok);
            else store32(addr, c.r[i], &ok);
            addr += 4;
        }
        stack_note(load ? "popw" : "pushw", base, decrement ? base - 4 * count : addr, list);
        if (!ok) { stop.reason = "thumb block transfer outside memory"; return false; }
        if (writeback) c.r[rn] = decrement ? base - 4 * count : addr;
        if (load && (list & 0x8000)) thumb_set_pc(c, c.r[15]);
        return true;
    }
    if ((hw & 0xFFF0) == 0xF10D || (hw & 0xFFF0) == 0xF1AD) {   // ADD/SUB (SP plus/minus immediate)
        // Rn is SP, but **Rd need not be** - `sub.w r4, sp, #0x10` (`f1ad 0410`) has Rd = r4. Only Rd == 13 writes SP.
        // Treating every match as an SP adjustment left r4 untouched, which is what put the lazyInit callback's
        // scratch buffer on top of its own saved return address (libswiftCore vma 0x198008).
        const uint32_t imm = (((instr >> 26) & 1) << 11) | (((instr >> 12) & 7) << 8) | (instr & 0xFF);
        const uint32_t rd = (instr >> 8) & 0xF;
        const uint32_t v = ((hw & 0xFFF0) == 0xF1AD) ? c.r[13] - imm : c.r[13] + imm;
        if (rd == 13) c.r[13] = v; else c.r[rd] = v;
        return true;
    }
    if ((hw & 0xFE00) == 0xEA00) {   // data processing, shifted register (T2); MOV/LSL/CMP live here too
        const uint32_t op = (hw >> 5) & 0xF;
        const bool S = (hw & 0x10) != 0;
        const uint32_t rn = hw & 0xF, rd = (hw2 >> 8) & 0xF, rm = hw2 & 0xF;
        const uint32_t amount = (((hw2 >> 12) & 7) << 2) | ((hw2 >> 6) & 3);
        const uint32_t type = (hw2 >> 4) & 3;
        const uint32_t v = c.r[rm];
        uint32_t shifted;
        if (type == 0) shifted = amount ? (v << amount) : v;
        else if (type == 1) shifted = amount ? (v >> amount) : 0;
        else if (type == 2) shifted = amount ? static_cast<uint32_t>(static_cast<int32_t>(v) >> amount) : (v & 0x80000000u ? 0xFFFFFFFFu : 0);
        else shifted = amount ? ((v >> amount) | (v << (32 - amount))) : v;
        const uint32_t flags = c.cpsr;
        const uint32_t a = rn == 15 ? 0u : c.r[rn];
        uint32_t res = 0;
        bool flags_done = false;
        switch (op) {
            case 0x0: res = a & shifted; break;   // AND / TST
            case 0x1: res = a & ~shifted; break;  // BIC
            case 0x2: res = a | shifted; break;   // ORR / MOV
            case 0x3: res = a | ~shifted; break;  // ORN / MVN
            case 0x4: res = a ^ shifted; break;   // EOR / TEQ
            case 0x8: res = addf(a, shifted, 0); flags_done = true; break;   // ADD / CMN
            case 0xA: res = addf(a, shifted, (flags & kC) ? 1u : 0u); flags_done = true; break;
            case 0xB: res = subf(a, shifted, (flags & kC) ? 1u : 0u); flags_done = true; break;
            case 0xD: res = subf(a, shifted, 0); flags_done = true; break;   // SUB / CMP
            case 0xE: res = subf(shifted, a, 0); flags_done = true; break;   // RSB
            default: return unhandled("thumb32 dp register");
        }
        if (!S) c.cpsr = flags;
        else if (!flags_done) set_nz(c, res);
        if (rd != 15) c.r[rd] = res;
        return true;
    }
    if ((hw & 0xFA00) == 0xF000 && (hw2 & 0x8000) == 0) {   // data processing with immediate: T3 (modified) and T4 (plain 12-bit)
        const uint32_t op5 = (hw >> 5) & 0x1F;
        const bool S = (hw & 0x10) != 0;
        // hw2 is 0 imm3 Rd imm8, so Rd lives in bits 11:8 and imm3 in bits 14:12.
        const uint32_t rn = hw & 0xF, rd = (hw2 >> 8) & 0xF;
        const uint32_t imm12 = (((hw >> 10) & 1) << 11) | (((hw2 >> 12) & 7) << 8) | (hw2 & 0xFF);
        const uint32_t flags = c.cpsr;
        uint32_t res = 0;
        bool flags_done = false;   // addf/subf already set the condition flags
        if (op5 <= 0xF) {
            uint32_t imm;
            if ((imm12 >> 10) == 0) {
                const uint32_t kind = (imm12 >> 8) & 3, b = imm12 & 0xFF;
                imm = kind == 0 ? b
                      : kind == 1 ? ((b << 16) | b)
                      : kind == 2 ? ((b << 24) | (b << 8))
                                  : (b * 0x01010101u);
            } else {
                const uint32_t unrot = 0x80u | (imm12 & 0x7Fu);
                const uint32_t rot = (imm12 >> 7) & 0x1Fu;
                imm = rot ? ((unrot >> rot) | (unrot << (32 - rot))) : unrot;
            }
            const uint32_t a = rn == 15 ? 0u : c.r[rn];   // Rn = 1111 turns ORR/ORN into MOV/MVN
            switch (op5) {
                case 0x0: res = a & imm; break;
                case 0x1: res = a & ~imm; break;
                case 0x2: res = a | imm; break;
                case 0x3: res = a | ~imm; break;
                case 0x4: res = a ^ imm; break;
                case 0x8: res = addf(a, imm, 0); flags_done = true; break;
                case 0xA: res = addf(a, imm, (flags & kC) ? 1u : 0u); flags_done = true; break;
                case 0xB: res = subf(a, imm, (flags & kC) ? 1u : 0u); flags_done = true; break;
                case 0xD: res = subf(a, imm, 0); flags_done = true; break;
                case 0xE: res = subf(imm, a, 0); flags_done = true; break;
                default: return unhandled("thumb32 dp immediate");
            }
        } else if (op5 == 0x10) {
            res = addf(c.r[rn], imm12, 0);
            flags_done = true;
        } else if (op5 == 0x1A) {
            res = subf(c.r[rn], imm12, 0);
            flags_done = true;
        } else if (op5 == 0x0A) {
            res = imm12;
        } else {
            return unhandled("thumb32 dp immediate op");
        }
        if (!S) c.cpsr = flags;
        else if (!flags_done) set_nz(c, res);
        if (rd != 15) c.r[rd] = res;
        return true;
    }
    if ((hw & 0xFFF0) == 0xF1B0 || (hw & 0xFFF0) == 0xF010) {   // cmp/tst immediate
        const uint32_t rn = hw & 0xF;
        const uint32_t imm = (((instr >> 26) & 1) << 11) | (((instr >> 12) & 7) << 8) | (instr & 0xFF);
        if ((hw & 0xFFF0) == 0xF1B0) subf(c.r[rn], imm, 0);
        else set_nz(c, c.r[rn] & imm);
        return true;
    }
    if ((hw & 0xFFC0) == 0xFB80 || (hw & 0xFFC0) == 0xFBA0 || (hw & 0xFFC0) == 0xFBC0 ||
        (hw & 0xFFC0) == 0xFBE0) {   // SMULL / UMULL / SMLAL / UMLAL
        const bool sign = (hw & 0x20) == 0;       // 0xFB80/0xFBC0 are the signed forms
        const bool accumulate = (hw & 0x40) != 0; // 0xBFC0/0xFBE0 add into RdHi:RdLo
        const uint32_t rn = hw & 0xF, rd_lo = (hw2 >> 12) & 0xF, rd_hi = (hw2 >> 8) & 0xF, rm = hw2 & 0xF;
        uint64_t result = sign ? static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(c.r[rn])) *
                                                           static_cast<int64_t>(static_cast<int32_t>(c.r[rm])))
                               : static_cast<uint64_t>(c.r[rn]) * static_cast<uint64_t>(c.r[rm]);
        if (accumulate) result += (static_cast<uint64_t>(c.r[rd_hi]) << 32) | c.r[rd_lo];
        c.r[rd_lo] = static_cast<uint32_t>(result);
        c.r[rd_hi] = static_cast<uint32_t>(result >> 32);
        return true;
    }
    if ((hw & 0xFFF0) == 0xFB00) {   // MUL / MLA (Ra = 1111 means MUL)
        const uint32_t rn = hw & 0xF, ra = (hw2 >> 12) & 0xF, rd = (hw2 >> 8) & 0xF, rm = hw2 & 0xF;
        uint32_t v = c.r[rn] * c.r[rm];
        if (ra != 15) v += c.r[ra];
        c.r[rd] = v;
        return true;
    }
    if ((hw & 0xFF00) == 0xEE00 && (hw2 & 0x0F00) == 0x0A00) {   // vmov between a core register and a single
        const uint32_t sn = (hw & 0xF) | (((hw2 >> 7) & 1) << 4), rt = (hw2 >> 12) & 0xF;
        if (hw & 0x0010) write(rt, vfp_s(c, static_cast<int>(sn)));   // vmrs-style read: vmov Rt, Sn
        else vfp_set_s(c, static_cast<int>(sn), c.r[rt]);             // vmov Sn, Rt
        return true;
    }
    if ((hw & 0xFFF0) == 0xEEF0 || (hw & 0xFFF0) == 0xEEE0) {   // vmrs/vmsr (APSR_nzcv <-> fpscr)
        const uint32_t rt = (hw2 >> 12) & 0xF;
        if ((hw & 0xFFF0) == 0xEEF0) {
            if (rt == 15) c.cpsr = (c.cpsr & ~0xF0000000u) | (c.fpscr & 0xF0000000u);
            else write(rt, c.fpscr);
        } else if (rt != 15) c.fpscr = c.r[rt];
        return true;
    }
    if ((hw & 0xFFF0) == 0xEF80 || (hw & 0xFFE0) == 0xEFC0) {   // vmov.i32/i64 (immediate; #0 is the usual idiom)
        const uint32_t first = (((hw2 >> 12) & 0xF) | (((hw >> 6) & 1) << 4)) & 31;
        const uint64_t imm8 = hw2 & 0xF;
        const uint64_t fill = imm8 * 0x0101010101010101ull;
        c.d[first] = fill;
        if ((hw2 >> 6) & 1) c.d[(first + 1) & 31] = fill;   // quadword form covers the neighbour
        return true;
    }
    if (vfp_xfer(hw, hw2)) return true;
    if ((hw & 0xFF00) == 0xF900) {               // vst1 / vld1 (multiple single elements)
        const bool load = (hw & 0x20) != 0;
        const uint32_t rn = hw & 0xF;
        const uint32_t vd = ((hw2 >> 12) & 0xF) | (((hw >> 6) & 1) << 4);
        const uint32_t type = (hw2 >> 8) & 0xF;
        const uint32_t nregs = type == 0x7 ? 1u : type == 0xA ? 2u : type == 0x6 ? 3u : type == 0x2 ? 4u : 0u;
        if (!nregs) return unhandled("thumb32 neon load/store multiple");
        uint32_t addr = c.r[rn];
        for (uint32_t i = 0; i < nregs; ++i) {
            if (load) {
                const uint32_t lo = mem32(addr, &ok), hi = mem32(addr + 4, &ok);
                c.d[(vd + i) & 31] = (static_cast<uint64_t>(hi) << 32) | lo;
            } else {
                store32(addr, static_cast<uint32_t>(c.d[(vd + i) & 31]), &ok);
                store32(addr + 4, static_cast<uint32_t>(c.d[(vd + i) & 31] >> 32), &ok);
            }
            addr += 8;
        }
        if (!ok) { stop.reason = transfer_reason(addr, pc, 0); return false; }
        if ((hw2 & 0xF) != 15) c.r[rn] = addr;   // Rm != 1111 means write back
        return true;
    }
    // Load/store exclusive: Swift's refcount fast path and the locks libswiftCore builds its caches on are written with
    // them, so the monitor has to behave like the hardware's. LDREX arms it for the address it read; STREX succeeds only
    // while it is still armed for its own address, and consumes it.
    // LDREXD / STREXD: the 64-bit exclusive pair. libswiftCore's ConcurrentMap compares a (pointer, count) pair with a
    // doubleword compare-exchange on armv7, and only the word forms above were modelled, so the pair form ran through the
    // single-transfer decoder and the CAS read back a value that was not the one in memory. Same one-monitor model: the
    // LDREXD arms it for the pair, and any plain store to either word disarms it.
    if ((hw & 0xFFF0) == 0xE8D0 && (hw2 & 0x0FFF) == 0x0F9F) {   // LDREXD Rt, Rt2, [Rn]
        const uint32_t rn = hw & 0xF, rt = (hw2 >> 12) & 0xF;
        const uint32_t addr = c.r[rn];
        const uint32_t lo = mem32(addr, &ok), hi = mem32(addr + 4, &ok);
        if (ok) { g_excl_addr = addr; g_excl_valid = true; }
        write(rt, lo);
        if (rt < 15) write(rt + 1, hi);
        if (!ok) { stop.reason = transfer_reason(addr, pc, hw); return false; }
        return true;
    }
    if ((hw & 0xFFF0) == 0xE8C0 && (hw2 & 0x0FFF) == 0x0F9F) {   // STREXD Rd, Rt, Rt2, [Rn]
        const uint32_t rn = hw & 0xF, rd = (hw2 >> 12) & 0xF, rt = hw2 & 0xF;
        const uint32_t addr = c.r[rn];
        if (!g_excl_valid || g_excl_addr != addr) {
            if (rd != 15) write(rd, 1);   // monitor lost: report failure, do not write
        } else {
            const uint32_t hi = rt < 15 ? c.r[rt + 1] : 0u;
            store32(addr, c.r[rt], &ok);
            store32(addr + 4, hi, &ok);
            if (rd != 15) write(rd, 0);
        }
        if (!ok) { stop.reason = transfer_reason(addr, pc, hw); return false; }
        return true;
    }
    if ((hw & 0xFFF0) == 0xE850 || (hw & 0xFFF0) == 0xE840) {
        const bool load = (hw & 0xFFF0) == 0xE850;
        const uint32_t rn = hw & 0xF, rt = (hw2 >> 12) & 0xF, rd = (hw2 >> 8) & 0xF;
        const uint32_t addr = c.r[rn] + (hw2 & 0xFF) * 4u;
        if (load) {
            const uint32_t got = mem32(addr, &ok);
            if (ok) { g_excl_addr = addr; g_excl_valid = true; }
            write(rt, got);
            if (std::getenv("LOADER_ARMV7_EXCL_TRACE")) {
                static int n = 0;
                if (n++ < 40) std::printf("[excl] ldrex r%u = %08x @%08x (pc=%08x ok=%d)\n", rt, got, addr, pc, ok ? 1 : 0);
            }
        } else if (!g_excl_valid || g_excl_addr != addr) {
            // The monitor was reset by another exclusive access or by a plain store since the LDREX: the value the
            // caller computed from it is stale, so its STREX fails and the caller retries with a fresh read.
            if (rd != 15) c.r[rd] = 1;
        } else {
            store32(addr, c.r[rt], &ok);
            if (rd != 15) c.r[rd] = 0;   // armed for this address: the store wins, and store32 disarms the monitor
            if (std::getenv("LOADER_ARMV7_EXCL_TRACE")) {
                static int n = 0;
                if (n++ < 40)
                    std::printf("[excl] strex r%u <- %08x @%08x status->r%u=0 (pc=%08x ok=%d)\n", rt, c.r[rt], addr, rd, pc,
                                ok ? 1 : 0);
            }
        }
        if (!ok) { stop.reason = transfer_reason(addr, pc, hw); return false; }
        return true;
    }
    if ((hw & 0xFFF0) == 0xF360) {               // BFI / BFC (Rn = 1111 clears instead of inserting)
        const uint32_t rn = hw & 0xF, rd = (hw2 >> 8) & 0xF;
        const uint32_t lsb = (((hw2 >> 12) & 7) << 2) | ((hw2 >> 6) & 3);
        const uint32_t msb = hw2 & 0x1F;
        const uint32_t width = (msb >= lsb) ? msb - lsb + 1 : 0;
        const uint32_t src = rn == 15 ? 0u : c.r[rn];
        const uint32_t mask = width >= 32 ? 0xFFFFFFFFu : ((1u << width) - 1u) << lsb;
        c.r[rd] = (c.r[rd] & ~mask) | ((src << lsb) & mask);
        return true;
    }
    if ((hw & 0xFFF0) == 0xE8D0) {   // TBB / TBH (table branch); hw2 bit 4 selects the halfword table
        const bool half = (hw2 & 0x0010) != 0;
        const uint32_t rn = hw & 0xF, rm = hw2 & 0xF;
        // The table base is the aligned PC for Rn == 15, i.e. the byte right after this instruction.
        const uint32_t at = (rn == 15 ? ((pc + 4) & ~3u) : c.r[rn]) + c.r[rm];
        bool ok = true;
        const uint32_t off = (half ? mem16(at, &ok) * 2u : mem8(at, &ok) * 2u);
        if (!ok) { stop.reason = transfer_reason(at, pc, hw); return false; }
        c.r[15] = pc + 4 + off;   // a table branch stays in the current instruction set; no interworking bit here
        return true;
    }
    // LDRD / STRD, immediate (all index modes): the following word is the second register.
    if ((hw & 0xFE40) == 0xE840 && (hw2 & 0xFF00) != 0xF000) {
        const bool load = (hw & 0x0010) != 0;
        const bool pre = (hw & 0x0100) != 0, up = (hw & 0x0080) != 0, wb = (hw & 0x0020) != 0;
        const uint32_t rn = hw & 0xF, rt = (hw2 >> 12) & 0xF, rt2 = (hw2 >> 8) & 0xF;
        const uint32_t off = (hw2 & 0xFF) * 4u;
        const uint32_t base = c.r[rn];
        const uint32_t addr = pre ? (up ? base + off : base - off) : base;
        bool ok = true;
        if (load) {
            const uint32_t lo = mem32(addr, &ok), hi = mem32(addr + 4, &ok);
            if (ok) { write(rt, lo); write(rt2, hi); }
        } else {
            store32(addr, c.r[rt], &ok);
            store32(addr + 4, c.r[rt2], &ok);
        }
        if (!ok) { stop.reason = transfer_reason(addr, pc, hw); return false; }
        if (wb) c.r[rn] = up ? base + off : base - off;
        return true;
    }
    // UXTB / UXTH / SXTB / SXTH (T2): 1111 1010 x1x0. Bit 6 selects byte (set) or halfword, bit 4 selects
    // unsigned (set) or signed, and hw2 carries Rd, an optional rotate and Rm.
    if ((hw & 0xFFF0) == 0xFA50 || (hw & 0xFFF0) == 0xFA10 || (hw & 0xFFF0) == 0xFA40 ||
        (hw & 0xFFF0) == 0xFA00) {
        const bool byte = (hw & 0x0040) != 0;
        const bool sign = (hw & 0x0010) == 0;
        const uint32_t rd = (hw2 >> 8) & 0xF, rm = hw2 & 0xF;
        const uint32_t rot = ((hw2 >> 4) & 3) * 8;
        uint32_t v = rot ? ((c.r[rm] >> rot) | (c.r[rm] << (32 - rot))) : c.r[rm];
        if (byte) {
            v &= 0xFF;
            if (sign && (v & 0x80)) v |= 0xFFFFFF00u;
        } else {
            v &= 0xFFFF;
            if (sign && (v & 0x8000)) v |= 0xFFFF0000u;
        }
        c.r[rd] = v;
        return true;
    }
    if ((hw & 0xFFF0) == 0xF3C0 || (hw & 0xFFF0) == 0xF340) {   // UBFX / SBFX
        const bool sign = (hw & 0xFFF0) == 0xF340;
        const uint32_t rn = hw & 0xF, rd = (hw2 >> 8) & 0xF;
        const uint32_t lsb = (((hw2 >> 12) & 7) << 2) | ((hw2 >> 6) & 3);
        const uint32_t width = (hw2 & 0x1F) + 1;
        uint32_t v = width >= 32 ? (c.r[rn] >> lsb) : ((c.r[rn] >> lsb) & ((1u << width) - 1u));
        if (sign && width < 32 && (v & (1u << (width - 1)))) v |= ~((1u << width) - 1u);
        c.r[rd] = v;
        return true;
    }
    if (hw == 0xED2D || hw == 0xECBD) {   // vpush / vpop (VFP register save/restore across a call)
        const bool push = hw == 0xED2D;
        const bool dbl = (hw2 & 0x0100) != 0;   // double registers instead of singles
        const uint32_t words = hw2 & 0xFF;      // 32-bit words moved, so doubles count twice
        const uint32_t first = (((hw2 >> 12) & 0xF) | (((hw >> 6) & 1) << 4)) & 31;
        uint32_t addr = c.r[13];
        if (push) addr -= words * 4;
        uint32_t a = addr;
        if (dbl) {
            for (uint32_t i = 0; i < words / 2 && first + i < 32; ++i) {
                if (push) {
                    store32(a, static_cast<uint32_t>(c.d[first + i]), &ok);
                    store32(a + 4, static_cast<uint32_t>(c.d[first + i] >> 32), &ok);
                } else {
                    const uint32_t lo = mem32(a, &ok), hi = mem32(a + 4, &ok);
                    c.d[first + i] = (static_cast<uint64_t>(hi) << 32) | lo;
                }
                a += 8;
            }
        } else {
            for (uint32_t i = 0; i < words && first + i < 32; ++i) {
                if (push) store32(a, vfp_s(c, static_cast<int>(first + i)), &ok);
                else vfp_set_s(c, static_cast<int>(first + i), mem32(a, &ok));
                a += 4;
            }
        }
        if (!ok) { stop.reason = transfer_reason(addr, pc, 0); return false; }
        c.r[13] = push ? addr : addr + words * 4;
        return true;
    }
    return unhandled("thumb32");
}

// A guest-side string object: 16-byte header (magic, kind, length, reserved) followed by NUL-terminated bytes.
// Everything the guest can ask about it goes through the Objective-C shim below, so the layout is ours to choose.
uint32_t make_guest_string(const std::string& text) {
    const uint32_t need = 16 + static_cast<uint32_t>(text.size()) + 1;
    if (g_heap_used + need > kHeapSize) return 0;
    const uint32_t base = g_heap_base + g_heap_used;
    g_heap_used += (need + 7) & ~7u;
    bool ok = true;
    store32(base, kGuestStringMagic, &ok);
    store32(base + 4, 1, &ok);
    store32(base + 8, static_cast<uint32_t>(text.size()), &ok);
    store32(base + 12, 0, &ok);
    for (size_t i = 0; i < text.size() && ok; ++i) store8(base + 16 + static_cast<uint32_t>(i), static_cast<uint8_t>(text[i]), &ok);
    if (ok) store8(base + 16 + static_cast<uint32_t>(text.size()), 0, &ok);
    return ok ? base : 0;
}

bool is_guest_string(uint32_t addr) {
    bool ok = true;
    return mem32(addr, &ok) == kGuestStringMagic && ok;
}

std::string guest_cstr(uint32_t addr, size_t max = 128);
std::string guest_bytes(uint32_t addr, size_t n);
uint32_t guest_bump_alloc(uint32_t n);
std::string guest_format(uint32_t fmt_addr, Cpu& cpu, uint32_t first_arg);
uint32_t guest_string_to_host(uint32_t bytes, uint32_t length);
uint32_t guest_number_to_host(uint32_t value, bool boolean);
uint32_t host_string_object(const std::string& text);
bool is_guest_string(uint32_t addr);
bool in_host_region(uint32_t a);

bool is_stub_address(uint32_t a) { return a >= kStubHint && a < kStubHint + kPage; }

// Arm the interpreter's store watch on one instance field. The app runtime calls this when it mints an instance whose
// class matches LOADER_WATCH_CLASS, so the field's write (or its absence) is visible in the same run as the mint.
extern "C" void app_armv7_arm_ivar_watch(uint32_t addr) {
    g_watch = addr;
    std::printf("[ivar-watch] armed at 0x%08x\n", addr);
}

// Print the loader's own stub->symbol table, so a guest `bl` into the stub page is named from the loader's import
// mapping instead of being guessed from the call's register shape.
void dump_stub_map() {
    static bool done = false;
    if (done || !std::getenv("LOADER_STUB_MAP")) return;
    done = true;
    // The app's own __symbolstub1 entries: the loader stores these by guest address when it reads the image's stubs.
    std::vector<std::pair<uint32_t, std::string>> v(g_image_stubs.begin(), g_image_stubs.end());
    std::sort(v.begin(), v.end());
    for (const auto& kv : v) std::printf("[stubmap] %08x %s\n", kv.first, kv.second.c_str());
}

// `_OBJC_CLASS_$_Name` binds land on stubs; a message to one really targets the class object.
uint32_t stub_class_object(uint32_t addr) {
    const char* sym = stub_name(addr);
    if (!sym || !armv7bridge::class_object) return 0;
    static const char* const kPrefixes[] = {"_OBJC_CLASS_$_", "_OBJC_METACLASS_$_"};
    for (const char* prefix : kPrefixes) {
        const size_t len = std::strlen(prefix);
        if (std::strncmp(sym, prefix, len) == 0) return static_cast<uint32_t>(armv7bridge::class_object(sym + len));
    }
    return 0;
}

// Reference counting hooks that can be satisfied by handing the receiver straight back.
// A shim returns by restoring the guest pc from LR, which carries the (Thumb) state bit for the caller.
bool in_host_region(uint32_t a);

// What the host call currently being answered is, so a value handed back to the guest can be attributed to the selector
// that produced it instead of to whichever log line happens to precede it.
static const char* g_pending_call = "";
static uint32_t g_pending_recv = 0;
static uintptr_t g_pending_host = 0;
static std::string g_pending_sel_storage;

void return_to_caller(Cpu& cpu) {
    // A handle handed back to the guest has to be the same address the object was minted at. A Thumb bit belongs on code
    // pointers, never on an id, so an odd value inside the object arena is a broken handle: name it here, with the call
    // it belongs to, the receiver it was called on and the host pointer the handler produced.
    if (const uint32_t v = cpu.r[0]; (v & 1u) && in_host_region(v)) {
        static int shown = 0;
        if (shown++ < 12)
            std::printf("[ret] 0x%08x handed to guest by %s(recv=0x%08x) host=%p r0=0x%08x lr=0x%08x\n", v,
                        g_pending_call && *g_pending_call ? g_pending_call : "(direct)", g_pending_recv,
                        reinterpret_cast<void*>(g_pending_host), v, cpu.r[14]);
    }
    // A handler must never hand the guest an address it cannot use. A host allocation lives above the guest's own
    // mappings and outside the host object arena, so a return value that no guest region contains is a leaked host
    // pointer (its low 32 bits) the guest will store into an object, a dictionary or a String buffer - which is how a
    // Swift collection ends up with a bad isa and a count one short. Named here so one run enumerates every shim that
    // leaks, instead of reading the damage out of [odd-store] later.
    if (const uint32_t v = cpu.r[0]; v >= 0x60000001u && !in_regions(v, 4)) {
        static std::atomic<int> leaks{0};
        if (leaks.fetch_add(1) < 40)
            std::printf("[leak] %s returned 0x%08x, which is not guest memory (recv=0x%08x lr=0x%08x)\n",
                        g_pending_call && *g_pending_call ? g_pending_call : "(direct)", v, g_pending_recv,
                        cpu.r[14]);
    }
    // What the guest is actually handed, and what the tag/normalise step would make of it: an id must already be its
    // canonical handle here, so a difference between the two readings is the runtime inventing a value, not the guest.
    if (g_pending_call && *g_pending_call && cpu.r[0] >= 0x40000000u && cpu.r[0] <= 0xFFFFFFFFu) {
        static std::atomic<int> shown{0};
        if (shown.fetch_add(1) < 40)
            std::printf("[ret-handle] %s -> 0x%08x (normalize would give 0x%08x)\n", g_pending_call, cpu.r[0],
                        app::normalize_object_handle(static_cast<uint32_t>(cpu.r[0])));
    }
    cpu.thumb = (cpu.r[14] & 1) != 0;
    cpu.r[15] = cpu.r[14] & ~1u;
}

// ---------------------------------------------------------------------------------------------------------------
// 32-bit CoreGraphics / UIGraphics / CoreText shims (Goal 1 keypad drawing path).
//
// CGFloat is `float` on armv7 and the homogeneous-float aggregates (CGRect/CGPoint/CGSize/CGAffineTransform) ride
// the VFP s registers under AAPCS-VFP; everything else (pointers, counts, enums) uses the core registers. The shims
// convert the guest 32-bit values into the host 64-bit types and route through the SAME app registry the arm64 path
// uses (`app::resolve_symbol`), so both word sizes share one renderer implementation.
// ---------------------------------------------------------------------------------------------------------------
namespace {

double sh_f(const Cpu& c, int i) { return static_cast<double>(vfp_f32(c, i)); }

CGRect sh_rect(const Cpu& c, int s0) {
    return {{sh_f(c, s0), sh_f(c, s0 + 1)}, {sh_f(c, s0 + 2), sh_f(c, s0 + 3)}};
}

void sh_put_rect(Cpu& c, int s0, const CGRect& r) {
    vfp_set_f32(c, s0 + 0, static_cast<float>(r.origin.x));
    vfp_set_f32(c, s0 + 1, static_cast<float>(r.origin.y));
    vfp_set_f32(c, s0 + 2, static_cast<float>(r.size.width));
    vfp_set_f32(c, s0 + 3, static_cast<float>(r.size.height));
}

CGSize sh_size(const Cpu& c, int s0) { return {sh_f(c, s0), sh_f(c, s0 + 1)}; }

void sh_put_size(Cpu& c, int s0, const CGSize& s) {
    vfp_set_f32(c, s0, static_cast<float>(s.width));
    vfp_set_f32(c, s0 + 1, static_cast<float>(s.height));
}

CGAffineTransform sh_affine(const Cpu& c, int s0) {
    return {sh_f(c, s0), sh_f(c, s0 + 1), sh_f(c, s0 + 2), sh_f(c, s0 + 3), sh_f(c, s0 + 4), sh_f(c, s0 + 5)};
}

id sh_obj(uint32_t a) { return a && in_host_region(a) ? reinterpret_cast<id>(a) : nullptr; }

template <typename T>
T sh_fn(const char* sym) {   // a registered host implementation, or null when app mode is missing
    return reinterpret_cast<T>(app::resolve_symbol(sym));
}

// Guest floats (CGFloat arrays): count elements read from guest memory.
std::vector<double> sh_floats(uint32_t addr, size_t n) {
    std::vector<double> out(n, 0.0);
    for (size_t i = 0; i < n; ++i) {
        bool ok = true;
        const uint32_t w = mem32(addr + static_cast<uint32_t>(i) * 4, &ok);
        if (!ok) break;
        float f;
        std::memcpy(&f, &w, 4);
        out[i] = static_cast<double>(f);
    }
    return out;
}

// Write a guest CGRect (4 floats, 16 bytes) back into guest memory.
void sh_store_rect(uint32_t addr, const CGRect& r) {
    if (!addr) return;
    const float v[4] = {static_cast<float>(r.origin.x), static_cast<float>(r.origin.y),
                        static_cast<float>(r.size.width), static_cast<float>(r.size.height)};
    for (int i = 0; i < 4; ++i) {
        uint32_t w;
        std::memcpy(&w, v + i, 4);
        bool ok = true;
        store32(addr + static_cast<uint32_t>(i) * 4, w, &ok);
    }
}

uint32_t sh_zero_block(uint32_t bytes) {   // zeroed guest heap (the heap is zeroed at bump)
    const uint32_t need = (bytes + 7u) & ~7u;
    if (g_heap_used + need > kHeapSize) return 0;
    const uint32_t addr = g_heap_base + g_heap_used;
    g_heap_used += need;
    return addr;
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------------
// CalculatePerformExpression (private Calculate.framework)
//
// Calculator does not add its own numbers: it asks Apple's private Calculate framework, which is not in the bundle
// (it lived in the iOS 9.3 dyld shared cache). The Mach-O links /System/Library/PrivateFrameworks/Calculate.framework/
// Calculate as ordinal 3 but imports **no** symbol from it - `nm`-style walk of its LC_SYMTAB shows 512 undefined
// symbols and none from Calculate - and the only occurrence of the name is the __cstring `CalculatePerformExpression`
// at vm 0xf54e2, next to the framework path. So the app reaches it with dlopen + dlsym, which is why the resolve has
// to happen in the dlsym shim as well as under the import name.
//
// ABI (armv7 AAPCS, as described by the call shape this loader has to satisfy):
//     r0 = const char* expression      ("12+7")
//     r1 = int flags / precision
//     r2 = char* result buffer (the caller's)
//     r3 = size of that buffer
//     r0 = status on return: 0 evaluated, -1 unparsable
// The evaluator below covers what a keypad emits: + - * / % ( ), unary sign and decimals.
struct CalcExpression {
    const std::string& text;
    size_t at = 0;
    bool bad = false;

    explicit CalcExpression(const std::string& t) : text(t) {}

    void skip_space() {
        while (at < text.size() && std::isspace(static_cast<unsigned char>(text[at]))) ++at;
    }

    double number() {
        skip_space();
        const size_t start = at;
        while (at < text.size() && (std::isdigit(static_cast<unsigned char>(text[at])) || text[at] == '.')) ++at;
        if (start == at) { bad = true; return 0.0; }
        return std::strtod(text.substr(start, at - start).c_str(), nullptr);
    }

    double primary() {
        skip_space();
        if (at < text.size() && text[at] == '(') {
            ++at;
            const double v = sum();
            skip_space();
            if (at < text.size() && text[at] == ')') ++at;
            else bad = true;
            return v;
        }
        if (at < text.size() && (text[at] == '-' || text[at] == '+')) {
            const bool neg = text[at] == '-';
            ++at;
            const double v = primary();
            return neg ? -v : v;
        }
        return number();
    }

    double product() {
        double v = primary();
        for (;;) {
            skip_space();
            if (at >= text.size()) break;
            const char op = text[at];
            if (op != '*' && op != '/' && op != '%') break;
            ++at;
            const double r = primary();
            if (op == '*') v *= r;
            else if (op == '/') { if (r == 0.0) { bad = true; return 0.0; } v /= r; }
            else { if (r == 0.0) { bad = true; return 0.0; } v = std::fmod(v, r); }
        }
        return v;
    }

    double sum() {
        double v = product();
        for (;;) {
            skip_space();
            if (at >= text.size()) break;
            const char op = text[at];
            if (op != '+' && op != '-') break;
            ++at;
            const double r = product();
            v = op == '+' ? v + r : v - r;
        }
        return v;
    }
};

bool eval_calc_expression(const std::string& text, double* out) {
    CalcExpression e(text);
    const double v = e.sum();
    e.skip_space();
    if (e.bad || e.at != text.size() || text.empty()) return false;
    *out = v;
    return true;
}

bool handle_guest_cg(Cpu& cpu, const char* name) {

    // ---- UIGraphics context stack --------------------------------------------------------------------------------
    if (!std::strcmp(name, "_UIGraphicsBeginImageContextWithOptions")) {
        // (CGSize size in s0-s1, BOOL opaque in r1, CGFloat scale in s2)
        cpu.r[0] = reinterpret_cast<uintptr_t>(app::uigraphics_begin(sh_size(cpu, 0), sh_f(cpu, 2)));
        return true;
    }
    if (!std::strcmp(name, "_UIGraphicsEndImageContext")) { app::uigraphics_pop(); return true; }
    if (!std::strcmp(name, "_UIGraphicsGetCurrentContext")) {
        cpu.r[0] = reinterpret_cast<uintptr_t>(app::uigraphics_current());
        return true;
    }
    if (!std::strcmp(name, "_UIGraphicsGetImageFromCurrentImageContext")) {
        if (auto* f = sh_fn<id (*)()>("_UIGraphicsGetImageFromCurrentImageContext")) cpu.r[0] = reinterpret_cast<uintptr_t>(f());
        return true;
    }

    // ---- CGContext path/geometry (ctx in r0, floats in s registers) -----------------------------------------------
    id ctx = sh_obj(cpu.r[0]);
    if (!std::strcmp(name, "_CGContextSaveGState")) {
        if (auto* f = sh_fn<void (*)(id)>("_CGContextSaveGState")) f(ctx);
        return true;
    }
    if (!std::strcmp(name, "_CGContextRestoreGState")) {
        if (auto* f = sh_fn<void (*)(id)>("_CGContextRestoreGState")) f(ctx);
        return true;
    }
    if (!std::strcmp(name, "_CGContextBeginPath")) {
        if (auto* f = sh_fn<void (*)(id)>("_CGContextBeginPath")) f(ctx);
        return true;
    }
    if (!std::strcmp(name, "_CGContextMoveToPoint")) {
        if (auto* f = sh_fn<void (*)(id, double, double)>("_CGContextMoveToPoint")) f(ctx, sh_f(cpu, 0), sh_f(cpu, 1));
        return true;
    }
    if (!std::strcmp(name, "_CGContextAddLineToPoint")) {
        if (auto* f = sh_fn<void (*)(id, double, double)>("_CGContextAddLineToPoint")) f(ctx, sh_f(cpu, 0), sh_f(cpu, 1));
        return true;
    }
    if (!std::strcmp(name, "_CGContextAddPath")) {
        if (auto* f = sh_fn<void (*)(id, id)>("_CGContextAddPath")) f(ctx, sh_obj(cpu.r[1]));
        return true;
    }
    if (!std::strcmp(name, "_CGContextStrokePath")) {
        if (auto* f = sh_fn<void (*)(id)>("_CGContextStrokePath")) f(ctx);
        return true;
    }
    if (!std::strcmp(name, "_CGContextClip")) {
        if (auto* f = sh_fn<void (*)(id)>("_CGContextClip")) f(ctx);
        return true;
    }
    if (!std::strcmp(name, "_CGContextSetLineWidth")) {
        if (auto* f = sh_fn<void (*)(id, double)>("_CGContextSetLineWidth")) f(ctx, sh_f(cpu, 0));
        return true;
    }

    // ---- gradients (guest float arrays are converted to host doubles) --------------------------------------------
    if (!std::strcmp(name, "_CGGradientCreateWithColorComponents")) {
        // (space r0, const CGFloat components[] r1, const CGFloat locations[] r2, size_t count r3)
        const uint32_t n = cpu.r[3] & 0xFFFFu;
        if (auto* f = sh_fn<void* (*)(void*, const double*, const double*, size_t)>("_CGGradientCreateWithColorComponents")) {
            auto comps = sh_floats(cpu.r[1], n * 4);
            std::vector<double> locs = cpu.r[2] ? sh_floats(cpu.r[2], n) : std::vector<double>{};
            cpu.r[0] = reinterpret_cast<uintptr_t>(f(sh_obj(cpu.r[0]), comps.data(), cpu.r[2] ? locs.data() : nullptr, n));
        }
        return true;
    }
    if (!std::strcmp(name, "_CGColorSpaceCreateDeviceRGB")) {
        if (auto* f = sh_fn<void* (*)()>("_CGColorSpaceCreateDeviceRGB")) cpu.r[0] = reinterpret_cast<uintptr_t>(f());
        return true;
    }
    if (!std::strcmp(name, "_CGContextDrawLinearGradient")) {
        // (ctx r0, grad r1, CGPoint start s0-s1, CGPoint end s2-s3, options r2)
        if (auto* f = sh_fn<void (*)(id, id, CGPoint, CGPoint, int)>("_CGContextDrawLinearGradient"))
            f(ctx, sh_obj(cpu.r[1]), {sh_f(cpu, 0), sh_f(cpu, 1)}, {sh_f(cpu, 2), sh_f(cpu, 3)}, static_cast<int>(cpu.r[2]));
        return true;
    }
    if (!std::strcmp(name, "_CGContextDrawRadialGradient")) {
        // (ctx r0, grad r1, start s0-s1, r0rad s2, end s3-s4, r1rad s5, options r2)
        if (auto* f = sh_fn<void (*)(id, id, CGPoint, double, CGPoint, double, int)>("_CGContextDrawRadialGradient"))
            f(ctx, sh_obj(cpu.r[1]), {sh_f(cpu, 0), sh_f(cpu, 1)}, sh_f(cpu, 2), {sh_f(cpu, 3), sh_f(cpu, 4)}, sh_f(cpu, 5),
              static_cast<int>(cpu.r[2]));
        return true;
    }

    // ---- CGPath / CGAffineTransform / CGRect helpers --------------------------------------------------------------
    if (!std::strcmp(name, "_CGPathCreateWithRect")) {
        // (CGRect in s0-s3, const CGAffineTransform* transform in r0)
        if (auto* f = sh_fn<id (*)(CGRect, const void*)>("_CGPathCreateWithRect"))
            cpu.r[0] = reinterpret_cast<uintptr_t>(f(sh_rect(cpu, 0), nullptr));
        return true;
    }
    if (!std::strcmp(name, "_CGAffineTransformMakeScale")) {
        const double sx = sh_f(cpu, 0), sy = sh_f(cpu, 1);
        const CGAffineTransform t{sx, 0, 0, sy, 0, 0};
        vfp_set_f32(cpu, 0, static_cast<float>(t.a));
        vfp_set_f32(cpu, 1, static_cast<float>(t.b));
        vfp_set_f32(cpu, 2, static_cast<float>(t.c));
        vfp_set_f32(cpu, 3, static_cast<float>(t.d));
        vfp_set_f32(cpu, 4, static_cast<float>(t.tx));
        vfp_set_f32(cpu, 5, static_cast<float>(t.ty));
        return true;
    }
    if (!std::strcmp(name, "_CGSizeApplyAffineTransform")) {
        // (CGSize s0-s1, CGAffineTransform s2-s7) -> CGSize s0-s1
        const CGSize s = sh_size(cpu, 0);
        const CGAffineTransform t = sh_affine(cpu, 2);
        sh_put_size(cpu, 0, {s.width * t.a + s.height * t.c, s.width * t.b + s.height * t.d});
        return true;
    }
    if (!std::strcmp(name, "_CGRectContainsPoint")) {
        // (CGRect s0-s3, CGPoint s4-s5) -> BOOL r0
        if (auto* f = sh_fn<bool (*)(CGRect, CGPoint)>("_CGRectContainsPoint"))
            cpu.r[0] = f(sh_rect(cpu, 0), {sh_f(cpu, 4), sh_f(cpu, 5)}) ? 1u : 0u;
        return true;
    }
    if (!std::strcmp(name, "_CGRectDivide")) {
        // (CGRect s0-s3, CGRect* slice r0, CGRect* rem r1, CGFloat amount s4, CGRectEdge edge r2)
        if (auto* f = sh_fn<void (*)(CGRect, CGRect*, CGRect*, double, uint32_t)>("_CGRectDivide")) {
            CGRect slice{0, 0, 0, 0}, rest{0, 0, 0, 0};
            f(sh_rect(cpu, 0), &slice, &rest, sh_f(cpu, 4), cpu.r[2]);
            sh_store_rect(cpu.r[0], slice);
            sh_store_rect(cpu.r[1], rest);
        }
        return true;
    }
    if (!std::strcmp(name, "_CGRectGetMinX") || !std::strcmp(name, "_CGRectGetMinY") ||
        !std::strcmp(name, "_CGRectGetMaxX") || !std::strcmp(name, "_CGRectGetMaxY") ||
        !std::strcmp(name, "_CGRectGetMidX") || !std::strcmp(name, "_CGRectGetMidY") ||
        !std::strcmp(name, "_CGRectGetWidth") || !std::strcmp(name, "_CGRectGetHeight")) {
        if (auto* f = sh_fn<double (*)(CGRect)>(name))
            vfp_set_f32(cpu, 0, static_cast<float>(f(sh_rect(cpu, 0))));
        return true;
    }
    if (!std::strcmp(name, "_CGRectInset") || !std::strcmp(name, "_CGRectOffset")) {
        // (CGRect s0-s3, CGFloat dx s4, CGFloat dy s5) -> CGRect s0-s3
        if (auto* f = sh_fn<CGRect (*)(CGRect, double, double)>(name))
            sh_put_rect(cpu, 0, f(sh_rect(cpu, 0), sh_f(cpu, 4), sh_f(cpu, 5)));
        return true;
    }
    if (!std::strcmp(name, "_CGRectUnion")) {
        // (CGRect s0-s3, CGRect s4-s7) -> CGRect s0-s3
        if (auto* f = sh_fn<CGRect (*)(CGRect, CGRect)>("_CGRectUnion"))
            sh_put_rect(cpu, 0, f(sh_rect(cpu, 0), sh_rect(cpu, 4)));
        return true;
    }

    // ---- CoreText: the keypad's digit-glyph metrics ----------------------------------------------------------------
    if (!std::strcmp(name, "_CTFontCreateUIFontForLanguage")) {
        // (uiType r0, CGFloat size s0, CFStringRef language r1)
        if (auto* f = sh_fn<void* (*)(uint32_t, double, id)>("_CTFontCreateUIFontForLanguage"))
            cpu.r[0] = reinterpret_cast<uintptr_t>(f(cpu.r[0], sh_f(cpu, 0), sh_obj(cpu.r[1])));
        return true;
    }
    if (!std::strcmp(name, "_CTFontGetBoundingRectsForGlyphs")) {
        // (font r0, orientation r1, const CGGlyph glyphs[] r2, CGRect rects[] r3, CFIndex count on the stack)
        bool sok = true;
        const uint32_t count = mem32(cpu.r[13], &sok) & 0xFFFFu;
        // Generic font metrics: digits sit between the baseline and ~0.75em above, advance ~0.6em.
        double size = 12.0;
        if (auto* get = sh_fn<double (*)(id)>("_CTFontGetSize")) size = get(sh_obj(cpu.r[0]));
        const CGRect bounds{{0.0, -size * 0.75}, {size * 0.6, size}};
        for (uint32_t i = 0; i < count && i < 256; ++i)
            if (cpu.r[3]) sh_store_rect(cpu.r[3] + i * 16, bounds);
        sh_put_rect(cpu, 0, bounds);
        return true;
    }

    // ---- small system services -------------------------------------------------------------------------------------
    if (!std::strcmp(name, "_NSLog")) {
        const std::string text = guest_format(cpu.r[0], cpu, 1);
        std::fprintf(stderr, "[APP] NSLog: %s\n", text.c_str());
        return true;
    }
    if (!std::strcmp(name, "_AudioServicesPlaySystemSound")) return true;
    if (!std::strcmp(name, "_AudioServicesSetProperty")) { cpu.r[0] = 0; return true; }
    if (!std::strcmp(name, "_CFNotificationCenterGetDarwinNotifyCenter")) {
        cpu.r[0] = sh_zero_block(16);
        return true;
    }
    if (!std::strcmp(name, "_CFNotificationCenterAddObserver") || !std::strcmp(name, "_CFNotificationCenterRemoveObserver"))
        return true;
    if (!std::strcmp(name, "_MGGetBoolAnswer")) { cpu.r[0] = 0; return true; }   // no optional hardware feature

    // ---- private Calculate.framework (the app's arithmetic) --------------------------------------------------------
    // Registered under the import name so a bind or a dlsym lookup reaches it; Calculator itself reaches it through
    // dlsym (see the comment on CalcExpression). The status in r0 follows the classic 0 = success convention, and the
    // text of the result goes into the caller's buffer at r2 when that is a guest address.
    if (!std::strcmp(name, "_CalculatePerformExpression")) {
        const std::string expr = guest_cstr(cpu.r[0], 512);
        double value = 0.0;
        const bool ok = eval_calc_expression(expr, &value);
        char text[64] = {0};
        if (ok) std::snprintf(text, sizeof text, "%g", value);
        const uint32_t out = cpu.r[2];
        bool wrote = false;
        if (ok && out && in_regions(out, 2)) {
            const uint32_t cap = cpu.r[3] ? cpu.r[3] : 32u;
            size_t n = std::strlen(text);
            if (n + 1 > cap) n = cap > 1 ? cap - 1 : 0;
            bool sok = true;
            for (size_t k = 0; k < n; ++k) store8(out + static_cast<uint32_t>(k), static_cast<uint8_t>(text[k]), &sok);
            if (sok) store8(out + static_cast<uint32_t>(n), 0, &sok);
            wrote = sok;
        }
        static int shown = 0;
        if (std::getenv("LOADER_ARMV7_CALC_TRACE") || shown++ < 4)
            std::printf("[armv7] CalculatePerformExpression(\"%s\", flags=0x%x, out=0x%08x, len=%u) -> %s%s\n",
                        expr.c_str(), cpu.r[1], out, cpu.r[3], ok ? text : "(unparsable)",
                        wrote ? "" : " [no guest buffer written]");
        cpu.r[0] = ok ? 0u : 0xFFFFFFFFu;
        return true;
    }
    // The lookup path itself: Calculator holds the framework path and the symbol name in __cstring and never imports
    // them, so without these two the private function is unreachable no matter what the resolver knows.
    if (!std::strcmp(name, "_dlopen")) {
        const std::string path = guest_cstr(cpu.r[0], 512);
        if (std::getenv("LOADER_ARMV7_CALC_TRACE")) std::printf("[armv7] dlopen(\"%s\") -> handle 1\n", path.c_str());
        cpu.r[0] = 1;   // every framework this loader can answer is reachable through this one handle
        return true;
    }
    if (!std::strcmp(name, "_dlsym")) {
        const std::string wanted = guest_cstr(cpu.r[1], 256);
        // The answer is a loader stub, so calling it re-enters this dispatcher under the same import name.
        const uint32_t target = wanted.empty() ? 0u : add_stub("_" + wanted);
        if (std::getenv("LOADER_ARMV7_CALC_TRACE") || !std::strcmp(wanted.c_str(), "CalculatePerformExpression"))
            std::printf("[armv7] dlsym(handle=%u, \"%s\") -> 0x%08x\n", cpu.r[0], wanted.c_str(), target);
        cpu.r[0] = target;
        return true;
    }
    if (!std::strcmp(name, "_UIAccessibilityIsBoldTextEnabled") || !std::strcmp(name, "_UIAccessibilityIsVoiceOverRunning")) {
        cpu.r[0] = 0;
        return true;
    }
    if (!std::strcmp(name, "_UIAccessibilityVoiceOverStatusChanged") ||
        !std::strcmp(name, "_UIMenuControllerDidHideMenuNotification")) {
        cpu.r[0] = host_string_object(name + 1);   // the notification name as a real NSString
        return true;
    }

    // ---- compiler-internal arithmetic helpers ----------------------------------------------------------------------
    if (!std::strcmp(name, "___divsi3") || !std::strcmp(name, "__divsi3")) {
        const int32_t a = static_cast<int32_t>(cpu.r[0]), b = static_cast<int32_t>(cpu.r[1]);
        cpu.r[0] = static_cast<uint32_t>(b ? a / b : 0);
        return true;
    }
    if (!std::strcmp(name, "___umodsi3") || !std::strcmp(name, "__umodsi3")) {
        const uint32_t a = cpu.r[0], b = cpu.r[1];
        cpu.r[0] = b ? a % b : 0;
        return true;
    }
    if (!std::strcmp(name, "___udivdi3") || !std::strcmp(name, "__udivdi3")) {
        const uint64_t a = cpu.r[0] | static_cast<uint64_t>(cpu.r[1]) << 32;
        const uint64_t b = cpu.r[2] | static_cast<uint64_t>(cpu.r[3]) << 32;
        const uint64_t q = b ? a / b : 0;
        cpu.r[0] = static_cast<uint32_t>(q);
        cpu.r[1] = static_cast<uint32_t>(q >> 32);
        return true;
    }
    if (!std::strcmp(name, "___fixdfdi") || !std::strcmp(name, "__fixdfdi")) {
        const double v = *reinterpret_cast<const double*>(&cpu.d[0]);   // a double argument arrives in d0
        const int64_t q = v < -9.2e18 ? -9223372036854775807LL : v > 9.2e18 ? 9223372036854775807LL : static_cast<int64_t>(v);
        cpu.r[0] = static_cast<uint32_t>(q);
        cpu.r[1] = static_cast<uint32_t>(static_cast<uint64_t>(q) >> 32);
        return true;
    }
    return false;
}

// Process services Foundation reaches for during launch. None of them needs real precision here.
uint64_t call_guest_method(uint64_t imp, uint64_t self, uint64_t sel, const uint64_t* args, int nargs);   // below

// Interned guest selectors, by name. A selector the guest registers once has to keep the same address for the whole
// run, because the guest stores it and compares it later.
std::unordered_map<std::string, uint32_t> g_guest_selectors;

// One canonical guest address per selector name: dispatch here identifies a selector by the text it points at, so a
// stable NUL-terminated copy is all a "canonical" selector has to be. Shared by -sel_registerName and the Swift
// `Selector(stringLiteral:)` entry point, which otherwise returned the String literal's tagged pointer as a SEL.
uint32_t intern_guest_selector(const std::string& wanted) {
    if (wanted.empty()) return 0;
    auto it = g_guest_selectors.find(wanted);
    if (it != g_guest_selectors.end()) return it->second;
    const uint32_t at = guest_bump_alloc(static_cast<uint32_t>(wanted.size()) + 1u);
    if (!at) return 0;
    bool ok = true;
    for (size_t i = 0; i <= wanted.size(); ++i)
        store8(at + static_cast<uint32_t>(i), static_cast<uint8_t>(wanted[i]), &ok);
    if (!ok) return 0;
    g_guest_selectors[wanted] = at;
    return at;
}

// The guest's malloc/operator new. A pure bump allocator runs an app out of memory as soon as it recycles buffers,
// which libswiftCore does continuously, so freed blocks go on per-size free lists and are handed back out before the
// bump pointer moves. Blocks are zeroed on the way out: that is what calloc requires and what every caller here saw
// before. Sizes are rounded to 16 bytes so a recycled block is interchangeable with a fresh one.
static std::unordered_map<uint32_t, std::vector<uint32_t>>& guest_free_lists() {
    static std::unordered_map<uint32_t, std::vector<uint32_t>> lists;
    return lists;
}

static uint32_t guest_alloc(uint32_t size) {
    const uint32_t need = size ? ((size + 15u) & ~15u) : 16u;
    auto& lists = guest_free_lists();
    auto it = lists.find(need);
    uint32_t addr = 0;
    if (it != lists.end() && !it->second.empty()) {
        addr = it->second.back();
        it->second.pop_back();
    } else {
        if (g_heap_used + need > kHeapSize) {
            static bool said = false;
            if (!said) {
                said = true;
                std::printf("[armv7] guest heap exhausted: used %u of %u bytes, allocation of %u refused\n", g_heap_used,
                            static_cast<uint32_t>(kHeapSize), need);
            }
            return 0;
        }
        addr = g_heap_base + g_heap_used;
        g_heap_used += need;
    }
    bool ok = true;
    for (uint32_t i = 0; i < need; i += 4) store32(addr + i, 0, &ok);
    g_malloc_sizes[addr] = need;
    return addr;
}

static void guest_free_block(uint32_t addr) {
    if (!addr) return;
    auto it = g_malloc_sizes.find(addr);
    if (it == g_malloc_sizes.end()) return;   // not one of ours: nothing was ever handed out there
    const uint32_t need = it->second;
    g_malloc_sizes.erase(it);
    guest_free_lists()[need].push_back(addr);
}

bool handle_process_stub(Cpu& cpu, const char* name) {
    g_pending_call = name;
    g_pending_recv = cpu.r[0];
    g_pending_host = 0;
    // The name comes from the runtime-entry table, so it must be a host string. Print the pointer under a flag: a crash
    // inside a %s diagnostic (runs 144-154 faulted reading 0x2034c000, the end of the swiftCore mapping) is only
    // diagnosable if the last name handed in is on stderr, unbuffered.
    if (std::getenv("LOADER_STUB_NAME_TRACE")) {
        std::fprintf(stderr, "[stubname] %p lr=%08x pc=%08x\n", static_cast<const void*>(name), cpu.r[14], cpu.r[15]);
        std::fflush(stderr);
    }
    if (std::getenv("LOADER_ARMV7_CALL_TRACE"))
        std::printf("[stub] %s lr=%08x r0=%08x r1=%08x r2=%08x sp=%08x\n", name, cpu.r[14], cpu.r[0], cpu.r[1],
                    cpu.r[2], cpu.r[13]);
    if (handle_guest_cg(cpu, name)) {
        return_to_caller(cpu);
        return true;
    }
    // C math the app calls directly. armv7 VFP ABI: a single-precision argument and result live in s0 (the caller also
    // expects r0 to carry the bits back, which is what the compiler's call site does with the returned value).
    {
        static const struct { const char* name; float (*fn)(float); } math1[] = {
            {"_floorf", [](float x) { return std::floor(x); }},
            {"_ceilf", [](float x) { return std::ceil(x); }},
            {"_roundf", [](float x) { return std::round(x); }},
            {"_truncf", [](float x) { return std::trunc(x); }},
            {"_fabsf", [](float x) { return std::fabs(x); }},
            {"_sqrtf", [](float x) { return std::sqrt(x); }},
        };
        for (const auto& m : math1) {
            if (std::strcmp(name, m.name)) continue;
            const uint32_t bits = vfp_s(cpu, 0);
            float x = 0.0f;
            std::memcpy(&x, &bits, 4);
            const float r = m.fn(x);
            uint32_t out = 0;
            std::memcpy(&out, &r, 4);
            vfp_set_s(cpu, 0, out);
            cpu.r[0] = out;   // the call site reads the result back out of r0
            if (std::getenv("LOADER_ARMV7_STUB_LOG"))
                std::printf("[armv7] %s(%g -> 0x%08x) = %g (0x%08x)\n", name, static_cast<double>(x), bits,
                            static_cast<double>(r), out);
            return_to_caller(cpu);
            return true;
        }
    }
    // Swift runtime bookkeeping the guest performs directly. A class object is its own Objective-C class, and the
    // unknown-retain/release pair hands its argument back, which is what the real runtime does for objects it does not
    // track itself. Answering these stops the run at a place that is not about this loader at all.
    if (!std::strcmp(name, "_swift_getExistentialTypeMetadata")) {
        // (classConstraint, superclassConstraint, numProtocols, protocols): the metadata for a protocol composition.
        // Guest code asks `_swift_isClassOrObjCExistential` (guest 0x183b7c) whether it denotes a class:
        //     183b7c  ldr r2,[r1]                       ; kind word
        //     183b80  cmp r2,#0x41 ; it hi ; movhi r2,#0 ; a pointer-valued kind reads as Class
        //     183b8a  cmp r2,#0xf  ; bhi -> true         ; kinds above 15 are accepted outright
        //     183b8e  lsl.w sb,r3,r2 ; tst sb,#0xb706     ; only these kinds are classified further
        //     183ba8  subs r2,#0xa ; movs r0,#0 ; bhi -> false   ; plain Existential (8) is not a class existential
        //     183bba  (kind 10) ldr r0,[r1,#4] ; and r0,#0xf000000 ; cmp #0x1000000 ; moveq r0,#1
        // So a class-constrained existential is kind 10 whose flags word carries the class bit in bits 24-27 and
        // nothing else there. Build that from the guest's own arguments, with the superclass slot and a guest copy of
        // the protocol descriptor list the guest supplied, and answer the same block for the same tuple.
        const uint32_t constraint = cpu.r[0] & 1u;      // 0 = class constraint, 1 = Objective-C/class existential
        const uint32_t superclass = cpu.r[1];
        uint32_t count = cpu.r[2];
        if (count > 0x80u) count = 0;                   // a count that cannot be a protocol list is no list
        const uint32_t protocols = cpu.r[3];
        static const int kSlots = 64;
        static uint32_t seen[64][4];
        static uint32_t handed[64];
        static int nseen = 0;
        uint32_t meta = 0;
        const uint32_t key[4] = {constraint, superclass, count, protocols};
        for (int i = 0; i < nseen; ++i)
            if (seen[i][0] == key[0] && seen[i][1] == key[1] && seen[i][2] == key[2] && seen[i][3] == key[3]) {
                meta = handed[i];
                break;
            }
        if (!meta) {
            bool mok = true;
            const uint32_t list = count ? guest_bump_alloc(count * 4u) : 0;
            const uint32_t block = zeroed_block(0x10);
            if (block) {
                // Flags: the class-constraint bit lives in bits 24-27 (the classifier masks exactly those) and the
                // protocol count is packed above them, so the constraint test reads it unmodified.
                const uint32_t flags = (constraint ? 0x01000000u : 0u) | ((count & 0xfu) << 28);
                const uint32_t kind = constraint ? 10u : 8u;
                store32(block + 0, kind, &mok);
                store32(block + 4, flags, &mok);
                store32(block + 8, superclass, &mok);
                for (uint32_t i = 0; i < count; ++i)
                    if (list) store32(list + i * 4u, mem32(protocols + i * 4u, &mok), &mok);
                store32(block + 0xc, list, &mok);
                meta = block;
                if (nseen < kSlots) {
                    for (int k = 0; k < 4; ++k) seen[nseen][k] = key[k];
                    handed[nseen] = meta;
                    ++nseen;
                }
            }
        }
        cpu.r[0] = meta;
        return_to_caller(cpu);
        return true;
    }
    if (!std::strcmp(name, "_swift_getObjCClassMetadata")) {
        // A host-arena class object is our own C++ object: guest swiftCore cannot read its fields as Swift metadata.
        // The observed failure (run 176/184): `_swift_getInitializedObjCClass(0x50000018)` then
        // `_swift_getObjCClassMetadata(0x50000018) -> 0x50000018`, after which the guest ran
        //     20198232  ldr   r2, [r0, #-4]        ; r2 = [0x50000014] = 0x000076e7 (host bookkeeping)
        //     20198236  ldr.w r8, [r2, #0x48]     ; fault: address 0x0000772f is outside every guest region
        // and the loader answered the whole call nil, which truncated `-[CalculatorKeypadView layoutSubviews]`.
        // Hand the guest a mirror that lives in guest memory and looks like Swift 1.x class metadata: the word at -4
        // is the metadata negative-offset descriptor, so both reads stay inside guest memory and answer 0.
        const uint32_t host_meta = cpu.r[0];
        if (host_meta && in_host_region(host_meta)) {
            static uint32_t from[32] = {0}, to[32] = {0};
            static int n = 0;
            uint32_t mirror = 0;
            for (int i = 0; i < n; ++i)
                if (from[i] == host_meta) { mirror = to[i]; break; }
            if (!mirror) {
                const uint32_t desc = zeroed_block(0x100);
                const uint32_t block = zeroed_block(0x40);
                if (desc && block) {
                    mirror = block + 8;   // keep a writable word below the object for the negative offset
                    bool mok2 = true;
                    store32(mirror - 4, desc, &mok2);    // metadata descriptor at the negative offset
                    store32(mirror, mirror, &mok2);      // isa: a Swift class object is its own class
                    store32(mirror + 4, mirror, &mok2);  // superclass placeholder
                    // A zeroed mirror is not a conforming class record: the guest reads the word at +0xc as the
                    // class's data/instance-size field (its collection fast path reads the same word as an element
                    // count), and a zero there makes every bounds check fail. Copy the host class object's own word
                    // at that offset, so the mirror carries the type's real value instead of a zero placeholder.
                    // The registry's own instance size for this class: the value a class record carries at the
                    // data/instance-size word, and the one the guest's collection fast path reads as its element
                    // count. Reading it from the host class object's raw bytes gave 0 (host bookkeeping), so take the
                    // ABI quantity from the registry that defines the class instead of re-reading a host field.
                    {
                        const uint32_t isz =
                            app::instance_size(reinterpret_cast<Class>(static_cast<uintptr_t>(host_meta)));
                        if (isz) store32(mirror + 0xc, isz, &mok2);
                    }
                }
                if (!mirror) mirror = host_meta;         // heap exhausted: identity beats answering nothing
                if (n < 32) { from[n] = host_meta; to[n] = mirror; ++n; }
                std::printf("[armv7] metadata mirror: host class 0x%08x (%s, instance size %u) -> guest 0x%08x (descriptor 0x%08x) \n",
                            host_meta, app::class_name(reinterpret_cast<Class>(static_cast<uintptr_t>(host_meta))),
                            app::instance_size(reinterpret_cast<Class>(static_cast<uintptr_t>(host_meta))), mirror, desc);
            }
            cpu.r[0] = mirror;
            if (std::getenv("LOADER_ARMV7_STUB_LOG"))
                std::printf("[armv7] _swift_getObjCClassMetadata(host 0x%08x) -> mirror 0x%08x\n", host_meta, mirror);
        } else {
        // Derived from libswiftCore's own `Metadata::getClassObject()` (0x197848), which every class-object search in
        // this runtime bottoms out in:
        //     kind = mem32(meta);  if (kind > 0x41) kind = 0;      // an image class_t: word 0 is the isa pointer
        //     kind == 0xe -> class object = mem32(meta + 4)
        //     kind == 0   -> the metadata IS the class object
        //     otherwise   -> NULL
        // Answering identity for every metadata was what made `swift_conformsToProtocol` (0x1835e8-0x183600) take
        // mem32(struct_metadata + 4) - a *descriptor* - as a superclass metadata and loop forever: the app's struct
        // metadata at 0x201bb124 has kind 1 and descriptor 0x1bb0f0.
        bool mok = true;
        const uint32_t meta = cpu.r[0];
        const uint32_t word0 = meta ? mem32(meta, &mok) : 0u;
        const uint32_t kind = (mok && word0 <= 0x41u) ? word0 : 0u;
        if (kind == 0x0eu) {
            cpu.r[0] = mem32(meta + 4, &mok);
        } else if (kind == 0u) {
            cpu.r[0] = meta;   // Swift 2: class metadata is its own Objective-C class object
        } else {
            cpu.r[0] = 0;
        }
        if (std::getenv("LOADER_ARMV7_STUB_LOG"))
            std::printf("[armv7] _swift_getObjCClassMetadata(0x%08x kind=0x%x) -> 0x%08x\n", meta, kind, cpu.r[0]);
        }
    } else if (!std::strcmp(name, "_swift_getInitializedObjCClass") ||
        !std::strcmp(name, "_swift_unknownRetain") ||
        !std::strcmp(name, "_swift_unknownRelease") || !std::strcmp(name, "_swift_tryRetain") ||
        !std::strcmp(name, "_swift_retain") || !std::strcmp(name, "_swift_release") ||
        !std::strcmp(name, "_swift_retain_n") || !std::strcmp(name, "_swift_release_n") ||
        !std::strcmp(name, "_swift_bridgeObjectRetain") || !std::strcmp(name, "_swift_bridgeObjectRelease")) {
        // r0 is left as the guest passed it (identity), which is right for all of these
    } else if (std::strstr(name, "isUniquelyReferenced")) {
        // The loader does not maintain Swift's reference counts (`_swift_retain`/`_swift_release` above are identity,
        // by design, because the host owns object lifetime), so the guest's real `isUniquelyReferenced` cannot tell a
        // shared buffer from a private one: it reads the count word at buffer-4, which never moves, and answers
        // "unique" even for swiftCore's immutable `_EmptyArrayStorage`. Swift then mutates the shared buffer in place
        // instead of copying, and the array that owns it never sees the new element - observed as the keypad's label
        // array stuck at count 1 while two CalculatorKeypadLabels were constructed (r4=0x4400da38, [r4+0xc]=1, index
        // r5=1 -> `cmp r5,r0; bhs 0x9ad14` trap at app 0x9a27c). Answering "not unique" forces copy-on-write, which
        // is always the correct behaviour; it costs a copy, never correctness.
        cpu.r[0] = 0;
        if (std::getenv("LOADER_ARMV7_STUB_LOG")) std::printf("[armv7] %s -> false (copy on write)\n", name);
    } else if (!std::strcmp(name, "__TF10ObjectiveC22_convertBoolToObjCBoolFSbVS_8ObjCBool") ||
               !std::strcmp(name, "__TF10ObjectiveC22_convertObjCBoolToBoolFS0_VSb")) {
        // Swift 1.x ObjectiveC overlay: a Bool and an ObjCBool are one word here, so the argument comes straight back.
    } else if (std::strstr(name, "ObjectiveC8SelectorC")) {
        // `Selector(stringLiteral:)` / `Selector(_:)`. The argument is a Swift String, not a C string: a static literal
        // arrives as a tagged pointer into the image's __cstring (the String convention here, base|1, matching every
        // odd value this loader has had to decode), and a heap String as a two-word core {_baseAddress, _countAndFlags}.
        // The generic __TF catch-all below answered it with the argument unchanged, so the guest's selector argument was
        // 0x100f207d - one byte into "resetLocalData" - which the host runtime read as an object ("bad isa
        // 0x6c7070612e6d6f63" = the bytes of "com.appl"). A selector has to be a stable NUL-terminated C string.
        uint32_t text = cpu.r[0];
        uint32_t len = 0;
        bool sok = true;
        if (!(text & 1u) && text >= 0x1000u && text < 0x70000000u && !in_host_region(text)) {
            const uint32_t base = mem32(text, &sok), flags = sok ? mem32(text + 4, &sok) : 0u;
            if (sok && base >= 0x1000u && base < 0x70000000u && (flags & 0x00FFFFFFu) <= 0x10000u) {
                text = base;
                len = flags & 0x00FFFFFFu;
            }
        }
        text &= ~1u;
        const std::string wanted = len ? guest_bytes(text, len) : guest_cstr(text, 96);
        cpu.r[0] = wanted.empty() ? 0u : intern_guest_selector(wanted);
        std::printf("[armv7] Selector(\"%s\") -> 0x%08x\n", wanted.c_str(), cpu.r[0]);
    } else if (!std::strncmp(name, "__TF", 4) && !std::strstr(name, "SS19_bridgeToObjectiveC") &&
               !std::strstr(name, "SS23_bridgeToObjectiveCImpl")) {
        // A Swift 1.x stdlib overlay entry point we do not model. Nearly all of them are single-argument value
        // conversions, so hand the first argument back rather than ending the run over one of them. The String <->
        // NSString bridges are excluded: this catch-all used to swallow them, which left the specialised branches
        // below unreachable and returned the String core itself where the app expected an object.
        std::printf("[armv7] swift overlay %s: returning its argument\n", name);
    } else
    if (!std::strcmp(name, "_time")) {
        const uint32_t now = static_cast<uint32_t>(std::time(nullptr));
        bool ok = true;
        if (cpu.r[0]) store32(cpu.r[0] & ~3u, now, &ok);
        cpu.r[0] = now;
    } else if (!std::strcmp(name, "_gettimeofday")) {
        bool ok = true;
        if (cpu.r[0]) {
            store32(cpu.r[0], static_cast<uint32_t>(std::time(nullptr)), &ok);
            store32(cpu.r[0] + 4, 0, &ok);
        }
        cpu.r[0] = 0;
    } else if (!std::strcmp(name, "__Block_copy") || !std::strcmp(name, "_Block_copy")) {
        cpu.r[0] = cpu.r[0];   // our blocks live for the whole run, so a "copy" can be the block itself
    } else if (!std::strcmp(name, "__Block_release") || !std::strcmp(name, "_Block_release")) {
        cpu.r[0] = 0;
    } else if (!std::strcmp(name, "__Block_object_assign") || !std::strcmp(name, "__Block_object_dispose")) {
        cpu.r[0] = 0;   // objects are never freed here, so capturing one needs no bookkeeping
    } else if (!std::strcmp(name, "_dispatch_once_f")) {
        // (predicate, context, function): run the initializer inline the first time, then mark the predicate.
        const uint32_t pred = cpu.r[0], ctx = cpu.r[1], fn = cpu.r[2];
        bool ok = true;
        if (pred && fn && mem32(pred, &ok) == 0) {
            store32(pred, 0xFFFFFFFFu, &ok);
            std::printf("[armv7] dispatch_once(0x%08x) -> running 0x%08x\n", pred, fn);
            call_guest_method(fn, ctx, 0, nullptr, 0);
        }
        cpu.r[0] = 0;
    } else if (!std::strcmp(name, "_getsectiondata") || !std::strcmp(name, "__getsectiondata")) {
        // dyld section lookup: (mach_header*, segment, section, size_t *size). A Swift image finds its protocol
        // conformance records through it (the runtime's _addImage callback scans __swift1_proto), so nil is the wrong
        // answer: with no section, the runtime registers no conformance for that image and every later lookup fails.
        const uint32_t mh = cpu.r[0];
        const std::string seg = guest_cstr(cpu.r[1], 32), sect = guest_cstr(cpu.r[2], 32);
        uint32_t saddr = 0, ssize = 0;
        for (const Image& im : g_loaded_images) {
            if (im.base_addr != mh) continue;
            for (const Section& sc : im.sections) {
                if (sc.name != sect || sc.seg != seg) continue;
                saddr = im.base_addr + (sc.addr - im.min_vm);
                ssize = sc.size;
                break;
            }
            break;
        }
        bool sok = true;
        if (cpu.r[3]) store32(cpu.r[3], ssize, &sok);
        cpu.r[0] = saddr;
        {
            static std::atomic<int> said{0};
            if (said.fetch_add(1) < 24)
                std::printf("[armv7] _getsectiondata(0x%08x, %s, %s) -> 0x%08x (0x%x bytes)%c", mh, seg.c_str(),
                            sect.c_str(), saddr, ssize, 10);
        }
    } else if (!std::strcmp(name, "__dyld_register_func_for_add_image")) {
        // dyld calls the function once per image already loaded, and again for each image loaded later; the Swift
        // runtime's _addImage hangs its per-image work off it (protocol conformance sections, type metadata, class
        // tables). Answering "nothing to do" left that list empty, so swift_conformsToProtocol had no image to search
        // and every bridge that asks whether a type conforms took its failure path.
        {
            const uint32_t fn = cpu.r[0];
            size_t handed = 0, refused = 0;
            if (fn) {
                for (const Image& im : g_loaded_images) {
                    const uint32_t slide = im.base_addr - im.min_vm;
                    if (g_live_call_count >= kMaxLiveCalls) { ++refused; continue; }
                    call_guest_method(fn, im.base_addr, slide, nullptr, 0);
                    ++handed;
                }
            }
            std::printf("[armv7] __dyld_register_func_for_add_image(0x%08x): handed %zu images to the callback (%zu refused)%c",
                        fn, handed, refused, 10);
        }
        cpu.r[0] = 0;
    } else if (!std::strcmp(name, "__ZNSt3__111__call_onceERVmPvPFvS2_E")) {
        // libc++'s call_once(flag, arg, fn). libswiftCore's lazy caches go through it, so the initializer has to run
        // for the cache and the metadata it builds to exist. Darwin marks a finished once-flag with all ones.
        // A Darwin once-flag has three states, not two: 0 = untried, _ONCE_IN_PROGRESS while the initializer runs,
        // ~0 only after it finished. Marking the flag done *before* the call made a re-entrant instantiation (a
        // generic metadata cache whose initializer itself lazily builds another cache entry) see "done" and skip its
        // own initializer, leaving that entry's metadata unbuilt - the run_emu_18.log watch put the app's trampoline
        // inside MetadataCache<GenericCacheEntry>::addMetadataEntry (pc=20197b88) for exactly this path.
        static constexpr uint32_t kOnceInProgress = 0xFFFFFFFEu, kOnceDone = 0xFFFFFFFFu;
        const uint32_t flag = cpu.r[0], arg = cpu.r[1], fn = cpu.r[2];
        bool ok = true;
        if (flag && fn) {
            const uint32_t state = mem32(flag, &ok);
            if (state == 0) {
                store32(flag, kOnceInProgress, &ok);
                call_guest_method(fn, arg, 0, nullptr, 0);
                store32(flag, kOnceDone, &ok);
            }
        }
        cpu.r[0] = 0;
    } else if (!std::strcmp(name, "_pthread_once")) {
        // Darwin's pthread_once_t carries a signature word; the guest is single-threaded, so a visited set is the whole
        // implementation. libswiftCore hands its lazy caches to this and then dereferences what the initializer built,
        // so not running it leaves null metadata behind.
        // Same three-state protocol as __call_once: record the token as running before the initializer and as done
        // after it, so a nested pthread_once on the same token still runs its own initializer once.
        static std::unordered_set<uint32_t> running, done;
        const uint32_t token = cpu.r[0], fn = cpu.r[1];
        if (token && fn && running.insert(token).second) {
            std::printf("[armv7] pthread_once(0x%08x) -> running 0x%08x\n", token, fn);
            call_guest_method(fn, 0, 0, nullptr, 0);
            running.erase(token);
            done.insert(token);
        }
        cpu.r[0] = 0;
    } else if (!std::strcmp(name, "_pthread_mutex_init") || !std::strcmp(name, "_pthread_mutex_lock") ||
               !std::strcmp(name, "_pthread_mutex_unlock") || !std::strcmp(name, "_pthread_mutex_trylock") ||
               !std::strcmp(name, "_pthread_mutex_destroy") || !std::strcmp(name, "_pthread_mutexattr_init") ||
               !std::strcmp(name, "_pthread_mutexattr_destroy") || !std::strcmp(name, "_pthread_mutexattr_settype") ||
               !std::strcmp(name, "_pthread_mutexattr_setprotocol") || !std::strcmp(name, "_pthread_cond_init") ||
               !std::strcmp(name, "_pthread_cond_wait") || !std::strcmp(name, "_pthread_cond_timedwait") ||
               !std::strcmp(name, "_pthread_cond_signal") || !std::strcmp(name, "_pthread_cond_broadcast") ||
               !std::strcmp(name, "_pthread_cond_destroy") || !std::strcmp(name, "_pthread_rwlock_init") ||
               !std::strcmp(name, "_pthread_rwlock_rdlock") || !std::strcmp(name, "_pthread_rwlock_wrlock") ||
               !std::strcmp(name, "_pthread_rwlock_unlock") || !std::strcmp(name, "_pthread_rwlock_destroy")) {
        // A single-threaded guest: the lock and condition operations have nothing to protect, and the Darwin storage
        // (a signature word followed by zeros) is never read by a bionic lock here. Answer success without touching
        // it, exactly as the registered Darwin shims do for the 64-bit loader.
        cpu.r[0] = 0;
    } else if (!std::strcmp(name, "_pthread_self")) {
        cpu.r[0] = 1;   // any non-null, stable token is a thread handle for this guest
    } else if (!std::strcmp(name, "_pthread_main_np")) {
        cpu.r[0] = 1;
    } else if (!std::strcmp(name, "_pthread_getspecific")) {
        cpu.r[0] = 0;
    } else if (!std::strcmp(name, "_pthread_setspecific")) {
        cpu.r[0] = 0;
    } else if (!std::strcmp(name, "_pthread_key_create")) {
        static uint32_t next_key = 1;
        if (cpu.r[0]) {
            bool ok = true;
            store32(cpu.r[0], next_key++, &ok);
        }
        cpu.r[0] = 0;
    } else if (!std::strcmp(name, "_swift_once")) {
        // (token, function, context): the runtime's own version parks the initializer on dispatch_once, which never runs
        // here. Run it inline the first time and mark the token, exactly as the main loop's handler does.
        bool ok = true;
        const uint32_t token = cpu.r[0], fn = cpu.r[1], ctx = cpu.r[2];
        if (std::getenv("LOADER_ARMV7_CALL_TRACE"))
            std::printf("[swift_once] token=0x%08x fn=0x%08x ctx=0x%08x caller_lr=0x%08x\n", token, fn, ctx, cpu.r[14]);
        if (token && mem32(token, &ok) == 0) {
            store32(token, 1, &ok);
            std::printf("[armv7] _swift_once -> running initializer 0x%08x\n", fn);
            call_guest_method(fn, ctx, 0, nullptr, 0);
            if (std::getenv("LOADER_SWIFT_GLOBAL_TRACE")) {
                bool rok = true;
                std::printf("[swift-global] token=%#x fn=%#x value=%#x sel=%#x\n", token, fn,
                            mem32(0x10CA4Cu + 0xFFFC000u, &rok), mem32(0x10CC34u + 0xFFFC000u, &rok));
            }
        } else if (!ok) {
            // Same unreadable-token case as the main loop's handler: run the initializer anyway, once.
            static std::unordered_set<uint32_t> ran_unreadable;
            if (ran_unreadable.insert(fn).second) {
                std::printf("[armv7] _swift_once -> token %#x unreadable, running initializer %#x once\n", token, fn);
                call_guest_method(fn, ctx, 0, nullptr, 0);
            }
        }
        cpu.r[0] = 0;
    } else if (!std::strcmp(name, "_dispatch_once")) {
        // (predicate, block): run the block through the guest exactly once and mark the predicate, the same shape the
        // _swift_once handler above uses. The block takes no arguments and returns void.
        bool ok = true;
        const uint32_t predicate = cpu.r[0], block = cpu.r[1];
        const uint32_t seen = predicate ? mem32(predicate, &ok) : 0u;
        if (std::getenv("LOADER_ARMV7_STUB_LOG"))
            std::printf("[armv7] _dispatch_once(pred=0x%08x block=0x%08x seen=%u) lr=0x%08x\n", predicate, block, seen,
                        cpu.r[14]);
        if (predicate && ok && seen == 0) {
            store32(predicate, 1, &ok);
            call_guest_method(block, 0, 0, nullptr, 0);
        }
        cpu.r[0] = 0;
    } else if (!std::strcmp(name, "_swift_allocObject") || !std::strcmp(name, "_swift_allocObjectWithTask")) {
        // (metadata, size, alignMask, flags): a fresh object whose isa is the type metadata, out of the guest arena.
        const uint32_t meta = cpu.r[0];
        // A heap metadata is a class libswiftCore instantiated at run time; register it before its first instance
        // exists, so the object is never an unknown class to the host side.
        register_dynamic_swift_class(meta);
        const uint32_t size = cpu.r[1] ? cpu.r[1] : 64u;
        const uint32_t need = (size + 15u) & ~15u;
        if (g_heap_used + need <= kHeapSize) {
            const uint32_t base = g_heap_base + g_heap_used;
            g_heap_used += need;
            bool ok = true;
            for (uint32_t i = 0; i < need; i += 4) store32(base + i, 0, &ok);
            store32(base, meta, &ok);   // isa: the metadata is the type object
            // Swift sizes an array buffer from the allocator: `_swift_allocObject(bytes)` is followed by
            // `malloc_size(block)` and the capacity is `(size - 20) / stride`. Leaving the block out of the size table
            // made malloc_size answer 0, so `malloc_size - 20` went negative, the buffer grow path took its failure
            // branch and every append to a fresh array computed a negative trailing count (the `_memmove(len=
            // 0xfffffffc)` at the app's vmaddr 0xaec44, which is why only one keypad cell was ever built).
            // malloc_size answers the *requested* size, not the 16-byte padded arena block: Swift's array storage
            // derives its capacity as (malloc_size - header) / stride, so recording `need` made a storage report
            // a capacity up to 15 bytes larger than the caller reserved.
            g_malloc_sizes[base] = size;
            std::printf("[armv7] _swift_allocObject(meta=0x%08x, size=%u) -> 0x%08x\n", meta, size, base);
            cpu.r[0] = base;
        } else {
            std::printf("[armv7] _swift_allocObject: guest heap exhausted\n");
            cpu.r[0] = 0;
        }
    } else if (!std::strcmp(name, "_swift_malloc_size") || !std::strcmp(name, "_malloc_size")) {
        // Swift derives a storage's capacity as (malloc_size(block) - header) / stride. An object this loader handed
        // out answers the size it was asked for; an unknown pointer answers 0 instead of an invented block size.
        const uint32_t obj = cpu.r[0];
        const auto ms = g_malloc_sizes.find(obj);
        cpu.r[0] = ms == g_malloc_sizes.end() ? 0u : ms->second;
        std::printf("[armv7] _swift_malloc_size(0x%08x) -> %u\n", obj, cpu.r[0]);
    } else if (!std::strcmp(name, "_swift_bufferAllocate")) {
        // (bufferMetadata, size, align): Swift's HeapObject-based buffer factory. On a device it is swift_allocObject
        // plus `refCount = 1`, and the storage the caller writes starts after the two-word HeapObject header (isa,
        // refCount). Left unanswered, the call ran the bundled runtime's own copy, whose slow allocator answers 0 here,
        // and the caller's `guard buffer != nil` took its fatal tail: the app at vmaddr +0x8ed38 does `mov r5, r0` /
        // `cmp r5, #0` / `beq +0x8ed4c` -> `b +0x8ee7c` (the shared fatal epilogue that releases r8/r6/r11 and traps,
        // r11 having been set to this call's 0 result at +0x8eaac).
        const uint32_t meta = cpu.r[0];
        register_dynamic_swift_class(meta);
        const uint32_t size = cpu.r[1] ? cpu.r[1] : 32u;
        const uint32_t need = (size + 15u) & ~15u;
        if (g_heap_used + need <= kHeapSize) {
            const uint32_t base = g_heap_base + g_heap_used;
            g_heap_used += need;
            bool ok = true;
            for (uint32_t i = 0; i < need; i += 4) store32(base + i, 0, &ok);
            store32(base, meta, &ok);      // isa: the buffer metadata the caller asked for
            store32(base + 4, 1, &ok);     // refCount: a freshly created buffer is owned once
            g_malloc_sizes[base] = size;   // buffers ask malloc_size for their capacity, as arrays do
            std::printf("[armv7] _swift_bufferAllocate(meta=0x%08x, size=%u) -> 0x%08x\n", meta, size, base);
            cpu.r[0] = base;
        } else {
            std::printf("[armv7] _swift_bufferAllocate: guest heap exhausted\n");
            cpu.r[0] = 0;
        }
    } else if (!std::strcmp(name, "_swift_getGenericMetadata1") || !std::strcmp(name, "_swift_getGenericMetadata") ||
               !std::strcmp(name, "_swift_getGenericMetadata2") || !std::strcmp(name, "_swift_getGenericMetadata3")) {
        // `_swift_getGenericMetadata*` is no longer answered here. A type descriptor handed back in place of instantiated
        // metadata stays a unique pointer, but it carries no value witness table, no metadata cache and none of the
        // conditional conformances the caller dispatches through - which is why `Dictionary._bridgeToObjectiveC()`
        // answered nil and its caller asserted. The bundled libswiftCore.dylib is itself a guest image, so leaving the
        // import unhandled is what makes the guest run its own, correct, instantiation.
    } else if (!std::strcmp(name, "_swift_unknownWeakInit") || !std::strcmp(name, "_swift_unknownWeakAssign") ||
               !std::strcmp(name, "_swift_unknownWeakCopyInit") || !std::strcmp(name, "_swift_unknownWeakCopyAssign") ||
               !std::strcmp(name, "_swift_unknownWeakTakeInit") || !std::strcmp(name, "_swift_unknownWeakTakeAssign")) {
        // A weak slot is one aligned word in this model (nothing is ever freed, so a strong pointer in it stays valid).
        // Init/Assign take the object in r1; the Copy/Take forms take another weak slot there. The result is the
        // `WeakReference`, which is the slot address itself (r0) - not the object. Answering the object, or leaving the
        // four Copy/Take entries to the bundled runtime, was what put a native side-table pointer with bit 0 set into
        // the guest's `unowned` slots (an AppDelegate at 0x5001c200 read back as 0x5001c201 and then passed to
        // -addObserver:selector:name:object: as `self`).
        const bool copies_slot = std::strstr(name, "Copy") || std::strstr(name, "Take");
        bool ok = true;
        const uint32_t value = copies_slot ? (cpu.r[1] ? mem32(cpu.r[1], &ok) : 0u) : cpu.r[1];
        if (cpu.r[0]) store32(cpu.r[0], ok ? value : 0u, &ok);
        if (std::getenv("LOADER_ARMV7_STUB_LOG"))
            std::printf("[armv7] %s(slot=0x%08x, %s=0x%08x) -> slot\n", name, cpu.r[0],
                        copies_slot ? "source slot" : "object", cpu.r[1]);
    } else if (!std::strcmp(name, "_swift_unknownWeakLoadStrong")) {
        bool ok = true;
        const uint32_t v = cpu.r[0] ? mem32(cpu.r[0], &ok) : 0;
        cpu.r[0] = ok ? v : 0;
    } else if (!std::strcmp(name, "_swift_unknownWeakDestroy")) {
        bool ok = true;
        if (cpu.r[0]) store32(cpu.r[0], 0, &ok);
        cpu.r[0] = 0;
    } else if (!std::strcmp(name, "_srandom") || !std::strcmp(name, "_srand48")) {
        std::srand(static_cast<unsigned>(cpu.r[0]));
        cpu.r[0] = 0;
    } else if (!std::strcmp(name, "_drand48")) {
        // A double result travels in r0:r1; keep it deterministic so a seeded run behaves the same every time.
        const double v = static_cast<double>(std::rand() % 1000) / 1000.0;
        uint64_t bits;
        std::memcpy(&bits, &v, 8);
        cpu.r[0] = static_cast<uint32_t>(bits);
        cpu.r[1] = static_cast<uint32_t>(bits >> 32);
    } else if (!std::strcmp(name, "_random")) {
        cpu.r[0] = static_cast<uint32_t>(std::rand());
    } else if (!std::strcmp(name, "_arc4random")) {
        cpu.r[0] = static_cast<uint32_t>(std::rand());
    } else if (!std::strcmp(name, "_arc4random_uniform")) {
        const uint32_t bound = cpu.r[0];
        cpu.r[0] = bound ? static_cast<uint32_t>(std::rand()) % bound : 0;
    } else if (!std::strcmp(name, "__ZdlPv") || !std::strcmp(name, "__ZdaPv")) {   // operator delete / delete[]
        guest_free_block(cpu.r[0]);
        cpu.r[0] = 0;
    } else if (!std::strcmp(name, "__Znwm") || !std::strcmp(name, "__Znam") || !std::strcmp(name, "__Znwj") ||
               !std::strcmp(name, "__Znaj")) {
        // C++ `operator new`/`new[]`: libc++'s generic allocator is what libswiftCore's metadata cache allocates
        // through. A null return makes the guest store into address 0 and then call through the null it read back, so
        // this path has to be a real allocator that recycles, not a bump pointer.
        cpu.r[0] = guest_alloc(cpu.r[0]);
    } else if (!std::strcmp(name, "_malloc")) {
        cpu.r[0] = guest_alloc(cpu.r[0]);
    } else if (!std::strcmp(name, "_calloc")) {   // (count, size)
        cpu.r[0] = guest_alloc(cpu.r[0] * cpu.r[1]);
    } else if (!std::strcmp(name, "_malloc_size")) {
        auto it = g_malloc_sizes.find(cpu.r[0]);
        cpu.r[0] = it == g_malloc_sizes.end() ? 0u : it->second;   // zero means "not one of ours"
    } else if (!std::strcmp(name, "_malloc_good_size")) {
        cpu.r[0] = (cpu.r[0] + 7u) & ~7u;
    } else if (!std::strcmp(name, "_free")) {
        guest_free_block(cpu.r[0]);
        cpu.r[0] = 0;
    } else if (!std::strcmp(name, "_CPCopySharedResourcesPreferencesDomainForDomain")) {
        cpu.r[0] = host_string_object("com.apple.foundation");   // a non-NULL domain, so callers do not treat it as missing
    } else if (!std::strcmp(name, "_CFPreferencesCopyAppValue") || !std::strcmp(name, "_CFPreferencesCopyValue")) {
        cpu.r[0] = 0;
    } else if (!std::strcmp(name, "_CFPreferencesSynchronize") || !std::strcmp(name, "_CFPreferencesAppSynchronize")) {
        cpu.r[0] = 1;   // nothing is ever written to a preferences file, but the call has to report success
    } else if (!std::strcmp(name, "_CFPreferencesSetAppValue") || !std::strcmp(name, "_CFPreferencesSetValue")) {
        cpu.r[0] = 0;
    } else if (!std::strcmp(name, "_CFStringCreateCopy") || !std::strcmp(name, "_CFRetain") ||
               !std::strcmp(name, "_CFStringRetain")) {
        // CFStrings are host objects here and never die, so a copy can be the original and retention is a no-op.
        cpu.r[0] = !std::strcmp(name, "_CFStringCreateCopy") ? cpu.r[1] : cpu.r[0];
    } else if (!std::strcmp(name, "_CFRelease") || !std::strcmp(name, "_CFStringRelease")) {
        cpu.r[0] = 0;
    } else if (!std::strcmp(name, "_CFStringGetCStringPtr")) {
        cpu.r[0] = 0;   // no direct pointer into the host object; callers must fall back to _CFStringGetCString
    } else if (!std::strcmp(name, "_CFStringGetCharacters")) {
        const char* text = reinterpret_cast<const char*>(static_cast<uintptr_t>(
            armv7bridge::host_send(cpu.r[0], reinterpret_cast<uint64_t>("UTF8String"), nullptr, 0)));
        const uint32_t loc = cpu.r[1], len = cpu.r[2], buf = cpu.r[3];
        bool ok = text != nullptr;
        const size_t total = text ? std::strlen(text) : 0;
        if (ok && (loc > total || len > total - loc)) ok = false;
        if (ok && buf)
            for (uint32_t i = 0; i < len; ++i)
                store16(buf + i * 2, static_cast<uint16_t>(static_cast<unsigned char>(text[loc + i])), &ok);
    } else if (!std::strcmp(name, "_CFStringGetCharactersPtr")) {
        cpu.r[0] = 0;   // same story as the C-string pointer: no stable in-object pointer for guest code
    } else if (!std::strcmp(name, "_CFStringGetMaximumSizeForEncoding")) {
        cpu.r[0] = cpu.r[0] * 4u + 4u;
    } else if (!std::strcmp(name, "_CFStringCreateMutableCopy")) {
        cpu.r[0] = static_cast<uint32_t>(
            armv7bridge::host_send(cpu.r[2], reinterpret_cast<uint64_t>("mutableCopy"), nullptr, 0));
    } else if (!std::strcmp(name, "_CFStringGetLength")) {
        {
            // The Swift 2 String(cocoaString:) bridge reads an NSString through CoreFoundation. A length of 0 here is
            // how a dictionary literal ends up with two equal keys (the trap that aborts a keypad label's setup), so
            // name the object each answer is for.
            static std::atomic<int> shown{0};
            if (std::getenv("LOADER_CF_STRING_LOG") && shown.fetch_add(1) < 40) {
                const uint32_t obj = cpu.r[0];
                const uint32_t len = static_cast<uint32_t>(
                    armv7bridge::host_send(obj, reinterpret_cast<uint64_t>("length"), nullptr, 0));
                const uint32_t utf8 = static_cast<uint32_t>(
                    armv7bridge::host_send(obj, reinterpret_cast<uint64_t>("UTF8String"), nullptr, 0));
                std::printf("[cf-str] CFStringGetLength(0x%08x utf8=0x%08x) = %u\n", obj, utf8, len);
            }
        }
        cpu.r[0] = static_cast<uint32_t>(armv7bridge::host_send(cpu.r[0], reinterpret_cast<uint64_t>("length"), nullptr, 0));
    } else if (!std::strcmp(name, "_CFStringCreateWithCString")) {
        const char* text = reinterpret_cast<const char*>(static_cast<uintptr_t>(cpu.r[1]));
        cpu.r[0] = text ? host_string_object(text) : 0;
    } else if (!std::strcmp(name, "_CFStringGetCString")) {
        const char* text = reinterpret_cast<const char*>(static_cast<uintptr_t>(
            armv7bridge::host_send(cpu.r[0], reinterpret_cast<uint64_t>("UTF8String"), nullptr, 0)));
        const uint32_t buf = cpu.r[1], size = cpu.r[2];
        bool ok = true, fits = text != nullptr;
        const size_t len = text ? std::strlen(text) : 0;
        if (fits && buf && (size == 0 || len + 1 > size)) fits = false;
        if (fits && buf) {
            for (size_t i = 0; i <= len; ++i) store8(buf + static_cast<uint32_t>(i), static_cast<uint8_t>(text[i]), &ok);
        }
        cpu.r[0] = (fits && ok) ? 1u : 0u;
    } else if (!std::strcmp(name, "__ZNSt3__16__sortIRNS_6__lessImmEEPmEEvT0_S5_T_")) {
        // std::__sort<std::__less<unsigned long>&, unsigned long*> from libswiftCore: (comp, first, last) with 32-bit
        // elements, so an insertion sort over the guest array is the exact behaviour the caller expects.
        const uint32_t begin = cpu.r[1], end = cpu.r[2];
        if (end > begin && end - begin <= 0x100000u) {
            const uint32_t count = (end - begin) / 4;
            for (uint32_t i = 1; i < count; ++i) {
                bool ok = true;
                const uint32_t key = mem32(begin + i * 4, &ok);
                if (!ok) break;
                uint32_t j = i;
                while (j > 0) {
                    const uint32_t prev = mem32(begin + (j - 1) * 4, &ok);
                    if (!ok || prev <= key) break;   // std::less<unsigned long>
                    store32(begin + j * 4, prev, &ok);
                    if (!ok) break;
                    --j;
                }
                store32(begin + j * 4, key, &ok);
            }
        }
        cpu.r[0] = 0;
    } else if (std::strstr(name, "SS19_bridgeToObjectiveC") || std::strstr(name, "SS23_bridgeToObjectiveCImpl")) {
        // A Swift 2 String travels as (bytes, count) in r0/r1, so the same witness table entry is also the one the
        // runtime calls to come back from an NSString. Distinguish on the *count*, not on where the payload points:
        // an NSString argument leaves a stack or heap pointer in r1 (0x700fff28 at CalculatorController's
        // soundsPreferencesDomain call), while a String carries a byte count there. The old address-range test read a
        // host NSString as a String and handed the app a garbage String in its root-view-controller slot.
        const uint32_t arg = cpu.r[0];
        // A String reaches this entry as a pointer to its two-word core {_baseAddress, _countAndFlags}, which is the
        // job `String._bridgeToObjectiveC()` has: produce an NSString. The count lives in the low bits of the second
        // word, which is what distinguishes it from an object (whose second word is an ivar or a reference count).
        bool core_ok = true;
        const uint32_t core0 = (arg >= 0x1000u && arg < 0x70000000u) ? mem32(arg, &core_ok) : 0u;
        core_ok = true;
        const uint32_t core1 = core0 ? mem32(arg + 4, &core_ok) : 0u;
        const bool string_value = core0 >= 0x1000u && core0 < 0x70000000u && core1 <= 0x01000000u && !in_host_region(arg);
        if (std::getenv("LOADER_ARMV7_CALL_TRACE"))
            std::printf("[bridge] %s r0=0x%08x r1=0x%08x r2=0x%08x r3=0x%08x r7=0x%08x sp=0x%08x lr=0x%08x dir=%s\n",
                        name, cpu.r[0], cpu.r[1], cpu.r[2], cpu.r[3], cpu.r[7], cpu.r[13], cpu.r[14],
                        string_value ? "object->string" : "string->object");
        if (string_value) {
            // String -> NSString. The old fallback handed the app its own String core back where it expected an
            // object; the root-view-controller slot of CalculatorController is written from here.
            uint32_t n = core1 & 0x00FFFFFFu;
            if (n > 0x10000u) n = 0x10000u;
            std::string text = guest_cstr(core0, n + 1);
            if (text.size() > n) text.resize(n);
            const uint32_t obj = make_guest_string(text);
            if (std::getenv("LOADER_ARMV7_CALL_TRACE"))
                std::printf("[bridge] String->NSString core=0x%08x base=0x%08x flags=0x%08x \"%s\" -> 0x%08x\n", arg, core0,
                            core1, text.c_str(), obj);
            cpu.r[0] = obj;
        } else if (armv7bridge::host_send) {
            std::string text;
            const char* utf8 = reinterpret_cast<const char*>(static_cast<uintptr_t>(
                armv7bridge::host_send(arg, reinterpret_cast<uint64_t>("UTF8String"), nullptr, 0)));
            if (utf8) text = utf8;
            const uint32_t base = make_guest_string(text);
            cpu.r[0] = base ? base + 16 : 0;
            cpu.r[1] = static_cast<uint32_t>(text.size());
            if (cpu.r[2] >= 0x40000000u && cpu.r[2] < 0x70000000u) {
                bool ok = true;
                store32(cpu.r[2], cpu.r[0], &ok);
                store32(cpu.r[2] + 4, cpu.r[1], &ok);
            }
            if (cpu.r[7] >= 0x70000000u) {   // the caller keeps its "bridge succeeded" byte this low in the frame
                bool ok = true;
                store8(cpu.r[7] - 0x1c, 0, &ok);
                if (std::getenv("LOADER_ARMV7_CALL_TRACE"))
                    std::printf("[bridge] wrote success byte at 0x%08x, frame words now: %08x %08x %08x %08x %08x %08x\n",
                                cpu.r[7] - 0x1c, mem32(cpu.r[7] - 0x20, &ok), mem32(cpu.r[7] - 0x1c, &ok),
                                mem32(cpu.r[7] - 0x18, &ok), mem32(cpu.r[7] - 0x14, &ok), mem32(cpu.r[7] - 0x10, &ok),
                                mem32(cpu.r[7] - 0x0c, &ok));
            }
        } else {
            cpu.r[0] = guest_string_to_host(cpu.r[0], cpu.r[1]);
        }
    } else if (std::strstr(name, "__ZNSt3__15mutex")) {
        // libswiftCore's own mutex wrappers: the interpreter runs one guest thread, so nothing can ever contend.
        cpu.r[0] = std::strstr(name, "try_lock") ? 1u : 0u;
    } else if (std::strstr(name, "_swift_convertStringToNSString")) {
        // Foundation's String -> NSString bridge, which the app calls directly: the String arrives as (bytes, count).
        cpu.r[0] = guest_string_to_host(cpu.r[0], cpu.r[1]);
    } else if (std::strstr(name, "FSiFT_CSo8NSNumber") || std::strstr(name, "FSbFT_CSo8NSNumber")) {
        cpu.r[0] = guest_number_to_host(cpu.r[0], std::strstr(name, "FSbFT_") != nullptr);
    } else if (!std::strcmp(name, "_objc_readClassPair")) {
        cpu.r[0] = cpu.r[0];   // the guest recorded the class itself; report the pair as already published
    } else if (!std::strcmp(name, "_objc_registerClassPair") || !std::strcmp(name, "_class_addMethod") ||
               !std::strcmp(name, "_class_addProtocol")) {
        cpu.r[0] = 1;          // there is no guest-side ObjC runtime to mutate
    } else if (!std::strcmp(name, "_class_getSuperclass")) {
        bool ok = true;
        cpu.r[0] = in_host_region(cpu.r[0]) ? 0u : mem32(cpu.r[0] + 4, &ok);
    } else if (!std::strcmp(name, "_object_getClass")) {
        bool ok = true;
        cpu.r[0] = in_host_region(cpu.r[0]) ? cpu.r[0] : mem32(cpu.r[0], &ok);
    } else if (!std::strcmp(name, "_objc_initWeak") || !std::strcmp(name, "_objc_storeWeak")) {
        // `location` is a guest slot holding a raw 32-bit reference; our objects never die, so plain stores suffice.
        bool ok = true;
        if (cpu.r[0]) store32(cpu.r[0], cpu.r[1], &ok);
        cpu.r[0] = ok && !std::strcmp(name, "_objc_storeWeak") ? cpu.r[1] : cpu.r[0];
    } else if (!std::strcmp(name, "_objc_loadWeak") || !std::strcmp(name, "_objc_loadWeakRetained")) {
        bool ok = true;
        cpu.r[0] = cpu.r[0] ? mem32(cpu.r[0], &ok) : 0u;
    } else if (!std::strcmp(name, "_objc_copyWeak")) {
        bool ok = true;
        if (cpu.r[0]) store32(cpu.r[0], cpu.r[1] ? mem32(cpu.r[1], &ok) : 0u, &ok);
        cpu.r[0] = 0;
    } else if (!std::strcmp(name, "_objc_moveWeak")) {
        bool ok = true;
        const uint32_t value = cpu.r[1] ? mem32(cpu.r[1], &ok) : 0u;
        if (cpu.r[0]) store32(cpu.r[0], value, &ok);
        if (cpu.r[1]) store32(cpu.r[1], 0, &ok);
        cpu.r[0] = 0;
    } else if (!std::strcmp(name, "_objc_destroyWeak")) {
        bool ok = true;
        if (cpu.r[0]) store32(cpu.r[0], 0, &ok);
        cpu.r[0] = 0;
    } else if (!std::strcmp(name, "_objc_setProperty") || !std::strcmp(name, "_objc_setProperty_atomic") ||
               !std::strcmp(name, "_objc_setProperty_nonatomic") ||
               !std::strcmp(name, "_objc_setProperty_atomic_copy") ||
               !std::strcmp(name, "_objc_setProperty_nonatomic_copy")) {
        // objc_setProperty(self, _cmd, newValue, offset): the out-of-line setter the compiler emits for a synthesized
        // property. Nothing answered this family, so every guest setter that used it aborted its call and left the
        // property unset - run_emu_05.log:1378 `stopped (_objc_setProperty_nonatomic_copy) ... sel=
        // setSoundPreferenceChangeHandler:`. Ownership in this runtime is identity (nothing is ever freed, and the
        // values here are immutable Swift objects), so the reference the caller passed is the value the getter must
        // answer, including for the `copy` forms.
        bool ok = true;
        const uint32_t self = cpu.r[0], value = cpu.r[2], offset = cpu.r[3];
        if (self) store32(self + offset, value, &ok);
        cpu.r[0] = 0;
    } else if (!std::strcmp(name, "_objc_getProperty")) {
        // objc_getProperty(self, _cmd, offset, atomic)
        bool ok = true;
        cpu.r[0] = cpu.r[0] ? mem32(cpu.r[0] + cpu.r[2], &ok) : 0u;
    } else if (!std::strcmp(name, "_sysconf")) {
        cpu.r[0] = 4096;   // only _SC_PAGESIZE is asked for, and a 4 KiB guest page keeps the allocators aligned
    } else if (!std::strcmp(name, "_mmap")) {
        uint32_t size = cpu.r[1];
        if (!size || size == 0xFFFFFFFFu) size = 0x10000;
        size = (size + 4095u) & ~4095u;
        cpu.r[0] = guest_bump_alloc(size);
    } else if (!std::strcmp(name, "_munmap") || !std::strcmp(name, "_mprotect") ||
               !std::strcmp(name, "_madvise")) {
        cpu.r[0] = 0;
    } else if (!std::strcmp(name, "___cxa_guard_acquire")) {
        bool ok = true;
        const uint8_t state = mem8(cpu.r[0], &ok);
        if (ok && !state) store8(cpu.r[0], 1, &ok);
        cpu.r[0] = (ok && !state) ? 1u : 0u;   // one thread runs the initializer, the rest wait here
    } else if (!std::strcmp(name, "___cxa_guard_release") || !std::strcmp(name, "___cxa_guard_abort")) {
        bool ok = true;
        store8(cpu.r[0], 1, &ok);
        cpu.r[0] = 0;
    } else if (!std::strcmp(name, "_strlen")) {
        cpu.r[0] = static_cast<uint32_t>(guest_cstr(cpu.r[0]).size());
    } else if (!std::strcmp(name, "_strcmp")) {
        cpu.r[0] = static_cast<uint32_t>(std::strcmp(guest_cstr(cpu.r[0]).c_str(), guest_cstr(cpu.r[1]).c_str()));
    } else if (!std::strcmp(name, "_strncmp")) {
        cpu.r[0] = static_cast<uint32_t>(std::strncmp(guest_cstr(cpu.r[0]).c_str(),
                                                     guest_cstr(cpu.r[1]).c_str(), cpu.r[2]));
    } else if (!std::strcmp(name, "_memcmp")) {
        const std::string a = guest_bytes(cpu.r[0], cpu.r[2]), b = guest_bytes(cpu.r[1], cpu.r[2]);
        const uint32_t memcmp_result = static_cast<uint32_t>(a == b ? 0 : (a < b ? -1 : 1));
        // A dictionary probe compares a stored key with the key being looked up: a zero length here makes every probe
        // compare equal, which is indistinguishable from "the keys are the same" unless the operands are shown.
        if (std::getenv("LOADER_ARMV7_CALL_TRACE") && cpu.r[2] <= 64u) {
            static int shown = 0;
            if (shown++ < 80)
                std::printf("[memcmp] lr=0x%08x a=0x%08x b=0x%08x len=%u \"%s\" vs \"%s\" -> %d\n", cpu.r[14], cpu.r[0],
                            cpu.r[1], cpu.r[2], a.c_str(), b.c_str(), static_cast<int>(memcmp_result));
        }
        cpu.r[0] = memcmp_result;
    } else if (!std::strcmp(name, "_strcpy")) {
        const std::string s = guest_cstr(cpu.r[1]);
        bool ok = true;
        for (size_t i = 0; i <= s.size(); ++i) store8(cpu.r[0] + static_cast<uint32_t>(i), static_cast<uint8_t>(s[i]), &ok);
    } else if (!std::strcmp(name, "_memcpy") || !std::strcmp(name, "_memmove")) {
        bool ok = true;
        // A copy that crosses into an unmapped page is answered byte by byte: mem8 reports the failed byte through its
        // ok flag, so the guest sees zeros there instead of the loader faulting. Skipping whole copies whose range
        // spans two mapped regions (the guest image and the heap are separate) dropped legitimate 16-byte CGRect
        // copies and zeroed the window frame.
        // A length near 4 GB is a guest sign-extension artifact (vmaddr 0xaec38 computes `len = count << 2` from a
        // count of -1), and running it byte by byte hangs the run for the whole timeout: bound it and say so once.
        uint32_t n = cpu.r[2];
        if (n > (1u << 20)) {
            static int said = 0;
            if (said++ < 8) {
                std::printf("[memmove] dst=0x%08x src=0x%08x len=%u (0x%08x) lr=0x%08x\n", cpu.r[0], cpu.r[1], n, n,
                            cpu.r[14]);
                // The length came from the guest's own integer code (no VFP in that function), so print the whole
                // register set and stack window: the negative element count has to be traced to the value that made it.
                std::printf("[memmove] r0-r12=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x sp=%08x\n",
                            cpu.r[0], cpu.r[1], cpu.r[2], cpu.r[3], cpu.r[4], cpu.r[5], cpu.r[6], cpu.r[7],
                            cpu.r[8], cpu.r[9], cpu.r[10], cpu.r[11], cpu.r[12], cpu.r[13]);
                for (int w = 0; w < 8; ++w) {
                    const uint32_t a = cpu.r[13] + static_cast<uint32_t>(w * 16);
                    std::printf("[memmove] sp+%02x: %08x %08x %08x %08x\n", w * 16, mem32(a, &ok),
                                mem32(a + 4, &ok), mem32(a + 8, &ok), mem32(a + 12, &ok));
                }
                // r11 holds the array buffer whose header count feeds the length; dump its header so a wrong count can
                // be traced to the buffer itself (a stray write into the shared empty-array storage, or a bad rebase).
                std::printf("[memmove] buf=0x%08x hdr: %08x %08x %08x %08x %08x %08x\n", cpu.r[11],
                            mem32(cpu.r[11], &ok), mem32(cpu.r[11] + 4, &ok), mem32(cpu.r[11] + 8, &ok),
                            mem32(cpu.r[11] + 12, &ok), mem32(cpu.r[11] + 16, &ok), mem32(cpu.r[11] + 20, &ok));
            }
            n = 0;
        }
        for (uint32_t i = 0; i < n; ++i) store8(cpu.r[0] + i, mem8(cpu.r[1] + i, &ok), &ok);
    } else if (!std::strcmp(name, "_memset")) {
        bool ok = true;
        const uint32_t n = cpu.r[2] > (1u << 20) ? 0u : cpu.r[2];
        for (uint32_t i = 0; i < n; ++i) store8(cpu.r[0] + i, static_cast<uint8_t>(cpu.r[1]), &ok);
    } else if (!std::strcmp(name, "_strchr") || !std::strcmp(name, "_strrchr")) {
        const std::string s = guest_cstr(cpu.r[0]);
        const char ch = static_cast<char>(cpu.r[1]);
        const size_t at = !std::strcmp(name, "_strchr") ? s.find(ch) : s.rfind(ch);
        cpu.r[0] = at == std::string::npos ? 0u : cpu.r[0] + static_cast<uint32_t>(at);
    } else if (!std::strcmp(name, "_strstr")) {
        const std::string s = guest_cstr(cpu.r[0]), needle = guest_cstr(cpu.r[1]);
        const size_t at = s.find(needle);
        cpu.r[0] = at == std::string::npos ? 0u : cpu.r[0] + static_cast<uint32_t>(at);
    } else if (!std::strcmp(name, "_strdup")) {
        const std::string s = guest_cstr(cpu.r[0]);
        const uint32_t dst = guest_bump_alloc(static_cast<uint32_t>(s.size()) + 1u);
        bool ok = true;
        for (size_t i = 0; dst && i <= s.size(); ++i) store8(dst + static_cast<uint32_t>(i), static_cast<uint8_t>(s[i]), &ok);
        cpu.r[0] = dst;
    } else if (!std::strcmp(name, "_snprintf") || !std::strcmp(name, "_sprintf")) {
        const bool sized = std::strcmp(name, "_snprintf") == 0;   // snprintf takes the capacity in r1
        const std::string text = sized ? guest_format(cpu.r[2], cpu, 3) : guest_format(cpu.r[1], cpu, 2);
        uint32_t keep = static_cast<uint32_t>(text.size());
        if (sized && cpu.r[1] && keep > cpu.r[1] - 1) keep = cpu.r[1] - 1;
        bool ok = true;
        for (uint32_t i = 0; i < keep; ++i) store8(cpu.r[0] + i, static_cast<uint8_t>(text[i]), &ok);
        if (!sized || cpu.r[1]) store8(cpu.r[0] + keep, 0, &ok);
        cpu.r[0] = static_cast<uint32_t>(text.size());
    } else if (!std::strcmp(name, "_snprintf_l")) {
        const std::string text = guest_format(cpu.r[2], cpu, 4);
        uint32_t keep = static_cast<uint32_t>(text.size());
        if (cpu.r[1] && keep > cpu.r[1] - 1) keep = cpu.r[1] - 1;
        bool ok = true;
        for (uint32_t i = 0; i < keep; ++i) store8(cpu.r[0] + i, static_cast<uint8_t>(text[i]), &ok);
        if (cpu.r[1]) store8(cpu.r[0] + keep, 0, &ok);
        cpu.r[0] = static_cast<uint32_t>(text.size());
    } else if (!std::strcmp(name, "_atoi") || !std::strcmp(name, "_atol")) {
        cpu.r[0] = static_cast<uint32_t>(std::strtol(guest_cstr(cpu.r[0]).c_str(), nullptr, 10));
    } else if (!std::strcmp(name, "_sel_registerName") || !std::strcmp(name, "_sel_getUid")) {
        // The bundled ObjectiveC overlay interns a selector before sending it. Guest dispatch identifies a selector by
        // the text it points at, so a stable copy of the name is all a "canonical" selector has to be here; the same
        // name always answers with the same guest address, which is what the guest compares.
        const std::string wanted = guest_cstr(cpu.r[0], 96);
        auto it = g_guest_selectors.find(wanted);
        if (it != g_guest_selectors.end()) {
            cpu.r[0] = it->second;
        } else {
            cpu.r[0] = intern_guest_selector(wanted);
            if (std::getenv("LOADER_ARMV7_STUB_LOG"))
                std::printf("[armv7] %s(\"%s\") -> 0x%08x\n", name, wanted.c_str(), cpu.r[0]);
        }
    } else if (!std::strcmp(name, "_sel_getName")) {
        // Selectors are their own C strings here, so the name is the pointer it was handed.
    } else if (!std::strcmp(name, "_sel_isEqual")) {
        cpu.r[0] = guest_cstr(cpu.r[0], 96) == guest_cstr(cpu.r[1], 96) ? 1u : 0u;
    } else {
        return false;
    }
    return_to_caller(cpu);
    return true;
}

bool is_noop_retain(const char* name) {
    static const char* const kNames[] = {"_objc_retain", "_objc_release", "_objc_autorelease",
                                         "_objc_retainAutoreleasedReturnValue", "_objc_autoreleaseReturnValue",
                                         "_objc_unsafeClaimAutoreleasedReturnValue", "_objc_opt_self",
                                         "__objc_rootAutorelease", "_objc_rootAutorelease"};
    for (const char* n : kNames)
        if (!std::strcmp(name, n)) return true;
    return false;
}

// Guest class_t/metadata and the host class object that stands for it, in both directions. Only the guest's own
// metadata is a Swift metatype: a value of metatype type (or the metadata word of a protocol existential) is
// followed to its value witness table at metadata-4, which a host class object does not have.
std::unordered_map<uint32_t, uint32_t> g_host_of_guest;
std::unordered_map<uint32_t, uint32_t> g_guest_of_host;
std::unordered_map<uint32_t, bool> g_class_objects;   // host class objects the guest has ever been handed

uint32_t host_class_for_guest(uint32_t guest_cls) {
    auto it = g_host_of_guest.find(guest_cls);
    if (it != g_host_of_guest.end()) return it->second;
    // Swift instantiates generic classes at run time: their metadata is written by libswiftCore into the guest heap, so
    // it is not in any image's __objc_classlist and nothing registered it. The moment such a metadata pointer reaches
    // the bridge it has to become a registered class, or every instance of it is an object the host cannot name or
    // dispatch ("bad isa" on a 0x4000… metadata).
    if (!g_class_names.count(guest_cls)) register_dynamic_swift_class(guest_cls);
    auto ni = g_class_names.find(guest_cls);
    if (ni == g_class_names.end() || !armv7bridge::class_object) return 0;
    const uint32_t host = static_cast<uint32_t>(armv7bridge::class_object(ni->second.c_str()));
    if (host) {
        g_host_of_guest[guest_cls] = host;
        g_guest_of_host[host] = guest_cls;
        g_class_objects[host] = true;
    }
    return host;
}

std::string describe_guest_object(uint32_t addr) {
    bool ok = true;
    const uint32_t isa = mem32(addr, &ok);
    if (!ok || !isa) return std::string();
    auto cls = g_class_names.find(isa);
    if (cls != g_class_names.end()) return cls->second + " (guest class metadata as isa)";
    auto back = g_guest_of_host.find(isa);
    if (back != g_guest_of_host.end()) {
        auto g = g_class_names.find(back->second);
        return std::string("object of host class ") + (g != g_class_names.end() ? g->second : "?");
    }
    return std::string();
}

uint32_t guest_class_for_host(uint32_t host) {
    auto it = g_guest_of_host.find(host);
    if (it != g_guest_of_host.end()) return it->second;
    for (const auto& kv : g_class_names)
        if (host_class_for_guest(kv.first) == host) return kv.first;
    return 0;
}

// Resolves a guest class's superclass from guest memory at ask time. The file value of class_t.super is 0 for the
// Swift classes (no bind covers that slot); the guest's own Swift runtime writes the superclass in when it
// initializes the class metadata, so late in the launch this can name a real UIKit/Foundation class.
static std::string g_super_answer;
const char* guest_super_for(uint32_t cls) {
    if (!cls) return nullptr;
    bool ok = true;
    const uint32_t sup = mem32(cls + 4, &ok);
    if (!ok || !sup) return nullptr;
    if (auto it = g_class_names.find(sup); it != g_class_names.end()) {
        g_super_answer = it->second;
        return g_super_answer.c_str();
    }
    if (auto it = g_class_import_names.find(sup); it != g_class_import_names.end()) {
        g_super_answer = it->second;
        return g_super_answer.c_str();
    }
    if (const char* sn = stub_name(sup)) {
        const std::string s(sn);
        const size_t at = s.rfind("$_");
        g_super_answer = at == std::string::npos ? s : s.substr(at + 2);
        return g_super_answer.c_str();
    }
    return nullptr;
}

// An object pointer with bit 0 set is not an object, and a guest that hands one to a runtime entry reports it only
// much later (a garbage isa, an empty view). Say where the value came from and what the frame around it holds, so a
// misdecoded load can be told apart from a wrong answer to a runtime call.
void debug_odd_object(const char* what, const Cpu& c, uint32_t v) {
    if (!(v & 1u) || !std::getenv("LOADER_ARMV7_STUB_LOG")) return;
    static std::unordered_set<uint32_t> said;
    if (said.size() >= 16 || !said.insert(v).second) return;
    bool ok = true;
    std::printf("[odd] %s value=%08x even-word=%08x lr=%08x sp=%08x stack:", what, v, mem32(v - 1u, &ok), c.r[14],
                c.r[13]);
    for (int i = 0; i < 10; ++i) {
        const uint32_t w = mem32(c.r[13] + static_cast<uint32_t>(i) * 4u, &ok);
        std::printf(" %08x", ok ? w : 0u);
    }
    std::printf("\n");
}

// `_objc_msgSend_stret`: r0 is the return buffer, r1 the receiver, r2 the selector.
// A range-returning selector (NSRange is an integer aggregate, so armv7 returns it through sret) is answered by the
// value classifier; everything else keeps the geometry-oriented host path.
bool handle_stret(Cpu& cpu) {
    const std::string selector = guest_cstr(cpu.r[2], 96);
    std::printf("[armv7] objc_msgSend_stret(0x%08x, %s) -> 0x%08x\n", cpu.r[1], selector.c_str(), cpu.r[0]);
    if (armv7bridge::value_shape && armv7bridge::send_value && in_host_region(cpu.r[1])) {
        const char* sel = reinterpret_cast<const char*>(static_cast<uintptr_t>(cpu.r[2]));
        const int shape = armv7bridge::value_shape(sel);
        if (shape == 5) {   // NSRange: location, length
            bool aok = true;
            const uint32_t stack0 = mem32(cpu.r[13], &aok);
            const uint64_t args[6] = {0, 0, 0, 0, cpu.r[3], stack0};
            uint64_t words[2] = {0, 0};
            armv7bridge::send_value(cpu.r[1], cpu.r[2], shape, args, words, 2);
            bool ok = true;
            store32(cpu.r[0], static_cast<uint32_t>(words[0]), &ok);
            store32(cpu.r[0] + 4, static_cast<uint32_t>(words[1]), &ok);
            return_to_caller(cpu);
            return true;
        }
    }
    if (armv7bridge::host_send_stret) armv7bridge::host_send_stret(cpu.r[1], cpu.r[2], cpu.r[0]);
    return_to_caller(cpu);
    return true;
}

// Answers a guest -objc_msgSend/-objc_msgSendSuper2 from our own (small) object model; used both from the top-level
// instruction loop and from calls that entered the guest through call_guest_method().
bool handle_message_send(Cpu& cpu, bool super2) {
    if (super2) {
        // r0 points at a 32-bit objc_super {receiver, current_class}: the search starts at current_class's superclass.
        bool ok = true;
        const uint32_t receiver = mem32(cpu.r[0], &ok);
        const uint32_t current_class = ok ? mem32(cpu.r[0] + 4, &ok) : 0;
        const std::string selector = ok ? guest_cstr(cpu.r[1], 96) : std::string();
        const bool is_init = selector.rfind("init", 0) == 0;
        std::printf("[armv7] objc_msgSendSuper2(0x%08x : 0x%08x, %s)\n", receiver, current_class, selector.c_str());
        uint32_t result = is_init ? receiver : 0u;
        // Run the superclass implementation for real: a VC subclass's initialiser only becomes usable once
        // -[UIViewController initWithNibName:bundle:] has run.
        if (ok && receiver && !selector.empty() && armv7bridge::host_send_super && armv7bridge::class_object) {
            const uint32_t from = host_class_for_guest(current_class);
            if (from) {
                // The host interns the selector by pointer, so each call needs its own stable copy.
                static char sel_storage[8][128];
                static unsigned sel_next = 0;
                char* sel_copy = sel_storage[sel_next++ & 7u];
                std::snprintf(sel_copy, sizeof sel_storage[0], "%s", selector.c_str());
                const uint64_t args[2] = {cpu.r[2], cpu.r[3]};
                const bool rect_arg = selector == "initWithFrame:" || selector == "setFrame:" || selector == "setBounds:";
                // A CGRect reaches a guest `[super ...]` in one of two ways depending on how the caller's translation
                // unit classifies the aggregate: as a homogeneous float aggregate in s0-s3 (what a VFP caller does) or
                // as four integer words in r2/r3 with the remaining two on the stack (the base AAPCS split). This
                // bundle (Swift 1.2, armv7, iOS 8) uses the second form: `super.init(frame:)` for CalculatorWindow
                // arrives as s0-s3 = 0 with 320.0 and 568.0 sitting at sp and sp+4, which is how every one of its views
                // ended up 0x0. Pick whichever form carries a non-empty size.
                static auto as_float = [](uint32_t bits) {
                    float v;
                    std::memcpy(&v, &bits, 4);
                    return v;
                };
                bool sok = true;
                const uint32_t stack_w0 = mem32(cpu.r[13], &sok), stack_w1 = mem32(cpu.r[13] + 4, &sok);
                const uint32_t vfp_words[4] = {vfp_s(cpu, 0), vfp_s(cpu, 1), vfp_s(cpu, 2), vfp_s(cpu, 3)};
                const uint32_t aapcs_words[4] = {cpu.r[2], cpu.r[3], stack_w0, stack_w1};
                auto plausible = [&](const uint32_t* w) {
                    const float x = as_float(w[0]), y = as_float(w[1]), cw = as_float(w[2]), ch = as_float(w[3]);
                    (void)x; (void)y;
                    return std::isfinite(cw) && std::isfinite(ch) && (cw != 0.0f || ch != 0.0f);
                };
                // This bundle's `[super initWithFrame:]` always arrives in the integer form (r2/r3 plus the first two
                // stack words), so that form wins when it carries a size; the VFP form stays as a fallback for call
                // sites that really do pass the rect in s0-s3.
                const uint32_t* rect_words = plausible(aapcs_words) ? aapcs_words : vfp_words;
                if (rect_arg && std::getenv("LOADER_ARMV7_GEOM")) {
                    // Walk the guest stack for return addresses: this call's caller is what decides where the frame
                    // comes from, and without it the register dump alone cannot say.
                    std::printf("[geom-hi] s16-s23=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x s24-s31=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x\n",
                                vfp_s(cpu, 16), vfp_s(cpu, 17), vfp_s(cpu, 18), vfp_s(cpu, 19), vfp_s(cpu, 20),
                                vfp_s(cpu, 21), vfp_s(cpu, 22), vfp_s(cpu, 23), vfp_s(cpu, 24), vfp_s(cpu, 25),
                                vfp_s(cpu, 26), vfp_s(cpu, 27), vfp_s(cpu, 28), vfp_s(cpu, 29), vfp_s(cpu, 30),
                                vfp_s(cpu, 31));
                    std::printf("[geom-bt] lr=%08x:", cpu.r[14]);
                    for (int i = 0; i < 40; ++i) {
                        const uint32_t w = mem32(cpu.r[13] + static_cast<uint32_t>(i * 4), &sok);
                        if (w >= 0x10000000u && w < 0x10200000u) std::printf(" %08x", w);
                    }
                    std::printf("\n");
                    std::printf("[geom] super %s lr=%08x s0-s3=%08x,%08x,%08x,%08x s4-s9=%08x,%08x,%08x,%08x,%08x,%08x "
                                "r0-r7=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x sp0-7=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x\n",
                                selector.c_str(), cpu.r[14], vfp_s(cpu, 0), vfp_s(cpu, 1), vfp_s(cpu, 2), vfp_s(cpu, 3),
                                vfp_s(cpu, 4), vfp_s(cpu, 5), vfp_s(cpu, 6), vfp_s(cpu, 7), vfp_s(cpu, 8), vfp_s(cpu, 9),
                                cpu.r[0], cpu.r[1], cpu.r[2], cpu.r[3], cpu.r[4], cpu.r[5], cpu.r[6], cpu.r[7],
                                mem32(cpu.r[13], &sok), mem32(cpu.r[13] + 4, &sok), mem32(cpu.r[13] + 8, &sok),
                                mem32(cpu.r[13] + 12, &sok), mem32(cpu.r[13] + 16, &sok), mem32(cpu.r[13] + 20, &sok),
                                mem32(cpu.r[13] + 24, &sok), mem32(cpu.r[13] + 28, &sok));
                }
                const uint64_t r =
                    rect_arg && armv7bridge::host_send_super_rect
                        ? armv7bridge::host_send_super_rect(from, receiver, reinterpret_cast<uint64_t>(sel_copy),
                                                            rect_words[0], rect_words[1], rect_words[2],
                                                            rect_words[3])
                        : armv7bridge::host_send_super(from, receiver, reinterpret_cast<uint64_t>(sel_copy), args, 2);
                const uint32_t answered = static_cast<uint32_t>(r);
                // A superclass without this method answers nil; an initialiser still hands its instance back.
                if (answered || is_init) result = is_init && answered ? answered : receiver;
                std::printf("[armv7]   -> 0x%08x\n", result);
            }
        }
        debug_odd_object("super-result", cpu, result);
        cpu.r[0] = result;
        return_to_caller(cpu);
        return true;
    }
    uint32_t receiver = cpu.r[0];
    // A handle that arrives with a stale low tag bit names the same object: ask the runtime to strip it before any class
    // or metadata lookup, and do the same for the two argument registers, so a tagged reference never reaches the host
    // as an odd pointer.
    {
        const uint32_t raw = receiver;
        receiver = app::normalize_object_handle(receiver);
        if (receiver != raw) {
            static int shown = 0;
            if (shown++ < 8) std::printf("[handle] receiver 0x%08x -> 0x%08x (stale tag) lr=0x%08x\n", raw, receiver, cpu.r[14]);
            cpu.r[0] = receiver;
        }
        for (int i = 2; i <= 3; ++i) {
            const uint32_t a = cpu.r[i], fixed = app::normalize_object_handle(a);
            if (fixed == a) continue;
            static int shown_args = 0;
            if (shown_args++ < 8) std::printf("[handle] argument r%d 0x%08x -> 0x%08x (stale tag) lr=0x%08x\n", i, a, fixed, cpu.r[14]);
            cpu.r[i] = fixed;
        }
    }
    debug_odd_object("msgSend", cpu, receiver);
    debug_odd_object("msgSend-arg1", cpu, cpu.r[2]);
    debug_odd_object("msgSend-arg2", cpu, cpu.r[3]);
    if (is_stub_address(receiver)) {
        const uint32_t cls = stub_class_object(receiver);
        if (cls) {
            receiver = cls;
            g_class_objects[cls] = true;
        }
    } else if (!in_host_region(receiver)) {
        // Swift metadata and class_t pointers from the image stand for the host class registered under that name.
        const uint32_t cls = host_class_for_guest(receiver);
        if (!cls) {
            const uint32_t shifted = host_class_for_guest(receiver - 2);   // Swift metadata is class_t + 2
            if (shifted) receiver = shifted;
        } else {
            receiver = cls;
        }
    }
    const std::string selector = guest_cstr(cpu.r[1], 96);
    g_pending_sel_storage = selector;
    g_pending_call = g_pending_sel_storage.c_str();
    g_pending_recv = receiver;
    g_pending_host = 0;
    const bool guest_string = is_guest_string(receiver);
    std::printf("[armv7] objc_msgSend(0x%08x%s, %s) lr=%08x cls=%s\n", receiver, guest_string ? ", string" : "",
                selector.c_str(), cpu.r[14], describe_guest_object(receiver).c_str());
    // For hashed keys, show the bytes the object actually holds at hash time: a bridged Swift string carries its payload
    // inline or behind a pointer, and the empty-vs-populated question is settled only by the bytes.
    if (selector == "hash") {
        const std::string raw = guest_bytes(receiver, 64);
        char hex[3 * 64 + 1];
        size_t hn = 0;
        for (size_t i = 0; i < raw.size() && hn + 3 < sizeof hex; ++i)
            hn += std::snprintf(hex + hn, sizeof hex - hn, "%02x", static_cast<unsigned char>(raw[i]));
        hex[hn] = 0;
        std::printf("[armv7] hash-self 0x%08x dump=%s\n", receiver, hex);
    }
    // LOADER_TRACE_RECV=<hex>: name the caller of every message sent to one receiver. Construction shows up as a run of
    // sends to the same address, so this is what shows which path produced an instance whose own initialiser never ran
    // (an object built through the host's alloc/init chain instead of the guest subclass's).
    if (const char* recv_env = std::getenv("LOADER_TRACE_RECV")) {
        if (static_cast<uint32_t>(std::strtoul(recv_env, nullptr, 16)) == receiver)
            std::printf("[recv-trace] sel=%s self=0x%08x lr=0x%08x pc=0x%08x sp=0x%08x\n", selector.c_str(), receiver,
                        cpu.r[14], cpu.r[15], cpu.r[13]);
    }
    // An odd receiver word is either the tag the object router is meant to resolve or a handle that was never minted.
    // Print both readings so the log states what marshalling saw and what it could resolve it to.
    if (cpu.r[0] & 1u) {
        static std::atomic<int> shown{0};
        if (shown.fetch_add(1) < 20)
            std::printf("[marsh] sel=%s raw r0=0x%08x r2=0x%08x r3=0x%08x normalized r0=0x%08x\n", selector.c_str(),
                        cpu.r[0], cpu.r[2], cpu.r[3], app::normalize_object_handle(cpu.r[0]));
    }
    if (selector.empty())
        std::printf("[armv7]   bogus selector ptr=0x%08x lr=0x%08x r2=0x%08x r3=0x%08x\n", cpu.r[1], cpu.r[14], cpu.r[2],
                    cpu.r[3]);
    // Object references travel in r2/r3. Our low arena only ever hands out 16-byte aligned blocks, so an argument that is
    // inside that arena but only 4-byte (or 2-byte) aligned is not an object the host can dereference. Name the guest
    // instruction that produced it instead of letting the bad pointer surface later as a "bad isa" dereference.
    for (int argi = 2; argi <= 3; ++argi) {
        const uint32_t a = cpu.r[argi];
        if (!a || (a & 3) == 0 || !in_host_region(a)) continue;
        static int shown = 0;
        if (shown++ < 12)
            std::printf("[msg] misaligned object argument r%d=0x%08x to %s from lr=0x%08x (last %08x insn 0x%08x)\n", argi,
                        a, selector.c_str(), cpu.r[14], g_last_pc, g_last_word);
    }
    if (std::getenv("LOADER_TRACE_OBJ")) {
        bool ok = true;
        const uint32_t raw = cpu.r[0];
        const uint32_t isa = mem32(raw, &ok);
        std::printf("[obj] recv=0x%08x isa=0x%08x host=%d cls=0x%08x sel=%s\n", raw, ok ? isa : 0u,
                    in_host_region(raw) ? 1 : 0, ok ? host_class_for_guest(isa) : 0u, selector.c_str());
    }
    uint32_t result = 0;
    if (guest_string) {
        bool ok = true;
        const uint32_t length = mem32(receiver + 8, &ok);
        const uint32_t bytes = receiver + 16;
        if (selector == "UTF8String" || selector == "cString") result = bytes;
        else if (selector == "length" || selector == "count") result = length;
        else if (selector == "description" || selector == "self" || selector == "class") result = receiver;
        else if (selector == "hash") result = length * 31;
        else if (selector == "isEqualToString:") result = guest_cstr(bytes) == guest_cstr(cpu.r[2]) ? 1 : 0;
    } else if (selector == "class" || selector == "self") {
        // `class` has to answer the guest's own metadata, not our host class object: the result is stored in values
        // (metatypes, protocol existentials) that dereference metadata-4 to find the value witness table.
        if (selector == "self") {
            result = receiver;
        } else if (g_class_objects.count(receiver) && cpu.r[14] >= 0x20000000u && cpu.r[14] < 0x20130000u) {
            // libswiftCore walking a superclass chain to its root and asking `-class` there: a class object answers
            // with itself. Answering it with the guest metadata made its Swift 2 class-object search retry forever with
            // identical registers (the `_swift_getObjCClassMetadata` -> `[SwiftObject class]` spin), which is what kept
            // CalculatorController's initialiser from ever returning and left setRootViewController: holding a metatype.
            result = receiver;
        } else {
            const uint32_t guest = guest_class_for_host(receiver);
            if (guest) {
                result = guest;
            } else if (g_class_objects.count(receiver)) {
                result = receiver;   // a host class object without a guest counterpart stands for itself
            } else {
                bool ok = true;
                const uint32_t isa = mem32(receiver, &ok);
                result = ok && isa ? isa : receiver;
            }
        }
    } else if (selector == "isKindOfClass:" || selector == "respondsToSelector:" || selector == "conformsToProtocol:") {
        result = 1;
    } else if ((selector == "initWithFrame:" || selector == "setFrame:" || selector == "setBounds:") &&
               armv7bridge::host_send_rect && in_host_region(receiver)) {
        // A CGRect argument reaches a host method two ways in this bundle: as a homogeneous float aggregate in s0-s3,
        // or as four integer words in r2/r3 with the last two on the stack (Swift 1.2 decides per call site). Take the
        // integer form when it carries a real size and fall back to the VFP form, which is what the app's own keypad
        // and view initialisers use: their `[self initWithFrame:]` calls arrive as r2/r3/sp[0]/sp[1] carrying
        // 1.5,1.5,78.5,112.5 (a keypad key) with s0-s3 left over from an earlier call.
        bool gok = true;
        const uint32_t stack0 = mem32(cpu.r[13], &gok), stack1 = mem32(cpu.r[13] + 4, &gok);
        const uint32_t core_words[4] = {cpu.r[2], cpu.r[3], stack0, stack1};
        auto as_f = [](uint32_t bits) {
            float v = 0.0f;
            std::memcpy(&v, &bits, 4);
            return v;
        };
        const bool core_ok = std::isfinite(as_f(core_words[2])) && std::isfinite(as_f(core_words[3])) &&
                             (core_words[2] || core_words[3]);
        uint32_t rw[4] = {vfp_s(cpu, 0), vfp_s(cpu, 1), vfp_s(cpu, 2), vfp_s(cpu, 3)};
        const char* src_name = "vfp";
        if (core_ok) {
            for (int i = 0; i < 4; ++i) rw[i] = core_words[i];
            src_name = "core";
        }
        if (std::getenv("LOADER_ARMV7_GEOM"))
            std::printf("[geom-rect] %s on 0x%08x src=%s w=%g,%g,%g,%g (s0-s3=%08x,%08x,%08x,%08x core=%08x,%08x,%08x,%08x) lr=%08x\n",
                        selector.c_str(), receiver, src_name, as_f(rw[0]), as_f(rw[1]), as_f(rw[2]), as_f(rw[3]),
                        vfp_s(cpu, 0), vfp_s(cpu, 1), vfp_s(cpu, 2), vfp_s(cpu, 3), core_words[0], core_words[1],
                        core_words[2], core_words[3], cpu.r[14]);
        result = static_cast<uint32_t>(armv7bridge::host_send_rect(receiver, cpu.r[1], rw[0], rw[1], rw[2], rw[3]));
    } else if (armv7bridge::value_shape && armv7bridge::send_value && in_host_region(receiver) &&
               armv7bridge::value_shape(reinterpret_cast<const char*>(static_cast<uintptr_t>(cpu.r[1]))) != 0) {
        // A composite or float return: armv7 puts CGRect/CGPoint/CGSize/CGAffineTransform in s0-sN (homogeneous float
        // aggregates) and a float getter in s0, none of which a 64-bit host call can hand back. The classifier names
        // the shape and the host fills words the register file takes here.
        const char* sel = reinterpret_cast<const char*>(static_cast<uintptr_t>(cpu.r[1]));
        const int shape = armv7bridge::value_shape(sel);
        // s0-s3 first (CGPoint/CGSize/CGRect arguments), then the integer argument registers.
        const uint64_t args[6] = {vfp_s(cpu, 0), vfp_s(cpu, 1), vfp_s(cpu, 2), vfp_s(cpu, 3), cpu.r[2], cpu.r[3]};
        uint64_t words[8] = {0, 0, 0, 0, 0, 0, 0, 0};
        const int n = armv7bridge::send_value(receiver, cpu.r[1], shape, args, words, 8);
        int floats = 0;
        if (shape == 1) floats = 4;          // CGRect
        else if (shape == 2 || shape == 3) floats = 2;   // CGPoint / CGSize
        else if (shape == 4) floats = 6;     // CGAffineTransform
        else if (shape == 6) floats = 1;     // float
        for (int i = 0; i < floats && i < n; ++i) vfp_set_s(cpu, i, static_cast<uint32_t>(words[i]));
        // Shapes 7 (initWithSize:) and 9 (initWithFrame:textContainer: and its private sibling) are initialisers: the
        // receiver *is* the return value. Dropping words[0] for shape 9 made those init methods answer nil, and the
        // guest's "if (!view) trap" killed the UITextView build (app va 0x7524 / 0x7980).
        const bool returns_receiver = (shape == 7 || shape == 9);
        // A single-precision getter's value is also mirrored into r0: this app's Swift accessors read the result with
        // `mov r5, r0` and store that word (`UIScreen.mainScreen().scale` at va 0xc64b0), so answering only s0 left every
        // keypad metric at zero.
        result = (returns_receiver || shape == 6) && n >= 1 ? static_cast<uint32_t>(words[0]) : 0;
        if (std::getenv("LOADER_ARMV7_GEOM")) {
            auto as_f = [](uint64_t w) {
                const uint32_t bits = static_cast<uint32_t>(w);
                float f;
                std::memcpy(&f, &bits, 4);
                return f;
            };
            std::printf("[geom] 0x%08x %s shape=%d -> %g %g %g %g\n", receiver, sel, shape, as_f(words[0]),
                        as_f(words[1]), as_f(words[2]), as_f(words[3]));
        }
    } else if (!std::strcmp(selector.c_str(), "addObserver:selector:name:object:") ||
               !std::strcmp(selector.c_str(), "addObserverForName:object:queue:usingBlock:") ||
               !std::strcmp(selector.c_str(), "postNotificationName:object:") ||
               !std::strcmp(selector.c_str(), "postNotificationName:object:userInfo:") ||
               !std::strcmp(selector.c_str(), "removeObserver:name:object:")) {
        // NSNotificationCenter. `host_send` carries two argument words, while -addObserver:selector:name:object: takes
        // four, so forwarding it handed UIKit uninitialised registers: the app crashed inside -[NSNotificationCenter
        // addObserver:selector:name:object:] with the notification name read as an object (x0 = 0x100f207d, a tagged
        // Swift string literal). Nothing here ever delivers a notification, so the registration is recorded and
        // answered nil.
        std::printf("[armv7] %s on 0x%08x (notifications are not delivered)\n", selector.c_str(), receiver);
        result = 0;
    } else if (armv7bridge::host_send && in_host_region(receiver)) {
        // Not something we model here: hand it to the host UIKit runtime, which also dispatches back into guest code
        // for selectors that belong to these classes' own methods.
        const uint64_t args[2] = {cpu.r[2], cpu.r[3]};
        // A guest-visible handle that boxes a host object resolves back to that object before the host sees it, so the
        // host's own methods run on the instance the host knows rather than on the proxy.
        const uint64_t target = app::host_object_is_proxy(receiver)
                                    ? static_cast<uint64_t>(app::host_object_pointer(receiver))
                                    : static_cast<uint64_t>(receiver);
        uint64_t full = 0;
        bool answered = false;
        if (armv7bridge::scalar_reply && !selector.empty())
            answered = armv7bridge::scalar_reply(target, selector.c_str(), &full) != 0;
        if (!answered) full = armv7bridge::host_send(target, cpu.r[1], args, 2);
        // A host object can live above 4 GB, which a 32-bit guest register cannot name. Hand it over as a low-arena
        // handle instead of the low half of its address: the guest then holds something real (and translates back on
        // every later message or argument), where a sliced pointer used to be read as an object, metadata or vtable.
        const uint32_t boxed = app::host_object_handle(static_cast<uintptr_t>(full));
        {
            static std::atomic<int> dbg{0};
            if (selector == "editedMask" && dbg.fetch_add(1) < 8)
                std::printf("[mask] recv=0x%08x full=0x%llx boxed=0x%08x\n", receiver,
                            static_cast<unsigned long long>(full), boxed);
        }
        if (full > 0xFFFFFFFFull) {
            static std::atomic<int> noted{0};
            if (noted.fetch_add(1) < 8)
                std::printf("[armv7] host 0x%llx for %s on 0x%08x handed over as handle 0x%08x\n",
                            static_cast<unsigned long long>(full), selector.c_str(), receiver, boxed);
        }
        result = boxed;
    }
    if (std::getenv("LOADER_ARMV7_CALL_TRACE") && selector.rfind("init", 0) == 0)
        std::printf("[armv7]   %s on 0x%08x -> 0x%08x (in host region=%d, lr=0x%08x)\n", selector.c_str(), receiver,
                    result, in_host_region(receiver) ? 1 : 0, cpu.r[14]);
    // A Swift initialiser stores whatever an object-returning call hands it, so a property still nil at the first
    // force-unwrap is a call this bridge answered nil: the trap only shows the unwrap, never the empty answer. Name
    // the class, the selector and the sender of every nil object reply (LOADER_TRACE_NIL=1).
    if (result == 0 && std::getenv("LOADER_TRACE_NIL")) {
        static std::atomic<int> shown{0};
        if (shown.fetch_add(1) < 500) {
            std::printf("[nil-reply] %s on 0x%08x cls=%s lr=0x%08x depth=%zu\n", selector.c_str(), receiver,
                        describe_guest_object(receiver).c_str(), cpu.r[14], g_guest_calls.size());
        }
    }
    debug_odd_object("msgSend-result", cpu, result);
    cpu.r[0] = result;
    return_to_caller(cpu);
    return true;
}

std::string guest_cstr(uint32_t addr, size_t max);

// _TtC10Calculator11AppDelegate -> Calculator.AppDelegate
std::string swift_class_name(const std::string& mangled) {
    if (mangled.compare(0, 4, "_TtC") != 0) return mangled;
    size_t i = 4;
    auto read_len = [&](size_t* out) {
        size_t n = 0, digits = 0;
        while (i < mangled.size() && mangled[i] >= '0' && mangled[i] <= '9') { n = n * 10 + (mangled[i] - '0'); ++i; ++digits; }
        *out = n;
        return digits > 0;
    };
    size_t mod_len = 0, cls_len = 0;
    if (!read_len(&mod_len) || i + mod_len > mangled.size()) return mangled;
    const std::string module = mangled.substr(i, mod_len);
    i += mod_len;
    if (!read_len(&cls_len) || i + cls_len > mangled.size()) return mangled;
    return module + "." + mangled.substr(i, cls_len);
}

// A 32-bit method list is { entsize, count, entries[] } with 12-byte entries { SEL name, char* types, IMP imp }.
// Relative lists (entize flag bit 31) are an arm64 refinement, handled for completeness.
static void read_method_list(uint32_t list, std::vector<const char*>& sels, std::vector<uint64_t>& imps) {
    if (!list) return;
    bool ok = true;
    const uint32_t entsize = mem32(list, &ok);
    const uint32_t count = mem32(list + 4, &ok);
    if (!ok || !count || count > 1024) return;
    const bool relative = (entsize & 0x80000000u) != 0;
    for (uint32_t m = 0; m < count; ++m) {
        const uint32_t e = list + 8 + m * 12;
        uint32_t selp = 0, imp = 0;
        if (relative) {
            const uint32_t selref = e + static_cast<uint32_t>(static_cast<int32_t>(mem32(e, &ok)));
            selp = mem32(selref, &ok);
            imp = e + 8 + static_cast<uint32_t>(static_cast<int32_t>(mem32(e + 8, &ok)));
        } else {
            selp = mem32(e, &ok);
            imp = mem32(e + 8, &ok);
        }
        if (!ok || !selp || !imp) continue;
        const std::string sel = guest_cstr(selp, 96);
        if (sel.empty()) continue;
        sels.push_back(strdup(sel.c_str()));
        imps.push_back(imp);
    }
}

// One guest class queued for registration with the host runtime.
struct ClassRec {
    std::string objc_name, super_name;
    uint32_t cls = 0, size = 8;
    std::vector<const char*> sels, csels;    // instance methods, metaclass (class) methods
    std::vector<uint64_t> imps, cimps;
};

// Registers the image's own Objective-C classes (32-bit class_t, class_ro_t and method lists) by name.
// Registers a Swift class whose metadata lives in the guest heap (libswiftCore instantiates generic classes at run
// time and writes the record itself). Same reading rules as scan_classes: the name is the rodata name field at
// data+16, a Swift-only class takes its mangled name from the nominal type descriptor at +0x2c, and the instance size
// comes from the metadata's own field (+0x1c) when it is larger than the rodata size. The metadata block is used where
// it lies - it is never copied and no header is written over it, so the Swift vtable at +0x30/+0x34 stays intact.
std::unordered_set<uint32_t> g_dynamic_swift_classes;

bool register_dynamic_swift_class(uint32_t meta) {
    if (!armv7bridge::register_class) return false;
    if (meta < 0x40000000u || meta >= 0x60000000u) return false;   // only guest-heap metadata
    if (g_class_names.count(meta)) return true;
    if (!g_dynamic_swift_classes.insert(meta).second) return false;   // already tried once
    bool ok = true;
    const uint32_t data = mem32(meta + 16, &ok);
    if (!ok || !data || data < 0x1000) return false;
    const uint32_t ro = data & ~3u;
    const uint32_t namep = mem32(ro + 16, &ok);
    std::string name = ok && namep ? guest_cstr(namep, 128) : std::string();
    if ((data & 1u) != 0) {
        bool dok = true;
        const uint32_t desc = mem32(meta + 0x2c, &dok);
        const uint32_t desc_name = dok && desc ? mem32(desc + 4, &dok) : 0;
        if (dok && desc_name) {
            const std::string mangled = "_Tt" + guest_cstr(desc_name, 128);
            bool plausible = mangled.size() > 6 && mangled[3] == 'C';
            for (size_t i = 4; plausible && i < mangled.size(); ++i) {
                const char ch = mangled[i];
                plausible = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') ||
                            ch == '_' || ch == '$';
            }
            if (plausible) name = mangled;
        }
    }
    if (name.empty()) return false;
    const std::string objc_name = swift_class_name(name);
    std::string super_name = "NSObject";
    const uint32_t sup = mem32(meta + 4, &ok);
    if (sup) {
        if (auto si = g_class_names.find(sup); si != g_class_names.end()) super_name = si->second;
        else if (auto ci = g_class_import_names.find(sup); ci != g_class_import_names.end()) super_name = ci->second;
        else if (const char* sn = stub_name(sup)) {
            const std::string s(sn);
            const size_t at = s.rfind("$_");
            super_name = at == std::string::npos ? "NSObject" : s.substr(at + 2);
        }
    }
    uint32_t size = mem32(ro + 8, &ok);
    const uint32_t meta_size = mem32(meta + 0x1c, &ok);
    if (ok && (data & 1u) != 0 && meta_size > size) size = meta_size;
    if (size < 8 || size > 8192) size = 8;
    std::vector<const char*> sels, csels;
    std::vector<uint64_t> imps, cimps;
    read_method_list(mem32(ro + 20, &ok), sels, imps);
    if (const uint32_t mc = mem32(meta, &ok); ok && mc) {
        if (const uint32_t mro = mem32(mc + 16, &ok) & ~3u; ok && mro) read_method_list(mem32(mro + 20, &ok), csels, cimps);
    }
    g_classes.emplace(objc_name, meta);
    g_class_names.emplace(meta, objc_name);
    armv7bridge::register_class(objc_name.c_str(), super_name.c_str(), size, meta,
                                sels.empty() ? nullptr : sels.data(), imps.empty() ? nullptr : imps.data(),
                                static_cast<int>(sels.size()));
    if (!csels.empty() && armv7bridge::register_class_meta)
        armv7bridge::register_class_meta(objc_name.c_str(), csels.data(), cimps.data(), static_cast<int>(csels.size()));
    const uint32_t class_size = mem32(meta + 0x24, &ok);
    std::printf("[armv7] dynamic swift class %s at 0x%08x registered (classSize 0x%x, size 0x%x, super %s, %zu methods)\n",
                objc_name.c_str(), meta, ok ? class_size : 0u, size, super_name.c_str(), sels.size());
    return true;
}

void scan_classes(const Image& img) {
    const Section* list = nullptr;
    for (const Section& s : img.sections)
        if (s.name == "__objc_classlist") { list = &s; break; }
    if (!list || !list->size) return;
    std::vector<ClassRec> recs;
    std::unordered_map<uint32_t, size_t> by_guest_cls;
    unsigned swift_meta_total = 0, swift_meta_mapped = 0, swift_meta_zero = 0, shown_meta = 0;
    const uint32_t base = img.base_addr + (list->addr - img.min_vm);
    for (uint32_t i = 0; i + 4 <= list->size; i += 4) {
        bool ok = true;
        const uint32_t cls = mem32(base + i, &ok);
        if (!ok || !cls) continue;                       // already rebased to a host address
        const uint32_t data = mem32(cls + 16, &ok);      // class_t { isa, super, cache, vtable, data }
        if (!ok) continue;
        if (const char* dbg = std::getenv("LOADER_ARMV7_CLASSES"); dbg && *dbg)
            std::printf("[clslist] %u cls=0x%08x isa=0x%08x sup=0x%08x data=0x%08x\n", i / 4, cls,
                        mem32(cls, &ok), mem32(cls + 4, &ok), data);
        // Low bits are flags. This rodata is not a class_ro_t: the word order is { start, ?, size, 0, name, methods,
        // protocols, ivars, weakLayout, properties }. Reading the name/methods one word further (class_ro_t offsets)
        // silently gave private Swift classes a garbage name and no method list at all, so their `init` resolved to
        // NSObject's and left every stored property uninitialised.
        const uint32_t ro = data & ~3u;
        const uint32_t namep = mem32(ro + 16, &ok);
        if (!ok || !namep) continue;
        std::string name = guest_cstr(namep, 128);
        if (name.empty()) continue;
        // A Swift class that is not exposed to Objective-C has no ObjC name: the rodata name field points at a
        // length-prefixed Swift string, which reads back as a single odd byte. Every such class would then share that
        // name, so take the mangled name from the class's nominal type descriptor instead ("C10Mod4Name" -> _TtC...).
        if ((data & 1u) != 0) {
            bool dok = true;
            const uint32_t desc = mem32(cls + 0x2c, &dok);
            const uint32_t desc_name = dok && desc ? mem32(desc + 4, &dok) : 0;
            if (dok && desc_name) {
                const std::string mangled = "_Tt" + guest_cstr(desc_name, 128);
                bool plausible = mangled.size() > 6 && mangled[3] == 'C';
                for (size_t i = 4; plausible && i < mangled.size(); ++i) {
                    const char ch = mangled[i];
                    plausible = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') ||
                                ch == '_' || ch == '$';
                }
                if (plausible) name = mangled;
            }
        }
        g_classes.emplace(name, cls);
        // Host UIKit looks classes up by their Objective-C name; a Swift class is _TtC<mod><cls>, name "Mod.Cls".
        std::string objc_name = swift_class_name(name);
        g_class_names.emplace(cls, objc_name);
        g_classes.emplace(objc_name, cls);
        objcrt::register_placeholder(objc_name, cls);
        if (objc_name != name) objcrt::register_placeholder(name, cls);

        if (!armv7bridge::register_class) continue;
        // superclass: a guest class, a foreign class import, or the root.
        std::string super_name = "NSObject";
        const uint32_t sup = mem32(cls + 4, &ok);
        if (sup) {
            auto si = g_class_names.find(sup);
            if (si != g_class_names.end()) super_name = si->second;
            else if (auto ci = g_class_import_names.find(sup); ci != g_class_import_names.end()) super_name = ci->second;
            else if (const char* sn = stub_name(sup)) {
                const std::string s(sn);
                const size_t at = s.rfind("$_");
                super_name = at == std::string::npos ? "NSObject" : s.substr(at + 2);
            }
        }
        if (const char* dbg = std::getenv("LOADER_ARMV7_CLASSES"); dbg && *dbg) {
            const uint32_t d = mem32(cls + 0x2c, &ok);
            std::printf("[cls] %s cls=0x%08x sup=0x%08x (%s) desc=0x%08x w=%08x %08x %08x %08x %08x %08x\n",
                        objc_name.c_str(), cls, sup, super_name.c_str(), d, d ? mem32(d, &ok) : 0u,
                        d ? mem32(d + 4, &ok) : 0u, d ? mem32(d + 8, &ok) : 0u, d ? mem32(d + 12, &ok) : 0u,
                        d ? mem32(d + 16, &ok) : 0u, d ? mem32(d + 20, &ok) : 0u);
        }
        // A Swift-only class has no method list at all, but it still needs a host class object: Swift allocates its
        // instances through `alloc`, and every instance has to come back with its own metadata as the isa.
        ClassRec rec;
        rec.objc_name = objc_name;
        rec.super_name = super_name;
        rec.cls = cls;
        read_method_list(mem32(ro + 20, &ok), rec.sels, rec.imps);
        // class methods live on the metaclass: class_t.isa is the metaclass_t, whose data carries the meta method list.
        if (const uint32_t meta = mem32(cls, &ok); ok && meta) {
            if (const uint32_t meta_ro = mem32(meta + 16, &ok) & ~3u; ok && meta_ro)
                read_method_list(mem32(meta_ro + 20, &ok), rec.csels, rec.cimps);
        }
        // Swift class metadata carries the instance size its own field offsets were derived from; the rodata size can
        // be smaller, and an object shorter than the metadata would put the last stored property past its end.
        const uint32_t ro_size = mem32(ro + 8, &ok);     // class_ro_t: flags, start, size, reserved, layout, name
        const uint32_t meta_size = mem32(cls + 0x1c, &ok);
        const uint32_t inst_size = (data & 1u) != 0 && meta_size > ro_size ? meta_size : ro_size;
        // A guest instance has to fit in the shared low arena; a wild size means the metadata was misread.
        if (ok && (inst_size < 8 || inst_size > 8192))
            std::printf("[armv7] class %s reports instance size 0x%x\n", objc_name.c_str(), inst_size);
        rec.size = ok && inst_size >= 8 && inst_size <= 8192 ? inst_size : 8;
        // Swift metadata completeness, measured on the image's own block. ClassMetadata places the vtable right after
        // `ivarDestroyer` at +0x30, so slot 0 lives at +0x34; `classSize` (+0x24) is where the record says it ends.
        // A block that is shorter than classSize, or whose first slot reads 0 while it declares a vtable, is a
        // `ldr r2, [metadata, #0x34]; blx r2` that will branch into the null page. Report it here, by class name, rather
        // than letting it surface as an unexplained jump to 0. Nothing is rewritten: the record belongs to the image and
        // is mapped from it verbatim (only the generic path allocates a copy), so a zero slot here is real data.
        if ((data & 1u) != 0) {
            const uint32_t class_size = ok ? mem32(cls + 0x24, &ok) : 0u;
            ++swift_meta_total;
            if (ok && class_size >= 0x38 && in_regions(cls, class_size)) {
                ++swift_meta_mapped;
                uint32_t slots = (class_size - 0x34) / 4u;
                if (slots > 32) slots = 32;
                uint32_t zero = 0;
                for (uint32_t k = 0; k < slots; ++k) {
                    bool zok = true;
                    if (mem32(cls + 0x34 + k * 4u, &zok) == 0 && zok) ++zero;
                }
                if (zero && shown_meta < 8) {
                    ++shown_meta;
                    ++swift_meta_zero;
                    std::printf("[armv7] metadata %s at 0x%08x: classSize 0x%x, %u of %u vtable slots at +0x34 read 0%s\n",
                                objc_name.c_str(), cls, class_size, zero, slots,
                                zero == slots ? " (no vtable: only a trailing-zero record is expected here)" : "");
                } else if (zero) {
                    ++swift_meta_zero;
                }
            } else if (ok && class_size >= 0x38) {
                if (shown_meta < 8) {
                    ++shown_meta;
                    std::printf("[armv7] metadata %s at 0x%08x: classSize 0x%x runs past mapped memory (truncated record)\n",
                                objc_name.c_str(), cls, class_size);
                }
            }
        }
        by_guest_cls.emplace(cls, recs.size());
        recs.push_back(std::move(rec));
    }

    // Swift 2 emits every @objc extension as a category in __objc_catlist (this app has 31 and its classes'
    // baseMethod lists hold only the stored-property accessors written in the class body). loadView, viewDidLoad,
    // touchDown:, the TextKit overrides and the TextKit protocol callbacks all live there, so the category walk is
    // what turns a guest class into a working UIViewController/UIView/NSTextStorage. A category whose classref
    // resolved to a guest class extends that class; one resolved to an import stub extends a host class (UIColor,
    // UIFont, UIView, ...), which does not exist yet at scan time, so those go to the bridge as a queue.
    const Section* catsec = nullptr;
    for (const Section& s : img.sections)
        if (s.name == "__objc_catlist") { catsec = &s; break; }
    if (catsec && catsec->size) {
        const uint32_t cbase = img.base_addr + (catsec->addr - img.min_vm);
        const uint32_t slide = img.base_addr - img.min_vm;
        const auto fix = [&](uint32_t v) { return v && v < img.base_addr ? v + slide : v; };
        // __objc_catlist is an array of POINTERS to category_t structs (in __objc_const); the pointers were rebased
        // by now, so accept both raw-vm and guest forms.
        for (uint32_t i = 0; i + 4 <= catsec->size; i += 4) {
            bool ok = true;
            const uint32_t cat = fix(mem32(cbase + i, &ok));
            if (!ok || !cat) continue;
            // category_t: { name, cls, instanceMethods, classMethods, protocols, instanceProps, classProps }
            const uint32_t cls = fix(mem32(cat + 4, &ok));
            const uint32_t instm = fix(mem32(cat + 8, &ok));
            const uint32_t clsm = fix(mem32(cat + 12, &ok));
            if (!ok) continue;
            if (auto it = by_guest_cls.find(cls); it != by_guest_cls.end()) {
                ClassRec& r = recs[it->second];
                read_method_list(instm, r.sels, r.imps);
                read_method_list(clsm, r.csels, r.cimps);
                continue;
            }
            // A bind or class_object resolve turned a foreign classref into the host class object itself; the bind
            // pass recorded those addresses under their class names, so extend that class.
            std::string host;
            if (auto ci = g_class_import_names.find(cls); ci != g_class_import_names.end()) host = ci->second;
            if (host.empty()) {
                if (const char* sn = stub_name(cls)) {
                    const std::string full(sn);
                    const size_t at = full.rfind("$_");
                    host = at == std::string::npos ? full : full.substr(at + 2);
                } else if (cls) {
                    std::printf("[armv7] category at 0x%08x: target 0x%08x is neither a guest class nor a stub\n", cat, cls);
                    continue;
                } else {
                    continue;
                }
            }
            {
                std::vector<const char*> fs;
                std::vector<uint64_t> fi;
                read_method_list(instm, fs, fi);
                for (size_t k = 0; k < fs.size(); ++k)
                    if (armv7bridge::register_foreign_method)
                        armv7bridge::register_foreign_method(host.c_str(), fs[k], fi[k], 0);
                fs.clear(); fi.clear();
                read_method_list(clsm, fs, fi);
                for (size_t k = 0; k < fs.size(); ++k)
                    if (armv7bridge::register_foreign_method)
                        armv7bridge::register_foreign_method(host.c_str(), fs[k], fi[k], 1);
            }
        }
    }

    for (const ClassRec& r : recs) {
        armv7bridge::register_class(r.objc_name.c_str(), r.super_name.c_str(), r.size, r.cls,
                                    r.sels.empty() ? nullptr : r.sels.data(), r.imps.empty() ? nullptr : r.imps.data(),
                                    static_cast<int>(r.sels.size()));
        if (!r.csels.empty() && armv7bridge::register_class_meta)
            armv7bridge::register_class_meta(r.objc_name.c_str(), r.csels.data(), r.cimps.data(),
                                             static_cast<int>(r.csels.size()));
    }
    if (swift_meta_total)
        std::printf("[armv7] swift metadata: %u classes, %u with the whole classSize mapped, %u with a zero +0x34 slot\n",
                    swift_meta_total, swift_meta_mapped, swift_meta_zero);
    std::printf("[armv7] guest classes: %zu", g_classes.size());
    int shown = 0;
    for (const auto& kv : g_classes)
        if (kv.first.find("AppDelegate") != std::string::npos && shown++ < 4)
            std::printf(", %s @0x%08x", kv.first.c_str(), kv.second);
    std::printf("\n");
}

void add_guest_region(uint64_t lo, uint64_t hi) {
    if (lo >= hi || hi > 0x100000000ull) return;
    g_regions.push_back({static_cast<uint32_t>(lo), static_cast<uint32_t>(hi), "host"});
    g_host_ranges.emplace_back(static_cast<uint32_t>(lo), static_cast<uint32_t>(hi));
}

// True for addresses inside blocks the host runtime allocated for its own objects.
bool in_host_region(uint32_t a) {
    for (const Region& r : g_regions)
        if (r.what && std::strcmp(r.what, "host") == 0 && a >= r.lo && a < r.hi) return true;
    return false;
}

bool is_guest_imp(uint64_t imp) {
    const uint32_t a = static_cast<uint32_t>(imp);
    for (const auto& r : g_code_ranges)
        if (a >= r.first && a < r.second) return true;
    return false;
}

std::string guest_cstr(uint32_t addr, size_t max);
bool is_guest_string(uint32_t addr);
bool handle_message_send(Cpu& cpu, bool super2);
uint32_t host_class_for_guest(uint32_t guest_cls);

// Bump allocation out of the guest heap, zero-filled: callers (metadata templates) rely on the zeroes.
uint32_t guest_bump_alloc(uint32_t n) {
    const uint32_t need = (n + 7u) & ~7u;
    if (!need || g_heap_used + need > kHeapSize) return 0;
    const uint32_t base = g_heap_base + g_heap_used;
    g_heap_used += need;
    bool ok = true;
    for (uint32_t i = 0; i < need; i += 4) store32(base + i, 0, &ok);
    return ok ? base : 0;
}

// Handles a call that landed on one of the Swift runtime entry points we satisfy ourselves. False when the pc is
// not one of them. The guest state is left exactly as a returned call would leave it.
bool handle_swift_runtime(Cpu& cpu);

// A dylib calling one of its own imports jumps to that image's __symbolstub1 entry, not to the loader's stub page, and
// the stub then does `ldr pc, [pc, #imm]` through a lazily bound slot. Map the import name back to the runtime entry
// point the hooks match so the same handling runs.
uint32_t swift_entry_for_import(const char* name) {
    static const char* const kNames[5] = {"_swift_getGenericMetadata", "_swift_getGenericMetadata1",
                                          "_swift_getGenericMetadata2", "_swift_getGenericMetadata3",
                                          "_swift_getGenericMetadata4"};
    for (int i = 0; i < 5; ++i)
        if (!std::strcmp(name, kNames[i]) && g_swift_generic_meta[i]) return g_swift_generic_meta[i] & ~1u;
    if (!std::strcmp(name, "_swift_allocateGenericValueMetadata") && g_swift_alloc_generic_value)
        return g_swift_alloc_generic_value & ~1u;
    if (!std::strcmp(name, "_swift_allocateGenericClassMetadata") && g_swift_alloc_generic_class)
        return g_swift_alloc_generic_class & ~1u;
    return 0;
}

// Answers a call that landed on an image-owned import stub for one of the Swift runtime entry points we model. False
// leaves the pc untouched, so the guest's own stub still runs for every other symbol (those slots are bound at load
// time and already reach the right place; re-dispatching them here only risks a wrong calling convention).
bool handle_image_stub(Cpu& cpu, const char* name) {
    const uint32_t entry = swift_entry_for_import(name);
    if (!entry) return false;
    const uint32_t saved = cpu.r[15];
    cpu.r[15] = entry;
    if (handle_swift_runtime(cpu)) return true;
    cpu.r[15] = saved;
    return false;
}

// What a stop report adds beyond the register dump: the host->guest calls still in flight, and every word on the guest
// stack that names a guest method, resolved through the host runtime's own method registry.
static void report_guest_context(const Cpu& c) {
    if (!g_guest_calls.empty()) {
        const size_t n = g_guest_calls.size();
        std::printf("[armv7] guest calls in flight: %zu\n", n);
        for (size_t i = (n > 12 ? n - 12 : 0); i < n; ++i) {
            const GuestCall& f = g_guest_calls[i];
            std::string name;
            if (f.sel >= 0x100000000ull) name = reinterpret_cast<const char*>(static_cast<uintptr_t>(f.sel));
            else if (f.sel) name = guest_cstr(f.sel, 96);
            const char* d = app_armv7_describe_imp ? app_armv7_describe_imp(f.imp & ~1u) : nullptr;
            const std::string obj = describe_guest_object(f.self);
            std::printf("[armv7]   #%zu imp=0x%08x self=0x%08x %s%s%s [%s]\n", i, f.imp, f.self, name.c_str(),
                        d ? "  " : "", d ? d : "", obj.c_str());
        }
    }
    if (!std::getenv("LOADER_ARMV7_BT")) return;
    const uint32_t base = c.r[13] & ~3u;
    int shown = 0;
    for (uint32_t a = base; a < base + 0x600u && shown < 16; a += 4) {
        bool ok = true;
        const uint32_t v = mem32(a, &ok);
        if (!ok || !pc_is_code(v)) continue;
        const char* d = app_armv7_describe_imp ? app_armv7_describe_imp(v & ~1u) : nullptr;
        std::printf("[armv7]   stack[%08x] = %08x%s%s\n", a, v, d ? "  " : "", d ? d : "");
        ++shown;
    }
}

// A message answered in host code must give the guest back the stack pointer it was called with: the caller's frame is
// still live below it, so a handler that leaves sp higher makes the next callee push over that frame's saved return
// address. Name the selector when it happens, instead of leaving the damage to surface as a branch into data.
// Host-originated TextKit notifications that were deferred while a guest send or a guest construction path was on the
// stack are delivered here, at the outermost host->guest boundary: by then the guest's own initializer has returned and
// the stored properties its `processEditing` override force-unwraps actually hold their values.
static void maybe_flush_text_notifications();   // defined below send_preserving_sp's helpers

static void send_preserving_sp(Cpu& c, bool super2) {
    const uint32_t sp = c.r[13];
    const uint32_t sel = c.r[1];
    handle_message_send(c, super2);
    maybe_flush_text_notifications();
    if (c.r[13] != sp) {
        static std::atomic<int> noted{0};
        if (noted.fetch_add(1) < 12)
            std::printf("[armv7] %s left sp=0x%08x, called with 0x%08x (self=0x%08x pc=0x%08x)\n",
                        sel ? guest_cstr(static_cast<uint32_t>(sel), 96).c_str() : "(no selector)", c.r[13], sp,
                        c.r[0], c.r[15]);
    }
}

static void maybe_flush_text_notifications() {
    // Only at a real host boundary: a msgSend stub handled while the interpreter is stepping guest code is *inside* the
    // guest's own initializer chain, and delivering `processEditing` there is what made the guest read its own
    // still-nil stored property (+0x28) and take the udf at guest 0x100db2a4 (lr=0x100da72c, r0=0x28,
    // r11=0x5001a218). Deferring is what the queue is for; the delivery happens when no guest frame is executing.
    if (g_in_guest_step || !g_guest_calls.empty() || !armv7bridge::flush_text_notifications) return;
    armv7bridge::flush_text_notifications();
}

// A stub handler answers with r0 and must leave the guest's callee-saved registers exactly as it found them. Several
// handlers run guest code or host code that writes them, which is how the lazyInit callback's scratch frame ended up over
// its own saved return address, and how a PIC base in r11 reached a load as 0xFFC00000. r0-r3 and r12 are caller-saved
// by the AAPCS, so only r4-r11 are restored.
bool handle_stub_keep_callee(Cpu& c, const char* name) {
    const uint32_t save[8] = {c.r[4], c.r[5], c.r[6], c.r[7], c.r[8], c.r[9], c.r[10], c.r[11]};
    const uint32_t sp = c.r[13];
    const bool handled = handle_process_stub(c, name);
    if (handled) {
        for (int i = 0; i < 8; ++i) c.r[4 + i] = save[i];
        // The guest's stack pointer is callee-saved: a handler that runs guest or host code must give back the sp it was
        // called with. A handler that leaves it higher shifts every later frame of that call upward, so the next callee
        // pushes over a live frame's saved registers - and the frame below then returns through whatever was written
        // there. Name the import that breaks the contract instead of letting the damage surface as a wild branch.
        if (c.r[13] != sp) {
            static std::atomic<int> noted{0};
            if (noted.fetch_add(1) < 12)
                std::printf("[armv7] %s returned sp=0x%08x, called with 0x%08x (pc=0x%08x lr=0x%08x)\n", name,
                            c.r[13], sp, c.r[15], c.r[14]);
        }
    }
    return handled;
}

// A message from the host runtime to a guest method: run it to its return address and hand back r0.
uint64_t call_guest_method(uint64_t imp, uint64_t self, uint64_t sel, const uint64_t* args, int nargs) {
    // Every hop from a host framework object into guest code goes through here. A receiver that is not a handle this
    // runtime minted cannot be dereferenced by the callee, so name it at the crossing point, with the selector it is
    // being messaged with, instead of letting it fail later as a bad isa inside the guest.
    {
        static std::atomic<int> shown{0};
        if ((self & 1u) && shown.fetch_add(1) < 20)
            std::printf("[imp-send] imp=0x%llx self=0x%llx (odd) sel=0x%llx nargs=%d\n",
                        static_cast<unsigned long long>(imp), static_cast<unsigned long long>(self),
                        static_cast<unsigned long long>(sel), nargs);
    }
    if (!g_cpu) return 0;
    if ((imp & ~1ull) == 0) return 0;   // nothing was registered for this selector; answering nil beats jumping to 0
    // An IMP that is not inside any loaded image's code is not a method: it is a heap or data word the caller read as
    // one (Swift classes dispatch some of their own calls through tables in __DATA). Report the exact address and
    // selector and answer nil, rather than executing object memory as instructions.
    const uint32_t imp_addr = static_cast<uint32_t>(imp & ~1ull);
    bool imp_is_code = false;
    for (const auto& r : g_code_ranges)
        if (imp_addr >= r.first && imp_addr < r.second) { imp_is_code = true; break; }
    if (!imp_is_code) {
        static std::unordered_set<uint32_t> reported;
        if (reported.size() < 16 && reported.insert(imp_addr).second)
            std::printf("[armv7] call to 0x%08x is not code in any loaded image (sel=0x%08x, self=0x%08x): answering nil\n",
                        imp_addr, static_cast<uint32_t>(sel), static_cast<uint32_t>(self));
        return 0;
    }
    g_guest_calls.push_back({imp_addr, static_cast<uint32_t>(self), static_cast<uint32_t>(sel)});
    const Cpu previous = *g_cpu;
    Cpu& c = *g_cpu;
    uint32_t outer_slot_base = g_call_slot_base;   // restored when this call finishes (see below)
    uint32_t outer_entry_sp = g_call_entry_sp;
    uint32_t owned_slot = 0xFFFFFFFFu;             // this call's stack region, released when it finishes
    unsigned outer_call_id = 0;                    // caller's execution identity, restored when this call finishes
    // A call must run on its own stack. Inheriting the caller's sp made a nested host-to-guest re-entry (guest code
    // calling a host method that sends another guest message) push over the caller's saved frame, so the caller resumed
    // with a corrupted lr and its body stopped after the first nested call. Each call depth gets a private slot inside
    // the reserved stack region; the caller's sp comes back with `*g_cpu = previous` on return.
    {
        const uint32_t depth = static_cast<uint32_t>(g_guest_calls.size());
        outer_call_id = g_current_call;
        g_current_call = ++g_call_serial;
        owned_slot = acquire_stack_slot();
        if (owned_slot == 0xFFFFFFFFu) {
            // Every slot belongs to a call that has not finished. Starting this one would put two live frames on one
            // stack, so refuse it by name instead of overwriting someone's saved return address.
            static std::atomic<int> said{0};
            if (said.fetch_add(1) < 8)
                std::printf("[armv7] no free call stack slot for imp=0x%08x (depth %u, all %u slots live)\n",
                            static_cast<uint32_t>(imp), depth, kStackSlots);
            g_guest_calls.pop_back();
    maybe_flush_text_notifications();
            return 0;
        }
        outer_slot_base = g_call_slot_base;
        outer_entry_sp = g_call_entry_sp;
        g_call_slot_base = kStackHint + owned_slot * kCallStackBytes;
        c.r[13] = g_call_slot_base + kCallStackBytes - 64;
        g_call_entry_sp = c.r[13];
        g_sp_seen = 0;   // this call establishes its own baseline: nothing before it can be a handoff
        g_sp_seen_pc = 0;
        g_frame_count = 0;   // frames are per execution: a new call starts with its own chain
        if (g_live_call_count >= kMaxLiveCalls) {
            // The table is what makes a resume pair with its own entry; without a record the resume could not be checked.
            static std::atomic<int> refusals{0};
            if (refusals.fetch_add(1) < 8)
                std::printf("[armv7] refusing guest entry imp=0x%08x: %u live entries already recorded (limit %u)\n",
                            static_cast<uint32_t>(imp), g_live_call_count, kMaxLiveCalls);
            release_stack_slot(owned_slot);
            g_guest_calls.pop_back();
    maybe_flush_text_notifications();
            return 0;
        }
        {
            LiveCall& lc = g_live_calls[g_live_call_count++];
            lc = LiveCall{};
            lc.id = g_current_call;
            lc.slot = owned_slot;
            lc.slot_base = g_call_slot_base;
            lc.entry_sp = c.r[13];
            lc.imp = imp;
            lc.saved = previous;
        }
        note_call_event(static_cast<uint32_t>(imp), c.r[13], g_call_slot_base, depth, true);
        static std::atomic<int> sp_shown{0};
        if (sp_shown.fetch_add(1) < 16)
            std::printf("[call-stack] depth=%u sp=0x%08x caller_sp=0x%08x imp=0x%08x\n", depth, c.r[13], previous.r[13],
                        static_cast<uint32_t>(imp));
    }
    if (std::getenv("LOADER_ARMV7_CALL_TRACE"))
        std::printf("[call_guest_method] imp=0x%08x self=0x%08x sel=0x%08x (%s) guest_pc=0x%08x guest_lr=0x%08x\n",
                    static_cast<uint32_t>(imp), static_cast<uint32_t>(self), static_cast<uint32_t>(sel),
                    sel >= 0x100000000ull ? reinterpret_cast<const char*>(static_cast<uintptr_t>(sel)) :
                                            (sel ? guest_cstr(static_cast<uint32_t>(sel), 96).c_str() : "?"),
                    previous.r[15], previous.r[14]);
    const uint32_t ret = 0xFFFFFFF0u;
    c.r[0] = static_cast<uint32_t>(self);
    // A selector handed down by the host points above 4 GB; the guest needs its own copy.
    if (sel >= 0x100000000ull) {
        const char* name = reinterpret_cast<const char*>(static_cast<uintptr_t>(sel));
        const size_t n = name ? std::strlen(name) + 1 : 0;
        uint32_t copy = 0;
        if (n && g_heap_used + n <= kHeapSize) {
            copy = g_heap_base + g_heap_used;
            g_heap_used += static_cast<uint32_t>((n + 7) & ~static_cast<size_t>(7));
            bool ok = true;
            for (size_t i = 0; i < n && ok; ++i) store8(copy + static_cast<uint32_t>(i), static_cast<uint8_t>(name[i]), &ok);
            if (!ok) copy = 0;
        }
        c.r[1] = copy;
    } else {
        c.r[1] = static_cast<uint32_t>(sel);
    }
    for (int i = 0; i < 2 && i < nargs; ++i) c.r[2 + i] = static_cast<uint32_t>(args[i]);
    // A host-originated call has no live guest caller frame, so the callee-saved registers have no caller values to hold:
    // they must start defined for every call instead of inheriting whatever the previous guest incarnation left there. A
    // stale handle in r6 was being pushed, popped and finally stored as the window's root view controller.
    {
        static std::atomic<int> shown{0};
        const bool trace = shown.fetch_add(1) < 12;
        for (int i = 4; i <= 11; ++i) c.r[i] = 0;
        if (trace)
            std::printf("[call-entry] imp=0x%08x sel=%s r4-r11=0x%08x 0x%08x 0x%08x 0x%08x 0x%08x 0x%08x 0x%08x 0x%08x\n",
                        static_cast<uint32_t>(imp), c.r[1] ? guest_cstr(c.r[1], 64).c_str() : "?",
                        static_cast<uint32_t>(c.r[4]), static_cast<uint32_t>(c.r[5]), static_cast<uint32_t>(c.r[6]),
                        static_cast<uint32_t>(c.r[7]), static_cast<uint32_t>(c.r[8]), static_cast<uint32_t>(c.r[9]),
                        static_cast<uint32_t>(c.r[10]), static_cast<uint32_t>(c.r[11]));
    }
    c.r[14] = ret;
    c.thumb = (imp & 1) != 0;
    c.r[15] = static_cast<uint32_t>(imp) & ~1u;
    {
        static int entry_shown = 0;
        if (entry_shown++ < 10) {
            bool wok = true;
            const uint32_t w = mem32(c.r[15], &wok);
            std::printf("[call] imp=0x%08x mode=%s pc=0x%08x word=0x%08x lr=0x%08x sp=0x%08x\n",
                        static_cast<uint32_t>(imp), c.thumb ? "thumb" : "arm", c.r[15], wok ? w : 0xffffffffu, c.r[14],
                        c.r[13]);
        }
    }
    Stop stop;
    uint64_t steps = 0;
    // Deep enough to show how the guest reached a bad pc: the last 128 instructions, not just the last 32, which
    // was usually all zero words after a jump into __bss.
    struct Traced { uint32_t pc, word; bool thumb; } ring[128] = {};
    unsigned ring_at = 0;
    const bool method_trace = std::getenv("LOADER_ARMV7_METHOD_TRACE") != nullptr;
    if (method_trace)
        std::printf("[armv7] call guest imp=0x%08x self=0x%08x sel=%s\n", static_cast<uint32_t>(imp),
                    static_cast<uint32_t>(self), c.r[1] ? guest_cstr(c.r[1], 96).c_str() : "?");
    // The step budget is a safety net, not a timeout: a Swift initialiser that instantiates a generic type runs
    // libswiftCore's class-pair machinery for tens of thousands of instructions, and the old 400000 limit fired in the
    // middle of it. The guest then "returned" that moment's r0 (SwiftObject's metadata) to the caller, which stored a
    // metatype where the window's root view controller belongs.
    static const uint64_t kStepBudget = [] {
        const char* e = std::getenv("LOADER_ARMV7_STEP_BUDGET");
        return e ? std::strtoull(e, nullptr, 0) : 10000000ull;
    }();
    g_trap_spin_pc = 0;   // the trap streak is per call: a new call may legitimately trap at the same address again
    g_trap_spin_hits = 0;
    while (c.r[15] != ret && steps < kStepBudget) {
        // A branch that lands in a host object block used a value as a function pointer: an isa word, a boxed handle, a
        // vtable slot read from the wrong metadata. Interpreting that object's bytes as instructions would execute an
        // object and then report whatever table the words happened to touch, so refuse before the first fetch and name
        // the branch instead. Nothing legitimate lives there.
        if (!g_host_ranges.empty() && in_host_object_block(c.r[15] & ~1u)) {
            // Report the branch site and the registers the jump went through: the target is always an object, so the
            // interesting fact is which value the guest loaded and called, and from where.
            static char branch_note[192];
            std::snprintf(branch_note, sizeof branch_note,
                          "branch into host object memory at pc=0x%08x lr=0x%08x r0=0x%08x r1=0x%08x r2=0x%08x r3=0x%08x",
                          c.r[15], c.r[14], c.r[0], c.r[1], c.r[2], c.r[3]);
            stop.hit = true;
            stop.reason = branch_note;
            // Which live entries own a region at this moment, and what each expects to resume on: if two of them share a
            // region, or one's saved sp sits inside another's region, the entry that handed out the stack is right here.
            std::printf("[live-calls] %u recorded, examine sp=0x%08x:\n", g_live_call_count, c.r[13]);
            for (unsigned i = 0; i < g_live_call_count; ++i) {
                const LiveCall& lc = g_live_calls[i];
                std::printf("[live-calls] id=%u imp=0x%08x region=0x%08x-0x%08x entry_sp=0x%08x resume_sp=0x%08x pc=0x%08x\n",
                            lc.id, static_cast<uint32_t>(lc.imp), lc.slot_base, lc.slot_base + kCallStackBytes,
                            lc.entry_sp, lc.saved.r[13], lc.saved.r[15]);
            }
            dump_call_events();
            dump_sp_events(c.r[13]);
            dump_boundaries();
            dump_recent_stack_stores(c.r[13]);
            break;
        }
        // A call owns the slot it was given. A frame that keeps pushing below it writes into the neighbouring slot, and
        // the call that owns that slot later returns through an address built from this frame's locals. Name the
        // overflow at the frame that caused it instead of letting the damaged return pop.
        if (g_call_entry_sp && c.r[13] > g_call_entry_sp) {
            static char unwind_note[176];
            std::snprintf(unwind_note, sizeof unwind_note,
                          "stack pointer 0x%08x restored above this call's entry 0x%08x at pc=0x%08x lr=0x%08x", c.r[13],
                          g_call_entry_sp, c.r[15], c.r[14]);
            stop.hit = true;
            stop.reason = unwind_note;
            break;
        }
        if (g_call_slot_base && c.r[13] < g_call_slot_base) {
            static char slot_note[176];
            std::snprintf(slot_note, sizeof slot_note,
                          "guest stack 0x%08x below its call slot 0x%08x at pc=0x%08x lr=0x%08x", c.r[13],
                          g_call_slot_base, c.r[15], c.r[14]);
            stop.hit = true;
            stop.reason = slot_note;
            break;
        }
        // A guest method can reach the bundled runtime's retained/released entry points directly; those are host
        // answers here, exactly as when the same symbol arrives through an import stub.
        if (!g_runtime_entries.empty()) {
            auto re = g_runtime_entries.find(c.r[15] & ~1u);
            if (re != g_runtime_entries.end() && handle_stub_keep_callee(c, re->second)) {
                ++steps;
                continue;
            }
        }
        bool tok = true;
        ring[ring_at % 128] = {c.r[15], c.thumb ? mem16(c.r[15], &tok) : mem32(c.r[15], &tok), c.thumb};
        // LOADER_ARMV7_TRACE_PC=<hex guest pc>: print every instruction in the 0x200 bytes from there. A stop deep in
        // libswiftCore is otherwise impossible to line up with the disassembly, because the first N steps are long past.
        static const uint32_t trace_pc = [] {
            const char* e = std::getenv("LOADER_ARMV7_TRACE_PC");
            return e ? static_cast<uint32_t>(std::strtoul(e, nullptr, 16)) : 0u;
        }();
        const bool near = trace_pc && c.r[15] >= trace_pc && c.r[15] < trace_pc + 0x200u;
        if (near || (method_trace && steps < 128))
            std::printf("[armv7]   %c%08x  %08x  r0=%08x r1=%08x r2=%08x r3=%08x r7=%08x sp=%08x lr=%08x\n", c.thumb ? 'T' : 'A',
                        c.r[15], ring[ring_at % 128].word, c.r[0], c.r[1], c.r[2], c.r[3], c.r[7], c.r[13], c.r[14]);
        ++ring_at;
        if (const char* name = stub_name(c.r[15])) {
            if (!std::strcmp(name, "_objc_msgSend")) { send_preserving_sp(c, false); ++steps; continue; }
            if (!std::strcmp(name, "_objc_msgSendSuper2")) { send_preserving_sp(c, true); ++steps; continue; }
            if (!std::strcmp(name, "_objc_msgSend_stret")) { handle_stret(c); ++steps; continue; }
            if (is_noop_retain(name)) { return_to_caller(c); ++steps; continue; }
            if (handle_stub_keep_callee(c, name)) { ++steps; continue; }
            if (!std::strcmp(name, "_dispatch_once_f")) {
                // (predicate, context, function): run the initializer as a nested guest call exactly once.
                bool ok = true;
                const uint32_t pred = c.r[0], ctx = c.r[1], fn = c.r[2];
                if (ok && pred && !mem32(pred, &ok)) {
                    store32(pred, 0xFFFFFFFFu, &ok);   // dispatch_once marks the predicate with all ones
                    call_guest_method(fn, ctx, 0, nullptr, 0);
                }
                c.r[0] = 0;
                return_to_caller(c);
                ++steps;
                continue;
            }
            if (stub_survey()) {
                std::printf("[stub-survey] %s lr=0x%08x r0=0x%08x r1=0x%08x r2=0x%08x -> 0\n", name, c.r[14], c.r[0],
                            c.r[1], c.r[2]);
                c.r[0] = 0;
                return_to_caller(c);
                ++steps;
                continue;
            }
            stop.hit = true;
            stop.reason = name;
            break;
        }
        // The stub page holds no instructions. Reaching a slot that no import registered means the caller jumped to a
        // stub address this loader never handed out (a stale slot in an image, or a slot past the table): walking the
        // zeroed page derails the caller into unrelated data, so name the slot instead of fetching it.
        if (c.r[15] >= kStubHint && c.r[15] < kStubHint + kPage && !stub_name(c.r[15])) {
            static char stub_note[144];
            std::snprintf(stub_note, sizeof stub_note,
                          "execution reached unnamed stub slot 0x%08x (table has %zu) at lr=0x%08x", c.r[15],
                          g_stubs.size(), c.r[14]);
            stop.hit = true;
            stop.reason = stub_note;
            break;
        }
        if (const char* iname = image_stub_name(c.r[15])) {
            if (std::getenv("LOADER_ARMV7_STUB_LOG")) {
                bool lok = true;
                const uint32_t sins = c.thumb ? 0u : mem32(c.r[15], &lok);
                const uint32_t sslot = c.r[15] + 8u + (sins & 0xFFFu);
                std::printf("[image stub] %s at %08x lr=%08x r0=%08x insn=%08x slot=%08x val=%08x\n", iname, c.r[15],
                            c.r[14], c.r[0], sins, sslot, (sins & 0xFFFFF000u) == 0xE59FF000u ? mem32(sslot, &lok) : 0u);
            }
            // Swift's copy-on-write hinges on a real reference count, which this loader deliberately does not keep
            // (`_swift_retain`/`_swift_release` below are identity because the host owns object lifetime). The guest's
            // real `isUniquelyReferenced*` reads the count word below the buffer, so it reports "unique" for buffers
            // that are in fact shared - including swiftCore's immutable `_EmptyArrayStorage` (0x201c7a78) - and Swift
            // then mutates the shared buffer in place while the array that owns it never sees the element. Observed as
            // the keypad's label array stuck at count 1 while two CalculatorKeypadLabels were built (r4=0x4400da38,
            // [r4+0xc]=1, index r5=1 -> app 0x9a27c `cmp r5,r0; bhs 0x9ad14` trap). Answering "not unique" forces the
            // copy, which is always correct.
            if (!std::strncmp(iname, "_swift_isUniquelyReferenced", 27)) {
                c.r[0] = 0;
                return_to_caller(c);
                ++steps;
                continue;
            }
            // String ordering: the app imports the specialized form `__TTSf4gs_s_...compareDeterministicUnicodeCollation`,
            // which libswiftCore has no prebuilt entry for, so this import fell through and answered 0 - meaning "every
            // pair of Strings is equal". The keypad's text dictionary reads that as a duplicate key and takes its
            // assertion path (`cmp r4,#0; beq <cold>`), which is what killed every call that configures a
            // CalculatorKeypadLabel. Answer it from the two (bytes, count) pairs instead.
            if (std::strstr(iname, "compareDeterministicUnicodeCollation")) {
                auto plausible = [](uint32_t v) { return v >= 0x1000u && v < 0x70000000u; };
                uint32_t a_base = c.r[0], a_len = c.r[1], b_base = c.r[2], b_len = c.r[3];
                if (!plausible(a_base) && plausible(a_len)) std::swap(a_base, a_len);
                if (!plausible(b_base) && plausible(b_len)) std::swap(b_base, b_len);
                int result = 0;
                if (plausible(a_base) && plausible(b_base)) {
                    if (a_len > 0x10000u) a_len = 0x10000u;
                    if (b_len > 0x10000u) b_len = 0x10000u;
                    const std::string left = guest_cstr(a_base, a_len + 1);
                    const std::string right = guest_cstr(b_base, b_len + 1);
                    const size_t n = left.size() < right.size() ? left.size() : right.size();
                    const int cmp = n ? std::memcmp(left.data(), right.data(), n) : 0;
                    result = cmp != 0 ? (cmp < 0 ? -1 : 1)
                                      : (left.size() == right.size() ? 0 : (left.size() < right.size() ? -1 : 1));
                    if (std::getenv("LOADER_ARMV7_CALL_TRACE"))
                        std::printf("[cmp] \"%s\"(%u) vs \"%s\"(%u) -> %d\n", left.c_str(), a_len, right.c_str(),
                                    b_len, result);
                } else if (std::getenv("LOADER_ARMV7_CALL_TRACE")) {
                    std::printf("[cmp] unreadable pair r0=0x%08x r1=0x%08x r2=0x%08x r3=0x%08x -> 0\n", c.r[0], c.r[1],
                                c.r[2], c.r[3]);
                }
                c.r[0] = static_cast<uint32_t>(result);
                return_to_caller(c);
                ++steps;
                continue;
            }
            if (std::getenv("LOADER_IMAGE_STUB_CALLS") && handle_image_stub(c, iname)) { ++steps; continue; }
        }
        if (handle_swift_runtime(c)) { ++steps; continue; }
        note_executing_data(c.r[15], c.r[14], c.r[13]);
        const uint32_t sp_before = c.r[13], at_pc = c.r[15], at_lr = c.r[14];
        note_conforms_request(at_pc, c.r[0], c.r[1], c.r[14]);
        note_conforms_return(at_pc, c.r[0]);
        g_in_guest_step = true;
        const bool ran = c.thumb ? step_thumb(c, stop) : step(c, stop);
        g_in_guest_step = false;
        note_sp_step(at_pc, at_lr, sp_before, c.r[13]);
        note_boundary(at_pc, c.r[15], at_lr, sp_before, c.r[13]);
        if (!ran) break;
        {
            std::string why;
            if (!note_frame_step(at_pc, sp_before, c.r[13], why)) {
                stop.hit = true;
                stop.reason = why;
                dump_call_events();
                break;
            }
        }
        ++steps;
    }
    uint64_t result = c.r[0];
    // A budget exhaustion is not a return: the callee was still running. Handing the caller the moment's r0 fabricated
    // a value out of whatever register happened to be live (this is how a metatype became the window's root view
    // controller), so say so and answer something the caller can use.
    const bool truncated = c.r[15] != ret;
    std::string selname = sel && sel <= 0xFFFFFFFFull ? guest_cstr(static_cast<uint32_t>(sel), 96) : std::string();
    // A call whose selector slot was unreadable still has a known implementation, so the initializer rule keeps
    // working: without this, `-initWithNibName:bundle:` answered nil and the window lost its root view controller.
    if (selname.empty()) selname = method_name_for_imp(imp);
    const bool keeps_receiver = selname.rfind("init", 0) == 0 || selname.rfind("alloc", 0) == 0 ||
                                selname.rfind("new", 0) == 0 || selname.rfind("copy", 0) == 0;
    if (truncated) {
        // A stop that named a reason (a Swift trap, a mis-decoded instruction) is a failure, not a budget overrun:
        // printing "TRUNCATED" for both hid which of the two happened, and a 97-step "truncation" is self-evidently not
        // the budget.
        std::printf("[armv7] %s guest call after %llu steps: imp=0x%08x self=0x%08x sel=%s -> answering %s (r0 was "
                    "0x%08x)\n",
                    stop.reason.empty() ? "TRUNCATED" : (std::string("stopped (") + stop.reason + ")").c_str(),
                    static_cast<unsigned long long>(steps), static_cast<uint32_t>(imp), static_cast<uint32_t>(self),
                    selname.empty() ? "?" : selname.c_str(), keeps_receiver ? "the receiver" : "nil", c.r[0]);
        result = keeps_receiver ? (self & 0xFFFFFFFFull) : 0ull;
        // Where the callee was still spinning when the budget ran out: without this the log only said "400000 steps",
        // which is the same line whether the guest is waiting on a host answer or looping on a mis-decoded instruction.
        if (stop.reason.empty() && std::getenv("LOADER_ARMV7_STALL_TRACE")) {
            std::printf("[armv7] truncated at pc=0x%08x (%s) sp=0x%08x r0=0x%08x r1=0x%08x r2=0x%08x r3=0x%08x\n",
                        c.r[15], c.thumb ? "thumb" : "arm", c.r[13], c.r[0], c.r[1], c.r[2], c.r[3]);
            for (unsigned i = 0; i < 40 && i < ring_at; ++i) {
                const Traced& t = ring[(ring_at - 40 + i) % 128];
                std::printf("[armv7]   tail %c%08x  %08x\n", t.thumb ? 'T' : 'A', t.pc, t.word);
            }
        }
    }
    const std::string why = stop.reason;
    const uint32_t stop_pc = c.r[15], stop_lr = c.r[14], stop_r0 = c.r[0], stop_r2 = c.r[2], stop_sp = c.r[13];
    const uint32_t stop_r1 = c.r[1], stop_r3 = c.r[3], stop_r4 = c.r[4], stop_r5 = c.r[5];
    // A call must give the stack back exactly as it took it. If its sp ended anywhere else, a frame of this call was
    // unwound by a path that did not own it, and whoever runs next in this region finds another frame's saved registers
    // where its own should be - which is how a return ends up popping an object. Name the call; never restore silently.
    if (!why.empty() || c.r[13] != g_call_entry_sp) {
        static std::atomic<int> said{0};
        if (c.r[13] != g_call_entry_sp && said.fetch_add(1) < 10)
            std::printf("[armv7] call imp=0x%08x finished on sp=0x%08x, entered with 0x%08x (depth %u, reason=%s)\n",
                        static_cast<uint32_t>(imp), c.r[13], g_call_entry_sp,
                        static_cast<uint32_t>(g_guest_calls.size()), why.empty() ? "returned" : why.c_str());
    }
    note_call_event(static_cast<uint32_t>(imp), c.r[13], g_call_slot_base,
                    static_cast<uint32_t>(g_guest_calls.size()), false);
    // The resume belongs to this entry's identity. Read the saved context from the record for that identity and refuse the
    // transfer when the record is not this entry's, or when the sp it would resume on is a region another live entry is
    // still running in - both mean a shallower frame would be handed a stack a deeper chain already owns.
    {
        const unsigned my_id = g_current_call;
        const LiveCall* top = g_live_call_count ? &g_live_calls[g_live_call_count - 1] : nullptr;
        // The context this entry resumes belongs to its caller, so the region it lands in must be the caller's own region -
        // any other region means the resume would land on a stack a different live entry is still running in.
        const LiveCall* caller = g_live_call_count >= 2 ? &g_live_calls[g_live_call_count - 2] : nullptr;
        const LiveCall* holder = top ? live_call_owning(top->saved.r[13]) : nullptr;
        const bool identity_ok = top && top->id == my_id;
        const bool region_ok = !holder || holder == caller;
        if (!identity_ok || !region_ok) {
            static std::atomic<int> refusals{0};
            if (refusals.fetch_add(1) < 8)
                std::printf("[armv7] refusing to resume after imp=0x%08x (entry id %u, exit sp 0x%08x, pc 0x%08x): %s"
                            "%s\n",
                            static_cast<uint32_t>(imp), my_id, c.r[13], c.r[15],
                            identity_ok ? "" : "the live entry is a different call; ",
                            region_ok ? "" : "resume sp is inside another live entry's stack region");
            if (identity_ok) --g_live_call_count;
        } else {
            const Cpu resume = top->saved;
            --g_live_call_count;
            *g_cpu = resume;
        }
    }
    release_stack_slot(owned_slot);
    g_frame_count = 0;   // the callee's frames end with it; the caller re-establishes its chain with its own steps
    if (!why.empty()) {
        std::printf("[armv7] guest method stopped: %s (pc=0x%08x lr=0x%08x r0=0x%08x r1=0x%08x r2=0x%08x r3=0x%08x "
                    "r4=0x%08x r5=0x%08x sp=0x%08x)\n",
                    why.c_str(), stop_pc, stop_lr, stop_r0, stop_r1, stop_r2, stop_r3, stop_r4, stop_r5, stop_sp);
        // Which of the registers that were live at the stop name a stub: a stub used as a value (a class, a function) is
        // the usual reason a guest traps, and the raw numbers alone do not say so.
        {
            const uint32_t live[6] = {stop_r0, stop_r1, stop_r2, stop_r3, stop_r4, stop_r5};
            for (int i = 0; i < 6; ++i)
                if (const char* sn = stub_name(live[i])) std::printf("[armv7]   r%d = 0x%08x is stub %s\n", i, live[i], sn);
        }
        for (unsigned i = 0; i < 128 && i < ring_at; ++i) {
            const Traced& t = ring[(ring_at - 128 + i) % 128];
            std::printf("[armv7]   %c%08x  %08x\n", t.thumb ? 'T' : 'A', t.pc, t.word);
        }
        if (const char* dump_env = std::getenv("LOADER_ARMV7_DUMP")) {
            const uint32_t at = static_cast<uint32_t>(std::strtoul(dump_env, nullptr, 16));
            bool dok = true;
            std::printf("[dump] %08x:", at);
            for (uint32_t i = 0; i < 16; ++i) std::printf(" %08x", mem32(at + i * 4, &dok));
            std::printf("\n");
        }
        const uint32_t base = stop_sp & ~15u;
        for (uint32_t a = base - 16; a < base + 48; a += 16) {
            bool sok = true;
            std::printf("[armv7]   stack %08x: %08x %08x %08x %08x\n", a, mem32(a, &sok), mem32(a + 4, &sok),
                        mem32(a + 8, &sok), mem32(a + 12, &sok));
        }
        // r0 at an abandon point is not a return value, but an initializer's contract is: it owns the receiver it was
        // given, whether or not it reached its own return. Zeroing this here overrode the rule right above and made
        // every abandoned `init` answer nil, even though the object it had allocated was alive and partly built: the
        // caller then force-unwrapped that nil and the launch path died holding it.
        // The reason a call stopped names where it died, never that the object does not exist.
        result = keeps_receiver ? (self & 0xFFFFFFFFull) : 0ull;
        report_guest_context(c);
    }
    g_guest_calls.pop_back();
    maybe_flush_text_notifications();
    g_call_slot_base = outer_slot_base;
    g_call_entry_sp = outer_entry_sp;
    g_current_call = outer_call_id;
    return result;
}

// GenericMetadata is CreateFunction, MetadataSize, NumKeyArguments, AddressPoint, sixteen private words and then the
// metadata template. Uniquing is all these entry points really do, so keep our own table keyed by pattern + arguments.
constexpr uint32_t kGenericMetaTemplateOffset = 0x4c;

bool handle_swift_runtime(Cpu& cpu) {
    // LOADER_SWIFT_REAL_GENERIC=1: do not model generic metadata at all and let the bundled libswiftCore run its own
    // allocator. Off by default because the C++ metadata caches used to diverge in the interpreter; on, it is the only
    // way to get the exact block layout the app's own CreateFunction expects (it writes the metaclass pointer it
    // computes into [metadata], and only the real allocator reserves that metaclass).
    // Generic metadata is never modelled here: the bundled libswiftCore is a guest image, so its own instantiation code
    // is the only implementation that yields the real layout, the value witness tables and the `_ObjectiveCBridgeable`
    // conformance the app's bridges dispatch through. The old model answered with the type descriptor, and the app's
    // `Dictionary._bridgeToObjectiveC()` then returned nil (the assertion at guest 0x10007d2c). LOADER_SWIFT_MODEL_GENERIC=1
    // restores the approximation for comparison only.
    if (!std::getenv("LOADER_SWIFT_MODEL_GENERIC")) return false;
    const uint32_t pc = cpu.r[15] & ~1u;
    bool is_generic = false;
    int which = -1;
    for (int i = 0; i < 5; ++i) {
        if (g_swift_generic_meta[i] && (g_swift_generic_meta[i] & ~1u) == pc) {
            is_generic = true;
            which = i;
            break;
        }
    }
    const bool is_alloc_value = g_swift_alloc_generic_value && (g_swift_alloc_generic_value & ~1u) == pc;
    const bool is_alloc_class = g_swift_alloc_generic_class && (g_swift_alloc_generic_class & ~1u) == pc;
    if (!is_generic && !is_alloc_value && !is_alloc_class) return false;

    bool ok = true;
    const uint32_t pattern = cpu.r[0];
    if (std::getenv("LOADER_SWIFT_META_TRACE")) {
        static int shown = 0;
        if (shown++ < 40) {
            bool mok = true;
            std::printf("[meta] hook %d pc=%08x pattern=%08x r1=%08x r2=%08x lr=%08x sp=%08x site=%08x,%08x\n", which, pc,
                        cpu.r[0], cpu.r[1], cpu.r[2], cpu.r[14], cpu.r[13], mem32(cpu.r[14] - 8u, &mok),
                        mem32(cpu.r[14] - 4u, &mok));
        }
    }
    if (!pattern) {
        // A null pattern means the guest handed the runtime a nil type metadata (something upstream answered nil). The
        // runtime would dereference it further down, so name the caller here instead of faulting at +0x68 later.
        static int nulls = 0;
        if (nulls++ < 8) {
            bool mok = true;
            std::printf("[armv7] getGenericMetadata with a null pattern, lr=%08x sp=%08x site=%08x,%08x r1=%08x\n",
                        cpu.r[14], cpu.r[13], mem32(cpu.r[14] - 8u, &mok), mem32(cpu.r[14] - 4u, &mok), cpu.r[1]);
        }
    }
    if (is_alloc_value || is_alloc_class) {
        // Mirrors the runtime: the block starts with the key arguments, then any superclass prefix words, then the
        // pattern template; the caller gets the address point inside that block.
        const uint32_t superclass = is_alloc_class ? cpu.r[2] : 0;
        const uint32_t arguments = cpu.r[1];
        const uint32_t size = mem32(pattern + 4, &ok);
        const uint32_t address_point = mem16(pattern + 0xa, &ok);
        const uint32_t num_args = mem16(pattern + 8, &ok);
        uint32_t prefix_words = 0, prefix_size = 0;
        if (is_alloc_class && superclass && (mem8(superclass + 0x10, &ok) & 1)) {
            const uint32_t super_words = mem32(superclass + 0x28, &ok);
            if (super_words > address_point) {
                prefix_words = super_words - address_point;
                prefix_size = prefix_words * 4;
            }
        }
        const uint32_t args_bytes = num_args * 4;
        // Never copy less than the template's own classSize. ClassMetadata puts the vtable right after `ivarDestroyer`
        // (+0x30), so slot 0 lives at +0x34; a copy bounded by a smaller MetadataSize left those slots zero in the new
        // block, which is exactly the `ldr r2, [metadata, #0x34]; blx r2` jump into the null page - here on a synthesized
        // record instead of an image one. The extra bytes are read from the template inside a mapped image, so a larger
        // bound can only add real template words.
        uint32_t copy_size = size;
        {
            bool cok = true;
            const uint32_t tpl_class_size = mem32(pattern + kGenericMetaTemplateOffset + 0x24, &cok);
            if (cok && tpl_class_size > copy_size && tpl_class_size <= 0x1000u) copy_size = tpl_class_size;
        }
        const uint32_t total = copy_size + prefix_size + 0xc + args_bytes + 0x6c;   // + room for the metaclass the template describes
        const uint32_t base = ok ? guest_bump_alloc(total) : 0;
        if (base) {
            store32(base + args_bytes + 8, num_args, &ok);
            for (uint32_t i = 0; i < args_bytes; i += 4) store32(base + i, mem32(arguments + i, &ok), &ok);
            for (uint32_t i = 0; i < prefix_size; i += 4)
                store32(base + 0xc + args_bytes + i, mem32(superclass - prefix_size + i, &ok), &ok);
            // The template is a prototype *in the image*, so every pointer it carries (vtable entries, the descriptor,
            // the field-offset vector) is a vmaddr and has to move with the image slide. Copying them verbatim left the
            // instantiated class's vtable slots pointing at 0x9xxxx, which is not mapped in the guest at all - the
            // "vtable slots do not resolve to the app's implementations" half of the root cause.
            for (uint32_t i = 0; i + 4 <= copy_size; i += 4) {
                uint32_t w = mem32(pattern + kGenericMetaTemplateOffset + i, &ok);
                if (w >= 0x4000u && w < 0x130000u) w += 0xfffc000u;
                store32(base + 0xc + args_bytes + prefix_size + i, w, &ok);
            }
            const uint32_t metadata = base + 0xc + args_bytes + prefix_size + address_point;
            if (is_alloc_class) {
                store32(metadata + 4, superclass, &ok);   // ClassMetadata::SuperClass
                if (prefix_size) {
                    store32(metadata + 0x24, mem32(metadata + 0x24, &ok) + prefix_size, &ok);
                    store32(metadata + 0x28, address_point + prefix_words, &ok);
                }
                // The compiler's generic class CreateFunction (app vmaddr 0x91464 for the one class this app
                // instantiates) writes `[metadata] = metadata + 108` itself: it expects the allocator to have already
                // reserved and initialised the metaclass there. Leaving the template's zero words in place made isa a
                // pointer into the vtable, which is what sent libswiftCore's class-pair creation into its retry loop.
                const uint32_t metaclass = metadata + 0x6c;
                const uint32_t meta_isa = superclass ? mem32(superclass, &ok) : 0u;   // the superclass's own metaclass
                store32(metaclass + 0x00, meta_isa, &ok);
                store32(metaclass + 0x04, meta_isa, &ok);
                store32(metaclass + 0x10, mem32(metadata + 0x10, &ok), &ok);
                store32(metaclass + 0x14, 1, &ok);
                store32(metaclass + 0x1c, mem32(metadata + 0x1c, &ok), &ok);
                store32(metaclass + 0x24, 0x6c, &ok);
                store32(metaclass + 0x28, 8, &ok);
                store32(metaclass + 0x2c, mem32(metadata + 0x2c, &ok), &ok);
            }
            cpu.r[0] = metadata;
        } else {
            cpu.r[0] = 0;
        }
        std::printf("[armv7] allocateGeneric%sMetadata(pattern=0x%08x, args=0x%08x) -> 0x%08x\n",
                    is_alloc_class ? "Class" : "Value", pattern, arguments, cpu.r[0]);
        return_to_caller(cpu);
        return true;
    }

    const uint32_t num_args = mem16(pattern + 8, &ok);
    uint32_t values[4] = {cpu.r[1], cpu.r[2], cpu.r[3], cpu.r[4]};
    if (which == 0) {
        const uint32_t argbuf = cpu.r[1];
        for (uint32_t i = 0; i < num_args && i < 4; ++i) values[i] = mem32(argbuf + i * 4, &ok);
    }
    std::string key(reinterpret_cast<const char*>(&pattern), sizeof pattern);
    for (uint32_t i = 0; i < num_args && i < 4; ++i) key.append(reinterpret_cast<const char*>(&values[i]), sizeof values[0]);
    uint32_t metadata = 0;
    auto found = g_generic_metadata.find(key);
    if (found != g_generic_metadata.end()) metadata = found->second;
    if (!metadata) {
        const uint32_t create = mem32(pattern, &ok);
        const uint32_t argbuf = ok && (which != 0 || !cpu.r[1]) ? guest_bump_alloc(16) : (which == 0 ? cpu.r[1] : 0);
        if (create && argbuf && (which != 0 || !cpu.r[1])) {
            for (uint32_t i = 0; i < 4; ++i) store32(argbuf + i * 4, values[i], &ok);
        }
        // The pattern's CreateFunction is a plain function pointer; bit 0 already carries the instruction set.
        metadata = static_cast<uint32_t>(call_guest_method(create, pattern, argbuf, nullptr, 0));
        if (!metadata) {
            // The creator needs more of the runtime than we can honour; a template copy still yields a usable record
            // with the right kind and descriptor, which is all the uniquing caller needs.
            uint32_t size = mem32(pattern + 4, &ok);
            const uint32_t address_point = mem16(pattern + 0xa, &ok);
            const uint32_t nargs = mem16(pattern + 8, &ok);
            const uint32_t args_bytes = nargs * 4;
            // Same rule as the allocator above: never copy less than the template's classSize, or the block's vtable
            // slots (metadata + 0x34) come out zero and a `blx` through one lands in the null page.
            const uint32_t tpl_class_size = mem32(pattern + kGenericMetaTemplateOffset + 0x24, &ok);
            if (ok && tpl_class_size > size && tpl_class_size <= 0x1000u) size = tpl_class_size;
            const uint32_t base = ok ? guest_bump_alloc(size + 0xc + args_bytes) : 0;
            if (base) {
                for (uint32_t i = 0; i + 4 <= size; i += 4)
                    store32(base + 0xc + args_bytes + i, mem32(pattern + kGenericMetaTemplateOffset + i, &ok), &ok);
                metadata = base + 0xc + args_bytes + address_point;
            }
        }
        if (metadata) g_generic_metadata[key] = metadata;
        std::printf("[armv7] getGenericMetadata(pattern=0x%08x) -> 0x%08x\n", pattern, metadata);
    }
    cpu.r[0] = metadata;
    return_to_caller(cpu);
    return true;
}

// Formats a guest printf-style format string. Arguments arrive in r3 and up, then spill onto the caller's stack, which
// is where %s/%d pull them from for the snprintf/sprintf shims.
std::string guest_format(uint32_t fmt_addr, Cpu& cpu, uint32_t first_arg) {
    const std::string fmt = guest_cstr(fmt_addr, 512);
    std::string out;
    uint32_t taken = 0;
    auto next_arg = [&]() -> uint32_t {
        bool ok = true;
        const uint32_t index = first_arg + taken++;
        const uint32_t v = index <= 3 ? cpu.r[index] : mem32(cpu.r[13] + 4 * (index - 4), &ok);
        return ok ? v : 0;
    };
    for (size_t i = 0; i < fmt.size(); ++i) {
        if (fmt[i] != '%') { out.push_back(fmt[i]); continue; }
        if (i + 1 < fmt.size() && fmt[i + 1] == '%') { out.push_back('%'); ++i; continue; }
        const size_t start = i;
        size_t j = i + 1;
        while (j < fmt.size() && std::strchr("-+ #0123456789.*hlLzjt", fmt[j])) ++j;
        if (j >= fmt.size()) break;
        const char conv = fmt[j];
        const std::string spec = fmt.substr(start, j - start + 1);
        const bool is_long = spec.find('l') != std::string::npos || spec.find('z') != std::string::npos ||
                             spec.find('j') != std::string::npos || spec.find('t') != std::string::npos;
        const bool is_short = spec.find('h') != std::string::npos;
        char buf[256];
        const uint32_t arg = next_arg();
        switch (conv) {
            case 'd': case 'i':
                if (is_long) std::snprintf(buf, sizeof buf, spec.c_str(), static_cast<long long>(static_cast<int32_t>(arg)));
                else if (is_short) std::snprintf(buf, sizeof buf, spec.c_str(), static_cast<int>(static_cast<int16_t>(arg)));
                else std::snprintf(buf, sizeof buf, spec.c_str(), static_cast<int32_t>(arg));
                break;
            case 'u': case 'x': case 'X': case 'o':
                if (is_long) std::snprintf(buf, sizeof buf, spec.c_str(), static_cast<unsigned long long>(arg));
                else std::snprintf(buf, sizeof buf, spec.c_str(), arg);
                break;
            case 'c': std::snprintf(buf, sizeof buf, spec.c_str(), static_cast<int>(arg & 0xFF)); break;
            case 'p': std::snprintf(buf, sizeof buf, "%08x", arg); break;
            case 's': std::snprintf(buf, sizeof buf, spec.c_str(), guest_cstr(arg, 512).c_str()); break;
            case 'n': buf[0] = 0; break;
            default: std::snprintf(buf, sizeof buf, "%%%c", conv); break;
        }
        out += buf;
        i = j;
    }
    return out;
}

// Swift's String._bridgeToObjectiveC: the guest value arrives as a one-byte-per-character buffer plus a count, and the
// host side needs a real NSString for any AppKit/Foundation call that follows.
uint32_t host_string_object(const std::string& text) {
    if (!armv7bridge::host_send || !armv7bridge::class_object) return 0;
    static std::deque<std::string> keepalive;
    keepalive.push_back(text);
    const uint32_t cls = static_cast<uint32_t>(armv7bridge::class_object("NSString"));
    const uint32_t obj =
        cls ? static_cast<uint32_t>(armv7bridge::host_send(cls, reinterpret_cast<uint64_t>("alloc"), nullptr, 0)) : 0;
    if (!obj) return 0;
    uint64_t arg = reinterpret_cast<uint64_t>(reinterpret_cast<uintptr_t>(keepalive.back().c_str()));
    return static_cast<uint32_t>(
        armv7bridge::host_send(obj, reinterpret_cast<uint64_t>("initWithUTF8String:"), &arg, 1));
}

// Swift's String._bridgeToObjectiveC: the guest value arrives as a one-byte-per-character buffer plus a count, and the
// host side needs a real NSString for any AppKit/Foundation call that follows.
uint32_t guest_string_to_host(uint32_t bytes, uint32_t length) {
    if (!bytes) return 0;
    const std::string text = (length && length < 0x100000) ? guest_bytes(bytes, length) : guest_cstr(bytes, 4096);
    return host_string_object(text);
}

// Swift's Int/Bool._bridgeToObjectiveC, boxed as an NSNumber (a pointer-width integer argument is the same register).
uint32_t guest_number_to_host(uint32_t value, bool boolean) {
    if (!armv7bridge::host_send || !armv7bridge::class_object) return 0;
    const uint32_t cls = static_cast<uint32_t>(armv7bridge::class_object("NSNumber"));
    if (!cls) return 0;
    const uint32_t obj =
        static_cast<uint32_t>(armv7bridge::host_send(cls, reinterpret_cast<uint64_t>("alloc"), nullptr, 0));
    if (!obj) return 0;
    uint64_t arg = boolean ? (value ? 1u : 0u) : value;
    const char* sel = boolean ? "initWithBool:" : "initWithInt:";
    return static_cast<uint32_t>(armv7bridge::host_send(obj, reinterpret_cast<uint64_t>(sel), &arg, 1));
}

std::string guest_bytes(uint32_t addr, size_t n) {
    std::string out;
    out.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        bool ok = true;
        out.push_back(static_cast<char>(mem8(addr + static_cast<uint32_t>(i), &ok)));
        if (!ok) break;
    }
    return out;
}

std::string guest_cstr(uint32_t addr, size_t max) {
    std::string out;
    for (size_t i = 0; i < max; ++i) {
        bool ok = true;
        const char ch = static_cast<char>(mem8(addr + static_cast<uint32_t>(i), &ok));
        if (!ok || !ch) break;
        out.push_back(ch);
    }
    return out;
}

// Loads the bundled Swift runtime (or any other armv7 dylib) into the same low arena. Its exports are recorded so the
// app's Swift imports bind to real runtime code instead of trampolines.
// Every runtime image, by value: the extra-image loader builds its Image in a loop scope, so a pointer into it would
// dangle by the time the conformance sections below are registered.
std::vector<Image> g_side_images;

// Each dylib is one image per app, however its dependents spell the path: a Mach-O load command names a framework by
// path relative to the bundle while the host list of overlays names the same file absolutely, and mapping both copies
// gives the runtime two sets of globals. Swift's protocol-conformance table, metadata cache and class registry are
// process globals, so a conformance registered in one copy can never answer a lookup that lands in the other - the
// lookup fails, and every bridge that asks "is this type bridged" then traps. The file's own bytes identify the image;
// identical content is the same dylib.
static std::unordered_map<uint64_t, uint32_t> g_side_by_content;

static uint64_t image_content_hash(const std::vector<uint8_t>& bytes) {
    uint64_t h = 1469598103934665603ull;
    for (uint8_t b : bytes) {
        h ^= b;
        h *= 1099511628211ull;
    }
    return h;
}

// Places a mapping at exactly `at` or reports failure: a side image must not drift to whatever address a plain mmap
// happens to choose, because its own fixups have already been computed against the base we report.
bool map_exact(uint32_t at, uint32_t span, void** out) {
    void* p = mmap(reinterpret_cast<void*>(static_cast<uintptr_t>(at)), span, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (p == MAP_FAILED) {
        p = mmap(reinterpret_cast<void*>(static_cast<uintptr_t>(at)), span, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) return false;
        if (reinterpret_cast<uintptr_t>(p) != at) { munmap(p, span); return false; }
    } else if (reinterpret_cast<uintptr_t>(p) != at) {
        munmap(p, span);
        return false;
    }
    *out = p;
    return true;
}

// A side image needs a free window below 4 GB that misses everything the loader already owns.
//
// The placement used to walk a fixed 0x10000000 stride from 0x21000000, so the third overlay asked for 0x41000000 -
// inside the guest heap window (0x40000000 + 64 MB) - the fourth for 0x51000000, which is the host runtime's object
// arena, and every later one fell through to map_fixed's plain-mmap fallback, which answers above 4 GB and fails. In a
// Calculator run that meant only libswiftFoundation and libswiftUIKit loaded: libswiftCoreGraphics (CGFloat's type
// metadata and its `Comparable` witness table), libswiftObjectiveC, libswiftDarwin and libswiftDispatch were missing,
// so `__TWPV12CoreGraphics7CGFloatSs10ComparableS_` bound to a loader code stub and `ldr r5, [r1, #4]; blx r5` read a
// zero slot and branched into the null page. Candidate windows are therefore checked against the mapped regions and
// against the host arena, and each is mapped at its exact address or skipped.
bool map_side_span(uint32_t span, uint32_t preferred, void** out) {
    auto free_window = [&](uint32_t at) {
        if (!at || at + span > 0x80000000u) return false;
        for (const Region& r : g_regions)
            if (at < r.hi && r.lo < at + span) return false;
        if (at < 0x60000000u && at + span > 0x50000000u) return false;   // host object arena
        return true;
    };
    if (free_window(preferred) && map_exact(preferred, span, out)) return true;
    struct Range { uint32_t lo, hi; };
    static const Range kRanges[] = {
        {0x22000000u, 0x2f000000u},   // between libswiftCore and the stub page
        {0x62000000u, 0x6f000000u},   // above the host arena, below the guest stack
        {0x74000000u, 0x7f000000u},   // above the guest stack window
    };
    for (const Range& rg : kRanges)
        for (uint32_t at = rg.lo; at + span <= rg.hi; at += 0x01000000u)
            if (free_window(at) && map_exact(at, span, out)) return true;
    // Last resort: any address, but only accept one below 4 GB (a 32-bit guest cannot name anything else).
    void* p = mmap(nullptr, span, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return false;
    if (reinterpret_cast<uintptr_t>(p) + span > 0x100000000ull) { munmap(p, span); return false; }
    *out = p;
    return true;
}

bool load_side_image(const char* path, uint32_t hint, std::vector<uint8_t>& store, Image& img) {
    std::FILE* f = std::fopen(path, "rb");
    if (!f) return false;
    std::fseek(f, 0, SEEK_END);
    const long n = std::ftell(f);
    std::rewind(f);
    if (n <= 0) { std::fclose(f); return false; }
    store.resize(static_cast<size_t>(n));
    const size_t got = std::fread(store.data(), 1, store.size(), f);
    std::fclose(f);
    if (got != store.size()) return false;

    uint32_t ro = 0, rs = 0, bo = 0, bs = 0, lo = 0, ls = 0;
    if (!parse(store.data(), store.size(), path, img, ro, rs, bo, bs, lo, ls)) return false;

    // Already mapped under another path: reuse that base so both names reach one set of globals. Nothing is copied and no
    // fixups are applied a second time - the mapping is already patched, and applying the slide twice would corrupt it.
    if (const auto dup = g_side_by_content.find(image_content_hash(store)); dup != g_side_by_content.end()) {
        img.base_addr = dup->second;
        img.base = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(img.base_addr));
        for (const auto& kv : img.defined) g_extern.emplace(kv.first, img.base_addr + (kv.second - img.min_vm));
        std::printf("[armv7] %s is already loaded at 0x%08x (same file): reusing that mapping%c", path, img.base_addr, 10);
        return true;
    }
    const uint32_t span = (img.span + kPage - 1) & ~(kPage - 1);
    void* map = nullptr;
    if (!map_side_span(span, hint, &map)) {
        std::fprintf(stderr, "[armv7] no free window below 4 GB for %s (span 0x%x)\n", path, span);
        return false;
    }
    img.base = static_cast<uint8_t*>(map);
    img.base_addr = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(map));
    for (const Segment& s : img.segments) {
        if (!s.filesize) continue;
        if (s.fileoff + s.filesize > store.size()) return false;
        std::memcpy(img.base + (s.vmaddr - img.min_vm), store.data() + s.fileoff, s.filesize);
    }
    g_regions.push_back({img.base_addr, img.base_addr + span, "side"});
    add_code_segments(img);
    for (const auto& kv : img.defined) g_extern.emplace(kv.first, img.base_addr + (kv.second - img.min_vm));
    dump_stub_map();
    std::printf("[armv7] runtime image %s at 0x%08x, %zu exports, %zu stubs\n", path, img.base_addr,
                img.defined.size(), img.stub_names.size());
    g_side_by_content.emplace(image_content_hash(store), img.base_addr);
    g_side_images.push_back(img);
    g_loaded_images.push_back(img);

    // The runtime has its own fixups (including its own stubs); resolve them the same way so a stub reachable from the
    // app's call path reports the symbol it wants instead of jumping into zeros.
    const uint32_t side_slide = img.base_addr - img.min_vm;
    size_t side_rebases = 0, side_binds = 0, side_missing = 0;
    if (!apply_rebases(img, store.data(), ro, rs, side_slide, &side_rebases)) return false;
    if (!apply_binds(img, store.data(), img.weak_off, img.weak_size, false, &side_binds, &side_missing)) return false;
    if (!apply_binds(img, store.data(), bo, bs, false, &side_binds, &side_missing)) return false;
    if (!apply_binds(img, store.data(), lo, ls, true, &side_binds, &side_missing)) return false;
    std::printf("[armv7] runtime image: %zu rebases, %zu binds, %zu unresolved\n", side_rebases, side_binds,
                side_missing);
    // After the fixups: a rebase or bind that also covers a lazy slot must not undo the empty-slot patch below.
    register_image_stubs(img);
    return true;
}

// Present only in the Android build: starts the real host UIKit application.
extern "C" int xnuroid_armv7_ui_main(int argc, char** argv, const char* delegate_name) __attribute__((weak));

int run_image(uint8_t* data, size_t size, const char* path) {
    Image img;
    uint32_t rebase_off = 0, rebase_size = 0, bind_off = 0, bind_size = 0, lazy_off = 0, lazy_size = 0;
    if (!parse(data, size, path, img, rebase_off, rebase_size, bind_off, bind_size, lazy_off, lazy_size)) return 1;
    if (!img.entry) { std::fprintf(stderr, "[armv7] no entry point\n"); return 1; }

    void* image_map = nullptr;
    uint32_t map_span = (img.span + kPage - 1) & ~(kPage - 1);
    if (!map_fixed(kImageHint, map_span, &image_map)) {
        std::fprintf(stderr, "[armv7] cannot reserve %u bytes below 4 GB for the image\n", map_span);
        return 1;
    }
    img.base = static_cast<uint8_t*>(image_map);
    img.base_addr = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(image_map));
    const uint32_t slide = img.base_addr - img.min_vm;

    for (const Segment& s : img.segments) {
        if (!s.filesize) continue;   // __TEXT legitimately starts at file offset 0
        if (s.fileoff + s.filesize > size) { std::fprintf(stderr, "[armv7] segment %s beyond file\n", s.name.c_str()); return 1; }
        std::memcpy(img.base + (s.vmaddr - img.min_vm), data + s.fileoff, s.filesize);
    }

    // Mapping assertion: the guest must see, at each segment's address, exactly the bytes the Mach-O tables put there.
    // Print the arithmetic actually used (min_vm, base_addr, slide) and compare memory against the file for every
    // file-backed segment plus the code addresses the cond-trace reported, so nothing has to be reasoned about by hand.
    if (std::getenv("LOADER_MAP_ASSERT")) {
        auto word_at = [](const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; };
        const uint64_t data_end_off = size;
        std::printf("[map] min_vm=0x%x base=0x%x slide=0x%x span=0x%x\n", img.min_vm, img.base_addr, slide, img.span);
        for (const Segment& s : img.segments) {
            if (s.filesize < 8) continue;
            const uint8_t* dst = img.base + (s.vmaddr - img.min_vm);
            const uint32_t gf = word_at(dst), ff = word_at(data + s.fileoff);
            const uint32_t gl = word_at(dst + s.filesize - 4), fl = word_at(data + s.fileoff + s.filesize - 4);
            std::printf("[map] %-12s vmaddr=0x%06x fileoff=0x%06x dst=base+0x%06x guest_addr=0x%08x  first mem=%08x file=%08x %s  last mem=%08x file=%08x %s\n",
                        s.name.c_str(), s.vmaddr, s.fileoff, s.vmaddr - img.min_vm, (s.vmaddr - img.min_vm) + img.base_addr,
                        gf, ff, gf == ff ? "OK" : "MISMATCH", gl, fl, gl == fl ? "OK" : "MISMATCH");
        }
        // Every file-backed section, sampled at its first, middle and last word: guest memory is read through mem32 (the
        // path the interpreter uses) and compared with the file bytes that the section's own segment tables say belong
        // at that vma. No vma is assumed here - the section list decides what is probed.
        for (const Section& s : img.sections) {
            if (s.size < 4 || !s.addr) continue;
            const Segment* host = nullptr;
            for (const Segment& seg : img.segments)
                if (s.addr >= seg.vmaddr && s.addr < seg.vmaddr + seg.vmsize) { host = &seg; break; }
            if (!host) continue;
            const uint32_t in_seg = s.addr - host->vmaddr;
            if (host->fileoff + in_seg + s.size > data_end_off) continue;
            const uint32_t samples[3] = {0u, (s.size / 2u) & ~3u, (s.size > 4 ? (s.size - 4u) & ~3u : 0u)};
            std::printf("[map] section %-12s %-16s vma=0x%06x size=0x%05x", s.seg.c_str(), s.name.c_str(), s.addr,
                        s.size);
            int bad = 0;
            for (uint32_t k = 0; k < 3; ++k) {
                const uint32_t guest = img.base_addr + (s.addr - img.min_vm) + samples[k];
                const uint32_t memw = word_at(img.base + (s.addr - img.min_vm) + samples[k]);
                const uint32_t filew = word_at(data + host->fileoff + in_seg + samples[k]);
                if (memw != filew) ++bad;
                std::printf(" [%#x guest=%08x mem=%08x file=%08x %s]", samples[k], guest, memw, filew,
                            memw == filew ? "OK" : "MISMATCH");
            }
            std::printf(" %s\n", bad ? "FAIL" : "VERIFIED");
        }
    }

    void* stub_map = nullptr;
    if (!map_fixed(kStubHint, kPage, &stub_map)) { std::fprintf(stderr, "[armv7] cannot reserve stub page\n"); return 1; }
    void* stack_map = nullptr;
    if (!map_fixed(kStackHint, kStackSize, &stack_map)) { std::fprintf(stderr, "[armv7] cannot reserve stack\n"); return 1; }

    g_regions.push_back({img.base_addr, img.base_addr + map_span, "image"});
    void* heap_map = nullptr;
    if (!map_fixed(g_heap_base, kHeapSize, &heap_map)) {
        // The preferred window is taken often enough to matter: this process's own image and allocator are both tens
        // of megabytes and land wherever ASLR puts them. The guest only ever sees heap addresses the loader hands it,
        // so any free one-megabyte window below the UI arena will do.
        for (uint32_t probe = kHeapDefault + 0x04000000u; probe < 0x60000000u && !heap_map; probe += 0x04000000u) {
            if (map_fixed(probe, kHeapSize, &heap_map)) {
                g_heap_base = probe;
                std::fprintf(stderr, "[armv7] guest heap moved to 0x%08x (0x%08x is taken)\n", probe, kHeapDefault);
            }
        }
    }
    if (!heap_map) { std::fprintf(stderr, "[armv7] cannot reserve guest heap\n"); return 1; }
    g_regions.push_back({kStubHint, kStubHint + kPage, "stubs"});
    g_regions.push_back({g_heap_base, g_heap_base + kHeapSize, "heap"});
    g_regions.push_back({kStackHint, kStackHint + kStackSize, "stack"});
    // Marshalling only: host code asks which 32-bit values the guest can name itself, so a host object crosses the
    // boundary as its own address only when that address is inside one of these regions and as a minted handle
    // otherwise. This is not a frame, sp or stop rule; nothing here inspects the guest's execution state.
    app::set_guest_address_predicate([](uint32_t a) { return region_at(a) != nullptr; });
    // Guest-visible C strings: the host string model copies its UTF-8 bytes here instead of handing the guest a
    // host-heap pointer it cannot read.
    if (app_set_guest_alloc) {
        app_set_guest_alloc(+[](uint32_t n) -> uint32_t {
            const uint32_t need = (n + 7u) & ~7u;
            if (g_heap_used + need > kHeapSize) return 0;
            const uint32_t base = g_heap_base + g_heap_used;
            g_heap_used += need;
            bool ok = true;
            for (uint32_t i = 0; i < need; i += 4) store32(base + i, 0, &ok);
            return base;
        });
    }
    app::set_guest_u32_reader([](uint32_t a, uint32_t* out) {
        bool ok = true;
        const uint32_t v = mem32(a, &ok);
        if (!ok) return false;
        *out = v;
        return true;
    });
    add_code_segments(img);

    // Optional side image: the app bundle ships the armv7 Swift runtime. When it is present, Swift imports bind to it.
    std::vector<uint8_t> side_store;
    if (const char* side = std::getenv("LOADER_ARMV7_SWIFTCORE"); side && *side) {
        Image side_img;
        if (!load_side_image(side, 0x20000000u, side_store, side_img))
            std::fprintf(stderr, "[armv7] could not load %s; Swift imports stay stubs\n", side);
        else {
            auto it = g_extern.find("_swift_once");
            if (it != g_extern.end()) g_swift_once = it->second;
            static const char* const kRefcountNames[] = {"_swift_retain",          "_swift_release",
                                                         "_swift_retain_n",        "_swift_release_n",
                                                         "_swift_unknownRetain",   "_swift_unknownRelease",
                                                         "_swift_tryRetain",       "_swift_bridgeObjectRetain",
                                                         "_swift_bridgeObjectRelease", "_swift_allocObject",
                                                         "_swift_getInitializedObjCClass"};
            for (const char* rn : kRefcountNames) {
                auto ri = g_extern.find(rn);
                if (ri != g_extern.end()) g_runtime_entries[ri->second & ~1u] = rn;
            }
            // The same is true of the runtime entry points the loader already models at the import stubs: the app's
            // calls bind to the bundled runtime's own addresses, so they ran the real libswiftCore code instead of
            // the modelled answer. `_swift_getExistentialTypeMetadata` is the one that matters most: the real one
            // builds its result through MetadataCache/ConcurrentList, and its Thumb-2 frame is deep enough that the
            // guest abandoned it with a stack slot holding an object pointer. Answer it here, as the stub does.
            static const char* const kModelledNames[] = {"_swift_getExistentialTypeMetadata", "_swift_once",
                                                         "_swift_allocObjectWithTask",
                                                         // The app's buffer factory binds to the bundled runtime's export,
                                                         // whose slow allocator answers 0 in this process; the modelled
                                                         // answer is the arena buffer with its two-word HeapObject
                                                         // header (isa + refCount = 1).
                                                         "_swift_bufferAllocate",
                                                         // The app binds malloc_size to the bundled runtime's own
                                                         // export; it must answer the same sizes the modelled
                                                         // allocators recorded, not 0.
                                                         "_swift_malloc_size", "_malloc_size",
                                                         // The bundled runtime answers this through its
                                                         // Lazy<MetadataCache<ObjCClassCacheEntry>>, which is C++
                                                         // (std::__call_once, llvm::function_ref, ConcurrentMap) and
                                                         // derailed the interpreter: a frame pop returned a heap
                                                         // object as the pc and the guest executed it as code. The
                                                         // answer is the class object for the metadata it was given,
                                                         // and this loader maps a guest class_t to its host class on
                                                         // every message send anyway, so identity is exact here.
                                                         "_swift_getObjCClassMetadata",
                                                         // The bundled runtime stores an `unowned` reference as an
                                                         // UnownedTable entry pointer with bit 0 set (its own C++
                                                         // side table). This model keeps every object alive, so a weak
                                                         // slot is a plain strong pointer; running the real table code
                                                         // here hands the encoded entry (0x5001c201) back as if it were
                                                         // the object, and the guest then messages it.
                                                         "_swift_unknownWeakInit", "_swift_unknownWeakAssign",
                                                         "_swift_unknownWeakLoadStrong", "_swift_unknownWeakDestroy",
                                                         // The four Copy/Take forms are what an initialiser uses to
                                                         // move a fresh object into an `unowned` slot. Left to the
                                                         // bundled runtime they build its native side table and
                                                         // store the encoded pointer (bit 0 set), which then reads
                                                         // back as 0x5001c201 for an object at 0x5001c200.
                                                         "_swift_unknownWeakCopyInit",
                                                         "_swift_unknownWeakCopyAssign",
                                                         "_swift_unknownWeakTakeInit",
                                                         "_swift_unknownWeakTakeAssign"};
            for (const char* rn : kModelledNames) {
                auto ri = g_extern.find(rn);
                if (ri != g_extern.end()) g_runtime_entries[ri->second & ~1u] = rn;
            }
            std::printf("[armv7] runtime entry points answered in host code: %zu\n", g_runtime_entries.size());
            static const char* const kGenericNames[5] = {"_swift_getGenericMetadata", "_swift_getGenericMetadata1",
                                                         "_swift_getGenericMetadata2", "_swift_getGenericMetadata3",
                                                         "_swift_getGenericMetadata4"};
            for (int k = 0; k < 5; ++k) {
                auto gi = g_extern.find(kGenericNames[k]);
                if (gi != g_extern.end()) g_swift_generic_meta[k] = gi->second;
            }
            auto av = g_extern.find("_swift_allocateGenericValueMetadata");
            if (av != g_extern.end() && !std::getenv("LOADER_ARMV7_REAL_GENERIC")) g_swift_alloc_generic_value = av->second;
            auto ac = g_extern.find("_swift_allocateGenericClassMetadata");
            if (ac != g_extern.end() && !std::getenv("LOADER_ARMV7_REAL_GENERIC")) g_swift_alloc_generic_class = ac->second;
            std::printf("[armv7] swift runtime hooks: generic=%u/%08x/%08x alloc=%08x class=%08x\n", (unsigned)g_extern.count("_swift_getGenericMetadata"),
                        g_swift_generic_meta[0], g_swift_generic_meta[1], g_swift_alloc_generic_value, g_swift_alloc_generic_class);
            // The runtime's own Objective-C/Swift classes (SwiftObject, _DictionaryStorage, the bridged collection
            // types) are allocated by guest code from this image, so their class_t addresses reach the host runtime as
            // isas. Registering them here is what makes `isa 0x…201c5fe0` (a libswiftCore metadata pointer) resolve
            // instead of being reported as a bad isa.
            if (!std::getenv("LOADER_ARMV7_NO_SIDE_CLASSES")) scan_classes(side_img);
        }
    }

    // Additional runtime images: LOADER_ARMV7_DYLIBS is a ':'-separated list of dylibs the Swift overlay needs
    // (Foundation, ObjectiveC, ...). Each gets its own base below 4 GB and their exports bind app imports.
    if (const char* extra = std::getenv("LOADER_ARMV7_DYLIBS"); extra && *extra) {
        // Preferred windows only: map_side_span moves an image that would land on the heap, the host object arena or
        // another image, instead of letting the whole overlay fail to load (see the comment on map_side_span).
        uint32_t next_hint = 0x22000000u;
        std::string list(extra);
        size_t at = 0;
        while (at <= list.size()) {
            const size_t sep = list.find(':', at);
            const std::string one = list.substr(at, sep == std::string::npos ? std::string::npos : sep - at);
            at = (sep == std::string::npos) ? list.size() + 1 : sep + 1;
            if (one.empty()) continue;
            std::vector<uint8_t> store;
            Image extra_img;
            // Each extra dylib asks for the next window; the placer skips windows that are already owned, so a
            // collision costs one candidate instead of the whole overlay.
            const uint32_t hint = next_hint;
            next_hint += 0x01000000u;
            if (!load_side_image(one.c_str(), hint, store, extra_img)) {
                std::fprintf(stderr, "[armv7] could not load %s (base hint 0x%08x)\n", one.c_str(), hint);
                continue;
            }
            scan_classes(extra_img);
        }
    }

    size_t rebases = 0, binds = 0, missing = 0;
    if (!apply_rebases(img, data, rebase_off, rebase_size, slide, &rebases)) return 1;
    for (const Segment& s : img.segments)
        if (s.vmaddr == img.min_vm) {
            std::printf("[armv7] mapped %s at 0x%08x (span 0x%x), slide 0x%08x\n", s.name.c_str(), img.base_addr,
                        map_span, slide);
        }
    if (!apply_binds(img, data, img.weak_off, img.weak_size, false, &binds, &missing)) return 1;
    if (!apply_binds(img, data, bind_off, bind_size, false, &binds, &missing)) return 1;
    if (!apply_binds(img, data, lazy_off, lazy_size, true, &binds, &missing)) return 1;
    register_image_stubs(img);

    const uint32_t entry_va = img.entry;
    img.entry = img.base_addr + (entry_va - img.min_vm);
    std::printf("[armv7] %zu rebases, %zu binds, %zu import stubs (%zu skipped)\n", rebases, binds, g_stubs.size(),
                missing);
    g_loaded_images.push_back(img);
    scan_classes(img);
    // LOADER_ARMV7_META_DUMP=0x10105998,0x101050c8: dump class metadata words after the fixups, so a slot the guest reads
    // can be compared with what the image says it should contain.
    if (const char* meta_env = std::getenv("LOADER_ARMV7_META_DUMP"); meta_env && *meta_env) {
        std::string list(meta_env);
        size_t at = 0;
        while (at <= list.size()) {
            const size_t sep = list.find(',', at);
            const std::string one = list.substr(at, sep == std::string::npos ? std::string::npos : sep - at);
            at = (sep == std::string::npos) ? list.size() + 1 : sep + 1;
            if (one.empty()) continue;
            const uint32_t base = static_cast<uint32_t>(std::strtoul(one.c_str(), nullptr, 16));
            if (!base) continue;
            std::printf("[meta-dump] %08x:", base);
            for (uint32_t i = 0; i < 0x60; i += 4) {
                bool mok = true;
                const uint32_t v = mem32(base + i, &mok);
                const char* mark = !mok ? "!" : (v && is_guest_imp(v) ? "*" : "");   // * = points into guest code
                std::printf(" %08x%s", v, mark);
            }
            std::printf("\n");
        }
    }
    std::printf("[armv7] entry 0x%08x (%s)\n", img.entry, img.entry_thumb ? "Thumb" : "ARM");
    if (img.entry_thumb) {
        std::printf("[armv7] stopped: Thumb entry is not implemented yet\n");
        return 1;
    }

    Cpu cpu;
    g_cpu = &cpu;
    armv7bridge::is_imp = &is_guest_imp;
    armv7bridge::send = &call_guest_method;
    armv7bridge::add_region = &add_guest_region;
    // Objects the app built before this point sit in below-4GB blocks the interpreter has not heard of; register them or
    // the first guest store into one of those objects stops the run as "outside guest memory".
    app::low_arena_ranges(&add_guest_region);
    armv7bridge::guest_super = &guest_super_for;
    cpu.thumb = (img.entry & 1) != 0;
    cpu.r[15] = img.entry & ~1u;
    cpu.r[14] = 0xFFFFFFFEu;
    cpu.r[13] = kStackHint + kStackSize - 64;
    cpu.r[0] = 1;  // argc; no argv yet
    // A Swift image publishes its protocol conformances in its own conformance section, and dyld's image load hands that
    // range to the runtime, which is what makes swift_conformsToProtocol able to find a witness table for the overlay's
    // own types (Dictionary/String _bridgeToObjectiveC traps without it). Register each runtime image's section through
    // the runtime's own exported registration entry point, exactly as an image's initialiser would.
    uint32_t reg = 0;
    if (const auto cf = g_extern.find("_swift_conformsToProtocol"); cf != g_extern.end()) g_conforms_fn = cf->second;
    for (const char* nm : {"_swift_registerProtocolConformances", "swift_registerProtocolConformances"}) {
        auto it = g_extern.find(nm);
        if (it != g_extern.end()) { reg = it->second; break; }
    }
    if (reg) {
        for (const Image& im : g_side_images) {
            for (const Section& s : im.sections) {
                if (s.name.rfind("__swift1_proto", 0) != 0) continue;
                const uint32_t begin = im.base_addr + (s.addr - im.min_vm);
                const uint32_t end = begin + s.size;
                if (std::getenv("LOADER_ARMV7_CALL_TRACE")) {
                    for (uint32_t r = 0; r + 12 <= s.size && r < 72u; r += 12) {
                        const uint32_t at = begin + r;
                        bool rok = true;
                        const uint32_t w0 = mem32(at, &rok), w1 = mem32(at + 4, &rok), w2 = mem32(at + 8, &rok);
                        std::printf("[conforms] record=0x%08x words=%08x %08x %08x proto=0x%08x witness=0x%08x type=0x%08x%c", at, w0,
                                    w1, w2, at + w0, at + 4 + w1, at + 8 + w2, 10);
                    }
                }
                std::printf("[conformance] image 0x%08x section %s 0x%08x..0x%08x (%u records) via 0x%08x\n",
                            im.base_addr, s.name.c_str(), begin, end, s.size / 12, reg);
                // The range reaches the runtime from the runtime itself: dyld's add-image callback (_addImage, entered
                // through __dyld_register_func_for_add_image) calls _getsectiondata for every image and registers these
                // bytes. Registering them from here instead ran before the runtime's lazy initialisation, so the entries
                // landed in state that initialisation then rebuilt: every lookup saw an empty list and answered 0 without
                // touching a record.
                g_conformance_ranges.emplace_back(begin, end);
            }
        }
    } else {
        std::printf("[conformance] runtime exposes no swift_registerProtocolConformances; sections left unregistered\n");
    }
    std::printf("[armv7] executing guest code...\n");

    const char* trace_env = std::getenv("LOADER_ARMV7_TRACE");
    const int trace = trace_env ? std::atoi(trace_env) : 12;
    if (const char* watch_env = std::getenv("LOADER_ARMV7_WATCH"))
        g_watch = static_cast<uint32_t>(std::strtoul(watch_env, nullptr, 16));
    if (const char* watchv_env = std::getenv("LOADER_ARMV7_WATCH_VALUE"))
        g_watch_value = static_cast<uint32_t>(std::strtoul(watchv_env, nullptr, 16));
    const char* steps_env = std::getenv("LOADER_ARMV7_STEPS");
    const uint64_t budget = steps_env ? std::strtoull(steps_env, nullptr, 0) : 2000000ull;

        Stop stop;
    uint64_t steps = 0;
    auto describe = [](uint32_t v) {
        const char* n = stub_name(v);
        return n ? std::string(n) : std::string();
    };

    // Runs a guest function to its return address. Used by the Swift runtime shim below.
    [[maybe_unused]] auto call_guest = [&](uint32_t fn, uint32_t ctx) -> bool {
        const uint32_t ret = 0xFFFFFFF0u;
        bool mapped = false;
        for (const auto& range : g_code_ranges)
            if (fn >= range.first && fn < range.second) mapped = true;
        if (!mapped) {
            // An initializer the app imported but this loader answers with a stub: the address is a trampoline that
            // returns nil, not guest code, so there is nothing to execute. Running it through the emulator can only
            // fault, and the guest's own state is exactly what a nil-returning shim would leave behind, so treat the
            // call as done and let the app continue.
            if (const char* n = stub_name(fn)) {
                std::printf("[armv7] call_guest: 0x%08x is the stub for %s; treating the initializer as a no-op\n", fn, n);
                return true;
            }
            // Otherwise it is a runtime-built thunk or a corrupt pointer: say what the address is, since the stop looks
            // the same either way.
            std::fprintf(stderr, "[armv7] call_guest: 0x%08x is in no code range (%zu ranges, heap=%s)\n", fn,
                         g_code_ranges.size(), in_regions(fn, 4) ? "yes" : "no");
            for (const auto& r : g_code_ranges)
                std::fprintf(stderr, "[armv7]   code range 0x%08x-0x%08x\n", r.first, r.second);
            stop.reason = "initializer address outside every loaded image";
            return false;
        }
        const uint32_t saved_lr = cpu.r[14], saved_pc = cpu.r[15];
        cpu.r[0] = ctx;
        cpu.r[14] = ret;
        cpu.thumb = (fn & 1) != 0;
        cpu.r[15] = fn & ~1u;
        while (cpu.r[15] != ret) {
            if (steps >= budget) { stop.reason = "instruction budget inside initializer"; return false; }
            if (!g_host_ranges.empty() && in_host_object_block(cpu.r[15] & ~1u)) {
                static char branch_note[192];
                std::snprintf(branch_note, sizeof branch_note,
                              "branch into host object memory inside initializer at pc=0x%08x lr=0x%08x r0=0x%08x r1=0x%08x r2=0x%08x",
                              cpu.r[15], cpu.r[14], cpu.r[0], cpu.r[1], cpu.r[2]);
                stop.hit = true;
                stop.reason = branch_note;
                return false;
            }
            if (const char* n = stub_name(cpu.r[15])) { stop.hit = true; stop.reason = n; return false; }
            const bool ran = cpu.thumb ? step_thumb(cpu, stop) : step(cpu, stop);
            if (!ran) return false;
            ++steps;
        }
        cpu.r[14] = saved_lr;
        cpu.r[15] = saved_pc;
        // The caller's mode comes from its return address, not from `saved_thumb`. `saved_thumb` described the *stub* we
        // were standing on: an import stub is `ldr pc, [pc, #imm]`, and the runtime export it loads is an odd (Thumb)
        // address, so `cpu.thumb` was true there even when the caller was ARM app code. EABI keeps the caller's mode in
        // bit 0 of lr (Thumb callers set it), so returning through lr restores the right decoder.
        cpu.thumb = (saved_lr & 1) != 0;
        return true;
    };

    // _swift_once(token, function, context): the runtime's own implementation uses dispatch_once, so keep running it
    // here and call the initializer directly. Works whether the call landed on a stub or on the real runtime export.
    auto handle_swift_once = [&]() -> bool {
        const uint32_t token = cpu.r[0], fn = cpu.r[1], ctx = cpu.r[2];
        if (std::getenv("LOADER_ARMV7_CALL_TRACE"))
            std::printf("[swift_once-real] token=0x%08x fn=0x%08x ctx=0x%08x caller_lr=0x%08x\n", token, fn, ctx,
                        cpu.r[14]);
        bool ok = true;
        const uint32_t before = mem32(token, &ok);
        if (!ok) {
            // A token whose pointer slot never got rebased reads as token 0, which is unmapped: the initializer below
            // would never run and the global it publishes stays 0. This app's keypad metric is one of those globals,
            // and an uninitialised one made every key label's frame -nan (run 144). Run it once per initializer.
            static std::unordered_set<uint32_t> ran_unreadable;
            if (ran_unreadable.insert(fn).second) {
                std::printf("[armv7] swift_once -> token %#x unreadable, running initializer %#x once\n", token, fn);
                // An initializer is guest code like any other call: it runs through the same entry path so it owns a stack
                // region of its own. Running it on the caller's stack let its frames overwrite the caller's live ones.
                call_guest_method(fn, ctx, 0, nullptr, 0);
            }
        } else if (std::getenv("LOADER_SWIFT_GLOBAL_TRACE")) {
            // Diagnostic for a global that publishes a computed metric (this app's keypad size): print the token, the
            // initializer and the published word, so a zero metric can be traced to its source.
            const uint32_t before_val = mem32(0x10CA4Cu + 0xFFFC000u, &ok);
            std::printf("[swift-global] token=%#x fn=%#x before=%#x value=%#x sel=%#x\n", token, fn, before,
                        ok ? before_val : 0xffffffffu, mem32(0x10CC34u + 0xFFFC000u, &ok));
        } else if (before == 0) {
            store32(token, 1, &ok);
            std::printf("[armv7] swift_once -> running initializer 0x%08x\n", fn);
            const uint64_t at = steps;
            if (!ok) return false;
            call_guest_method(fn, ctx, 0, nullptr, 0);
            std::printf("[armv7] swift_once -> initializer returned after %llu instructions\n",
                        static_cast<unsigned long long>(steps - at));
        }
        cpu.r[0] = 0;
        const uint32_t ret = cpu.r[14];
        if (ret == 0 || ret == 0xFFFFFFFEu || ret == 0xFFFFFFF0u || stub_name(ret)) {
            stop.reason = "_swift_once has no usable return address";
            return false;
        }
        // As in call_guest: return to the caller in the mode its lr encodes, never in the stub's mode.
        cpu.thumb = (ret & 1) != 0;
        cpu.r[15] = ret & ~1u;
        ++steps;
        return true;
    };

    while (true) {
        const uint32_t pc = cpu.r[15];
        note_executing_data(pc, cpu.r[14], cpu.r[13]);
        if (pc >= kStubHint && pc < kStubHint + kPage && std::getenv("LOADER_ARMV7_STUB_LOG")) {
            static std::unordered_set<uint32_t> said;
            if (said.size() < 40 && said.insert(pc).second)
                std::printf("[stub-page] pc=%08x name=%s code=%d lr=%08x\n", pc,
                            stub_name(pc) ? stub_name(pc) : "(none)", pc_is_code(pc) ? 1 : 0, cpu.r[14]);
        }
        if (static_cast<int>(steps) < trace) {
            bool tok = true;
            const uint32_t word = cpu.thumb ? mem16(pc, &tok) : mem32(pc, &tok);
            std::printf("[armv7] %c%08llx  %08x  r0=%08x r1=%08x r12=%08x sp=%08x lr=%08x\n", cpu.thumb ? 'T' : 'A',
                        static_cast<unsigned long long>(pc), word, cpu.r[0], cpu.r[1], cpu.r[12], cpu.r[13], cpu.r[14]);
        }

        if (g_swift_once && ((pc | 1u) == (g_swift_once | 1u))) {
            if (!handle_swift_once()) break;
            continue;
        }
        if (handle_swift_runtime(cpu)) { ++steps; continue; }

        if (const char* iname = image_stub_name(pc)) {
            if (std::getenv("LOADER_ARMV7_STUB_LOG")) {
                bool lok = true;
                const uint32_t sins = cpu.thumb ? 0u : mem32(pc, &lok);
                const uint32_t sslot = pc + 8u + (sins & 0xFFFu);
                std::printf("[image stub] %s at %08x lr=%08x r0=%08x insn=%08x slot=%08x val=%08x\n", iname, pc,
                            cpu.r[14], cpu.r[0], sins, sslot, (sins & 0xFFFFF000u) == 0xE59FF000u ? mem32(sslot, &lok) : 0u);
            }
            if (std::getenv("LOADER_IMAGE_STUB_CALLS") && handle_image_stub(cpu, iname)) { ++steps; continue; }
        }
        // A pc inside the host stub page is an import that was reached as code: the page holds no instructions, so running
        // it walked zeroed memory and derailed the caller into unrelated trap thunks. A named slot is dispatched by the
        // import handler below; an unnamed one has no implementation to reach, so stop with the slot named instead.
        if (pc >= kStubHint && pc < kStubHint + kPage && !stub_name(pc)) {
            static std::unordered_set<uint32_t> said;
            if (said.size() < 32 && said.insert(pc).second) {
                bool wok = true;
                std::printf("[stub-page] exec pc=%08x word=%08x lr=%08x\n", pc, mem32(pc, &wok), cpu.r[14]);
            }
            stop.reason = "execution reached an unnamed stub slot with no implementation";
            break;
        }
        // Swift imports bind to the bundled runtime's own export addresses, so the app's retain/release/alloc calls
        // run real libswiftCore code that dereferences object+0 as Swift metadata. Our objects are host UIKit/arena
        // objects, and this app also passes sentinels such as -1 through these calls; answer them by name as usual.
        if (!g_runtime_entries.empty()) {
            auto re = g_runtime_entries.find(pc & ~1u);
            if (re != g_runtime_entries.end() && handle_stub_keep_callee(cpu, re->second)) { ++steps; continue; }
        }
        if (const char* name = stub_name(pc)) {
            if (std::getenv("LOADER_ARMV7_STUB_LOG"))
                std::printf("[stub] %s lr=%08x r0=%08x\n", name, cpu.r[14], cpu.r[0]);
            if (!std::strcmp(name, "_swift_once")) {
                if (!handle_swift_once()) break;
                continue;
            }
            if (!std::strcmp(name, "_objc_msgSendSuper2")) { send_preserving_sp(cpu, true); ++steps; continue; }
            if (!std::strcmp(name, "_objc_msgSend")) { send_preserving_sp(cpu, false); ++steps; continue; }
            if (!std::strcmp(name, "_objc_msgSend_stret")) { handle_stret(cpu); ++steps; continue; }
            if (is_noop_retain(name)) { debug_odd_object(name, cpu, cpu.r[0]); return_to_caller(cpu); ++steps; continue; }
            // ObjectiveC.ObjCBool(Bool): a one-instruction Swift function in the overlay dylibs that a UIKit setter
            // (`editable`, `selectable`) calls through an import this loader leaves as a stub. Answering it here keeps
            // the guest's own control flow intact: ObjCBool is Int8, returned in r0.
            if (std::strstr(name, "convertBoolToObjCBool")) {
                cpu.r[0] = cpu.r[0] ? 1u : 0u;
                return_to_caller(cpu);
                ++steps;
                continue;
            }
            if (handle_image_stub(cpu, name)) { ++steps; continue; }
            if (handle_stub_keep_callee(cpu, name)) { ++steps; continue; }
            if (!std::strcmp(name, "_UIApplicationMain")) {
                const uint32_t argc = cpu.r[0];
                const uint32_t argv = cpu.r[1];
                std::string delegate;
                if (is_guest_string(cpu.r[3])) delegate = guest_cstr(cpu.r[3] + 16);
                std::printf("[armv7] UIApplicationMain(argc=%u, argv=0x%08x, principal=0x%08x, delegate=\"%s\")\n", argc,
                            argv, cpu.r[2], delegate.c_str());
                int rc = 0;
                if (xnuroid_armv7_ui_main) {
                    rc = xnuroid_armv7_ui_main(static_cast<int>(argc),
                                               reinterpret_cast<char**>(static_cast<uintptr_t>(argv)),
                                               delegate.c_str());
                } else {
                    std::printf("[armv7] host UIKit startup is not linked in this build\n");
                }
                cpu.r[0] = static_cast<uint32_t>(rc);
                return_to_caller(cpu);
                ++steps;
                continue;
            }
            if (!std::strcmp(name, "_NSStringFromClass")) {
                // The classic main() hands this name to UIApplicationMain as the principal class.
                uint32_t cls = cpu.r[0];
                auto it = g_class_names.find(cls);
                if (it == g_class_names.end()) it = g_class_names.find(cls - 2);   // Swift metadata is class_t + 2
                const std::string name = it != g_class_names.end() ? it->second : "Calculator.AppDelegate";
                const uint32_t text = make_guest_string(name);
                std::printf("[armv7] NSStringFromClass(0x%08x) -> \"%s\"\n", cls, name.c_str());
                cpu.r[0] = text;
                return_to_caller(cpu);
                ++steps;
                continue;
            }
            // A Swift class object *is* its Objective-C class once the runtime has initialized it, so the metadata
            // pointer the guest passes comes straight back as the Class. Answering zero would send the app's messages
            // to nil and unwind silently, which looks like a missing class rather than a missing shim.
            if (!std::strcmp(name, "_swift_getInitializedObjCClass")) {
                std::printf("[armv7] _swift_getInitializedObjCClass(0x%08x) -> same\n", cpu.r[0]);
                return_to_caller(cpu);
                ++steps;
                continue;
            }
            if (!std::strcmp(name, "_swift_retain") || !std::strcmp(name, "_swift_release")) {
                const uint32_t ret = cpu.r[14];
                if (ret == 0 || ret == 0xFFFFFFFEu || ret == 0xFFFFFFF0u || stub_name(ret)) {
                    stop.reason = std::string(name) + " has no usable return address";
                    break;
                }
                cpu.r[15] = ret;
                ++steps;
                continue;
            }
            if (stub_survey()) {
                std::printf("[stub-survey] %s lr=0x%08x r0=0x%08x r1=0x%08x r2=0x%08x -> 0\n", name, cpu.r[14], cpu.r[0],
                            cpu.r[1], cpu.r[2]);
                cpu.r[0] = 0;
                return_to_caller(cpu);
                ++steps;
                continue;
            }
            stop.hit = true;
            stop.reason = name;
            break;
        }

        if (steps >= budget) { stop.reason = "instruction budget exhausted"; break; }
        const uint32_t sp_before = cpu.r[13], at_pc = cpu.r[15], at_lr = cpu.r[14];
        note_conforms_request(at_pc, cpu.r[0], cpu.r[1], cpu.r[14]);
        note_conforms_return(at_pc, cpu.r[0]);
        g_in_guest_step = true;
        const bool ran = cpu.thumb ? step_thumb(cpu, stop) : step(cpu, stop);
        g_in_guest_step = false;
        note_sp_step(at_pc, at_lr, sp_before, cpu.r[13]);
        note_boundary(at_pc, cpu.r[15], at_lr, sp_before, cpu.r[13]);
        if (!ran) break;
        {
            std::string why;
            if (!note_frame_step(at_pc, sp_before, cpu.r[13], why)) {
                stop.hit = true;
                stop.reason = why;
                break;
            }
        }
        ++steps;
    }

    if (stop.hit) {
        std::printf("[armv7] sign of life: ran %llu guest instructions, then called %s\n",
                    static_cast<unsigned long long>(steps), stop.reason.c_str());
        for (int i = 0; i < 4; ++i) {
            const std::string named = describe(cpu.r[i]);
            std::printf("[armv7]   r%d = 0x%08x%s\n", i, cpu.r[i], named.empty() ? "" : ("  (" + named + ")").c_str());
        }
    } else
        std::printf("[armv7] stopped after %llu instructions: %s (pc=0x%08x)\n",
                    static_cast<unsigned long long>(steps), stop.reason.c_str(), cpu.r[15]);
    report_guest_context(cpu);
    return stop.hit ? 0 : 1;
}

}  // namespace armv7
