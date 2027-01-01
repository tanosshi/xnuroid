#include <set>
#include <mutex>
// App-mode Objective-C runtime: classes (guest + native), selectors, dispatch, reference counting, autorelease
// pools, weak references, associated objects, blocks and the objc_* / class_* C API the guest imports.
#include "app.hpp"

#include <dlfcn.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <unistd.h>

#include <cstdarg>
#include <cstdlib>
#include <set>
#include <shared_mutex>
#include <unordered_set>
#include <vector>

extern "C" void app_objc_msgSend();
extern "C" void app_objc_msgSendSuper2();
extern "C" void app_objc_msgSendSuper();
extern "C" void app_nil_imp();
extern "C" void app_forward_thunk();
extern "C" void* app_Block_copy(const void* arg);
extern "C" void app_Block_release(const void* arg);

namespace app {

// ---------------------------------------------------------------------------------------------------------------
// logging
// ---------------------------------------------------------------------------------------------------------------
void log(const char* fmt, ...) {
    char buf[4096];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    fprintf(stderr, "[APP] %s\n", buf);
}

bool trace_enabled(const char* what) {
    static const char* t = getenv("LOADER_APP_TRACE");
    if (!t) return false;
    return std::strstr(t, what) != nullptr || std::strcmp(t, "all") == 0;
}

// ---------------------------------------------------------------------------------------------------------------
// image range
// ---------------------------------------------------------------------------------------------------------------
static uintptr_t g_img_lo = 0, g_img_hi = 0;
void set_image_range(uintptr_t lo, uintptr_t hi) { g_img_lo = lo; g_img_hi = hi; }
static uintptr_t g_extra_images[16][2];
static std::atomic<int> g_extra_image_count{0};
void add_image_range(uintptr_t lo, uintptr_t hi) {
    const int n = g_extra_image_count.load();
    if (n >= 16) return;
    g_extra_images[n][0] = lo;
    g_extra_images[n][1] = hi;
    g_extra_image_count.store(n + 1, std::memory_order_release);
}
bool in_image(const void* p) {
    const auto a = reinterpret_cast<uintptr_t>(p);
    if (a >= g_img_lo && a < g_img_hi) return true;
    for (int i = 0, n = g_extra_image_count.load(std::memory_order_acquire); i < n; ++i)
        if (a >= g_extra_images[i][0] && a < g_extra_images[i][1]) return true;
    return false;
}
uintptr_t image_base() { return g_img_lo; }

// ---------------------------------------------------------------------------------------------------------------
// selectors
// ---------------------------------------------------------------------------------------------------------------
static std::mutex g_sel_mu;
static std::unordered_map<std::string, const char*>* g_sels;
SEL sel(const char* name) {
    if (!name) return nullptr;
    std::lock_guard<std::mutex> l(g_sel_mu);
    if (!g_sels) g_sels = new std::unordered_map<std::string, const char*>();
    auto it = g_sels->find(name);
    if (it != g_sels->end()) return it->second;
    const char* c = in_image(name) ? name : strdup(name);
    g_sels->emplace(c, c);
    return c;
}

// ---------------------------------------------------------------------------------------------------------------
// classes
// ---------------------------------------------------------------------------------------------------------------
struct class_t { uintptr_t isa, superclass, cache, vtable, data; };
struct class_ro_t {
    uint32_t flags, instanceStart, instanceSize, reserved;
    uintptr_t ivarLayout;
    const char* name;
    uintptr_t baseMethods, baseProtocols, ivars, weakIvarLayout, baseProperties;
};
struct MethodEntry { SEL name; const char* types; IMP imp; };

constexpr uint64_t kClassMagic = 0x5243'4c41'5353'2121ull;   // "RCLASS!!"

struct Cache {
    uint32_t mask, count, epoch;
    struct Slot { std::atomic<SEL> sel; std::atomic<IMP> imp; };
    Slot slots[1];
};

static bool (*g_guest_read)(uint32_t, uint32_t*) = nullptr;
void set_guest_u32_reader(bool (*fn)(uint32_t, uint32_t*)) { g_guest_read = fn; }
static bool guest_u32(uint32_t addr, uint32_t* out) { return g_guest_read && addr && g_guest_read(addr, out); }
struct RClass {
    uint64_t magic = kClassMagic;
    std::string name;
    Class cls = 0;
    RClass* super = nullptr;
    RClass* meta = nullptr;          // class -> its metaclass
    RClass* instance = nullptr;      // metaclass -> its class
    bool is_meta = false, native = false, zombie = false;
    bool swift_root = false;                     // descends from SwiftObject: refcounted by the Swift runtime
    bool swift = false;                          // class data carried Swift's FAST_IS_SWIFT_* bits
    uint32_t inst_size = 8;
    std::unordered_map<SEL, MethodEntry*> methods;
    std::vector<uintptr_t> protocols;             // guest protocol_t addresses
    std::unordered_set<std::string> proto_names;  // native conformances
    std::atomic<Cache*> cache{nullptr};
    std::atomic<int> init_state{0};               // 0 none, 1 running, 2 done
    std::atomic<int> swift_realized{0};           // 0 not yet, 1 running, 2 done (see realize_swift_class)
    pthread_t init_thread{};
    uintptr_t ro = 0;                             // guest class_ro_t
    // .cxx_construct of each class from the root down / .cxx_destruct from this class up (C++ ivars, ARC ivars)
    std::atomic<bool> cxx_ready{false};
    std::vector<IMP> cxx_ctors, cxx_dtors;
};

static std::recursive_mutex g_rt;
static std::unordered_map<uintptr_t, RClass*>* g_by_addr;
static std::unordered_map<std::string, RClass*>* g_by_name;
static std::atomic<uint32_t> g_epoch{1};
static RClass* g_nsobject = nullptr;
static RClass* g_zombie = nullptr;

static std::unordered_map<uintptr_t, RClass*>& by_addr() { if (!g_by_addr) g_by_addr = new std::unordered_map<uintptr_t, RClass*>(); return *g_by_addr; }
static std::unordered_map<std::string, RClass*>& by_name() { if (!g_by_name) g_by_name = new std::unordered_map<std::string, RClass*>(); return *g_by_name; }

static RClass* rc_of_class(Class c);

// Guest classes registered by the 32-bit loader: image class_t address -> host class, and the reverse, so a fresh
// instance can carry the guest metadata pointer as its isa.
static std::unordered_map<uintptr_t, uint32_t>* g_guest_of_host;
static std::unordered_map<uintptr_t, uint32_t>& guest_of_host() {
    if (!g_guest_of_host) g_guest_of_host = new std::unordered_map<uintptr_t, uint32_t>();
    return *g_guest_of_host;
}
static std::atomic<uintptr_t> g_alias_lo{1}, g_alias_hi{0};

void set_guest_identity(Class host, uint32_t guest) {
    RClass* r = rc_of_class(host);
    if (!r || !guest) {
        fprintf(stderr, "[armv7] guest identity NOT set: class=0x%08lx guest=0x%08x rclass=%p\n",
                static_cast<unsigned long>(host), guest, static_cast<void*>(r));
        return;
    }
    std::lock_guard<std::recursive_mutex> l(g_rt);
    guest_of_host()[reinterpret_cast<uintptr_t>(r)] = guest;
    by_addr()[guest] = r;
    by_addr()[guest + 2] = r;   // Swift metadata sits at class_t + 2
    const uintptr_t a = guest;
    if (a < g_alias_lo.load()) g_alias_lo.store(a);
    if (a + 2 > g_alias_hi.load()) g_alias_hi.store(a + 2);
}

static inline uintptr_t rd(uintptr_t a);   // defined with the class-image readers below; class_named's tracing uses it


static RClass* rc_of_class_exact(Class c) {
    if (!c) return nullptr;
    // Every class this runtime knows is registered under the address its objects carry, so answer from the table first:
    // that is the whole cost of a lookup for a 64-bit guest whose classes live far above the 32-bit range. This has to
    // precede the alignment guard below: a 32-bit class_t in the guest image is only 4-byte aligned (0x…9c), and
    // rejecting it for not being 8-byte aligned hid every other armv7 class from the runtime ("bad isa" on a freshly
    // allocated guest view controller).
    {
        std::lock_guard<std::recursive_mutex> l(g_rt);
        auto it = by_addr().find(reinterpret_cast<uintptr_t>(c));
        if (it != by_addr().end()) return it->second;
    }
    // Reject misaligned and low (tagged-pointer / small-integer) values before dereferencing: a host class pointer is
    // 8-byte aligned and well above the first page.
    if (c < 0x1000 || (c & 7)) return nullptr;
    // A metadata accessor that could not complete answers with a placeholder, and 32-bit guest classes arrive as
    // truncated words: neither is a mapped host object. Reading class_t.cache through one is an unmapped load, so
    // reject anything the kernel does not have a page for and let the caller report "?" instead.
    {
        unsigned char present = 0;
        const uintptr_t page = reinterpret_cast<uintptr_t>(c) & ~static_cast<uintptr_t>(4095);
        if (mincore(reinterpret_cast<void*>(page), 4096, &present) != 0) {
            if (getenv("LOADER_TRACE_CLASS"))
                log("class %p: no mapped page (mincore errno %d)",
                    reinterpret_cast<void*>(static_cast<uintptr_t>(c)), errno);
            return nullptr;
        }
    }
    // A guest class_t lives in the interpreter's image, so its bytes must not be read as one of our class structs.
    const uintptr_t a = reinterpret_cast<uintptr_t>(c);
    if (a >= g_alias_lo.load(std::memory_order_relaxed) && a <= g_alias_hi.load(std::memory_order_relaxed)) {
        std::lock_guard<std::recursive_mutex> l(g_rt);
        auto it = by_addr().find(a);
        return it == by_addr().end() ? nullptr : it->second;
    }
    auto* ct = reinterpret_cast<class_t*>(c);
    auto* rc = reinterpret_cast<RClass*>(ct->cache);
    if (rc && reinterpret_cast<uintptr_t>(rc) >= 0x1000 && (reinterpret_cast<uintptr_t>(rc) & 7) == 0 && rc->magic == kClassMagic && rc->cls == c) return rc;
    std::lock_guard<std::recursive_mutex> l(g_rt);
    auto it = by_addr().find(c);
    return it == by_addr().end() ? nullptr : it->second;
}

// 32-bit Swift stores an object's refcount in the word right after its metadata, and that is the upper half of a host
// object's 64-bit isa. Retaining such an object from guest code therefore overwrites bits 32..63 of the isa, so every
// class address below 4 GB is also accepted with a clobbered high word.
static RClass* rc_of_class(Class c) {
    // The exact address comes first. An arm64 guest's classes live far above 4 GB (the image is mapped by the host), so
    // truncating first sent every app class to an unmapped low word: names came back "?" and storyboard classes
    // degraded to their base class.
    if (RClass* exact = rc_of_class_exact(c)) return exact;
    const uintptr_t v = reinterpret_cast<uintptr_t>(c);
    // 32-bit Swift stores an object's refcount in the word right after its metadata, and that is the upper half of a
    // host object's 64-bit isa; retrying the low word recovers a class whose high half a 32-bit guest overwrote.
    if (v > 0xFFFFFFFFull) return rc_of_class_exact(static_cast<Class>(v & 0xFFFFFFFFull));
    return nullptr;
}

Class class_named(const char* name) {
    std::lock_guard<std::recursive_mutex> l(g_rt);
    auto it = by_name().find(name);
    return it == by_name().end() ? 0 : it->second->cls;
}

// Darwin keeps NSNumber/NSString/NSDate/NSIndexPath instances as *tagged pointers*: bit 63 set, the class chosen by the
// tag bits, and no object behind the pointer at all. Dereferencing one yields literal payload (a tagged NSNumber's value
// is the number itself), which is how `isa & _swift_isaMask` ended up zero and the next load faulted at 0x90.
bool is_tagged_pointer(const void* p) { return (reinterpret_cast<uintptr_t>(p) >> 63) != 0; }

Class tagged_pointer_class(const void* p) {
    const uintptr_t bits = reinterpret_cast<uintptr_t>(p);
    const int tag = static_cast<int>((bits >> 60) & 7);   // objc_tag_index_t, as on Darwin arm64
    const char* name = "NSObject";
    switch (tag) {
        case 3: name = "NSNumber"; break;
        case 5: name = "NSString"; break;
        case 6: name = "NSDate"; break;
        case 7: name = "NSIndexPath"; break;
        default: break;
    }
    if (Class c = class_named(name)) return c;
    return class_named("NSObject");
}

Class class_of(id o) {
    if (!o) return 0;
    if (app::is_tagged_pointer(o)) return app::tagged_pointer_class(o);
    return o->isa;
}
Class superclass_of(Class c) { RClass* r = rc_of_class(c); return r && r->super ? r->super->cls : 0; }
const char* class_name(Class c) { RClass* r = rc_of_class(c); return r ? r->name.c_str() : "?"; }
bool is_meta(Class c) { RClass* r = rc_of_class(c); return r && r->is_meta; }
Class metaclass_of(Class c) { RClass* r = rc_of_class(c); return r && r->meta ? r->meta->cls : 0; }
bool is_subclass(Class c, Class of) {
    for (RClass* r = rc_of_class(c); r; r = r->super)
        if (r->cls == of) return true;
    return false;
}
bool is_kind(id o, Class of) { return o && is_subclass(o->isa, of); }
bool is_kind(id o, const char* n) { Class c = class_named(n); return c && is_kind(o, c); }
uint32_t instance_size(Class c) { RClass* r = rc_of_class(c); return r ? r->inst_size : 8; }
IMP nil_imp() { return reinterpret_cast<IMP>(&app_nil_imp); }

// Host objects and classes have to live below 4 GB: 32-bit guest code stores their addresses in 32-bit registers and
// ivars, so any object that crosses into guest code must survive the truncation. The blocks are never returned to the
// OS; a session allocates a few MB at most.
static std::mutex g_low_mu;
static uint8_t* g_low_cur = nullptr;
static size_t g_low_left = 0;
static uintptr_t g_low_hint = 0x50000000u;
// Every chunk ever mapped. A 32-bit guest starts after the app has already built objects here, so those chunks have to be
// replayed into the interpreter's region list when it takes over (`low_arena_ranges`), not only reported as they appear.
static std::vector<std::pair<uintptr_t, uintptr_t>> g_low_chunks;

void low_arena_ranges(void (*fn)(uint64_t, uint64_t)) {
    if (!fn) return;
    std::lock_guard<std::mutex> l(g_low_mu);
    for (const auto& c : g_low_chunks) fn(c.first, c.second);
}

static bool in_low_arena(uintptr_t a) {
    std::lock_guard<std::mutex> l(g_low_mu);
    for (const auto& c : g_low_chunks)
        if (a >= c.first && a < c.second) return true;
    return false;
}

static void* low_alloc(size_t n) {
    if (!n) n = 1;
    n = (n + 15) & ~static_cast<size_t>(15);
    std::lock_guard<std::mutex> l(g_low_mu);
    if (n > g_low_left) {
        const size_t chunk = n > (1u << 20) ? n : (1u << 20);
        void* p = MAP_FAILED;
        while (g_low_hint + chunk <= 0x70000000u) {
            p = mmap(reinterpret_cast<void*>(g_low_hint), chunk, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
            if (p == MAP_FAILED)   // kernels without MAP_FIXED_NOREPLACE: the address is only a hint
                p = mmap(reinterpret_cast<void*>(g_low_hint), chunk, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (p != MAP_FAILED && reinterpret_cast<uintptr_t>(p) < 0x100000000ull) break;
            if (p != MAP_FAILED) munmap(p, chunk);
            p = MAP_FAILED;
            g_low_hint += chunk;
        }
        if (p == MAP_FAILED) {
            // Nobody can use a block above 4 GB: a 32-bit guest storing this pointer would keep only the low half.
            void* fallback = calloc(1, n);
            fprintf(stderr, "[app] low arena exhausted (%zu bytes): fallback at %p\n", n, fallback);
            return fallback;
        }
        // 32-bit guest code may touch these objects directly, so the interpreter has to treat the block as guest memory.
        g_low_chunks.emplace_back(reinterpret_cast<uintptr_t>(p), reinterpret_cast<uintptr_t>(p) + chunk);
        if (armv7bridge::add_region)
            armv7bridge::add_region(reinterpret_cast<uintptr_t>(p), reinterpret_cast<uintptr_t>(p) + chunk);
        g_low_hint = reinterpret_cast<uintptr_t>(p) + chunk;
        g_low_cur = static_cast<uint8_t*>(p);
        g_low_left = chunk;
    }
    void* r = g_low_cur;
    g_low_cur += n;
    g_low_left -= n;
    std::memset(r, 0, n);
    return r;
}

// 24-byte header: magic, refcount, ext, then one word sitting at object[-8]. For class objects that last word is the
// Swift value-witness table, and the ext word at object[-16] is the Swift class-metadata destructor slot, because
// libswiftCore reads metadata[-8] (VWT) and metadata[-0x10] (destructor) directly.
struct Header { uint32_t magic; std::atomic<int32_t> rc; Ext* ext; void* swift_vwt; };
static_assert(sizeof(Header) == 24, "header");
constexpr uint32_t kObjMagic = 0xa110c8ed;
constexpr uint32_t kClsMagic = 0x0b1ec7ed;
constexpr uint32_t kBlkMagic = 0xb10cc0de;   // in front of a heap block: counted in the block's own flags, not here
constexpr int32_t kImmortal = 1 << 30;
constexpr int32_t kDeallocating = 1 << 29;

// Swift's runtime reads a type's value-witness table from metadata[-1] and destroys class-reference array elements
// through VWT slot 1. Objective-C classes have no such table in this (Linux) Swift runtime, so every class object
// gets one shared table backed by this runtime's retain/release. Flags: alignment mask 7, IsNonPOD (bit 16) so
// swift_arrayDestroy actually calls destroy, HasExtraInhabitants (bit 18) for Optional<AnyObject>.
struct SwiftValueWitnessTable {
    void* initializeBufferWithCopyOfBuffer;
    void* destroy;
    void* initializeWithCopy;
    void* assignWithCopy;
    void* initializeWithTake;
    void* assignWithTake;
    void* getEnumTagSinglePayload;
    void* storeEnumTagSinglePayload;
    size_t size, stride, flags;
    void* getEnumTag;
    void* destructiveProjectEnumData;
    void* destructiveInjectEnumTag;
};
static void objc_vwt_init_with_copy(SwiftValueWitnessTable*, id* dest, id* src) { *dest = *src ? retain(*src) : nullptr; }
static void objc_vwt_destroy(SwiftValueWitnessTable*, id* value) {
    if (getenv("LOADER_TRACE_OBJC_RC")) log("vwt destroy %p", static_cast<void*>(*value));
    if (*value) release(*value);
    *value = nullptr;
}
static void objc_vwt_assign_with_copy(SwiftValueWitnessTable*, id* dest, id* src) {
    if (*dest == *src) return;
    id old = *dest;
    *dest = *src ? retain(*src) : nullptr;
    if (old) release(old);
}
static void objc_vwt_init_with_take(SwiftValueWitnessTable*, id* dest, id* src) { *dest = *src; }
static void objc_vwt_assign_with_take(SwiftValueWitnessTable*, id* dest, id* src) {
    if (*dest == *src) return;
    if (*dest) release(*dest);
    *dest = *src;
}
static void* objc_vwt_init_buffer_with_copy(SwiftValueWitnessTable*, id* dest, id* src, void*) {
    *dest = *src ? retain(*src) : nullptr;
    return dest;
}
// Value-witness slots for a single-payload Optional: the stdlib calls them as (value, which, extraInhabitants, metadata),
// so the value pointer is the first argument, not a table pointer.
static uint32_t objc_vwt_get_enum_tag(void* value, uint32_t extra, void* metadata) {
    (void)extra;
    (void)metadata;
    if (!value) return 1;
    return *static_cast<uint64_t*>(value) == 0x7ff8000000000000ULL ? 1 : 0;
}
static void objc_vwt_store_enum_tag(void* value, uint32_t which, uint32_t extra, void* metadata) {
    (void)extra;
    (void)metadata;
    if (!value) return;
    if (which != 0) *static_cast<uint64_t*>(value) = 0x7ff8000000000000ULL;   // NaN payload = .none
}
static uint32_t objc_vwt_get_enum_tag_multi(SwiftValueWitnessTable*, const id*, uint32_t) { return 0; }
static void objc_vwt_project(SwiftValueWitnessTable*, id*) {}
static void objc_vwt_inject(SwiftValueWitnessTable*, uint32_t, id*) {}
extern "C" void app_swift_objc_destroy_trap(void* obj);   // defined after has_header()

static SwiftValueWitnessTable g_objc_vwt = {
    reinterpret_cast<void*>(&objc_vwt_init_buffer_with_copy),
    reinterpret_cast<void*>(&objc_vwt_destroy),
    reinterpret_cast<void*>(&objc_vwt_init_with_copy),
    reinterpret_cast<void*>(&objc_vwt_assign_with_copy),
    reinterpret_cast<void*>(&objc_vwt_init_with_take),
    reinterpret_cast<void*>(&objc_vwt_assign_with_take),
    reinterpret_cast<void*>(&objc_vwt_get_enum_tag),
    reinterpret_cast<void*>(&objc_vwt_store_enum_tag),
    8, 8, 0x50007,
    reinterpret_cast<void*>(&objc_vwt_get_enum_tag_multi),
    reinterpret_cast<void*>(&objc_vwt_project),
    reinterpret_cast<void*>(&objc_vwt_inject),
};

extern "C" void* app_swift_objc_vwt_addr() { return &g_objc_vwt; }
// Value metadata for a plain 8-byte Foundation value (Date, URL, IndexPath...). The Android image has no
// libswiftFoundation, so these accessors are absent; the layout answers keep the guest's generic machinery running.
extern "C" void* app_bridge_key_metadata();
extern "C" void* app_bridge_value_metadata();

extern "C" void* app_swift_struct_metadata() {
    // [-16] = destructor slot, [-8] = value witness table, [0..] = metadata. Eight-byte POD with extra inhabitants
    // so Optional<Date> and friends pack their tag into the value itself.
    //
    // The block is deliberately larger than the struct's own fields. Any unknown `/Ma/` accessor answers with this one
    // record, and generic stdlib code then reads the class-metadata generic-argument slots at +0x90/+0x98 (that is
    // what `_DictionaryStorage.allocate` does: `ldp x10, x9, [x20, #0x90]`, then `ldur x10, [x10, #-8]`). With an
    // eight-word block those reads landed in the loader's neighbouring statics and produced `0x4000000000000000`,
    // which is the `fault_addr=0x3ffffffffffffff8` this process kept dying on. The two slots now hold real String and
    // Any metadata, so a generic read finds a usable type instead of adjacent data.
    static struct { void* dtor; void* vwt; uintptr_t meta[32]; } block = {
        reinterpret_cast<void*>(&app_swift_objc_destroy_trap),
        &g_objc_vwt,
        {0x201, 0, 0, 0, 8, 8, 0, 0}};
    static std::once_flag once;
    std::call_once(once, [] {
        const uintptr_t self = reinterpret_cast<uintptr_t>(block.meta);
        const auto key = reinterpret_cast<uintptr_t>(app_bridge_key_metadata());     // String metadata
        const auto val = reinterpret_cast<uintptr_t>(app_bridge_value_metadata());   // Any metadata
        // A null slot would be dereferenced as `[0 + 0x90]`; point it back at this record, which is always mapped.
        block.meta[0x90 / 8] = key ? key : self;
        block.meta[0x98 / 8] = val ? val : self;
        if (!key || !val) log("bridge: generic argument metadata missing (key %p, value %p)",
                              reinterpret_cast<void*>(key), reinterpret_cast<void*>(val));
    });
    return block.meta;
}

// A `...Ma` symbol is a metadata accessor function, never data: (metadata, state) = accessor(request). Hand the
// import an executable thunk that returns the synthesized metadata with state Complete instead of the metadata value
// itself, which the guest would blr into 0x201.
extern "C" void* app_swift_metadata_accessor(void* metadata) {
    static std::mutex mu;
    static std::unordered_map<void*, void*> cache;
    std::lock_guard<std::mutex> l(mu);
    auto it = cache.find(metadata);
    if (it != cache.end()) return it->second;
    const long page = sysconf(_SC_PAGESIZE);
    if (page <= 0) return nullptr;
    void* p = mmap(nullptr, static_cast<size_t>(page), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return nullptr;
    uint32_t code[4] = {0x58000080u /* ldr x0, #16 */, 0xD2800001u /* mov x1, #0 */, 0xD65F03C0u /* ret */, 0xD503201Fu};
    std::memcpy(p, code, sizeof code);
    std::memcpy(static_cast<char*>(p) + 16, &metadata, sizeof metadata);
    mprotect(p, static_cast<size_t>(page), PROT_READ | PROT_EXEC);
    __builtin___clear_cache(static_cast<char*>(p), static_cast<char*>(p) + 32);
    cache[metadata] = p;
    return p;
}

static class_t* new_class_struct(const char* name, uint32_t size) {
    // classes get a header too (immortal), so has_header()/retain treat them uniformly. Given the 24-byte header, the
    // ext word lands at class[-0x10] (Swift's class-metadata destructor slot) and the header's last word at class[-8]
    // (Swift's value-witness table slot). An 8-byte pad keeps class metadata +0x28 zero so swift_arrayDestroy takes
    // its generic destroy path instead of the compound-value-witness path.
    auto* mem = static_cast<uint8_t*>(low_alloc(sizeof(Header) + sizeof(class_t) + 8 + sizeof(class_ro_t)));
    *reinterpret_cast<uint32_t*>(mem) = 0x0b1ec7ed;
    reinterpret_cast<std::atomic<int32_t>*>(mem + 4)->store(1 << 30);
    *reinterpret_cast<void**>(mem + 8) = reinterpret_cast<void*>(&app_swift_objc_destroy_trap);
    auto* ct = reinterpret_cast<class_t*>(mem + sizeof(Header));
    *reinterpret_cast<void**>(mem + 16) = reinterpret_cast<void*>(&g_objc_vwt);
    *reinterpret_cast<uintptr_t*>(mem + sizeof(Header) + sizeof(class_t)) = 0;
    auto* ro = reinterpret_cast<class_ro_t*>(mem + sizeof(Header) + sizeof(class_t) + 8);
    ro->name = strdup(name);
    ro->instanceStart = 8;
    ro->instanceSize = size;
    ct->data = reinterpret_cast<uintptr_t>(ro);
    return ct;
}

static void invalidate_caches() { g_epoch.fetch_add(1); }

static void add_method_locked(RClass* r, SEL s, IMP imp, const char* types) {
    auto it = r->methods.find(s);
    if (it != r->methods.end()) {
        it->second->imp = imp;
        if (types) it->second->types = types;
    } else {
        r->methods[s] = new MethodEntry{s, types ? types : "", imp};
    }
}

Class def_class(const char* name, const char* super_name, uint32_t size) {
    std::lock_guard<std::recursive_mutex> l(g_rt);
    auto existing = by_name().find(name);
    if (existing != by_name().end()) return existing->second->cls;
    RClass* sup = nullptr;
    if (super_name) {
        auto it = by_name().find(super_name);
        if (it == by_name().end()) { log("def_class %s: unknown superclass %s", name, super_name); abort(); }
        sup = it->second;
    }
    class_t* c = new_class_struct(name, size);
    class_t* m = new_class_struct(name, 40);
    auto* rc = new RClass();
    auto* rm = new RClass();
    rc->name = rm->name = name;
    rc->cls = reinterpret_cast<Class>(c);
    rm->cls = reinterpret_cast<Class>(m);
    rc->native = rm->native = true;
    rm->is_meta = true;
    rc->meta = rm;
    rm->instance = rc;
    rc->inst_size = sup && sup->inst_size > size ? sup->inst_size : size;
    rc->super = sup;
    rc->init_state = rm->init_state = 2;
    if (sup) {
        rm->super = sup->meta;
    } else {
        rm->super = rc;   // root metaclass -> root class
    }
    c->isa = rm->cls;
    c->superclass = sup ? sup->cls : 0;
    c->cache = reinterpret_cast<uintptr_t>(rc);
    m->isa = sup ? reinterpret_cast<class_t*>(sup->meta->cls)->isa : rm->cls;   // every metaclass's isa = root metaclass
    if (!sup) m->isa = rm->cls;
    m->superclass = rm->super->cls;
    m->cache = reinterpret_cast<uintptr_t>(rm);
    by_addr()[rc->cls] = rc;
    by_addr()[rm->cls] = rm;
    by_name()[name] = rc;
    if (std::getenv("LOADER_RT_CLASSES"))
        log("def_class %s cls=%p meta=%p sup=%s", name, static_cast<void*>(c), static_cast<void*>(m),
            sup ? sup->name.c_str() : "-");
    if (!g_nsobject && std::strcmp(name, "NSObject") == 0) g_nsobject = rc;
    return rc->cls;
}

void def(Class c, const char* s, IMP imp) {
    std::lock_guard<std::recursive_mutex> l(g_rt);
    RClass* r = rc_of_class(c);
    if (!r) {
        if (std::getenv("LOADER_RT_CLASSES")) log("def %s on unknown class %p dropped", s,
                                                   reinterpret_cast<void*>(static_cast<uintptr_t>(c)));
        return;
    }
    if (std::getenv("LOADER_RT_CLASSES") &&
        (!std::strcmp(s, "loadView") || !std::strcmp(s, "viewDidLoad") || !std::strcmp(s, "view")))
        log("def %s -%s = %p (class %p)", r->name.c_str(), s, reinterpret_cast<void*>(imp),
            reinterpret_cast<void*>(static_cast<uintptr_t>(c)));
    add_method_locked(r, sel(s), imp, nullptr);
    invalidate_caches();
}
void defc(Class c, const char* s, IMP imp) {
    std::lock_guard<std::recursive_mutex> l(g_rt);
    RClass* r = rc_of_class(c);
    if (!r || !r->meta) return;
    add_method_locked(r->meta, sel(s), imp, nullptr);
    invalidate_caches();
}

// ---------------------------------------------------------------------------------------------------------------
// objects
// ---------------------------------------------------------------------------------------------------------------


// iOS ignores the top byte of a pointer (TBI), and guest code uses it: our objects come back with flags there. The
// memory behind an object is always addressed through its canonical pointer, and anything outside the user address
// range (a scalar mistaken for an object) is not one of ours.
static inline id canon(id o) { return reinterpret_cast<id>(reinterpret_cast<uintptr_t>(o) & 0x00ffffffffffffffull); }
static inline Header* hdr(id o) { return reinterpret_cast<Header*>(canon(o)) - 1; }
bool has_header(id o) {
    o = canon(o);
    if (!o || in_image(o)) return false;
    uintptr_t a = reinterpret_cast<uintptr_t>(o);
    if ((a & 7) || a < 0x10000 || a >= (1ull << 48)) return false;
    uint32_t m = hdr(o)->magic;
    return m == kObjMagic || m == kClsMagic;
}
// The Ext slot is only dereferenced when it holds a canonical, aligned pointer inside the process's own address range.
// A guest 32-bit word (0x5001xxxx) or a TBI-tagged garbage value in that slot otherwise reached dynamic_cast, whose
// type_info walk read the value as a vtable and faulted inside libc++abi (x8 = 0xb40001c8d35efc08 in the crash dump).
namespace {
struct SideKey { id o; const void* type; };
}  // namespace

static std::mutex g_ext_side_mu;
static std::unordered_map<id, std::unordered_map<const void*, Ext*>> g_ext_side;
Ext* ext_side_find(id o, const void* type) {
    std::lock_guard<std::mutex> l(g_ext_side_mu);
    auto it = g_ext_side.find(o);
    if (it == g_ext_side.end()) return nullptr;
    auto jt = it->second.find(type);
    return jt == it->second.end() ? nullptr : jt->second;
}
Ext* ext_side(id o, const void* type, Ext* (*make)()) {
    if (Ext* have = ext_side_find(o, type)) return have;
    Ext* e = make();
    std::lock_guard<std::mutex> l(g_ext_side_mu);
    g_ext_side[o][type] = e;
    return e;
}
static void ext_side_drop(id o) {
    std::unordered_map<const void*, Ext*> records;
    {
        std::lock_guard<std::mutex> l(g_ext_side_mu);
        auto it = g_ext_side.find(o);
        if (it == g_ext_side.end()) return;
        records.swap(it->second);
        g_ext_side.erase(it);
    }
    for (auto& r : records) delete r.second;
}

Ext* ext_checked(id o) {
    if (!o || !has_header(o) || hdr(o)->magic != kObjMagic) return nullptr;   // a class keeps its Swift destructor there
    Ext* e = ext_slot(o);
    const uintptr_t p = reinterpret_cast<uintptr_t>(e);
    if (!p) return nullptr;
    if ((p & 7) || p < 0x10000 || p >= (1ull << 48)) return nullptr;
    return e;
}

// Swift class metadata's destructor slot (class[-0x10]). Reached from _swift_release_dealloc once a refcount hits
// zero: release this runtime's instances, ignore classes (immortal), and never fall through to arbitrary memory.
extern "C" void app_swift_objc_destroy_trap(void* obj) {
    id o = reinterpret_cast<id>(obj);
    const uintptr_t v = reinterpret_cast<uintptr_t>(o);
    if (!o || v < 0x40000000 || v >= 0x70000000 || !has_header(o)) return;
    if (hdr(o)->magic == kObjMagic) release(o);
}

bool is_class_object(id o) {
    if (!o) return false;
    // One of our own instances is not a class, and must not be looked at as one: rc_of_class follows the word at
    // +16, which in an instance is an ivar (two floats, a double) or already the next allocation.
    if (has_header(o) && hdr(o)->magic == kObjMagic) return false;
    return rc_of_class(reinterpret_cast<Class>(canon(o))) != nullptr;
}
// A block copied to the heap (app_Block_copy). Retaining, releasing and autoreleasing one as an object counts in
// the block's flags, so a block kept in an array or an ARC ivar lives exactly as long as its owners.
static bool heap_block(id o) {
    o = canon(o);
    uintptr_t a = reinterpret_cast<uintptr_t>(o);
    if (!o || (a & 7) || a < 0x10000 || a >= (1ull << 48) || in_image(o)) return false;
    return hdr(o)->magic == kBlkMagic;
}
// The Ext pointer sits in the last 8 bytes before the object, and something sets bits in its top byte (a stray byte
// write at object - 1). A heap pointer never has bits there, so they are cleared on every access; the first few
// occurrences are reported with the object's class and the header bytes, to find the writer.
static void scrub_ext(id o, Header* h) {
    uintptr_t v = reinterpret_cast<uintptr_t>(h->ext);
    if (!(v >> 56)) return;
    static std::atomic<int> reported{0};
    if (reported++ < 6) {
        const auto* b = reinterpret_cast<const uint8_t*>(h);
        log("object %p (%s): header ext %p had top-byte bits; header %02x%02x%02x%02x rc=%d", static_cast<void*>(canon(o)),
            class_name(canon(o)->isa), reinterpret_cast<void*>(v), b[0], b[1], b[2], b[3], h->rc.load());
    }
    h->ext = reinterpret_cast<Ext*>(v & 0x00ffffffffffffffull);
}
Ext*& ext_slot(id o) {
    Header* h = hdr(o);
    scrub_ext(o, h);
    return h->ext;
}

static bool g_no_free = false;
void set_no_free(bool on) { g_no_free = on; }
static bool g_zombies = false;

// The compiler emits .cxx_construct / .cxx_destruct for classes whose ivars need it (C++ members, ARC strong
// references); the runtime runs every class's own one around the object's lifetime.
static void cxx_structors(RClass* r) {
    if (!r || r->cxx_ready.load(std::memory_order_acquire)) return;
    std::lock_guard<std::recursive_mutex> l(g_rt);
    if (r->cxx_ready.load(std::memory_order_relaxed)) return;
    SEL ctor = sel(".cxx_construct"), dtor = sel(".cxx_destruct");
    for (RClass* k = r; k; k = k->super) {
        auto c = k->methods.find(ctor);
        if (c != k->methods.end()) r->cxx_ctors.insert(r->cxx_ctors.begin(), c->second->imp);
        auto d = k->methods.find(dtor);
        if (d != k->methods.end()) r->cxx_dtors.push_back(d->second->imp);
    }
    r->cxx_ready.store(true, std::memory_order_release);
}

id alloc(Class c) { return alloc_extra(c, 0); }
// `extra` bytes follow the instance variables (object_getIndexedIvars)
id alloc_extra(Class c, size_t extra) {
    RClass* r = rc_of_class(c);
    if (!r && c && reinterpret_cast<uintptr_t>(c) < 0x100000000ull) {
        // A guest class pointer this runtime never registered: every object minted here would carry that raw pointer
        // as its isa, so log the address once (with a backtrace hint from the interpreter trace when enabled).
        static std::atomic<int> bad_alloc{0};
        if (bad_alloc.fetch_add(1) < 10)
            log("alloc: unregistered class pointer %p (%zu extra bytes)", reinterpret_cast<void*>(c), extra);
    }
    // The block is the inline instance size resolved from class metadata, but never shorter than the isa word: the
    // `o->isa = c` store below is 8 bytes, so a shorter block would overwrite the next object's header. A metadata
    // defect that asks for less is reported and raised, not trusted.
    size_t size = r ? r->inst_size : 8;
    // Swift completes a class's layout after registration and records the final size in its class_ro_t.
    if (r && r->swift && r->ro && darwin_swift())         size = std::max<size_t>(size, *reinterpret_cast<const uint32_t*>(r->ro + 8));
    if (size < 8) {
        static std::atomic<int> short_size{0};
        if (short_size.fetch_add(1) < 10)
            log("alloc: class %s reports instance size %zu, raised to 8", r ? r->name.c_str() : "?", size);
        size = 8;
    }
    auto* mem = static_cast<uint8_t*>(low_alloc(sizeof(Header) + size + extra));
    auto* h = reinterpret_cast<Header*>(mem);
    h->magic = kObjMagic;
    h->rc.store(1, std::memory_order_relaxed);
    id o = reinterpret_cast<id>(mem + sizeof(Header));
    if (reinterpret_cast<uintptr_t>(o) > 0xFFFFFFFFull)
        fprintf(stderr, "[app] alloc for %s landed above 4 GB (%p)\n", r ? r->name.c_str() : "?",
                static_cast<void*>(o));
    o->isa = c;
    if (r) {
        std::lock_guard<std::recursive_mutex> l(g_rt);
        auto it = guest_of_host().find(reinterpret_cast<uintptr_t>(r));
        if (it != guest_of_host().end()) o->isa = reinterpret_cast<Class>(static_cast<uintptr_t>(it->second));
    }
    // Every instance this runtime mints has to round-trip: the handle the guest stores must read back, through the
    // 32-bit view of the object, as the very isa written here. Print that pair for the first allocations of a session so a
    // handle that later arrives odd or truncated can be checked against what was actually minted.
    {
        // First sighting per class: the resolved instance size, the class and how it was resolved. A plain counter is
        // exhausted by foundation churn long before the app's own classes are allocated.
        static std::mutex seen_mu;
        static std::set<std::string> seen;
        bool first = false;
        {
            std::lock_guard<std::mutex> l(seen_mu);
            if (seen.size() < 400) first = seen.insert(r ? r->name : std::string("?")).second;
        }
        if (first) {
            const uint32_t handle = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(o));
            const uint32_t isa_slot = *reinterpret_cast<const uint32_t*>(o);
            const uint32_t ro_start = (r && r->ro) ? *reinterpret_cast<const uint32_t*>(r->ro + 4) : 0;
            std::printf("[mint] class=%s size=%zu handle=0x%08x isa=0x%08x slot-readback=0x%08x%s meta=%s "
                        "super-inline=%u own=%u total=%zu\n",
                        r ? r->name.c_str() : "?", size, handle,
                        static_cast<uint32_t>(reinterpret_cast<uintptr_t>(o->isa)), isa_slot,
                        isa_slot == static_cast<uint32_t>(reinterpret_cast<uintptr_t>(o->isa)) ? "" : " MISMATCH",
                        r ? (r->swift ? "swift" : "objc-ro") : "none",
                        ro_start, static_cast<uint32_t>(size) - ro_start, size);
            // Ivatar watch selected by class name and field offset: arm the interpreter's store watch at this instance's
            // slot so the write (or its absence) for that field is reported in the same run that minted the handle.
            if (app_armv7_arm_ivar_watch && r) {
                const char* wc = std::getenv("LOADER_WATCH_CLASS");
                const char* wo = std::getenv("LOADER_WATCH_IVAR");
                if (wc && *wc && wo && *wo && r->name.find(wc) != std::string::npos)
                    app_armv7_arm_ivar_watch(handle + static_cast<uint32_t>(std::strtoul(wo, nullptr, 16)));
            }
        }
    }
        // Read-only diagnostic: the guest class object this instance carries as its isa, its class_ro_t, and the ivar
        // list, read through the loader so a field an initialiser must fill can be named from the guest's own layout.
        if (o && o->isa && g_guest_read) {
            uint32_t cls = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(o->isa));
            for (int depth = 0; cls && depth < 6; ++depth) {
                uint32_t isa = 0, sup = 0, ro = 0;
                if (!guest_u32(cls + 0, &isa) || !guest_u32(cls + 4, &sup) || !guest_u32(cls + 0x10, &ro)) break;
                ro &= ~7u;   // the class data word carries its flags in the low bits
                uint32_t w[10] = {0};
                bool ok = ro != 0;
                for (int i = 0; i < 10 && ok; ++i) ok = guest_u32(ro + 4u * i, &w[i]);
                char name[128] = {0};
                if (ok && w[4]) {
                    for (int i = 0; i < 127; ++i) {
                        uint32_t ch = 0;
                        if (!guest_u32(w[4] + i, &ch) || !(ch & 0xff)) break;
                        name[i] = static_cast<char>(ch & 0xff);
                    }
                }
                std::printf("[ro] class=0x%08x super=0x%08x ro=0x%08x w=%08x %08x %08x %08x %08x %08x %08x %08x %08x %08x name=%s\n",
                            cls, sup, ro, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9], name);
                const uint32_t ivp = w[7];
                uint32_t ents = 0, cnt = 0;
                if (ok && ivp && guest_u32(ivp, &ents) && guest_u32(ivp + 4, &cnt) && cnt < 64) {
                    std::printf("[ro]   ivars entsize=%u count=%u\n", ents, cnt);
                    for (uint32_t i = 0; i < cnt; ++i) {
                        uint32_t e[5] = {0};
                        bool eok = true;
                        for (int k = 0; k < 5 && eok; ++k) eok = guest_u32(ivp + 8 + i * (ents ? ents : 20) + 4u * k, &e[k]);
                        if (!eok) break;
                        uint32_t offv = 0;
                        if (e[0]) guest_u32(e[0], &offv);
                        char nm[96] = {0}, tp[96] = {0};
                        for (int k = 0; k < 95 && e[1]; ++k) {
                            uint32_t ch = 0;
                            if (!guest_u32(e[1] + k, &ch) || !(ch & 0xff)) break;
                            nm[k] = static_cast<char>(ch & 0xff);
                        }
                        for (int k = 0; k < 95 && e[2]; ++k) {
                            uint32_t ch = 0;
                            if (!guest_u32(e[2] + k, &ch) || !(ch & 0xff)) break;
                            tp[k] = static_cast<char>(ch & 0xff);
                        }
                        std::printf("[ro]     ivar[%u] off=0x%x name=%s type=%s\n", i, offv, nm, tp);
                    }
                }
                cls = sup;
                if (cls == isa) break;
            }
        }
    if (r && !r->is_meta) {
        cxx_structors(r);
        SEL s = sel(".cxx_construct");
        for (IMP imp : r->cxx_ctors) reinterpret_cast<id (*)(id, SEL)>(imp)(o, s);
    }
    return o;
}

// Instances of pure Swift classes are allocated and counted by the iOS Swift runtime; objc_retain and friends forward
// to it, which on iOS happens through SwiftObject's own -retain/-release.
static void* (*g_native_swift_retain)(void*) = nullptr;
static void (*g_native_swift_release)(void*) = nullptr;
void bind_native_swift_refcounting(void* retain_fn, void* release_fn) {
    g_native_swift_release = reinterpret_cast<void (*)(void*)>(release_fn);
    g_native_swift_retain = reinterpret_cast<void* (*)(void*)>(retain_fn);
}
static bool is_opaque(const void* p);
static bool swift_native(id o) {
    if (!g_native_swift_retain || !o || is_tagged_pointer(o)) return false;
    const uintptr_t a = reinterpret_cast<uintptr_t>(o);
    if ((a & 7) || a < 0x10000 || a >= (1ull << 48) || is_opaque(o)) return false;
    RClass* r = rc_of_class(static_cast<Class>(o->isa));
    return r && r->swift_root && !r->is_meta;
}

id retain(id o) {
    if (!has_header(o)) {
        if (swift_native(o)) { g_native_swift_retain(o); return o; }
        if (heap_block(o)) app_Block_copy(canon(o));
        return o;
    }
    Header* h = hdr(o);
    if (h->rc.load(std::memory_order_relaxed) >= kDeallocating) return o;
    h->rc.fetch_add(1, std::memory_order_relaxed);
    return o;
}

void release(id o) {
    if (!has_header(o)) {
        if (swift_native(o)) { g_native_swift_release(o); return; }
        if (heap_block(o)) app_Block_release(canon(o));
        return;
    }
    Header* h = hdr(o);
    int32_t v = h->rc.load(std::memory_order_relaxed);
    if (v >= kDeallocating) return;
    if (h->rc.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        h->rc.store(kDeallocating);
        send<void>(o, "dealloc");
    }
}

// Retains o unless it is already being deallocated (its count reached zero): what a weak reference load needs. A
// plain retain of a dying object returns it, and another thread then uses it after it is freed.
// Objects the loader hands to Swift as class refs but which are not built on the runtime header (GCD queues are plain
// C++ records): retain/release must leave them alone instead of reading a refcount out of a mutex.
static std::unordered_set<uintptr_t>& opaque_set() { static std::unordered_set<uintptr_t> s; return s; }
extern "C" void app_mark_opaque(void* p) { if (p) opaque_set().insert(reinterpret_cast<uintptr_t>(p)); }
static bool is_opaque(const void* p) { return p && opaque_set().count(reinterpret_cast<uintptr_t>(p)) != 0; }

bool try_retain(id o) {
    if (!has_header(o)) return o != nullptr;
    auto& rc = hdr(o)->rc;
    int32_t v = rc.load(std::memory_order_relaxed);
    while (true) {
        if (v <= 0 || v >= kDeallocating) return v >= kImmortal;   // immortal objects (classes, constants) stay valid
        if (rc.compare_exchange_weak(v, v + 1, std::memory_order_acq_rel)) return true;
    }
}

int32_t retain_count(id o) {
    if (!has_header(o)) return INT32_MAX;
    int32_t v = hdr(o)->rc.load();
    return v >= kDeallocating ? INT32_MAX : v;
}

// associated objects and weak references, cleared at dealloc
static std::mutex g_side_mu;
struct Assoc { uintptr_t policy; id value; };
static std::unordered_map<id, std::unordered_map<const void*, Assoc>>* g_assoc;
static std::unordered_map<id, std::set<id*>>* g_weak;
static std::unordered_map<id, std::recursive_mutex*>* g_sync;

static void clear_side_tables(id o) {
    std::vector<id> release_later;
    {
        std::lock_guard<std::mutex> l(g_side_mu);
        if (g_assoc) {
            auto it = g_assoc->find(o);
            if (it != g_assoc->end()) {
                for (auto& kv : it->second)
                    if (kv.second.policy & 3) release_later.push_back(kv.second.value);
                g_assoc->erase(it);
            }
        }
        if (g_weak) {
            auto it = g_weak->find(o);
            if (it != g_weak->end()) {
                for (id* loc : it->second)
                    if (*loc == o) *loc = nullptr;
                g_weak->erase(it);
            }
        }
    }
    for (id v : release_later) release(v);
}

static std::vector<void (*)(id)> g_dealloc_hooks;
void add_dealloc_hook(void (*hook)(id)) { g_dealloc_hooks.push_back(hook); }

// reads memory that may not be mapped, without faulting
static bool peek(const void* at, void* out, size_t n) {
    iovec local{out, n}, remote{const_cast<void*>(at), n};
    return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(n);
}

// An Ext is polymorphic, so a live one starts with a vtable pointer into this library. Anything else means the
// object's header was overwritten, by a heap overflow from the memory in front of it. That is reported, with the bytes
// found there, and the object is leaked rather than handing the allocator a corrupted chunk.
static bool ext_intact(id o, Ext* e) {
    static const uintptr_t lib = [] {
        Dl_info info{};
        return dladdr(reinterpret_cast<void*>(&dealloc_object), &info) ? reinterpret_cast<uintptr_t>(info.dli_fbase) : 0;
    }();
    uintptr_t vt = 0;
    if (!e) return true;
    if ((reinterpret_cast<uintptr_t>(e) & 7) == 0 && peek(e, &vt, sizeof vt) && lib && vt >= lib && vt < lib + (256u << 20)) return true;
    uint8_t before[64] = {};
    peek(reinterpret_cast<uint8_t*>(o) - sizeof before, before, sizeof before);
    char hex[3 * sizeof before + 1];
    for (size_t i = 0; i < sizeof before; ++i) snprintf(hex + 3 * i, 4, "%02x ", before[i]);
    log("heap overflow: object %p (%s) has a corrupted header (ext=%p); 64 bytes before it: %s", static_cast<void*>(o),
        class_name(o->isa), static_cast<void*>(e), hex);
    return false;
}

void dealloc_object(id o) {
    if (!has_header(o)) return;
    o = canon(o);   // side tables and the allocator know the canonical pointer
    Header* h = hdr(o);
    if (h->magic == kClsMagic) return;
    if (RClass* r = rc_of_class(o->isa); r && !r->is_meta) {
        cxx_structors(r);
        SEL s = sel(".cxx_destruct");
        for (IMP imp : r->cxx_dtors) reinterpret_cast<void (*)(id, SEL)>(imp)(o, s);
    }
    scrub_ext(o, h);
    if (!ext_intact(o, h->ext)) return;   // leaked: freeing it would abort in the allocator
    for (auto hook : g_dealloc_hooks) hook(o);
    clear_side_tables(o);
    ext_side_drop(o);
    scrub_ext(o, h);
    Ext* e = h->ext;
    h->ext = nullptr;
    delete e;
    if (g_zombies && g_zombie) {
        h->ext = reinterpret_cast<Ext*>(o->isa);   // remembers the class for the zombie report
        o->isa = g_zombie->cls;
        return;
    }
    if (g_no_free) return;
    h->magic = 0xdeadbeef;
    // Instances come from the low arena (low_alloc), which is mmap'd, not malloc'd: handing those blocks to free()
    // aborts in the allocator. Only pointers outside that arena belong to the heap.
    if (reinterpret_cast<uintptr_t>(h) >= 0x70000000ull || reinterpret_cast<uintptr_t>(h) < 0x40000000ull) free(h);
}

// ---------------------------------------------------------------------------------------------------------------
// autorelease pools (per thread)
// ---------------------------------------------------------------------------------------------------------------
static thread_local std::vector<id>* t_pool;
static std::vector<id>& pool() { if (!t_pool) t_pool = new std::vector<id>(); return *t_pool; }
id autorelease(id o) {
    if (!o) return o;
    if (!has_header(o) && !heap_block(o) && !swift_native(o)) return o;
    pool().push_back(o);
    return o;
}
void* pool_push() { return reinterpret_cast<void*>(pool().size() + 1); }
void pool_pop(void* token) {
    size_t mark = reinterpret_cast<size_t>(token);
    if (mark) --mark;
    auto& p = pool();
    while (p.size() > mark) {
        id o = p.back();
        p.pop_back();
        release(o);
    }
}

// ---------------------------------------------------------------------------------------------------------------
// method lookup
// ---------------------------------------------------------------------------------------------------------------
static Cache* new_cache(uint32_t cap) {
    auto* c = static_cast<Cache*>(calloc(1, sizeof(Cache) + sizeof(Cache::Slot) * cap));
    c->mask = cap - 1;
    c->epoch = g_epoch.load();
    return c;
}

static inline IMP cache_find(RClass* r, SEL s) {
    Cache* c = r->cache.load(std::memory_order_acquire);
    if (!c || c->epoch != g_epoch.load(std::memory_order_relaxed)) return nullptr;
    uint32_t i = (reinterpret_cast<uintptr_t>(s) >> 3) & c->mask;
    for (uint32_t n = 0; n <= c->mask; ++n, i = (i + 1) & c->mask) {
        SEL k = c->slots[i].sel.load(std::memory_order_acquire);
        if (k == s) return c->slots[i].imp.load(std::memory_order_relaxed);
        if (!k) return nullptr;
    }
    return nullptr;
}

static void cache_insert_locked(RClass* r, SEL s, IMP imp) {
    Cache* c = r->cache.load();
    if (!c || c->epoch != g_epoch.load()) {
        c = new_cache(64);
        r->cache.store(c, std::memory_order_release);   // the old table is leaked: readers may still be in it
    }
    if ((c->count + 1) * 2 > c->mask + 1) {
        Cache* bigger = new_cache((c->mask + 1) * 2);
        for (uint32_t i = 0; i <= c->mask; ++i) {
            SEL k = c->slots[i].sel.load();
            if (!k) continue;
            uint32_t j = (reinterpret_cast<uintptr_t>(k) >> 3) & bigger->mask;
            while (bigger->slots[j].sel.load()) j = (j + 1) & bigger->mask;
            bigger->slots[j].imp.store(c->slots[i].imp.load());
            bigger->slots[j].sel.store(k);
            bigger->count++;
        }
        c = bigger;
        r->cache.store(c, std::memory_order_release);
    }
    uint32_t i = (reinterpret_cast<uintptr_t>(s) >> 3) & c->mask;
    while (true) {
        SEL k = c->slots[i].sel.load();
        if (k == s) { c->slots[i].imp.store(imp); return; }
        if (!k) break;
        i = (i + 1) & c->mask;
    }
    c->slots[i].imp.store(imp, std::memory_order_relaxed);
    c->slots[i].sel.store(s, std::memory_order_release);
    c->count++;
}

static MethodEntry* find_method_locked(RClass* r, SEL s) {
    for (; r; r = r->super) {
        auto it = r->methods.find(s);
        if (it != r->methods.end()) return it->second;
    }
    return nullptr;
}

// +initialize: superclasses first, once per class, before the class (or an instance) receives its first message
static void ensure_initialized(RClass* cls) {
    if (!cls || cls->init_state.load(std::memory_order_acquire) == 2) return;
    if (cls->super) ensure_initialized(cls->super);
    {
        std::lock_guard<std::recursive_mutex> l(g_rt);
        int st = cls->init_state.load();
        if (st == 2) return;
        if (st == 1) {
            if (pthread_equal(cls->init_thread, pthread_self())) return;   // re-entrant message during +initialize
        } else {
            cls->init_state = 1;
            cls->init_thread = pthread_self();
            goto run;
        }
    }
    while (cls->init_state.load() != 2) usleep(100);
    return;
run:
    if (trace_enabled("init")) log("+[%s initialize]", cls->name.c_str());
    send<void>(reinterpret_cast<id>(cls->cls), "initialize");
    cls->init_state.store(2, std::memory_order_release);
}

struct MissKey { RClass* r; SEL s; bool operator==(const MissKey& o) const { return r == o.r && s == o.s; } };
struct MissHash { size_t operator()(const MissKey& k) const { return std::hash<void*>()(k.r) ^ std::hash<const void*>()(k.s); } };
static std::unordered_set<MissKey, MissHash>* g_misses;

static thread_local id t_forward_target;

static IMP slow_lookup(RClass* r, SEL s, id obj, bool forward) {
    IMP imp = nullptr;
    {
        std::lock_guard<std::recursive_mutex> l(g_rt);
        if (MethodEntry* m = find_method_locked(r, s)) {
            imp = m->imp;
            cache_insert_locked(r, s, imp);
            return imp;
        }
    }
    if (!forward) return nullptr;
    // forwardingTargetForSelector: overridden by a guest class
    static SEL s_fwd = sel("forwardingTargetForSelector:");
    if (s != s_fwd && !r->zombie) {
        MethodEntry* m;
        {
            std::lock_guard<std::recursive_mutex> l(g_rt);
            m = find_method_locked(r, s_fwd);
        }
        if (m && !rc_of_class(r->cls)->native && m->imp) {
            RClass* owner = nullptr;
            {
                std::lock_guard<std::recursive_mutex> l(g_rt);
                for (RClass* c = r; c; c = c->super)
                    if (c->methods.count(s_fwd)) { owner = c; break; }
            }
            if (owner && !owner->native) {
                id target = reinterpret_cast<id (*)(id, SEL, SEL)>(m->imp)(obj, s_fwd, s);
                if (target && target != obj) {
                    t_forward_target = target;
                    return reinterpret_cast<IMP>(&app_forward_thunk);
                }
            }
        }
    }
    {
        std::lock_guard<std::recursive_mutex> l(g_rt);
        if (!g_misses) g_misses = new std::unordered_set<MissKey, MissHash>();
        if (g_misses->insert({r, s}).second) {
            if (r->zombie) {
                log("*** message -%s sent to deallocated instance %p", s, static_cast<void*>(obj));
            } else {
                log("MISSING %c[%s %s] recv=%p isa=%p", r->is_meta ? '+' : '-', r->name.c_str(), s,
                    static_cast<void*>(obj), reinterpret_cast<void*>(obj->isa));
            }
        }
        cache_insert_locked(r, s, nil_imp());
    }
    return nil_imp();
}

static inline RClass* receiver_class(id obj) {
    // A class message may arrive addressed at either struct: the class (0x…c078) or its metaclass (0x…c108). Guest
    // Swift code hands us the metaclass, and its isa is the *root* metaclass, so looking the receiver up through isa
    // landed on NSObject and every class method (sharedApplication, mainScreen, blackColor, standardUserDefaults)
    // reported MISSING. When the receiver pointer is itself a registered class struct, its own lookup chain applies.
    {
        std::lock_guard<std::recursive_mutex> l(g_rt);
        auto it = by_addr().find(reinterpret_cast<Class>(obj));
        if (it != by_addr().end()) {
            RClass* own = it->second;
            if (own->is_meta) return own;
            return own->meta ? own->meta : own;
        }
    }
    RClass* r = rc_of_class(obj->isa);
    if (!r) {
        static std::atomic<int> bad{0};
        if (bad.fetch_add(1) < 20) log("bad isa %p for object %p", reinterpret_cast<void*>(obj->isa), static_cast<void*>(obj));
    }
    return r;
}

// A handle that reaches the runtime with its low bit set is the same object carrying a stale tag: every object this
// runtime mints lives in a low-arena block at a 16-byte boundary, so the untagged address names that object whenever it
// falls inside one of those blocks (and, for a class/metatype handle, whenever it is already a registered address).
// Masking it here keeps a tagged reference from being dereferenced as an odd pointer, which is how a window's
// rootViewController slot ended up holding a …801 value and reporting "bad isa" on every later message.
// Whatever an address names, if this runtime knows it, this returns the 32-bit handle that names it back: a registered
// class/metatype address, an object, or the object that belongs to a header block (the header sits sizeof(Header) before
// its object and carries kObjMagic). Returns 0 when the address names nothing.
static uint32_t handle_for_base(uintptr_t base) {
    if (base < 0x1000) return 0;
    {
        std::lock_guard<std::recursive_mutex> l(g_rt);
        if (by_addr().count(base)) return static_cast<uint32_t>(base);
    }
    if (!in_low_arena(base)) return 0;
    id o = reinterpret_cast<id>(base);
    if (o->isa && rc_of_class(o->isa)) return static_cast<uint32_t>(base);
    const Header* h = reinterpret_cast<const Header*>(base);
    if (h->magic == kObjMagic) {
        const uintptr_t obj = base + sizeof(Header);
        id at = reinterpret_cast<id>(obj);
        if (at->isa && rc_of_class(at->isa)) return static_cast<uint32_t>(obj);
    }
    return 0;
}

// A handle that reaches the runtime carrying bits its address cannot use is the same object with a tag on top. Only the
// low bits an address could never occupy are dropped, and only when what survives actually names something here, so a
// value that names nothing is returned untouched instead of being turned into an invented object.
uint32_t normalize_object_handle(uint32_t v) {
    if (!v || !(v & 1u)) return v;
    const uintptr_t bits = v;
    for (int drop = 1; drop <= 4; ++drop) {
        const uintptr_t base = bits & ~static_cast<uintptr_t>((1u << drop) - 1u);
        if (base < 0x1000) return v;
        const uint32_t resolved = handle_for_base(base);
        if (!resolved) continue;
        static std::atomic<int> shown{0};
        if (shown.fetch_add(1) < 12) {
            const char* what = "object";
            if (const RClass* r = rc_of_class(reinterpret_cast<Class>(static_cast<uintptr_t>(resolved)))) what = r->name.c_str();
            std::printf("[handle] tagged 0x%08x names 0x%08x (%s), %d low bit%s dropped\n", v, resolved, what, drop,
                        drop == 1 ? "" : "s");
        }
        return resolved;
    }
    return v;
}

// ---- Host objects that live above the 32-bit range --------------------------------------------------------------
// 32-bit guest code keeps every reference in a 32-bit register, an ivar or a struct slot, so a host object above 4 GB
// cannot cross the boundary as its own address: the guest would keep the low half and later read the rest of a heap
// address as an object, a metadata record or a vtable entry. Such a pointer crosses as a proxy instead - an ordinary
// object minted in the low arena whose payload is the native address - memoised in both directions, so one host object
// always answers one handle (identity comparisons, ivar round-trips and `isEqual:`-style checks then agree with the
// identity the host itself uses). Every host entry point that takes or returns an object translates here.
struct HostProxy {
    Class isa;          // the proxy class; the guest sees this word as its isa
    uintptr_t native;   // the object the host actually holds; never read by guest code
    uint32_t magic;
    uint32_t reserved;
};
constexpr uint32_t kHostProxyMagic = 0x9a0b1ec7u;

static std::recursive_mutex g_proxy_mu;
static std::unordered_map<uintptr_t, uint32_t>* g_proxy_of;    // native address -> handle the guest holds
static std::unordered_map<uint32_t, uintptr_t>* g_native_of;   // handle -> native address
static Class g_proxy_class;

// One class for every boxed host object. NSObject, so the messages a guest may legitimately send to an opaque object
// (`class`, `description`, `isEqual:`, `hash`, retain/release) have an answer, while the messages that need the real
// object are dispatched through host_object_pointer() before any lookup happens.
static Class host_proxy_class() {
    if (!g_proxy_class) g_proxy_class = def_class("_XNHostObjectProxy", "NSObject", sizeof(HostProxy));
    return g_proxy_class;
}

// Set by the loader: true for a 32-bit value inside one of the guest's own mapped regions. Without it the runtime only
// trusts the addresses it minted itself, which is the conservative answer rather than a wrong one.
static bool (*g_guest_names)(uint32_t) = nullptr;

void set_guest_address_predicate(bool (*fn)(uint32_t)) { g_guest_names = fn; }

static bool guest_can_name(uintptr_t a) {
    if (a > 0xFFFFFFFFull) return false;
    const uint32_t v = static_cast<uint32_t>(a);
    if (in_low_arena(v)) return true;   // a handle this runtime minted, whatever the loader knows
    if (g_guest_names) return g_guest_names(v);
    return in_image(reinterpret_cast<const void*>(static_cast<uintptr_t>(v)));
}

uint32_t host_object_handle(uintptr_t native) {
    if (!native) return 0;
    // An object crosses as its own address only when the guest can actually name that address: a guest image, its heap
    // or stack, or a low-arena handle this runtime minted. Living below 4 GB is not the same test: the Foundation fakes
    // sit in the host's own heap below 4 GB, and handing one over raw made guest code dereference host memory (a Swift
    // init reading `[bundle + 0x14]` landed outside the guest's mapping), so those cross as proxies now.
    if (guest_can_name(native)) return static_cast<uint32_t>(native);
    std::lock_guard<std::recursive_mutex> l(g_proxy_mu);
    if (!g_proxy_of) g_proxy_of = new std::unordered_map<uintptr_t, uint32_t>();
    if (auto it = g_proxy_of->find(native); it != g_proxy_of->end()) return it->second;
    Class c = host_proxy_class();
    if (!c) return 0;
    id o = alloc(c);
    if (!o) return 0;
    auto* p = reinterpret_cast<HostProxy*>(o);
    p->native = native;
    p->magic = kHostProxyMagic;
    if (!g_native_of) g_native_of = new std::unordered_map<uint32_t, uintptr_t>();
    const uint32_t handle = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(o));
    (*g_proxy_of)[native] = handle;
    (*g_native_of)[handle] = native;
    return handle;
}

uintptr_t host_object_pointer(uint32_t handle) {
    if (!handle) return 0;
    std::lock_guard<std::recursive_mutex> l(g_proxy_mu);
    if (!g_native_of || g_native_of->empty()) return handle;
    auto it = g_native_of->find(handle);
    return it == g_native_of->end() ? handle : it->second;
}

bool host_object_is_proxy(uint32_t handle) {
    if (!handle) return false;
    std::lock_guard<std::recursive_mutex> l(g_proxy_mu);
    return g_native_of && g_native_of->find(handle) != g_native_of->end();
}

IMP lookup(id obj, SEL s) {
    if (!obj) return nil_imp();
    if (getenv("LOADER_TRACE_VC") && s && std::strcmp(s, "viewDidLoad") == 0)
        log("lookup(inner) viewDidLoad for %s isa=%#lx", class_name(obj->isa), static_cast<unsigned long>(reinterpret_cast<uintptr_t>(obj->isa)));
    RClass* r = receiver_class(obj);
    if (!r) return nil_imp();
    RClass* init_cls = r->is_meta ? r->instance : r;
    if (init_cls && init_cls->init_state.load(std::memory_order_acquire) != 2) ensure_initialized(init_cls);
    const bool trace_vdl = getenv("LOADER_TRACE_VC") && s && std::strcmp(s, "viewDidLoad") == 0;
    if (IMP imp = cache_find(r, s)) {
        if (trace_vdl) log("  viewDidLoad IMP (cache) %p guest=%d", reinterpret_cast<void*>(imp), in_image(reinterpret_cast<void*>(imp)) ? 1 : 0);
        return imp;
    }
    IMP imp = slow_lookup(r, s, obj, true);
    if (trace_vdl) log("  viewDidLoad IMP (slow) %p guest=%d", reinterpret_cast<void*>(imp), in_image(reinterpret_cast<void*>(imp)) ? 1 : 0);
    return imp;
}

IMP lookup_noforward(id obj, SEL s) {
    if (!obj) return nullptr;
    RClass* r = rc_of_class(obj->isa);
    if (!r) return nullptr;
    IMP imp = cache_find(r, s);
    if (imp == nil_imp()) return nullptr;
    if (imp) return imp;
    return slow_lookup(r, s, obj, false);
}

bool responds(id obj, SEL s) { return lookup_noforward(obj, s) != nullptr; }

// The IMP registered in the class's own method list, bypassing the dispatch cache. Used where a stale cache entry would
// otherwise hide a guest method (for example right after a class's methods are parsed).
IMP method_imp(id obj, SEL s) {
    RClass* r = rc_of_class(obj ? obj->isa : 0);
    if (!r) return nullptr;
    auto it = r->methods.find(s);
    // The entry's IMP, not the entry: callers use this to call the method (app_text.cpp does), so handing back the
    // MethodEntry* made them jump into the runtime's own tables.
    return it == r->methods.end() ? nullptr : it->second->imp;
}

IMP lookup_super(Class from, SEL s) {
    RClass* r = rc_of_class(from);
    if (!r || !r->super) return nullptr;
    std::lock_guard<std::recursive_mutex> l(g_rt);
    MethodEntry* m = find_method_locked(r->super, s);
    return m ? m->imp : nullptr;
}

// Reverse lookup for the 32-bit loader's stop reports: an address on the guest stack or in a register usually belongs to
// one of the app's own methods, and "0x10016f34" on its own does not say where the run was.
extern "C" const char* app_armv7_describe_imp(uint32_t addr) {
    static char buf[192];
    std::lock_guard<std::recursive_mutex> l(g_rt);
    for (const auto& kv : by_addr()) {
        RClass* r = kv.second;
        if (!r) continue;
        for (const auto& m : r->methods) {
            if (static_cast<uint32_t>(reinterpret_cast<uintptr_t>(m.second->imp) & ~1ull) != addr) continue;
            std::snprintf(buf, sizeof buf, "%s %c%s", r->name.c_str(), r->is_meta ? '+' : '-', m.first ? m.first : "?");
            return buf;
        }
    }
    return nullptr;
}

}  // namespace app

using namespace app;

extern "C" IMP app_lookup_c(id obj, SEL s) {
    if (reinterpret_cast<uintptr_t>(obj) < 0x1000) {   // 0/1 sentinels must never be dereferenced as objects
        log("msgSend receiver %p sel %s -> nil", reinterpret_cast<void*>(obj), s ? s : "?");
        void** fp = reinterpret_cast<void**>(__builtin_frame_address(0));
        for (int i = 0; fp && i < 8; ++i) {
            void* ret = fp[1];
            if (ret) log("  caller[%d] %p", i, ret);
            fp = reinterpret_cast<void**>(fp[0]);
        }
        return nil_imp();
    }
    if (getenv("LOADER_TRACE_MSG")) {
        RClass* r = rc_of_class(obj->isa);
        log("msg %c[%s %s]", r && r->is_meta ? '+' : '-', r ? r->name.c_str() : "?", s);
    }
    IMP imp = lookup(obj, s);
    if (getenv("LOADER_TRACE_VC") && s && std::strcmp(s, "viewDidLoad") == 0)
        log("lookup viewDidLoad -> %p (guest=%d) for %s", reinterpret_cast<void*>(imp), in_image(reinterpret_cast<void*>(imp)) ? 1 : 0,
            class_name(obj ? obj->isa : 0));
    return imp;
}

// objc_super { receiver, current_class }: search starts at current_class's superclass
// An initializer always hands its receiver back; ObjC and Swift both read the result as `self`. When a superclass has
// no implementation, answering the message with nil turns `super.init(...)` into a nil self, which the guest then
// dereferences (seen as a fault at [self + offset] inside a Swift initializer while a storyboard nib instantiated).
// `init`, `initWith...` and the ObjC-style `initWith...:` all follow that rule, and returning the receiver is also
// what the fakes do for every initializer they do implement.
extern "C" id app_self_imp(id self, SEL) { return self; }
static bool init_selector(SEL s) {
    const char* n = reinterpret_cast<const char*>(s);
    return n && (std::strcmp(n, "init") == 0 || std::strncmp(n, "initWith", 8) == 0);
}
static IMP super_fallback(SEL s) {
    return init_selector(s) ? reinterpret_cast<IMP>(&app_self_imp) : nil_imp();
}

extern "C" IMP app_lookup_super2_c(uintptr_t* sup, SEL s) {
    RClass* r = rc_of_class(static_cast<Class>(sup[1]));
    // Swift reaches `super` through objc_msgSendSuper2 with the class from _swift_getObjectType, and that is a guest
    // metadata address rather than a host class record, so rc_of_class can fail to name it. The receiver's own class
    // is the right answer then: the message has to start above the class that defined the initializer, and the object
    // knows that class even when the pointer the compiler passed does not resolve.
    if (!r) r = receiver_class(reinterpret_cast<id>(sup[0]));
    if (!r) return super_fallback(s);
    RClass* start = r->super;
    if (!start) return super_fallback(s);
    if (IMP imp = cache_find(start, s)) return imp;
    IMP imp = slow_lookup(start, s, reinterpret_cast<id>(sup[0]), true);
    if (imp == nil_imp()) imp = super_fallback(s);
    return imp;
}

extern "C" IMP app_lookup_super_c(uintptr_t* sup, SEL s) {
    RClass* r = rc_of_class(static_cast<Class>(sup[1]));
    if (!r) r = receiver_class(reinterpret_cast<id>(sup[0]));
    if (!r) return super_fallback(s);
    if (IMP imp = cache_find(r, s)) return imp;
    IMP imp = slow_lookup(r, s, reinterpret_cast<id>(sup[0]), true);
    if (imp == nil_imp()) imp = super_fallback(s);
    return imp;
}

extern "C" id app_take_forward_target() { id t = t_forward_target; t_forward_target = nullptr; return t; }

// ---------------------------------------------------------------------------------------------------------------
// guest image registration
// ---------------------------------------------------------------------------------------------------------------
namespace app {

static constexpr uintptr_t kPtrMask = 0x00007ffffffffff8ull;
static inline uintptr_t rd(uintptr_t a) { return *reinterpret_cast<uintptr_t*>(a); }
static inline uint32_t rd32(uintptr_t a) { return *reinterpret_cast<uint32_t*>(a); }
static inline int32_t rdi32(uintptr_t a) { return *reinterpret_cast<int32_t*>(a); }

static const char* safe_class_name(uintptr_t p);

// A __objc_selrefs slot that is not a pointer into the image can still be one of the selectors interned by sel()
// (a heap copy made when the name was not in the image); recover its spelling by reverse lookup.
static const char* selector_for_pointer(uintptr_t p) {
    std::lock_guard<std::mutex> l(g_sel_mu);
    if (!g_sels) return nullptr;
    for (const auto& kv : *g_sels) if (reinterpret_cast<uintptr_t>(kv.second) == p) return kv.first.c_str();
    return nullptr;
}

static void read_method_list_locked(uintptr_t list, RClass* into) {
    if (!list || (list & 7) || !in_image(reinterpret_cast<const void*>(list))) return;
    uint32_t ent = rd32(list), cnt = rd32(list + 4);
    bool rel = ent & 0x80000000u;
    uint32_t esz = rel ? 12 : (ent & 0xfffc);
    if (!rel && esz < 24) esz = 24;
    if (cnt > 4096) return;   // not a method list: the word came from another layout
    for (uint32_t i = 0; i < cnt; ++i) {
        uintptr_t e = list + 8 + i * esz;
        // The name field is either the selector string itself (classic lists) or a selector *slot* holding a pointer
        // to it (relative lists). The slot comes first: the bytes of a pointer can all be printable, depending on
        // where the image was loaded, while the bytes of a name never make a pointer to a selector.
        uintptr_t namep = rel ? e + rdi32(e) : rd(e);
        // A selector is ASCII; a selector slot's pointer bytes are not (0x8d, 0x00, ...), and accepting those as a
        // name would register a garbage method and hide the real one.
        auto selector_name = [](const char* s) -> const char* {
            if (!s || !*s) return nullptr;
            for (const unsigned char* p = reinterpret_cast<const unsigned char*>(s); *p; ++p)
                if (*p < 0x20 || *p > 0x7e) return nullptr;
            return s;
        };
        const char* name = rel ? nullptr : selector_name(safe_class_name(namep));
        if (!name && namep && (namep & 7) == 0 && in_image(reinterpret_cast<const void*>(namep))) {
            uintptr_t slot = rd(namep);
            if (!in_image(reinterpret_cast<const void*>(slot))) {
                if (const char* interned = selector_for_pointer(slot)) {
                    name = selector_name(interned);
                } else {
                    // chained-fixup rebase that the loader did not apply on this pass: bits 0..35 are the target offset
                    const uintptr_t decoded = image_base() + (slot & 0xfffffffffull);
                    if (in_image(reinterpret_cast<const void*>(decoded))) slot = decoded;
                }
            }
            if (!name && in_image(reinterpret_cast<const void*>(slot))) name = selector_name(safe_class_name(slot));
        }
        if (!name && rel) name = selector_name(safe_class_name(namep));
        // Only follow entries whose selector really is a string in the image: a Swift class descriptor has no ObjC
        // method list behind ro+32, and the word there points at something that is not one.
        if (getenv("LOADER_TRACE_MLIST") && into->name.find("ViewController") != std::string::npos)
            log("mlist %s [%u/%u] list=%p e=%p namep=%p slot=%p name=%s nameoff=%d impoff=%d", into->name.c_str(), i, cnt,
                reinterpret_cast<void*>(list), reinterpret_cast<void*>(e), reinterpret_cast<void*>(namep),
                (namep && (namep & 7) == 0 && in_image(reinterpret_cast<const void*>(namep))) ? reinterpret_cast<void*>(rd(namep)) : nullptr,
                name ? name : "(none)", rdi32(e), rdi32(e + 8));
        if (!name) continue;
        const char* types = rel ? reinterpret_cast<const char*>(e + 4 + rdi32(e + 4))
                                : reinterpret_cast<const char*>(rd(e + 8));
        IMP imp = rel ? reinterpret_cast<IMP>(e + 8 + rdi32(e + 8))
                      : reinterpret_cast<IMP>(rd(e + 16));
        if (!imp) continue;
        if (rel) {
            add_method_locked(into, sel(name), imp, types);
        } else {
            SEL canon = sel(name);
            *reinterpret_cast<uintptr_t*>(e) = reinterpret_cast<uintptr_t>(canon);   // uniqued, as libobjc does
            add_method_locked(into, canon, imp, types);
        }
    }
}

static void read_protocols(uintptr_t list, RClass* into) {
    if (!list || (list & 7) || !in_image(reinterpret_cast<const void*>(list))) return;
    uint64_t n = rd(list);
    if (n > 1024) return;
    for (uint64_t i = 0; i < n; ++i) into->protocols.push_back(rd(list + 8 + 8 * i));
}

// A class_ro_t name is only taken when it really is a string inside the image: Swift class metadata shares the
// class_t layout but its rodata has no ObjC name field, so the word at +24 is some other field of the descriptor.
// A name is a plain C string, not a struct: __objc_classname packs its bytes, so the pointer is often unaligned.
static const char* safe_class_name(uintptr_t p) {
    if (!p || !in_image(reinterpret_cast<const void*>(p))) return nullptr;
    const char* s = reinterpret_cast<const char*>(p);
    for (size_t i = 0; i < 256; ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (!c) return i ? s : nullptr;
        if (c < 0x20 || c == 0x7f) return nullptr;  // not a class name: the pointer came from another layout
    }
    return nullptr;
}

static RClass* register_guest_class_locked(uintptr_t cls, bool heap_metadata = false) {
    auto it = by_addr().find(cls);
    if (it != by_addr().end()) return it->second;
    uintptr_t meta = rd(cls) & ~7ull;
    auto mk = [&](uintptr_t c, bool is_meta) {
        auto* r = new RClass();
        r->cls = c;
        r->is_meta = is_meta;
        // Bits 0..1 of class data are FAST_IS_SWIFT_LEGACY / FAST_IS_SWIFT_STABLE; a Swift class has no ObjC
        // class_ro_t behind the pointer, only Swift's own class descriptor.
        const uintptr_t data = rd(c + 32);
        const bool swift = (data & 3) != 0;
        uintptr_t ro = data & kPtrMask;
        r->swift = swift;
        r->inst_size = 8;
        const char* nm = nullptr;
        if (ro && (ro & 7) == 0 && (heap_metadata || in_image(reinterpret_cast<const void*>(ro)))) {
            r->ro = ro;
            // class_ro_t (32-bit): flags, instanceStart, instanceSize. instanceStart is where this class's own ivars
            // begin, i.e. the inline footprint its superclass must already occupy; instanceSize is the total.
            const uint32_t start = rd32(ro + 4);
            const uint32_t sz = rd32(ro + 8);
            // Measured on JellyCar Worlds (engine mode: a real 64-bit image with consistent class_ro_t): accepting
            // `sz >= start` and widening superclasses to a subclass's ivar start both broke the title — 3,832
            // `abnormal mesh bounds ... NaN` lines and a paper-only screen, against 2 lines and a fully drawn title UI
            // with the plain `sz >= 8` rule. The widening stays behind LOADER_INST_WIDEN=1 for apps whose classes were
            // laid out against a bridged host superclass.
            static const bool inst_widen = getenv("LOADER_INST_WIDEN") != nullptr;
            if (sz >= 8 && sz < 0x100000) r->inst_size = sz;
            nm = safe_class_name(rd(ro + 24));
            // A class's realised inline size has to cover the ivar start of every subclass it has, whatever that
            // subclass was compiled against: a bridged host superclass whose own stand-in is smaller than the offset
            // the guest's class was laid out at would otherwise hand the guest a block shorter than its own layout.
            if (inst_widen && start >= 8 && start < 0x100000) {
                uintptr_t sup_slot = rd(c + 4);
                for (int depth = 0; depth < 32 && sup_slot; ++depth) {
                    auto sit = by_addr().find(sup_slot);
                    if (sit == by_addr().end()) break;
                    RClass* s = sit->second;
                    if (s->inst_size >= start) break;
                    s->inst_size = start;
                    sup_slot = rd(sup_slot + 4);
                }
            }
        }
        if (nm) {
            r->name = nm;
            read_method_list_locked(rd(ro + 32), r);
            if (trace_enabled("swift") &&
                (r->name.find("SceneDelegate") != std::string::npos || r->name.find("AppDelegate") != std::string::npos ||
                 (getenv("LOADER_TRACE_MORE_CLASSES") && r->name.find("ViewController") != std::string::npos))) {
                log("%s methods (%zu):", r->name.c_str(), r->methods.size());
                for (const auto& m : r->methods) log("  %s -> %p", m.first, reinterpret_cast<void*>(m.second));
                log("  meta=%p (+0x%zx) data=%p (+0x%zx)", reinterpret_cast<void*>(c), static_cast<size_t>(c - image_base()),
                    reinterpret_cast<void*>(ro), static_cast<size_t>(ro - image_base()));
                for (int i = 0; i < 12; ++i)
                    log("  data[%02x]=%016llx", i * 8, static_cast<unsigned long long>(rd(ro + i * 8)));
                for (int i = 0; i < 16; ++i)
                    log("  meta[%02x]=%016llx", i * 8, static_cast<unsigned long long>(rd(c + i * 8)));
            }
            read_protocols(rd(ro + 40), r);
        } else {
            char buf[48];
            std::snprintf(buf, sizeof buf, "%s@%llx", swift ? "swift" : "class",
                          static_cast<unsigned long long>(c));
            r->name = buf;
        }
        by_addr()[c] = r;
        reinterpret_cast<class_t*>(c)->cache = reinterpret_cast<uintptr_t>(r);
        return r;
    };
    RClass* rc = mk(cls, false);
    RClass* rm = mk(meta, true);
    rc->meta = rm;
    rm->instance = rc;
    by_name()[rc->name] = rc;
    return rc;
}

static void link_super_locked(RClass* r) {
    uintptr_t sup = rd(r->cls + 8) & ~7ull;
    if (!sup) {
        // a guest root class: its metaclass's superclass is the class itself
        r->super = r->is_meta ? r->instance : nullptr;
        return;
    }
    auto it = by_addr().find(sup);
    if (it != by_addr().end()) {
        r->super = it->second;
    } else {
        log("class %s%s: unknown superclass %p, using NSObject", r->is_meta ? "meta " : "", r->name.c_str(), reinterpret_cast<void*>(sup));
        r->super = r->is_meta ? g_nsobject->meta : g_nsobject;
    }
}

static void mark_swift_root_locked(RClass* r) {
    const RClass* top = r;
    while (top->super && top->super != top && top->super->super != top) top = top->super;
    r->swift_root = top->name == "_TtCs12_SwiftObject" || top->name == "Swift._SwiftObject";
}

// Classes the Swift runtime builds or completes while running (generic instantiations, resilient layouts).
static Class rt_realize_swift_class(Class c) {
    if (!c) return 0;
    std::lock_guard<std::recursive_mutex> l(g_rt);
    const bool known = by_addr().count(c) != 0;
    RClass* r = register_guest_class_locked(c, true);
    if (!known) {
        for (RClass* k : {r, r->meta}) { link_super_locked(k); mark_swift_root_locked(k); }
        invalidate_caches();
    }
    if (r->ro) r->inst_size = std::max<uint32_t>(8, rd32(r->ro + 8));
    return c;
}
static Class rt_realize_class_from_swift(Class c, void*) { return rt_realize_swift_class(c); }
static Class rt_read_class_pair(Class c, const void*) { return rt_realize_swift_class(c); }

static std::vector<std::pair<RClass*, IMP>> g_load_list;

void boot_guest(const ImageInfo& im) {
    g_no_free = getenv("LOADER_APP_NO_FREE") != nullptr;
    g_zombies = getenv("LOADER_APP_ZOMBIES") != nullptr;
    set_image_range(im.base, im.base + im.size);
    register_image(im);
}

void register_image(const ImageInfo& im) {
    std::lock_guard<std::recursive_mutex> l(g_rt);
    // uniqued selector references: a slot is either already a rebased pointer to the string or still the raw
    // chained-fixup value (0x1<<56 | target offset). Passing the raw value to sel() would intern whatever bytes
    // live at address 0x10000000xxxxxxxx, so decode it first and leave anything unresolved alone.
    for (uintptr_t p = im.selrefs; p < im.selrefs + im.selrefs_size; p += 8) {
        auto* slot = reinterpret_cast<uintptr_t*>(p);
        uintptr_t str = *slot;
        if (!in_image(reinterpret_cast<const void*>(str))) {
            const uintptr_t decoded = im.base + (str & 0xfffffffffull);
            if (in_image(reinterpret_cast<const void*>(decoded))) str = decoded;
        }
        if (in_image(reinterpret_cast<const void*>(str))) *slot = reinterpret_cast<uintptr_t>(sel(reinterpret_cast<const char*>(str)));
    }
    std::vector<RClass*> guest;
    size_t n_swift = 0;
    for (uintptr_t p = im.classlist; p < im.classlist + im.classlist_size; p += 8) {
        uintptr_t c = rd(p) & ~7ull;
        if (!c) continue;
        RClass* r = register_guest_class_locked(c);
        if (getenv("LOADER_TRACE_CLASS"))
            log("guest class %p \"%s\" super %p \"%s\"%s", reinterpret_cast<void*>(c), r->name.c_str(),
                reinterpret_cast<void*>(rd(c + 8)), class_name(reinterpret_cast<Class>(rd(c + 8))),
                r->swift ? " (swift)" : "");
        if (r->swift) ++n_swift;
        guest.push_back(r);
        guest.push_back(r->meta);
    }
    if (!guest.empty()) log("%zu guest classes, %zu with Swift metadata", guest.size() / 2, n_swift);
    for (RClass* r : guest) link_super_locked(r);
    for (RClass* r : guest) mark_swift_root_locked(r);
    size_t ncat = 0;
    auto attach = [&](uintptr_t list, uintptr_t size, bool nonlazy) {
        for (uintptr_t p = list; p < list + size; p += 8) {
            uintptr_t cat = rd(p) & ~7ull;
            if (!cat) continue;
            uintptr_t cls = rd(cat + 8) & ~7ull;
            RClass* r = rc_of_class(cls);
            if (!r) {
                log("category %s on unknown class %p", reinterpret_cast<const char*>(rd(cat)), reinterpret_cast<void*>(cls));
                continue;
            }
            read_method_list_locked(rd(cat + 16), r);
            if (r->meta) read_method_list_locked(rd(cat + 24), r->meta);
            read_protocols(rd(cat + 32), r);
            ++ncat;
            (void)nonlazy;
        }
    };
    attach(im.catlist, im.catlist_size, false);
    attach(im.nlcatlist, im.nlcatlist_size, true);
    invalidate_caches();
    log("runtime: %zu guest classes, %zu categories, %zu selectors", guest.size() / 2, ncat, g_sels ? g_sels->size() : 0);
    // +load: non-lazy classes, superclasses first (skip compatibility shims that patch the system runtime)
    static const char* kSkipLoad[] = {"__ARCLite__", "CBDynamicallyLoadedDependencies"};
    for (uintptr_t p = im.nlclslist; p < im.nlclslist + im.nlclslist_size; p += 8) {
        uintptr_t c = rd(p) & ~7ull;
        RClass* r = rc_of_class(c);
        if (!r) continue;
        bool skip = false;
        for (const char* s : kSkipLoad) skip |= r->name == s;
        auto it = r->meta->methods.find(sel("load"));
        if (it == r->meta->methods.end()) continue;
        if (skip) { log("+[%s load] skipped", r->name.c_str()); continue; }
        g_load_list.push_back({r, it->second->imp});
    }
}

void run_loads() {
    for (auto& [r, imp] : g_load_list) {
        log("+[%s load]", r->name.c_str());
        reinterpret_cast<void (*)(id, SEL)>(imp)(reinterpret_cast<id>(r->cls), sel("load"));
    }
    g_load_list.clear();
}

// the current implementation of a method (searching superclasses), or null
IMP method_imp(const char* cls_name, const char* sel_name, bool class_method) {
    std::lock_guard<std::recursive_mutex> l(g_rt);
    auto it = by_name().find(cls_name);
    if (it == by_name().end()) return nullptr;
    MethodEntry* m = find_method_locked(class_method ? it->second->meta : it->second, sel(sel_name));
    return m ? m->imp : nullptr;
}

// replaces a guest method with a native one (used to keep analytics/ad SDKs inert)
bool override_method(const char* cls_name, const char* sel_name, bool class_method, IMP imp) {
    std::lock_guard<std::recursive_mutex> l(g_rt);
    auto it = by_name().find(cls_name);
    if (it == by_name().end()) return false;
    RClass* r = class_method ? it->second->meta : it->second;
    add_method_locked(r, sel(sel_name), imp, nullptr);
    invalidate_caches();
    return true;
}

// ---------------------------------------------------------------------------------------------------------------
// protocols
// ---------------------------------------------------------------------------------------------------------------
static const char* protocol_name(uintptr_t p) { return p ? reinterpret_cast<const char*>(rd(p + 8)) : nullptr; }
static bool protocol_conforms(uintptr_t p, const char* name, int depth = 0) {
    if (!p || depth > 16) return false;
    const char* n = protocol_name(p);
    if (n && std::strcmp(n, name) == 0) return true;
    uintptr_t list = rd(p + 16);
    if (!list) return false;
    uint64_t cnt = rd(list);
    for (uint64_t i = 0; i < cnt; ++i)
        if (protocol_conforms(rd(list + 8 + 8 * i), name, depth + 1)) return true;
    return false;
}
bool class_conforms(Class c, const char* proto) {
    std::lock_guard<std::recursive_mutex> l(g_rt);
    for (RClass* r = rc_of_class(c); r; r = r->super) {
        if (r->proto_names.count(proto)) return true;
        for (uintptr_t p : r->protocols)
            if (protocol_conforms(p, proto)) return true;
    }
    return false;
}
void declare_protocol(Class c, const char* proto) {
    std::lock_guard<std::recursive_mutex> l(g_rt);
    if (RClass* r = rc_of_class(c)) r->proto_names.insert(proto);
}

// Protocol objects: the guest's protocol_t, or a native stand-in {isa, name}
static std::unordered_map<std::string, uintptr_t>* g_protocols;
uintptr_t protocol_named(const char* name) {
    std::lock_guard<std::recursive_mutex> l(g_rt);
    if (!g_protocols) g_protocols = new std::unordered_map<std::string, uintptr_t>();
    auto it = g_protocols->find(name);
    if (it != g_protocols->end()) return it->second;
    auto* p = static_cast<uintptr_t*>(calloc(1, sizeof(Header) + 80));
    reinterpret_cast<uint32_t*>(p)[0] = kClsMagic;
    reinterpret_cast<std::atomic<int32_t>*>(p)[1].store(kImmortal);
    uintptr_t* obj = p + sizeof(Header) / sizeof(uintptr_t);
    Class pc = class_named("Protocol");
    obj[0] = pc;
    obj[1] = reinterpret_cast<uintptr_t>(strdup(name));
    (*g_protocols)[name] = reinterpret_cast<uintptr_t>(obj);
    return reinterpret_cast<uintptr_t>(obj);
}
void register_guest_protocols(uintptr_t list, uintptr_t size) {
    std::lock_guard<std::recursive_mutex> l(g_rt);
    if (!g_protocols) g_protocols = new std::unordered_map<std::string, uintptr_t>();
    for (uintptr_t p = list; p < list + size; p += 8) {
        uintptr_t proto = rd(p) & ~7ull;
        if (const char* n = protocol_name(proto)) g_protocols->emplace(n, proto);
    }
}

}  // namespace app

// ---------------------------------------------------------------------------------------------------------------
// blocks
// ---------------------------------------------------------------------------------------------------------------
namespace {

struct BlockDescriptor { unsigned long reserved, size; void (*copy)(void*, const void*); void (*dispose)(const void*); };
struct BlockLayout { uintptr_t isa; std::atomic<int32_t> flags; int32_t reserved; void* invoke; BlockDescriptor* desc; };
struct Byref {
    uintptr_t isa;
    Byref* forwarding;
    std::atomic<int32_t> flags;
    uint32_t size;
    void (*keep)(Byref*, Byref*);
    void (*destroy)(Byref*);
};

enum : int32_t {
    BLOCK_REFCOUNT_MASK = 0xfffe,
    BLOCK_NEEDS_FREE = 1 << 24,
    BLOCK_HAS_COPY_DISPOSE = 1 << 25,
    BLOCK_IS_GC = 1 << 27,
    BLOCK_IS_GLOBAL = 1 << 28,
    BLOCK_BYREF_NEEDS_FREE = 1 << 24,
    BLOCK_BYREF_HAS_COPY_DISPOSE = 1 << 25,
};
enum { FIELD_IS_OBJECT = 3, FIELD_IS_BLOCK = 7, FIELD_IS_BYREF = 8, FIELD_IS_WEAK = 16, BYREF_CALLER = 128 };

Class g_malloc_block_cls = 0;

}  // namespace

extern "C" void* app_Block_copy(const void* arg) {
    if (!arg) return nullptr;
    auto* b = const_cast<BlockLayout*>(static_cast<const BlockLayout*>(arg));
    int32_t f = b->flags.load();
    if (f & BLOCK_IS_GLOBAL) return b;
    if (f & BLOCK_NEEDS_FREE) {
        b->flags.fetch_add(2);
        return b;
    }
    size_t size = b->desc->size;
    // heap blocks get an object header so retain/release/autorelease treat them as objects
    auto* mem = static_cast<uint8_t*>(malloc(16 + size));
    auto* h = reinterpret_cast<uint32_t*>(mem);
    h[0] = app::kBlkMagic;   // not an object header: blocks count in their own flags (see heap_block)
    auto* nb = reinterpret_cast<BlockLayout*>(mem + 16);
    std::memcpy(static_cast<void*>(nb), b, size);
    nb->isa = g_malloc_block_cls;
    nb->flags.store((f & ~(BLOCK_REFCOUNT_MASK)) | BLOCK_NEEDS_FREE | 2);
    if (f & BLOCK_HAS_COPY_DISPOSE) b->desc->copy(nb, b);
    return nb;
}

extern "C" void app_Block_release(const void* arg) {
    if (!arg) return;
    auto* b = const_cast<BlockLayout*>(static_cast<const BlockLayout*>(arg));
    int32_t f = b->flags.load();
    if (!(f & BLOCK_NEEDS_FREE)) return;
    if ((b->flags.fetch_sub(2) & BLOCK_REFCOUNT_MASK) == 2) {
        if (f & BLOCK_HAS_COPY_DISPOSE) b->desc->dispose(b);
        *reinterpret_cast<uint32_t*>(reinterpret_cast<uint8_t*>(b) - 16) = 0;
        free(reinterpret_cast<uint8_t*>(b) - 16);
    }
}

static Byref* byref_copy(Byref* src) {
    if (src->forwarding->flags.load() & BLOCK_REFCOUNT_MASK) {
        src->forwarding->flags.fetch_add(2);
        return src->forwarding;
    }
    auto* copy = static_cast<Byref*>(malloc(src->size));
    std::memcpy(static_cast<void*>(copy), src, src->size);
    copy->isa = 0;
    copy->flags.store(src->flags.load() | BLOCK_BYREF_NEEDS_FREE | 4);
    copy->forwarding = copy;
    src->forwarding = copy;
    if (src->flags.load() & BLOCK_BYREF_HAS_COPY_DISPOSE) {
        copy->keep = src->keep;
        copy->destroy = src->destroy;
        src->keep(copy, src);
    }
    return copy;
}

static void byref_release(Byref* b) {
    b = b->forwarding;
    if (!(b->flags.load() & BLOCK_BYREF_NEEDS_FREE)) return;
    if ((b->flags.fetch_sub(2) & BLOCK_REFCOUNT_MASK) == 2) {
        if (b->flags.load() & BLOCK_BYREF_HAS_COPY_DISPOSE) b->destroy(b);
        free(b);
    }
}

extern "C" void app_Block_object_assign(void* dst, const void* obj, int flags) {
    auto** d = static_cast<const void**>(dst);
    if (flags & BYREF_CALLER) { *d = obj; return; }
    switch (flags & 0x1f) {
        case FIELD_IS_OBJECT: app::retain(const_cast<id>(static_cast<const AppObj*>(obj))); *d = obj; break;
        case FIELD_IS_BLOCK: *d = app_Block_copy(obj); break;
        case FIELD_IS_BYREF:
        case FIELD_IS_BYREF | FIELD_IS_WEAK: *d = byref_copy(const_cast<Byref*>(static_cast<const Byref*>(obj))); break;
        default: *d = obj; break;
    }
}

extern "C" void app_Block_object_dispose(const void* obj, int flags) {
    if (flags & BYREF_CALLER) return;
    switch (flags & 0x1f) {
        case FIELD_IS_OBJECT: app::release(const_cast<id>(static_cast<const AppObj*>(obj))); break;
        case FIELD_IS_BLOCK: app_Block_release(obj); break;
        case FIELD_IS_BYREF:
        case FIELD_IS_BYREF | FIELD_IS_WEAK: byref_release(const_cast<Byref*>(static_cast<const Byref*>(obj))); break;
        default: break;
    }
}

// block objects receive retain/release/copy/autorelease like any object
namespace app {
id block_copy(id b) { return static_cast<id>(app_Block_copy(b)); }
void block_release(id b) { app_Block_release(b); }
void* block_invoke_ptr(id b) { return b ? reinterpret_cast<BlockLayout*>(b)->invoke : nullptr; }
}

// ---------------------------------------------------------------------------------------------------------------
// objc_* C API
// ---------------------------------------------------------------------------------------------------------------
extern "C" {

static id rt_retain(id o) { return app::retain(o); }
static void rt_release(id o) { app::release(o); }
static id rt_autorelease(id o) { return app::autorelease(o); }
static id rt_retain_autorelease(id o) { return app::autorelease(app::retain(o)); }
static void* rt_pool_push() { return app::pool_push(); }
static void rt_pool_pop(void* t) { app::pool_pop(t); }
static void rt_store_strong(id* loc, id v) {
    id old = *loc;
    if (old == v) return;
    *loc = app::retain(v);
    app::release(old);
}
static id rt_retain_block(id b) { return static_cast<id>(app_Block_copy(b)); }

static void weak_register(id* loc, id v) {
    if (!v || !app::has_header(v)) return;
    std::lock_guard<std::mutex> l(g_side_mu);
    if (!g_weak) g_weak = new std::unordered_map<id, std::set<id*>>();
    (*g_weak)[v].insert(loc);
}
static void weak_unregister(id* loc, id v) {
    if (!v) return;
    std::lock_guard<std::mutex> l(g_side_mu);
    if (!g_weak) return;
    auto it = g_weak->find(v);
    if (it != g_weak->end()) it->second.erase(loc);
}
static id rt_store_weak(id* loc, id v) {
    weak_unregister(loc, *loc);
    *loc = v;
    weak_register(loc, v);
    return v;
}
static id rt_init_weak(id* loc, id v) { *loc = nullptr; return rt_store_weak(loc, v); }
static void rt_destroy_weak(id* loc) { weak_unregister(loc, *loc); *loc = nullptr; }
static id rt_load_weak_retained(id* loc) {
    std::lock_guard<std::mutex> l(g_side_mu);
    id o = *loc;
    return o && app::try_retain(o) ? o : nullptr;   // nil once the object has started deallocating, as on iOS
}
static id rt_load_weak(id* loc) { return app::autorelease(rt_load_weak_retained(loc)); }
static void rt_copy_weak(id* to, id* from) { rt_init_weak(to, *from); }
static void rt_move_weak(id* to, id* from) { rt_init_weak(to, *from); rt_destroy_weak(from); }

static id rt_get_property(id self, SEL, ptrdiff_t off, bool atomic) {
    id v = *reinterpret_cast<id*>(reinterpret_cast<uint8_t*>(self) + off);
    if (!atomic) return v;
    return app::autorelease(app::retain(v));
}
static void rt_set_property(id self, SEL, ptrdiff_t off, id v, bool, signed char copy) {
    id* slot = reinterpret_cast<id*>(reinterpret_cast<uint8_t*>(self) + off);
    id nv = copy ? (copy == 2 ? app::send(v, "mutableCopy") : app::send(v, "copy")) : app::retain(v);
    id old = *slot;
    *slot = nv;
    app::release(old);
}
static void rt_set_property_atomic_copy(id self, SEL s, id v, ptrdiff_t off) { rt_set_property(self, s, off, v, true, 1); }
static void rt_set_property_nonatomic_copy(id self, SEL s, id v, ptrdiff_t off) { rt_set_property(self, s, off, v, false, 1); }
static void rt_set_property_atomic(id self, SEL s, id v, ptrdiff_t off) { rt_set_property(self, s, off, v, true, 0); }
static void rt_set_property_nonatomic(id self, SEL s, id v, ptrdiff_t off) { rt_set_property(self, s, off, v, false, 0); }
static void rt_copy_struct(void* dst, const void* src, ptrdiff_t n, bool, bool) { std::memmove(dst, src, n); }
// atomic property of a C++ type: the compiler passes the type's copy (assignment) helper
static void rt_copy_cpp_object_atomic(void* dst, const void* src, void (*copy_helper)(void* dst, const void* src)) {
    static std::mutex mu;
    std::lock_guard<std::mutex> l(mu);
    copy_helper(dst, src);
}

static std::recursive_mutex* sync_mutex(id o) {
    std::lock_guard<std::mutex> l(g_side_mu);
    if (!g_sync) g_sync = new std::unordered_map<id, std::recursive_mutex*>();
    auto& m = (*g_sync)[o];
    if (!m) m = new std::recursive_mutex();
    return m;
}
static int rt_sync_enter(id o) { if (o) sync_mutex(o)->lock(); return 0; }
static int rt_sync_exit(id o) { if (o) sync_mutex(o)->unlock(); return 0; }

static void rt_set_assoc(id o, const void* key, id v, uintptr_t policy) {
    if (!o) return;
    id stored = v;
    if ((policy & 3) == 3) stored = app::send(v, "copy");
    else if (policy & 1) stored = app::retain(v);
    id old = nullptr;
    uintptr_t old_policy = 0;
    {
        std::lock_guard<std::mutex> l(g_side_mu);
        if (!g_assoc) g_assoc = new std::unordered_map<id, std::unordered_map<const void*, Assoc>>();
        auto& m = (*g_assoc)[o];
        auto it = m.find(key);
        if (it != m.end()) { old = it->second.value; old_policy = it->second.policy; }
        if (v) m[key] = {policy, stored};
        else m.erase(key);
    }
    if (old_policy & 3) app::release(old);
}
static id rt_get_assoc(id o, const void* key) {
    std::lock_guard<std::mutex> l(g_side_mu);
    if (!g_assoc) return nullptr;
    auto it = g_assoc->find(o);
    if (it == g_assoc->end()) return nullptr;
    auto k = it->second.find(key);
    return k == it->second.end() ? nullptr : k->second.value;
}
static void rt_remove_assocs(id o) {
    std::vector<id> rel;
    {
        std::lock_guard<std::mutex> l(g_side_mu);
        if (!g_assoc) return;
        auto it = g_assoc->find(o);
        if (it == g_assoc->end()) return;
        for (auto& kv : it->second)
            if (kv.second.policy & 3) rel.push_back(kv.second.value);
        g_assoc->erase(it);
    }
    for (id v : rel) app::release(v);
}

static Class rt_get_class(const char* name) { return name ? app::class_named(name) : 0; }
static Class rt_get_meta_class(const char* name) { return app::metaclass_of(app::class_named(name)); }
static Class rt_object_get_class(id o) { return app::class_of(o); }
static Class rt_object_set_class(id o, Class c) {
    // A tagged pointer has no isa to overwrite, and writing through it would corrupt the value it encodes.
    if (!o || app::is_tagged_pointer(o)) return 0;
    Class old = o->isa;
    o->isa = c;
    return old;
}
static const char* rt_class_get_name(Class c) { return c ? app::class_name(c) : "nil"; }
static const char* rt_object_get_class_name(id o) { return o ? app::class_name(app::class_of(o)) : "nil"; }
static Class rt_class_get_superclass(Class c) { return app::superclass_of(c); }
static bool rt_class_is_meta(Class c) { return app::is_meta(c); }
static size_t rt_class_get_instance_size(Class c) { return app::instance_size(c); }
static const char* rt_sel_get_name(SEL s) { return s; }
static SEL rt_sel_register(const char* n) { return app::sel(n); }
static bool rt_sel_is_equal(SEL a, SEL b) { return a == b; }

static MethodEntry* method_for(Class c, SEL s) {
    std::lock_guard<std::recursive_mutex> l(g_rt);
    RClass* r = rc_of_class(c);
    return r ? find_method_locked(r, s) : nullptr;
}
static void* rt_class_get_instance_method(Class c, SEL s) { return method_for(c, s); }
// the type encoding of an instance method ("d16@0:8"), null when unknown (native methods carry none)
extern "C" const char* app_method_types(Class c, SEL s) {
    MethodEntry* m = method_for(c, s);
    return m ? m->types : nullptr;
}
static void* rt_class_get_class_method(Class c, SEL s) { return method_for(app::metaclass_of(c), s); }
static IMP rt_class_get_method_implementation(Class c, SEL s) {
    MethodEntry* m = method_for(c, s);
    return m ? m->imp : app::nil_imp();
}
static bool rt_class_responds(Class c, SEL s) { return method_for(c, s) != nullptr; }
static bool rt_class_add_method(Class c, SEL s, IMP imp, const char* types) {
    std::lock_guard<std::recursive_mutex> l(g_rt);
    RClass* r = rc_of_class(c);
    if (!r || r->methods.count(s)) return false;
    add_method_locked(r, s, imp, types);
    invalidate_caches();
    return true;
}
static IMP rt_class_replace_method(Class c, SEL s, IMP imp, const char* types) {
    std::lock_guard<std::recursive_mutex> l(g_rt);
    RClass* r = rc_of_class(c);
    if (!r) return nullptr;
    auto it = r->methods.find(s);
    IMP old = it != r->methods.end() ? it->second->imp : nullptr;
    add_method_locked(r, s, imp, types);
    invalidate_caches();
    return old;
}
static bool rt_class_add_protocol(Class c, uintptr_t proto) {
    std::lock_guard<std::recursive_mutex> l(g_rt);
    RClass* r = rc_of_class(c);
    if (!r) return false;
    r->protocols.push_back(proto);
    return true;
}
static bool rt_class_conforms(Class c, uintptr_t proto) {
    const char* n = proto ? reinterpret_cast<const char*>(*reinterpret_cast<uintptr_t*>(proto + 8)) : nullptr;
    return n && app::class_conforms(c, n);
}
static bool rt_class_add_property(Class, const char*, const void*, unsigned) { return true; }

// properties: objc_property_t is the guest's property_t {name, attributes} inside class_ro_t's property list
static void* rt_class_copy_property_list(Class c, unsigned* out) {
    RClass* r = rc_of_class(c);
    uintptr_t list = r && r->ro ? rd(r->ro + 64) : 0;
    uint32_t n = list ? rd32(list + 4) : 0, esz = list ? std::max<uint32_t>(rd32(list) & 0xffff, 16) : 16;
    if (out) *out = n;
    if (!n) return nullptr;
    auto* v = static_cast<uintptr_t*>(calloc(n + 1, sizeof(uintptr_t)));
    for (uint32_t i = 0; i < n; ++i) v[i] = list + 8 + i * esz;
    return v;
}
static void* rt_class_get_property(Class c, const char* name) {
    if (!name) return nullptr;
    for (RClass* r = rc_of_class(c); r; r = r->super) {
        uintptr_t list = r->ro ? rd(r->ro + 64) : 0;
        if (!list) continue;
        uint32_t n = rd32(list + 4), esz = std::max<uint32_t>(rd32(list) & 0xffff, 16);
        for (uint32_t i = 0; i < n; ++i) {
            const char* nm = reinterpret_cast<const char*>(rd(list + 8 + i * esz));
            if (nm && std::strcmp(nm, name) == 0) return reinterpret_cast<void*>(list + 8 + i * esz);
        }
    }
    return nullptr;
}
static const char* rt_property_get_name(void* p) { return p ? reinterpret_cast<const char*>(rd(reinterpret_cast<uintptr_t>(p))) : nullptr; }
static const char* rt_property_get_attributes(void* p) { return p ? reinterpret_cast<const char*>(rd(reinterpret_cast<uintptr_t>(p) + 8)) : nullptr; }
// "T@\"NSString\",&,N,V_name" -> {T, @"NSString"}, {&, ""}, {N, ""}, {V, _name}; one malloc block, as libobjc returns
static void* rt_property_copy_attribute_list(void* p, unsigned* out) {
    if (out) *out = 0;
    const char* a = rt_property_get_attributes(p);
    if (!a || !*a) return nullptr;
    std::vector<std::pair<char, std::string>> attrs;
    for (const char* s = a; *s;) {
        const char* e = s;
        int depth = 0;   // commas inside a quoted class name or struct type do not separate attributes
        while (*e && (*e != ',' || depth)) {
            if (*e == '"') depth ^= 1;
            ++e;
        }
        attrs.push_back({*s, std::string(s + 1, e)});
        s = *e ? e + 1 : e;
    }
    size_t bytes = (attrs.size() + 1) * 16;
    for (auto& at : attrs) bytes += 2 + at.second.size() + 1;
    auto* block = static_cast<char*>(calloc(1, bytes));
    auto* ents = reinterpret_cast<const char**>(block);
    char* strs = block + (attrs.size() + 1) * 16;
    for (size_t i = 0; i < attrs.size(); ++i) {
        ents[2 * i] = strs;
        *strs++ = attrs[i].first;
        *strs++ = 0;
        ents[2 * i + 1] = strs;
        std::memcpy(strs, attrs[i].second.c_str(), attrs[i].second.size() + 1);
        strs += attrs[i].second.size() + 1;
    }
    if (out) *out = static_cast<unsigned>(attrs.size());
    return block;
}

// guest protocol_t: {isa, name, protocols, instanceMethods, classMethods, optionalInstanceMethods, optionalClassMethods, ...}
static bool rt_protocol_conforms_to_protocol(uintptr_t p, uintptr_t other) {
    const char* want = other ? reinterpret_cast<const char*>(rd(other + 8)) : nullptr;
    if (!p || !want) return false;
    std::vector<uintptr_t> todo{p};
    for (size_t k = 0; k < todo.size() && k < 256; ++k) {
        const char* n = reinterpret_cast<const char*>(rd(todo[k] + 8));
        if (n && std::strcmp(n, want) == 0) return true;
        uintptr_t list = rd(todo[k] + 16);
        if (rd(todo[k]) != app::class_named("Protocol") && list)   // native stand-ins have no lists
            for (uint64_t i = 0, cnt = rd(list); i < cnt; ++i) todo.push_back(rd(list + 8 + 8 * i));
    }
    return false;
}
static bool rt_protocol_is_equal(uintptr_t a, uintptr_t b) {
    return a == b || (a && b && std::strcmp(reinterpret_cast<const char*>(rd(a + 8)), reinterpret_cast<const char*>(rd(b + 8))) == 0);
}
static void* rt_protocol_copy_protocol_list(uintptr_t p, unsigned* out) {
    if (out) *out = 0;
    uintptr_t list = p && rd(p) != app::class_named("Protocol") ? rd(p + 16) : 0;
    uint64_t n = list ? rd(list) : 0;
    if (!n) return nullptr;
    auto* v = static_cast<uintptr_t*>(calloc(n + 1, sizeof(uintptr_t)));
    for (uint64_t i = 0; i < n; ++i) v[i] = rd(list + 8 + 8 * i);
    if (out) *out = static_cast<unsigned>(n);
    return v;
}
// objc_method_description {SEL name; char* types}
static void* rt_protocol_copy_method_description_list(uintptr_t p, bool required, bool instance, unsigned* out) {
    if (out) *out = 0;
    if (!p || rd(p) == app::class_named("Protocol")) return nullptr;
    uintptr_t list = rd(p + (required ? (instance ? 24 : 32) : (instance ? 40 : 48)));
    if (!list) return nullptr;
    uint32_t ent = rd32(list), n = rd32(list + 4);
    bool rel = ent & 0x80000000u;
    uint32_t esz = rel ? 12 : std::max<uint32_t>(ent & 0xfffc, 24);
    if (!n) return nullptr;
    auto* v = static_cast<uintptr_t*>(calloc(2 * n + 2, sizeof(uintptr_t)));
    for (uint32_t i = 0; i < n; ++i) {
        uintptr_t e = list + 8 + i * esz;
        const char* name = rel ? reinterpret_cast<const char*>(rd(e + rdi32(e))) : reinterpret_cast<const char*>(rd(e));
        const char* types = rel ? reinterpret_cast<const char*>(e + 4 + rdi32(e + 4)) : reinterpret_cast<const char*>(rd(e + 8));
        v[2 * i] = reinterpret_cast<uintptr_t>(app::sel(name));
        v[2 * i + 1] = reinterpret_cast<uintptr_t>(types);
    }
    if (out) *out = n;
    return v;
}
static void* rt_class_copy_protocol_list(Class c, unsigned* out) {
    if (out) *out = 0;
    RClass* r = rc_of_class(c);
    if (!r || r->protocols.empty()) return nullptr;
    std::lock_guard<std::recursive_mutex> l(g_rt);
    auto* v = static_cast<uintptr_t*>(calloc(r->protocols.size() + 1, sizeof(uintptr_t)));
    for (size_t i = 0; i < r->protocols.size(); ++i) v[i] = r->protocols[i];
    if (out) *out = static_cast<unsigned>(r->protocols.size());
    return v;
}
static IMP rt_method_get_implementation(MethodEntry* m) { return m ? m->imp : nullptr; }
static SEL rt_method_get_name(MethodEntry* m) { return m ? m->name : nullptr; }
static const char* rt_method_get_type_encoding(MethodEntry* m) { return m ? m->types : nullptr; }
static IMP rt_method_set_implementation(MethodEntry* m, IMP imp) {
    if (!m) return nullptr;
    std::lock_guard<std::recursive_mutex> l(g_rt);
    IMP old = m->imp;
    m->imp = imp;
    invalidate_caches();
    return old;
}
static void rt_method_exchange(MethodEntry* a, MethodEntry* b) {
    if (!a || !b) return;
    std::lock_guard<std::recursive_mutex> l(g_rt);
    std::swap(a->imp, b->imp);
    invalidate_caches();
}

// ivars: guest class_ro_t ivar lists {offset*, name, type, alignment, size}
static void* rt_class_get_instance_variable(Class c, const char* name) {
    for (RClass* r = rc_of_class(c); r; r = r->super) {
        if (!r->ro) continue;
        uintptr_t list = rd(r->ro + 48);
        if (!list) continue;
        uint32_t esz = rd32(list) & 0xffff, n = rd32(list + 4);
        if (esz < 32) esz = 32;
        for (uint32_t i = 0; i < n; ++i) {
            uintptr_t e = list + 8 + i * esz;
            const char* nm = reinterpret_cast<const char*>(rd(e + 8));
            if (nm && std::strcmp(nm, name) == 0) return reinterpret_cast<void*>(e);
        }
    }
    return nullptr;
}
void* app_class_get_instance_variable(Class c, const char* name) { return rt_class_get_instance_variable(c, name); }
static ptrdiff_t rt_ivar_get_offset(void* ivar) {
    if (!ivar) return 0;
    uintptr_t offp = rd(reinterpret_cast<uintptr_t>(ivar));
    return offp ? *reinterpret_cast<int32_t*>(offp) : 0;
}
static const char* rt_ivar_get_type(void* ivar) { return ivar ? reinterpret_cast<const char*>(rd(reinterpret_cast<uintptr_t>(ivar) + 16)) : ""; }
static id rt_object_get_ivar(id o, void* ivar) {
    if (!o || !ivar) return nullptr;
    return *reinterpret_cast<id*>(reinterpret_cast<uint8_t*>(o) + rt_ivar_get_offset(ivar));
}
static void rt_object_set_ivar(id o, void* ivar, id v) {
    if (!o || !ivar) return;
    *reinterpret_cast<id*>(reinterpret_cast<uint8_t*>(o) + rt_ivar_get_offset(ivar)) = v;
}
static id rt_construct_instance(Class c, void* bytes) {
    if (!bytes) return nullptr;
    reinterpret_cast<id>(bytes)->isa = c;
    return static_cast<id>(bytes);
}
static id rt_class_create_instance(Class c, size_t extra) { return app::alloc_extra(c, extra); }
static void* rt_object_get_indexed_ivars(id o) {
    RClass* r = o ? rc_of_class(o->isa) : nullptr;
    return o ? reinterpret_cast<uint8_t*>(o) + (r && r->inst_size >= 8 ? r->inst_size : 8) : nullptr;
}

// dynamic classes: objc_allocateClassPair/objc_initializeClassPair + objc_registerClassPair
static Class rt_allocate_class_pair(Class super, const char* name, size_t) {
    if (app::class_named(name)) return 0;
    return app::def_class(name, super ? app::class_name(super) : nullptr);
}
static Class rt_initialize_class_pair(Class super, const char* name, Class, Class) { return rt_allocate_class_pair(super, name, 0); }
static void rt_register_class_pair(Class) {}
static void rt_dispose_class_pair(Class) {}

static uintptr_t rt_get_protocol(const char* name) { return app::protocol_named(name); }
static const char* rt_protocol_get_name(uintptr_t p) { return p ? reinterpret_cast<const char*>(rd(p + 8)) : nullptr; }

static int rt_enumeration_mutation(id o) {
    app::log("collection %p mutated while being enumerated", static_cast<void*>(o));
    return 0;
}

// exceptions: there is no unwinder for Objective-C exceptions here; report and stop
// No unwinder: objc_exception_throw cannot reach an @catch, so log and return rather than aborting the app.
static std::atomic<int> g_throw_count{0};
static void rt_exception_throw(id ex) {
    std::string name = app::utf8(app::send(ex, "name"));
    std::string reason = app::utf8(app::send(ex, "reason"));
    app::log("*** uncaught exception (ignored) '%s': '%s'", name.c_str(), reason.c_str());
    if (g_throw_count.fetch_add(1) > 200) { app::log("too many exceptions; aborting"); fflush(stderr); abort(); }
}
static void rt_exception_rethrow() { app::log("objc_exception_rethrow (ignored)"); if (g_throw_count.fetch_add(1) > 200) abort(); }
static void* rt_begin_catch(void* e) { return e; }
static void rt_end_catch() {}
static void rt_terminate() { app::log("objc_terminate"); abort(); }

static id rt_alloc(Class c) { return app::send_cls(c, "alloc"); }
static id rt_alloc_init(Class c) { return app::send(app::send_cls(c, "alloc"), "init"); }
static id rt_opt_new(Class c) { return app::send_cls(c, "new"); }
static Class rt_opt_class(id o) { return app::send<Class>(o, "class"); }
static bool rt_opt_is_kind(id o, Class c) { return app::send<bool>(o, "isKindOfClass:", c); }
static bool rt_opt_responds(id o, SEL s) { return app::send<bool>(o, "respondsToSelector:", s); }
static id rt_retained_return(id o) { return o; }

// objc_opt_self: the class of an object, with the isa mask applied (Swift calls it at every class-metadata entry).
static id rt_opt_self(id o) {
    const uintptr_t v = reinterpret_cast<uintptr_t>(o);
    if (v < 0x1000 && getenv("LOADER_TRACE_MSG")) log("objc_opt_self(%p)", reinterpret_cast<void*>(v));
    return reinterpret_cast<id>(v & 0x00007ffffffffff8ULL);
}

// Swift runtime entry points. An Objective-C app imports these when it links a Swift static library (this one bundles
// FBAudienceNetwork's FBAdFont); no Swift code of its own runs, so the ABI answers are the Objective-C identities:
// an Objective-C class is its own type metadata.
static void swift_once(intptr_t* token, void (*function)(void*), void* context) {
    if (!token || !function) return;
    if (__atomic_load_n(token, __ATOMIC_ACQUIRE)) return;
    // A global initializer routinely triggers another global's initializer on the same thread (the os.Log handler
    // setup does), so the lock must be recursive: a plain mutex self-deadlocks the main thread inside viewDidLoad.
    static std::recursive_mutex mu;
    std::lock_guard<std::recursive_mutex> l(mu);
    if (__atomic_load_n(token, __ATOMIC_RELAXED)) return;
    if (getenv("LOADER_TRACE_VC")) log("swift_once %p -> %p", static_cast<void*>(token), reinterpret_cast<void*>(function));
    function(context);
    __atomic_store_n(token, 1, __ATOMIC_RELEASE);
    if (getenv("LOADER_TRACE_VC")) log("swift_once %p done", static_cast<void*>(token));
}
// String:CVarArg and friends live in Darwin's libswiftFoundation overlay, which Android does not have: the guest's
// conformance accessor receives a placeholder, and the real swift_getWitnessTable walks it and faults. Confirm the
// descriptor belongs to a loaded module before handing it over, and answer a zeroed table for the overlay ones the
// os_log plumbing only passes around.
static void* swift_get_witness_table_checked(void* conformance, void* type, void* args) {
    using Fn = void* (*)(void*, void*, void*);
    static Fn real = nullptr;
    if (!real) real = reinterpret_cast<Fn>(app::swift_runtime_symbol("swift_getWitnessTable"));
    Dl_info info{};
    const char* file = (conformance && dladdr(conformance, &info) && info.dli_fname) ? info.dli_fname : nullptr;
    // Only a conformance that lives in the runtime's own image is one this runtime can complete. Anything else is a
    // guest-image record (its protocol/type metadata is Darwin-laid-out) or a loader placeholder, and handing it over
    // faults inside the runtime (observed at libswiftCore+0x4b8cc4, `fault_addr=0x8`).
    Dl_info tinfo{};
    const char* tfile = (type && dladdr(type, &tinfo) && tinfo.dli_fname) ? tinfo.dli_fname : nullptr;
    const bool runtime_owned = file && std::strstr(file, "libswiftCore");
    const bool type_owned = tfile && std::strstr(tfile, "libswiftCore");
    if (getenv("LOADER_TRACE_WT") || getenv("LOADER_TRACE_MSG"))
        log("swift_getWitnessTable: conformance %p type %p in %s/%s -> %s", conformance, type, file ? file : "(unmapped)",
            tfile ? tfile : "(unmapped)", runtime_owned && type_owned && real ? "runtime" : "dummy");
    if (runtime_owned && type_owned && real) return real(conformance, type, args);
    static uintptr_t dummy[8] = {0};
    return dummy;
}
// A class (or struct/enum) whose layout depends on another module's types is completed lazily: its accessor calls
// swift_getSingletonMetadata, which runs the descriptor's completion function on the image's incomplete metadata and
// publishes the result in the descriptor's cache slot. The Android runtime has the ELF ClassMetadata layout (no
// cache/data words), so classes are completed here; value types have the same layout everywhere and go to it.
struct SwiftMetadataResponse { void* metadata; uintptr_t state; };
static SwiftMetadataResponse swift_get_singleton_metadata_checked(uintptr_t request, void* descriptor) {
    using Fn = SwiftMetadataResponse (*)(uintptr_t, void*);
    static Fn real = nullptr;
    if (!real) real = reinterpret_cast<Fn>(app::swift_runtime_symbol("swift_getSingletonMetadata"));
    constexpr uint32_t kKindMask = 0x1f, kKindClass = 16, kResilientSuperclass = 1u << 29;
    const uint32_t flags = descriptor ? *static_cast<const uint32_t*>(descriptor) : 0;
    if (!descriptor || !in_image(descriptor) || (flags & kKindMask) != kKindClass)
        return real ? real(request, descriptor) : SwiftMetadataResponse{nullptr, 0};

    auto relative = [](const int32_t* at) -> uintptr_t { return *at ? reinterpret_cast<uintptr_t>(at) + *at : 0; };
    // TargetClassDescriptor is 11 words; the resilient-superclass reference, when present, precedes the
    // {cache, incomplete metadata, completion function} record.
    const int32_t* init = static_cast<const int32_t*>(descriptor) + 11 + ((flags & kResilientSuperclass) ? 1 : 0);
    auto* cache = reinterpret_cast<std::atomic<uintptr_t>*>(relative(init));
    const uintptr_t metadata = relative(init + 1);
    const uintptr_t complete = relative(init + 2);
    const char* name = reinterpret_cast<const char*>(relative(static_cast<const int32_t*>(descriptor) + 2));
    if (!cache || !in_image(cache) || !in_image(reinterpret_cast<void*>(metadata))) {
        log("singleton metadata %s: unusable initialization record", name);
        return {nullptr, 0};
    }
    static std::recursive_mutex mu;
    static std::unordered_set<uintptr_t> started;
    std::lock_guard<std::recursive_mutex> l(mu);
    // A class that mentions itself re-enters here while it is being completed and gets the address early, as on Darwin.
    if (!cache->load(std::memory_order_acquire) && started.insert(metadata).second) {
        if (complete && in_image(reinterpret_cast<void*>(complete))) {
            uintptr_t context[4] = {};
            auto pending = reinterpret_cast<SwiftMetadataResponse (*)(uintptr_t, void*, void*)>(complete)(metadata, context, nullptr);
            if (pending.metadata) log("singleton metadata %s: incomplete dependency %p", name, pending.metadata);
        }
        cache->store(metadata, std::memory_order_release);
        if (getenv("LOADER_TRACE_CLASS")) log("singleton metadata %s -> %#lx", name, static_cast<unsigned long>(metadata));
    }
    return {reinterpret_cast<void*>(metadata), 0};
}
// Runtime type lookup by mangled name: the buffer can carry symbolic references (0x01 direct / 0x02 indirect relative
// offsets) to descriptors that live in Darwin-only overlays. libswiftCore walks those and branches into unmapped
// memory, so every reference is validated first and a plain eight-byte value metadata answers when one is unusable.
struct MetadataResponse { void* metadata; uintptr_t state; };
// mincore() reports mapped-but-PROT_NONE pages as present, so readability is decided from /proc/self/maps instead.
static bool addr_mapped(const void* p) {
    static std::vector<std::pair<uintptr_t, uintptr_t>> ranges;
    static std::mutex mu;
    auto lookup = [&](uintptr_t a) {
        for (auto& r : ranges)
            if (a >= r.first && a < r.second) return true;
        return false;
    };
    if (!p) return false;
    const uintptr_t a = reinterpret_cast<uintptr_t>(p);
    std::lock_guard<std::mutex> l(mu);
    if (!ranges.empty() && lookup(a)) return true;
    ranges.clear();
    if (FILE* f = std::fopen("/proc/self/maps", "r")) {
        char line[512];
        while (std::fgets(line, sizeof line, f)) {
            unsigned long lo = 0, hi = 0;
            char perms[8] = {0};
            if (std::sscanf(line, "%lx-%lx %7s", &lo, &hi, perms) == 3 && perms[0] == 'r')
                ranges.emplace_back(lo, hi);
        }
        std::fclose(f);
    }
    return lookup(a);
}
static bool guest_descriptor_usable(const char* d) {
    // Only proves the descriptor header is readable: reading deeper (flags/name) means trusting an offset from a
    // buffer that may not even be a mangled name, and a bad offset faults the loader instead of the runtime.
    return addr_mapped(d) && addr_mapped(d + 8);
}
static MetadataResponse swift_get_type_by_mangled_checked(const char* start, size_t len, const void* ctx, const void* args) {
    using Fn = MetadataResponse (*)(const char*, size_t, const void*, const void*);
    static Fn real = nullptr;
    if (!real) real = reinterpret_cast<Fn>(app::swift_runtime_symbol("swift_getTypeByMangledNameInContext2"));
    bool unsafe = false;
    for (size_t i = 0; i + 4 < len; ++i) {
        const unsigned char c = static_cast<unsigned char>(start[i]);
        if (c != 0x01 && c != 0x02) continue;
        int32_t off = 0;
        std::memcpy(&off, start + i + 1, 4);
        const char* target = start + i + 1 + off;
        if (c == 0x02) {
            if (!addr_mapped(target)) { unsafe = true; break; }
            void* slot = nullptr;
            std::memcpy(&slot, target, sizeof slot);
            target = static_cast<const char*>(slot);
        }
        if (!guest_descriptor_usable(target)) { unsafe = true; break; }
    }
    // Runtime name lookup is only ever used here for dynamic casts and storyboard class names; resolving through the
    // guest descriptors reaches Darwin-overlay types the Android runtime cannot walk, and an unreadable reference only
    // shows up deep inside swift_getTypeByMangledNode. Answer every lookup with the plain value metadata instead.
    if (getenv("LOADER_TRACE_VC"))
        log("type by mangled name (len=%zu unsafe=%d) -> value metadata", len, unsafe ? 1 : 0);
    (void)real;
    return {app_swift_struct_metadata(), 0};
}

// Identity/ownership entry points (not exported by the Android runtime). They must never answer NULL for a live
// pointer: return the object, and keep the retain balance through the ObjC runtime where it applies.
extern "C" void* app_unknown_retain(void* p) { if (p) retain(reinterpret_cast<id>(p)); return p; }
extern "C" void* app_unknown_retain_n(void* p, size_t n) {
    for (size_t i = 0; p && i < n; ++i) retain(reinterpret_cast<id>(p));
    return p;
}
extern "C" void app_unknown_release(void* p) { if (p) release(reinterpret_cast<id>(p)); }
extern "C" void app_unknown_release_n(void* p, size_t n) {
    for (size_t i = 0; p && i < n; ++i) release(reinterpret_cast<id>(p));
}
extern "C" void* app_unknown_weak_init(void* slot, void* value) {
    if (!slot) return nullptr;
    *static_cast<void**>(slot) = value ? retain(reinterpret_cast<id>(value)) : nullptr;
    return slot;
}
extern "C" void* app_unknown_weak_load(void* slot) {
    if (!slot) return nullptr;
    void* v = *static_cast<void**>(slot);
    return v ? retain(reinterpret_cast<id>(v)) : nullptr;
}
extern "C" void app_unknown_weak_destroy(void* slot) {
    if (!slot) return;
    void* v = *static_cast<void**>(slot);
    if (v) release(reinterpret_cast<id>(v));
    *static_cast<void**>(slot) = nullptr;
}

// Darwin's small strings carry the length in the top byte (0xE0 | count) with the bytes inline in the two words.
// Android's libswiftCore only understands its own bit-53 form, so it masks the tag away and dereferences address
// 0x18. Decoding the bytes here makes every short string from the guest readable by the runtime.
static thread_local uint8_t g_small_string_buf[16];
static void* g_tramp_string_utf8 = nullptr;
extern "C" const uint8_t* app_guard_string_shared_utf8(uint64_t w0, uint64_t w1) {
    // This app's small strings carry the discriminator in the high byte of the SECOND word (0xE0 | count), with the
    // UTF-8 bytes inline: 8 in the first word, 7 more in the second.
    const uint8_t tag = static_cast<uint8_t>(w1 >> 56);
    if (tag >= 0xE0 && tag <= 0xEF) {
        uint8_t raw[16];
        std::memcpy(raw, &w0, 8);
        std::memcpy(raw + 8, &w1, 8);
        const size_t n = (tag & 0x0F) > 15 ? 15 : static_cast<size_t>(tag & 0x0F);
        std::memcpy(g_small_string_buf, raw, n);
        g_small_string_buf[n] = 0;
        return g_small_string_buf;
    }
    if (tag >= 0x80 && tag <= 0xDF) {
        g_small_string_buf[0] = 0;
        return g_small_string_buf;
    }
    // Heap-backed string: the object pointer is in the first word and carries the UTF-8 start at +0x18.
    const uintptr_t object = w0 & 0x00FFFFFFFFFFFFFFULL;
    if (!object) {
        g_small_string_buf[0] = 0;
        return g_small_string_buf;
    }
    return *reinterpret_cast<const uint8_t**>(reinterpret_cast<char*>(object) + 0x18);
}
// A class/metadata reference is a 32-bit word the guest keeps in an object field, a vtable slot or a type argument, and
// it dereferences it (a Swift type argument reads `[metadata + 0x14]`). A host class record is not guest data: it lives
// in this process's heap, outside every guest region, so handing one over produced a stop where guest code read
// `[0x9b675c70 + 0x14]`. Answer what the guest can name instead: the handle the guest was given for that class when it
// has one, the address unchanged when it is already guest data, and a boxed handle otherwise, which is the same
// translation every other host object crosses by.
static uintptr_t guest_metadata_handle(uintptr_t c) {
    if (!c) return 0;
    if (guest_can_name(c)) return c;
    if (RClass* r = rc_of_class(reinterpret_cast<Class>(c))) {
        std::lock_guard<std::recursive_mutex> l(g_rt);
        auto it = guest_of_host().find(reinterpret_cast<uintptr_t>(r));
        if (it != guest_of_host().end()) return it->second;
    }
    return host_object_handle(c);
}

static void* swift_get_object_type(id o) {
    return reinterpret_cast<void*>(guest_metadata_handle(o ? reinterpret_cast<uintptr_t>(class_of(o)) : 0));
}// A guest Swift class is realized the first time the app asks for its metadata: Swift's class descriptor carries an
// accessor whose job is to run the class's metadata initializer, and that initializer calls
// swift_updateClassMetadata2, which fills the class's `field offset` globals. The loader builds its own class object
// from class_ro_t and used to answer this question by handing the guest its class back untouched, so the initialization
// never ran: the globals stayed zero, and the app's own initializers stored fields over the object's metadata word
// (10.0 at offset 0 -- the `isa & _swift_isaMask` fault at image+0x6908). Run the guest's accessor once per class
// instead of inventing a layout: the offsets then come from the guest itself.
// The guest hands back a class object that lives in the app image, so it has to be named through that image's own
// class_ro_t (data word at +0x20, name at +0x18) rather than through the loader's 32-bit guest mirror, which only
// holds the low half of a host handle.
static RClass* class_for_guest_metadata(uintptr_t guest) {
    if (guest < g_img_lo || guest + 0x28 > g_img_hi) return nullptr;
    const uintptr_t data = *reinterpret_cast<const uintptr_t*>(guest + 0x20) & ~static_cast<uintptr_t>(7);
    if (data < g_img_lo || data + 0x20 > g_img_hi) return nullptr;
    const uintptr_t namep = *reinterpret_cast<const uintptr_t*>(data + 24);
    if (namep < g_img_lo || namep >= g_img_hi) return nullptr;
    std::lock_guard<std::recursive_mutex> l(g_rt);
    auto it = by_name().find(reinterpret_cast<const char*>(namep));
    return it == by_name().end() ? nullptr : it->second;
}

static void realize_swift_class(uintptr_t guest_meta) {
    if (!guest_meta || guest_meta < g_img_lo || guest_meta + 0x48 > g_img_hi) return;
    RClass* r = class_for_guest_metadata(guest_meta);
    if (!r || !r->swift) return;
    // One attempt per class. The value that stays at 1 is the accessor asking for the class's metadata again while it
    // is being built, which must not recurse.
    if (r->swift_realized.exchange(1) != 0) return;
    // Swift's ClassMetadata keeps the ClassDescriptor pointer at +0x40, and the descriptor's accessor is the relative
    // pointer at +0x0C. Both must land inside the app image; anything else means the words in hand are not Swift's
    // class metadata, and calling them would be a wild branch.
    uintptr_t accessor = 0;
    const uintptr_t desc = *reinterpret_cast<const uintptr_t*>(guest_meta + 0x40);
    if (desc >= g_img_lo && desc + 0x10 <= g_img_hi) {
        const int32_t rel = *reinterpret_cast<const int32_t*>(desc + 0x0C);
        const uintptr_t fn = desc + 0x0C + static_cast<intptr_t>(rel);
        if (fn >= g_img_lo && fn < g_img_hi) accessor = fn;
    }
    if (accessor) {
        if (std::getenv("LOADER_TRACE_CLASS"))
            log("swift realize: %s metadata=%p accessor=%p", r->name.c_str(), reinterpret_cast<void*>(guest_meta),
                reinterpret_cast<void*>(accessor));
        reinterpret_cast<void (*)()>(accessor)();
    } else if (std::getenv("LOADER_TRACE_CLASS")) {
        log("swift realize: %s metadata=%p descriptor=%p (no accessor in image)", r->name.c_str(),
            reinterpret_cast<void*>(guest_meta), reinterpret_cast<void*>(desc));
    }
    r->swift_realized.store(2);
}

static void* swift_objc_class_metadata(void* metadata) {
    if (std::getenv("LOADER_TRACE_CLASS")) {
        static std::atomic<int> traced{0};
        if (traced.fetch_add(1) < 40) log("swift metadata request: %p", metadata);
    }
    realize_swift_class(reinterpret_cast<uintptr_t>(metadata));
    return reinterpret_cast<void*>(guest_metadata_handle(reinterpret_cast<uintptr_t>(metadata)));
}

}  // extern "C"

namespace app {

// libswiftCore's object model. iOS enforces W^X, so every Swift object the guest builds at runtime goes through
// these entry points; the arm64 device has no Swift runtime library of its own, so the loader provides them.
// A native Swift heap object begins with the metadata pointer (the isa ObjC sees) and a refcount word.
extern "C" {
static void* swift_rt_alloc_object(void* metadata, size_t size, size_t align_mask) {
    if (size < 16) size = 16;
    size_t align = (align_mask & 0xf) + 1;
    if (align < 8) align = 8;
    void* p = nullptr;
    if (posix_memalign(&p, align, size) != 0 || !p) {
        log("swift_allocObject(%p, %#zx) failed", metadata, size);
        return nullptr;
    }
    std::memset(p, 0, size);
    auto* w = static_cast<uintptr_t*>(p);
    w[0] = reinterpret_cast<uintptr_t>(metadata);
    w[1] = 1;
    return p;
}
static void swift_rt_dealloc_object(void* p, size_t, size_t) { if (p && !in_image(p)) free(p); }
static void* swift_rt_retain(void* p) { return p; }
static void* swift_rt_retain_n(void* p, size_t) { return p; }
static void swift_rt_release(void*) {}
static void swift_rt_release_n(void*, size_t) {}
static void swift_rt_noop(...) {}
// `swift_task_isCurrentExecutor(SerialExecutorRef, flags)`: the loader runs every MainActor job on the main thread, so
// the answer is always yes. The executor argument is a two-word value the loader does not need to decode.
static bool swift_rt_is_current_executor(void*, void*, uint64_t) {
    static const bool trace = getenv("LOADER_TRACE_ISOLATION") != nullptr;
    if (trace) {
        static int logged = 0;
        if (logged++ < 5) fprintf(stderr, "[APP] isolation: isCurrentExecutor -> true\n");
    }
    return true;
}
static void* swift_rt_begin_access(void* address, void*, uint32_t, void*) { return address; }
static void swift_rt_end_access(void*) {}
static void* swift_rt_weak_load(void* addr) { return addr ? *static_cast<void**>(addr) : nullptr; }
static void swift_rt_weak_assign(void* addr, void* value) { if (addr) *static_cast<void**>(addr) = value; }
// `_BridgeStorage` marks a bridged Objective-C object with bit 62 (`isObjC`); older Darwin builds also used bit 63.
// Both are stripped here, because the Android runtime has no bridged representation at all and would read the tagged
// word as a heap object and CAS a refcount into an unmapped address.
static constexpr uintptr_t kBridgeBits = (uintptr_t(1) << 62) | (uintptr_t(1) << 63);
// Darwin Swift bridges an Objective-C object into Swift by setting bit 63 of the object word. The Android runtime has
// no bridged representation (there is no ObjC there), so it would read such a word as a heap object and CAS a
// refcount into an unmapped address. Route those words through this runtime's ObjC retain/release instead.
static void* (*g_swift_real_retain)(void*) = nullptr;
static void* (*g_swift_real_release)(void*) = nullptr;
extern "C" void* swift_tag_retain(void* p) {
    const uintptr_t v = reinterpret_cast<uintptr_t>(p);
    if (v & kBridgeBits) return reinterpret_cast<void*>(retain(reinterpret_cast<id>(v & ~kBridgeBits)));
    // An object of this runtime's ObjC world (class or instance) must never reach libswiftCore: it has no header a
    // Swift release could read. Classes are immortal; instances go through the ObjC refcount.
    id o = reinterpret_cast<id>(v);
    if (o && v < 0x40000000 && has_header(o)) return reinterpret_cast<void*>(hdr(o)->magic == kClsMagic ? o : retain(o));
    return g_swift_real_retain ? g_swift_real_retain(p) : p;
}
extern "C" void* swift_tag_release(void* p) {
    const uintptr_t v = reinterpret_cast<uintptr_t>(p);
    if (v & kBridgeBits) {
        release(reinterpret_cast<id>(v & ~kBridgeBits));
        return nullptr;
    }
    id o = reinterpret_cast<id>(v);
    if (o && v < 0x40000000 && has_header(o)) {
        if (getenv("LOADER_TRACE_OBJC_RC")) log("swift_release(%p) magic=%#x", p, hdr(o)->magic);
        if (hdr(o)->magic != kClsMagic) release(o);
        return nullptr;
    }
    // An object whose metadata word is zero (a constructor answered by a zero stub) would send the runtime's dealloc
    // through metadata[-16] straight to address 0. Leak it rather than fault.
    if (o) {
        uintptr_t metadata = 0;
        if (!addr_mapped(o)) return nullptr;
        std::memcpy(&metadata, o, sizeof metadata);
        if (!metadata) return nullptr;
    }
    return g_swift_real_release ? g_swift_real_release(p) : nullptr;
}
// ---------------------------------------------------------------------------------------------------------------
// libswiftCore .text hooks: its internal release path (array deinit, ARC fast paths) calls swift_release directly,
// so import-level shims never see Objective-C objects. Each hooked entry keeps a relocated prologue trampoline that
// falls back to the original code for genuine Swift heap objects.
// ---------------------------------------------------------------------------------------------------------------
static void* g_tramp_swift_retain = nullptr;
static void* g_tramp_swift_release = nullptr;
static void* g_tramp_swift_dealloc = nullptr;
static void* g_tramp_bobj_retain = nullptr;
static void* g_tramp_bobj_release = nullptr;

static void write_abs_jump(void* at, void* target) {
    auto* p = static_cast<uint32_t*>(at);
    p[0] = 0x58000050u;   // ldr x16, #8
    p[1] = 0xD61F0200u;   // br x16
    memcpy(p + 2, &target, sizeof target);
}
static bool hook_swift_function(void* fn, void* target, void** orig) {
    if (!fn || !orig) return false;
    const long page = sysconf(_SC_PAGESIZE);
    if (page <= 0) return false;
    const uintptr_t start = reinterpret_cast<uintptr_t>(fn) & ~static_cast<uintptr_t>(page - 1);
    const uintptr_t end = (reinterpret_cast<uintptr_t>(fn) + 16 + page - 1) & ~static_cast<uintptr_t>(page - 1);
    void* tramp = mmap(nullptr, static_cast<size_t>(page), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (tramp == MAP_FAILED) return false;
    memcpy(tramp, fn, 16);
    write_abs_jump(static_cast<char*>(tramp) + 16, static_cast<char*>(fn) + 16);
    mprotect(tramp, static_cast<size_t>(page), PROT_READ | PROT_EXEC);
    __builtin___clear_cache(static_cast<char*>(tramp), static_cast<char*>(tramp) + 32);
    if (mprotect(reinterpret_cast<void*>(start), static_cast<size_t>(end - start), PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
        log("swift hook: mprotect(RWX) failed for %p (errno=%d)", fn, errno);
        return false;
    }
    write_abs_jump(fn, target);
    __builtin___clear_cache(static_cast<char*>(fn), static_cast<char*>(fn) + 16);
    if (mprotect(reinterpret_cast<void*>(start), static_cast<size_t>(end - start), PROT_READ | PROT_EXEC) != 0)
        log("swift hook: mprotect(RX) restore failed for %p (errno=%d)", fn, errno);
    *orig = tramp;
    return true;
}

static bool is_our_swift_object(void* p, bool* is_class) {
    const uintptr_t v = reinterpret_cast<uintptr_t>(p);
    if (v < 0x40000000 || v >= 0x70000000) return false;
    id o = reinterpret_cast<id>(p);
    if (!has_header(o)) return false;
    *is_class = hdr(o)->magic == kClsMagic;
    return true;
}

extern "C" void* app_guard_swift_retain(void* p) {
    const uintptr_t v = reinterpret_cast<uintptr_t>(p);
    if (!v) return nullptr;
    if (is_opaque(p)) return p;
    // A value that does not point at mapped memory is not an object at all (the app hands the runtime small integers
    // and tagged words): the real swift_retain would mask it to zero and fault loading the refcount at [0]. Nothing to
    // count, so answer with the value unchanged, the way an opaque object is answered.
    if (!addr_mapped(p)) return p;
    if (v & kBridgeBits) return reinterpret_cast<void*>(retain(reinterpret_cast<id>(v & ~kBridgeBits)));
    bool cls = false;
    if (is_our_swift_object(p, &cls)) return cls ? p : reinterpret_cast<void*>(retain(reinterpret_cast<id>(p)));
    // An object whose isa is one of the loader's 32-bit class handles is one of ours even when it lives on the guest
    // heap (guest code allocating an NSObject, say): its reference count is the header this loader maintains, not the
    // Swift runtime's side table.
    if (addr_mapped(p)) {
        const uintptr_t isa = *reinterpret_cast<const uintptr_t*>(p);
        if (isa && isa < 0x100000000ull) return reinterpret_cast<void*>(retain(reinterpret_cast<id>(p)));
    }
    return g_tramp_swift_retain ? reinterpret_cast<void* (*)(void*)>(g_tramp_swift_retain)(p) : p;
}
extern "C" void* app_guard_swift_release(void* p) {
    const uintptr_t v = reinterpret_cast<uintptr_t>(p);
    if (!v) return nullptr;
    if (is_opaque(p)) return nullptr;
    // A zero-answer stub can hand back a made-up object whose first word is 0. Releasing that reaches the runtime's
    // dealloc, which branches through metadata[-16] and lands on address 0; leak it instead of faulting.
    if (!addr_mapped(p)) return nullptr;
    if (*reinterpret_cast<uintptr_t*>(p) == 0) return nullptr;
    if (v >> 63) {
        release(reinterpret_cast<id>(v & ~kBridgeBits));
        return nullptr;
    }
    bool cls = false;
    if (is_our_swift_object(p, &cls)) {
        if (!cls) release(reinterpret_cast<id>(p));
        return nullptr;
    }
    // Same for a guest-heap instance of a loader class: releasing it through the Swift runtime would reach
    // _swift_release_dealloc, which branches to the class metadata's dealloc slot (metadata[-16]) and lands on 0
    // because a 32-bit class handle carries no Swift metadata.
    {
        const uintptr_t isa = *reinterpret_cast<const uintptr_t*>(p);
        if (isa && isa < 0x100000000ull) { release(reinterpret_cast<id>(p)); return nullptr; }
    }
    return g_tramp_swift_release ? reinterpret_cast<void* (*)(void*)>(g_tramp_swift_release)(p) : nullptr;
}
// Loading an `unowned` reference makes the Swift runtime validate the object through its class metadata: it reads the
// isa and branches to the word at metadata[-16]. An object of one of the loader's bridged/fake classes has a 32-bit
// class handle there rather than real metadata, so that branch lands on 0 (this was the null-pc fault right after the
// first frame). A bridged ObjC object has no Swift unowned side table to check, so the check has nothing to do for it;
// anything the runtime does own metadata for still goes through the real implementation.
static void* g_tramp_unowned_check = nullptr;
extern "C" void app_guard_swift_unowned_check(void* p) {
    if (!p) return;
    if (is_opaque(p)) return;
    bool cls = false;
    if (is_our_swift_object(p, &cls)) return;
    // The runtime validates through the class metadata: it reads the isa and branches to metadata[-16]. Both a guest-
    // heap instance of a loader class (isa = a 32-bit class handle) and a guest Swift class (synthetic metadata in the
    // image) leave that word zero, which is the null pc this fault came from. Validate only an object whose metadata
    // actually carries a Swift unowned hook; the real implementation still runs for everything else.
    if (addr_mapped(p)) {
        const uintptr_t isa = *reinterpret_cast<const uintptr_t*>(p);
        // 32-bit values are the loader's own class handles (the guest heap they live in is mapped, so address checks
        // alone do not tell them apart from real metadata).
        if (isa < 0x100000000ull) return;
        const uintptr_t hook_at = isa - 0x10;
        if (!addr_mapped(reinterpret_cast<const void*>(hook_at))) return;
        if (*reinterpret_cast<const uintptr_t*>(hook_at) == 0) return;
    }
    if (g_tramp_unowned_check) reinterpret_cast<void (*)(void*)>(g_tramp_unowned_check)(p);
}

extern "C" void app_guard_swift_dealloc(void* p) {
    bool cls = false;
    if (p && is_our_swift_object(p, &cls)) {
        if (!cls) release(reinterpret_cast<id>(p));
        return;
    }
    // A guest-heap instance of a loader class has no Swift metadata to run: dispatching through metadata[-16] is the
    // null pc this hook exists to prevent, so the object is left to this loader's own refcount.
    if (p && addr_mapped(p) && *reinterpret_cast<const uintptr_t*>(p) < 0x100000000ull) return;
    if (g_tramp_swift_dealloc) reinterpret_cast<void (*)(void*)>(g_tramp_swift_dealloc)(p);
}

// String equality is the one place the two String ABIs meet: the guest holds Darwin-layout keys, while bridged
// dictionary keys are ours. Comparing decoded UTF-8 makes both sides agree inside find(), Set and `switch`.
extern "C" bool app_string_equals(uint64_t, uint64_t, uint64_t, uint64_t);
static void* g_tramp_string_eq = nullptr;

static void install_swift_runtime_hooks() {
    struct { const char* name; void* guard; void** tramp; } hooks[] = {
        {"swift_retain", reinterpret_cast<void*>(&app_guard_swift_retain), &g_tramp_swift_retain},
        {"swift_release", reinterpret_cast<void*>(&app_guard_swift_release), &g_tramp_swift_release},
        {"_swift_release_dealloc", reinterpret_cast<void*>(&app_guard_swift_dealloc), &g_tramp_swift_dealloc},
        {"swift_unownedCheck", reinterpret_cast<void*>(&app_guard_swift_unowned_check), &g_tramp_unowned_check},
        {"swift_bridgeObjectRetain", reinterpret_cast<void*>(&app_guard_swift_retain), &g_tramp_bobj_retain},
        {"swift_bridgeObjectRelease", reinterpret_cast<void*>(&app_guard_swift_release), &g_tramp_bobj_release},
        {"$sSS2eeoiySbSS_SStFZ", reinterpret_cast<void*>(&app_string_equals), &g_tramp_string_eq},
    };
    for (auto& h : hooks) {
        void* fn = swift_runtime_symbol(h.name);
        if (!fn) { log("swift hook: %s not found", h.name); continue; }
        if (hook_swift_function(fn, h.guard, h.tramp)) log("swift hook: %s at %p", h.name, fn);
    }
    // _swift_release_dealloc is not exported by name in the 6.2 Android runtime, so its entry used to be located by a
    // fixed offset from the module base of libswiftCore (0x4aeefc, a build-specific constant). Hook it so a
    // metadata-less object cannot jump to 0: take an exported symbol when the runtime has one, allow the offset to be
    // overridden for another build (LOADER_SWIFT_DEALLOC_OFFSET), and only patch a slot that starts like a function.
    // Writing the `ret` into anything else would corrupt whatever the offset actually pointed at.
    // _swift_release_dealloc is a local symbol, so dlsym cannot name it (the "not found" line above). In every build
    // seen it sits immediately before the exported swift_deallocClassInstance and starts with `str x15, [sp, #-0x50]!`.
    // Find it by that prologue instead of a build-specific absolute offset: the 6.2 constant 0x4aeefc points into
    // unrelated code in 6.3, so this hook never installed and the runtime's metadata[-16] dispatch reached a null pc.
    if (void* anchor = swift_runtime_symbol("swift_deallocClassInstance")) {
        void* dealloc_fn = nullptr;
        if (const char* e = getenv("LOADER_SWIFT_DEALLOC_OFFSET")) {
            Dl_info bi{};
            if (dladdr(swift_runtime_symbol("swift_retain"), &bi) && bi.dli_fbase)
                dealloc_fn = static_cast<char*>(bi.dli_fbase) + strtoull(e, nullptr, 0);
        } else {
            for (size_t back = 4; back <= 0x400; back += 4) {
                const uintptr_t at = reinterpret_cast<uintptr_t>(anchor) - back;
                if (!addr_mapped(reinterpret_cast<const void*>(at))) break;
                if (*reinterpret_cast<const uint32_t*>(at) == 0xF81B0FEFu) { dealloc_fn = reinterpret_cast<void*>(at); break; }
            }
        }
        if (dealloc_fn && hook_swift_function(dealloc_fn, reinterpret_cast<void*>(&app_guard_swift_dealloc), &g_tramp_swift_dealloc))
            log("swift hook: swift_release_dealloc at %p", dealloc_fn);
        else
            log("swift hook: swift_release_dealloc not located");
    }
    // The app was built against Darwin's String layout, whose small-string discriminator lives in the high byte of
    // the second word (0xE0 | count). This runtime instead tests its own flag bits and then treats the words as a
    // heap object pointer, which turns "USER_GROUP_NAME" into an address and faults inside Hasher.combine(bytes:).
    // Dictionary hashing only needs to be consistent with itself, and every dictionary the guest touches is one of
    // our bridged NSDictionary objects resolved by lookup(), so hashing is replaced by a constant: equal hashes are
    // a legal hash-table state (a single bucket) and nothing can dereference a fake pointer again.
    auto patch_insn = [](const char* sym, uint32_t a, uint32_t b) {
        void* fn = swift_runtime_symbol(sym);
        if (!fn) { log("swift hook: %s not found", sym); return; }
        const long page = sysconf(_SC_PAGESIZE);
        const uintptr_t start = reinterpret_cast<uintptr_t>(fn) & ~static_cast<uintptr_t>(page - 1);
        if (page <= 0 || mprotect(reinterpret_cast<void*>(start), static_cast<size_t>(page), PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
            log("swift hook: %s mprotect failed", sym);
            return;
        }
        *static_cast<uint32_t*>(fn) = a;
        if (b) *reinterpret_cast<uint32_t*>(static_cast<char*>(fn) + 4) = b;
        __builtin___clear_cache(static_cast<char*>(fn), static_cast<char*>(fn) + 8);
        mprotect(reinterpret_cast<void*>(start), static_cast<size_t>(page), PROT_READ | PROT_EXEC);
        log("swift hook: %s stubbed at %p", sym, fn);
    };
    patch_insn("$sSS4hash4intoys6HasherVz_tF", 0xD65F03C0u, 0u);            // String.hash(into:) -> ret
    patch_insn("$sSS13_rawHashValue4seedS2i_tF", 0xD2800000u, 0xD65F03C0u);  // _rawHashValue(seed:) -> 0
    // This accessor is a leaf too short for a relocated-prologue trampoline (entry+16 lands mid-instruction), so the
    // whole function is replaced: the guard decodes Darwin small strings and reads heap-backed ones itself.
    if (void* fn = swift_runtime_symbol("$ss13_StringObjectV18getSharedUTF8StartSPys5UInt8VGyF")) {
        // Two entry points exist (the symbol and entry+12, which the runtime branches to directly), so only branch
        // instructions may be written here. The 16-byte absolute jump goes in a page mapped near the library.
        void* tramp = nullptr;
        Dl_info fn_info;
        if (dladdr(fn, &fn_info) && fn_info.dli_fbase) {
            for (int i = 1; i <= 64 && !tramp; ++i) {
                void* hint = static_cast<char*>(fn_info.dli_fbase) - static_cast<size_t>(i) * 0x100000;
                void* p = mmap(hint, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                if (p == MAP_FAILED) continue;
                const intptr_t delta = reinterpret_cast<char*>(p) - static_cast<char*>(fn);
                if (delta > -0x07f00000 && delta < 0x07f00000) tramp = p;
                else munmap(p, 4096);
            }
        }
        if (tramp) {
            write_abs_jump(tramp, reinterpret_cast<void*>(&app_guard_string_shared_utf8));
            __builtin___clear_cache(static_cast<char*>(tramp), static_cast<char*>(tramp) + 16);
            const long page = sysconf(_SC_PAGESIZE);
            const uintptr_t start = reinterpret_cast<uintptr_t>(fn) & ~static_cast<uintptr_t>(page - 1);
            const bool ok = page > 0 &&
                mprotect(reinterpret_cast<void*>(start), static_cast<size_t>(page), PROT_READ | PROT_WRITE | PROT_EXEC) == 0;
            auto patch_b = [&](int at) -> bool {
                const intptr_t d = reinterpret_cast<char*>(tramp) - (static_cast<char*>(fn) + at);
                if (d % 4 || d > 0x07fffffc || d < -0x07fffffc) return false;
                *reinterpret_cast<uint32_t*>(static_cast<char*>(fn) + at) =
                    0x14000000u | (static_cast<uint32_t>((d >> 2) & 0x03ffffff));
                return true;
            };
            if (ok && patch_b(0) && patch_b(12)) {
                __builtin___clear_cache(static_cast<char*>(fn), static_cast<char*>(fn) + 16);
                mprotect(reinterpret_cast<void*>(start), static_cast<size_t>(page), PROT_READ | PROT_EXEC);
                log("swift hook: getSharedUTF8Start -> b tramp %p", tramp);
            } else {
                if (ok) mprotect(reinterpret_cast<void*>(start), static_cast<size_t>(page), PROT_READ | PROT_EXEC);
                log("swift hook: getSharedUTF8Start patch failed");
            }
        } else log("swift hook: getSharedUTF8Start no nearby trampoline");
    } else log("swift hook: getSharedUTF8Start not found");
    // Our import-level shims must call the trampoline from now on; the entry point itself is the guard.
    if (g_tramp_swift_retain) g_swift_real_retain = reinterpret_cast<void* (*)(void*)>(g_tramp_swift_retain);
    if (g_tramp_swift_release) g_swift_real_release = reinterpret_cast<void* (*)(void*)>(g_tramp_swift_release);
}

// Targets of the register-alias entry points in app_msgsend.s: the alias moved xN into x0 already.
extern "C" id app_retain_entry(id o) { return retain(o); }
extern "C" void app_release_entry(id o) { release(o); }
extern "C" void* app_swift_retain_entry(void* p) { return swift_tag_retain(p); }
extern "C" void* app_swift_release_entry(void* p) { return swift_tag_release(p); }
#define ALIAS_REGS(X) X(1) X(2) X(3) X(4) X(5) X(6) X(7) X(8) X(9) X(10) X(11) X(12) X(13) X(14) \
    X(15) X(16) X(17) X(18) X(19) X(20) X(21) X(22) X(23) X(24) X(25) X(26) X(27) X(28)
#define DECL_OBJC_RETAIN(n) extern "C" void* app_objc_retain_x##n(void*);
#define DECL_OBJC_RELEASE(n) extern "C" void app_objc_release_x##n(void*);
#define DECL_SWIFT_RETAIN(n) extern "C" void* app_swift_retain_x##n(void*);
#define DECL_SWIFT_RELEASE(n) extern "C" void* app_swift_release_x##n(void*);
ALIAS_REGS(DECL_OBJC_RETAIN)
ALIAS_REGS(DECL_OBJC_RELEASE)
ALIAS_REGS(DECL_SWIFT_RETAIN)
ALIAS_REGS(DECL_SWIFT_RELEASE)
static void* objc_retain_alias_table[29] = {nullptr,
#define ENTRY_OBJC_RETAIN(n) reinterpret_cast<void*>(&app_objc_retain_x##n),
    ALIAS_REGS(ENTRY_OBJC_RETAIN)
#undef ENTRY_OBJC_RETAIN
};
static void* objc_release_alias_table[29] = {nullptr,
#define ENTRY_OBJC_RELEASE(n) reinterpret_cast<void*>(&app_objc_release_x##n),
    ALIAS_REGS(ENTRY_OBJC_RELEASE)
#undef ENTRY_OBJC_RELEASE
};
static void* swift_retain_alias_table[29] = {nullptr,
#define ENTRY_SWIFT_RETAIN(n) reinterpret_cast<void*>(&app_swift_retain_x##n),
    ALIAS_REGS(ENTRY_SWIFT_RETAIN)
#undef ENTRY_SWIFT_RETAIN
};
static void* swift_release_alias_table[29] = {nullptr,
#define ENTRY_SWIFT_RELEASE(n) reinterpret_cast<void*>(&app_swift_release_x##n),
    ALIAS_REGS(ENTRY_SWIFT_RELEASE)
#undef ENTRY_SWIFT_RELEASE
};

static void* swift_rt_weak_init(void* addr, void* value) { if (addr) *static_cast<void**>(addr) = value; return addr; }
static void swift_rt_weak_destroy(void* addr) { if (addr) *static_cast<void**>(addr) = nullptr; }
}

// ---- Swift -> Objective-C interop entry points ----------------------------------------------------------
// The side-loaded Android libswiftCore is built without SWIFT_OBJC_INTEROP, so the interop casting and error
// boxing entry points a guest app imports stay unbound and app mode terminated the process when the guest
// first called one (shim_unresolved). Implement the Darwin semantics against this port's object model.
// Casting.h: swift_dynamicCastObjCClass(object, targetType) -> object or nil (nil in, nil out).
extern "C" void* app_swift_dynamic_cast_objc_class(void* object, void* target) {
    if (!object) return nullptr;
    Class cls = class_of(reinterpret_cast<id>(object));
    if (!target || is_subclass(cls, reinterpret_cast<Class>(target))) return object;
    return nullptr;
}
// Casting.h: the unconditional variant does NOT abort for a nil object, only for a wrong type. An abort is
// never the answer on this port: a failed class lookup here is usually our class hierarchy being incomplete
// (a guest class that did not register), not a genuine type error, so hand the object back and log once per target.
extern "C" void* app_swift_dynamic_cast_objc_class_uncond(void* object, void* target, const char* file,
                                                           unsigned line, unsigned column) {
    if (!object) return nullptr;
    Class cls = class_of(reinterpret_cast<id>(object));
    if (!target || is_subclass(cls, reinterpret_cast<Class>(target))) return object;
    static std::mutex mu;
    static std::unordered_set<uintptr_t> logged;
    {
        std::lock_guard<std::mutex> l(mu);
        if (logged.insert(reinterpret_cast<uintptr_t>(target)).second)
            fprintf(stderr, "[APP] dynamicCastObjCClassUnconditional: object %p is %s, target %s -- handing it back (class hierarchy incomplete?)\n",
                    object, class_name(cls), class_name(reinterpret_cast<Class>(target)));
    }
    return object;
}
// MetadataDependency swift_updateClassMetadata2(self, layoutFlags, numFields, const TypeLayout* const* fieldTypes,
// size_t* fieldOffsets): lays the fields out after the superclass and publishes the result in the metadata, in the
// field-offset vector and in the ivar-offset variables that the guest's direct field accesses read.
struct SwiftTypeLayout { size_t size, stride; uint32_t flags, extra_inhabitants; };
struct SwiftMetadataDependency { void* metadata; uintptr_t requirement; };
extern "C" SwiftMetadataDependency app_swift_update_class_metadata2(uintptr_t self, uintptr_t, size_t numFields,
                                                                    const SwiftTypeLayout* const* fieldTypes, size_t* fieldOffsets) {
    RClass* r = rc_of_class(static_cast<Class>(self));
    constexpr size_t kInstanceSize = 0x30, kAlignMask = 0x34;
    const uintptr_t super = rd(self + 8);
    size_t cursor = 16;
    size_t align_mask = 7;
    if (super && in_image(reinterpret_cast<void*>(super)) && (rd(super + 0x20) & 3)) {
        cursor = *reinterpret_cast<uint32_t*>(super + kInstanceSize);
        align_mask = *reinterpret_cast<uint16_t*>(super + kAlignMask);
    } else if (RClass* s = super ? rc_of_class(static_cast<Class>(super)) : nullptr) {
        if (s->name.find("SwiftObject") == std::string::npos) cursor = s->inst_size;
    }
    if (cursor < 8) cursor = 8;
    const uintptr_t ro = rd(self + 0x20) & ~uintptr_t(7);
    const uintptr_t ivars = ro && in_image(reinterpret_cast<void*>(ro)) ? reinterpret_cast<class_ro_t*>(ro)->ivars : 0;
    const uint32_t ivar_size = ivars ? *reinterpret_cast<uint32_t*>(ivars) : 0;
    const uint32_t ivar_count = ivars ? *reinterpret_cast<uint32_t*>(ivars + 4) : 0;
    const bool trace = std::getenv("LOADER_TRACE_CLASS") != nullptr;
    const size_t start = cursor;
    for (size_t i = 0; i < numFields; ++i) {
        const SwiftTypeLayout* t = fieldTypes[i];
        size_t size = 8, mask = 7;
        if (t && addr_mapped(t)) { size = t->size; mask = t->flags & 0xff; }
        else log("class layout %s: field %zu has no type layout", r ? r->name.c_str() : "?", i);
        cursor = (cursor + mask) & ~mask;
        fieldOffsets[i] = cursor;
        if (i < ivar_count) {
            const uintptr_t slot = rd(ivars + 8 + i * ivar_size);
            // Offsets known at compile time live in read-only memory and already hold the right value.
            if (slot && in_image(reinterpret_cast<void*>(slot)) && *reinterpret_cast<size_t*>(slot) != cursor)
                *reinterpret_cast<size_t*>(slot) = cursor;
        }
        if (trace) log("class layout %s: field %zu offset %#zx size %#zx", r ? r->name.c_str() : "?", i, cursor, size);
        cursor += size;
        align_mask |= mask;
    }
    *reinterpret_cast<uint32_t*>(self + kInstanceSize) = static_cast<uint32_t>(cursor);
    *reinterpret_cast<uint16_t*>(self + kAlignMask) = static_cast<uint16_t>(align_mask);
    if (r) r->inst_size = static_cast<uint32_t>(cursor);
    if (trace) log("class layout %s: start %#zx size %#zx", r ? r->name.c_str() : "?", start, cursor);
    return {nullptr, 0};
}
// swift_stdlib_bridgeErrorToNSError(error, type) -> NSError: an ObjC-bridged error already is an NSError;
// anything else is boxed into a generic NSError so the caller's error path has a valid object.
extern "C" void* app_swift_bridge_error_to_nserror(void* swiftError, void* type) {
    if (!swiftError) return nullptr;
    Class cls = class_of(reinterpret_cast<id>(swiftError));
    const char* n = cls ? class_name(cls) : nullptr;
    if (n && strcmp(n, "NSError") == 0) return swiftError;
    return send_cls(class_named("NSError"), "errorWithDomain:code:userInfo:",
                    str("SwiftRuntimeError"), 0L, static_cast<id>(nullptr));
}

// A callable nil answer for data-like imports bound as functions (dyld_stub_binder never runs on this port).
extern "C" void* swift_rt_null_answer() { return nullptr; }

// objc_setHook_*: the Swift runtime chains to the previous hook, so each slot starts with a callable default.
static BOOL (*g_hook_get_class)(const char*, Class*) = +[](const char*, Class*) -> BOOL { return false; };
static BOOL (*g_hook_image_name)(Class, const char**) = +[](Class, const char**) -> BOOL { return false; };
static const char* (*g_hook_lazy_namer)(Class) = +[](Class) -> const char* { return nullptr; };
template <class F> static void set_hook(F& slot, F fn, F* old) {
    if (old) *old = slot;
    slot = fn;
}
static void rt_set_hook_get_class(decltype(g_hook_get_class) f, decltype(g_hook_get_class)* old) { set_hook(g_hook_get_class, f, old); }
static void rt_set_hook_image_name(decltype(g_hook_image_name) f, decltype(g_hook_image_name)* old) { set_hook(g_hook_image_name, f, old); }
static void rt_set_hook_lazy_namer(decltype(g_hook_lazy_namer) f, decltype(g_hook_lazy_namer)* old) { set_hook(g_hook_lazy_namer, f, old); }
static Class rt_class_set_superclass(Class c, Class super) {
    std::lock_guard<std::recursive_mutex> l(g_rt);
    const Class old = rd(c + 8);
    reinterpret_cast<class_t*>(c)->superclass = super;
    if (RClass* k = rc_of_class(c)) { link_super_locked(k); mark_swift_root_locked(k); invalidate_caches(); }
    return old;
}
static uintptr_t* rt_class_copy_ivar_list(Class c, unsigned* count) {
    if (count) *count = 0;
    RClass* k = rc_of_class(c);
    const uintptr_t list = k && k->ro ? reinterpret_cast<class_ro_t*>(k->ro)->ivars : 0;
    const uint32_t size = list ? *reinterpret_cast<uint32_t*>(list) : 0, n = list ? *reinterpret_cast<uint32_t*>(list + 4) : 0;
    if (!n) return nullptr;
    auto* out = static_cast<uintptr_t*>(calloc(n + 1, sizeof(uintptr_t)));
    for (uint32_t i = 0; i < n; ++i) out[i] = list + 8 + i * size;
    if (count) *count = n;
    return out;
}
static id rt_object_dispose(id o) { dealloc_object(o); return nullptr; }
static id rt_destruct_instance(id o) {
    if (o) { rt_remove_assocs(o); clear_side_tables(o); }
    return o;
}

void register_runtime_symbols(std::unordered_map<std::string, void*>& m) {
    auto r = [&](const char* n, auto f) { m[n] = reinterpret_cast<void*>(f); };
    r("__objc_realizeClassFromSwift", &rt_realize_class_from_swift);
    r("_objc_readClassPair", &rt_read_class_pair);
    r("_objc_setHook_getClass", &rt_set_hook_get_class);
    r("_objc_setHook_getImageName", &rt_set_hook_image_name);
    r("_objc_setHook_lazyClassNamer", &rt_set_hook_lazy_namer);
    r("_class_setSuperclass", &rt_class_set_superclass);
    r("_objc_destructInstance", &rt_destruct_instance);
    r("_object_dispose", &rt_object_dispose);
    r("_class_copyIvarList", &rt_class_copy_ivar_list);
    r("_objc_msgSend", &app_objc_msgSend);
    r("_objc_msgSendSuper2", &app_objc_msgSendSuper2);
    r("_objc_msgSendSuper", &app_objc_msgSendSuper);
    r("_objc_retain", &rt_retain);
    r("_objc_release", &rt_release);
    r("_objc_opt_self", &rt_opt_self);
    // Swift ABI: the app's only Swift code is inside a static library, reached through these four entry points.
    r("_swift_once", &swift_once);
    // Identity/ownership entry points that the Android runtime does not export. A zero answer turns a live pointer into
    // NULL, so they must hand the object back (and keep the retain/release balance through the ObjC runtime).
    r("_swift_unknownObjectRetain", &app_unknown_retain);
    r("_swift_unknownObjectRetain_n", &app_unknown_retain_n);
    r("_swift_unknownObjectRelease", &app_unknown_release);
    r("_swift_unknownObjectRelease_n", &app_unknown_release_n);
    r("_swift_unknownObjectWeakInit", &app_unknown_weak_init);
    r("_swift_unknownObjectWeakLoadStrong", &app_unknown_weak_load);
    r("_swift_unknownObjectWeakDestroy", &app_unknown_weak_destroy);
    r("_swift_unknownObjectUnownedInit", &app_unknown_weak_init);
    r("_swift_unknownObjectUnownedLoadStrong", &app_unknown_weak_load);
    r("_swift_unknownObjectUnownedDestroy", &app_unknown_weak_destroy);
    r("_swift_getWitnessTable", &swift_get_witness_table_checked);
    r("_swift_getSingletonMetadata", &swift_get_singleton_metadata_checked);
    r("_swift_getTypeByMangledNameInContext2", &swift_get_type_by_mangled_checked);
    r("_swift_getTypeByMangledNameInContext", &swift_get_type_by_mangled_checked);
    r("_swift_getObjectType", &swift_get_object_type);
    r("_swift_getObjCClassMetadata", &swift_objc_class_metadata);
    r("_swift_getInitializedObjCClass", &swift_objc_class_metadata);
    static uint64_t swift_bowv[2] = {0, 0};   // a stdlib global the linked library references but never reads
    r("_$sBOWV", swift_bowv);
    // Compiler-emitted aliases: _objc_retain_xN / _objc_release_xN take one argument like the base entry points.
    for (int i = 1; i <= 28; ++i) {
        std::string ret = "_objc_retain_x" + std::to_string(i);
        std::string rel = "_objc_release_x" + std::to_string(i);
        r(ret.c_str(), objc_retain_alias_table[i]);
        r(rel.c_str(), objc_release_alias_table[i]);
    }
    r("__objc_rootAutorelease", &rt_autorelease);
    r("_objc_autorelease", &rt_autorelease);
    r("_objc_autoreleaseReturnValue", &rt_autorelease);
    r("_objc_retainAutorelease", &rt_retain_autorelease);
    r("_objc_retainAutoreleaseReturnValue", &rt_retain_autorelease);
    r("_objc_retainAutoreleasedReturnValue", &rt_retain);
    r("_objc_unsafeClaimAutoreleasedReturnValue", &rt_retained_return);
    r("_objc_autoreleasePoolPush", &rt_pool_push);
    r("_objc_autoreleasePoolPop", &rt_pool_pop);
    r("_objc_storeStrong", &rt_store_strong);
    r("_objc_retainBlock", &rt_retain_block);
    r("_objc_initWeak", &rt_init_weak);
    r("_objc_storeWeak", &rt_store_weak);
    r("_objc_destroyWeak", &rt_destroy_weak);
    r("_objc_loadWeak", &rt_load_weak);
    r("_objc_loadWeakRetained", &rt_load_weak_retained);
    r("_objc_copyWeak", &rt_copy_weak);
    r("_objc_moveWeak", &rt_move_weak);
    r("_objc_getProperty", &rt_get_property);
    r("_objc_setProperty", &rt_set_property);
    r("_objc_setProperty_atomic_copy", &rt_set_property_atomic_copy);
    r("_objc_setProperty_nonatomic_copy", &rt_set_property_nonatomic_copy);
    r("_objc_setProperty_atomic", &rt_set_property_atomic);
    r("_objc_setProperty_nonatomic", &rt_set_property_nonatomic);
    r("_objc_copyStruct", &rt_copy_struct);
    r("_objc_copyCppObjectAtomic", &rt_copy_cpp_object_atomic);
    r("_objc_sync_enter", &rt_sync_enter);
    r("_objc_sync_exit", &rt_sync_exit);
    r("_objc_setAssociatedObject", &rt_set_assoc);
    r("_objc_getAssociatedObject", &rt_get_assoc);
    r("_objc_removeAssociatedObjects", &rt_remove_assocs);
    r("_objc_getClass", &rt_get_class);
    r("_objc_lookUpClass", &rt_get_class);
    r("_objc_getRequiredClass", &rt_get_class);
    r("_objc_getMetaClass", &rt_get_meta_class);
    r("_NSClassFromString_rt", &rt_get_class);
    r("_object_getClass", &rt_object_get_class);
    r("_object_setClass", &rt_object_set_class);
    r("_object_getClassName", &rt_object_get_class_name);
    r("_class_getName", &rt_class_get_name);
    r("_class_getSuperclass", &rt_class_get_superclass);
    r("_class_isMetaClass", &rt_class_is_meta);
    r("_class_getInstanceSize", &rt_class_get_instance_size);
    r("_class_getInstanceMethod", &rt_class_get_instance_method);
    r("_class_getClassMethod", &rt_class_get_class_method);
    r("_class_getMethodImplementation", &rt_class_get_method_implementation);
    r("_class_respondsToSelector", &rt_class_responds);
    r("_class_addMethod", &rt_class_add_method);
    r("_class_replaceMethod", &rt_class_replace_method);
    r("_class_addProtocol", &rt_class_add_protocol);
    r("_class_conformsToProtocol", &rt_class_conforms);
    r("_class_addProperty", &rt_class_add_property);
    r("_class_getInstanceVariable", &rt_class_get_instance_variable);
    r("_class_createInstance", &rt_class_create_instance);
    r("_object_getIndexedIvars", &rt_object_get_indexed_ivars);
    r("_NSAllocateObject", +[](Class c, size_t extra, void*) -> id { return app::alloc_extra(c, extra); });
    r("_NSDeallocateObject", +[](id o) { app::dealloc_object(o); });
    r("_property_copyAttributeList", &rt_property_copy_attribute_list);
    r("_class_copyPropertyList", &rt_class_copy_property_list);
    r("_class_getProperty", &rt_class_get_property);
    r("_property_getName", &rt_property_get_name);
    r("_property_getAttributes", &rt_property_get_attributes);
    r("_class_copyProtocolList", &rt_class_copy_protocol_list);
    r("_protocol_conformsToProtocol", &rt_protocol_conforms_to_protocol);
    r("_protocol_isEqual", &rt_protocol_is_equal);
    r("_protocol_copyProtocolList", &rt_protocol_copy_protocol_list);
    r("_protocol_copyMethodDescriptionList", &rt_protocol_copy_method_description_list);
    r("_method_getImplementation", &rt_method_get_implementation);
    r("_method_getName", &rt_method_get_name);
    r("_method_getTypeEncoding", &rt_method_get_type_encoding);
    r("_method_setImplementation", &rt_method_set_implementation);
    r("_method_exchangeImplementations", &rt_method_exchange);
    r("_ivar_getOffset", &rt_ivar_get_offset);
    r("_ivar_getTypeEncoding", &rt_ivar_get_type);
    r("_object_getIvar", &rt_object_get_ivar);
    r("_object_setIvar", &rt_object_set_ivar);
    r("_objc_constructInstance", &rt_construct_instance);
    r("_objc_allocateClassPair", &rt_allocate_class_pair);
    r("_objc_initializeClassPair", &rt_initialize_class_pair);
    r("_objc_registerClassPair", &rt_register_class_pair);
    r("_objc_disposeClassPair", &rt_dispose_class_pair);
    r("_objc_getProtocol", &rt_get_protocol);
    r("_protocol_getName", &rt_protocol_get_name);
    r("_sel_getName", &rt_sel_get_name);
    r("_sel_getUid", &rt_sel_register);
    r("_sel_registerName", &rt_sel_register);
    r("_sel_isEqual", &rt_sel_is_equal);
    r("_objc_enumerationMutation", &rt_enumeration_mutation);
    r("_objc_exception_throw", &rt_exception_throw);
    r("_objc_exception_rethrow", &rt_exception_rethrow);
    r("_objc_begin_catch", &rt_begin_catch);
    r("_objc_end_catch", &rt_end_catch);
    r("_objc_terminate", &rt_terminate);
    r("_objc_alloc", &rt_alloc);
    r("_objc_allocWithZone", &rt_alloc);
    r("_objc_alloc_init", &rt_alloc_init);
    r("_objc_opt_new", &rt_opt_new);
    r("_objc_opt_class", &rt_opt_class);
    r("_objc_opt_isKindOfClass", &rt_opt_is_kind);
    r("_objc_opt_respondsToSelector", &rt_opt_responds);
    // swift_allocObject / retain / release come from the side-loaded Android aarch64 runtime (see app_main.cpp);
    // only the entry points the Linux runtime does not export are answered here, plus tag-aware wrappers for the
    // object words Darwin's bridged representation produces.
    g_swift_real_retain = reinterpret_cast<void* (*)(void*)>(swift_runtime_symbol("swift_retain"));
    g_swift_real_release = reinterpret_cast<void* (*)(void*)>(swift_runtime_symbol("swift_release"));
    // Swift's ObjC interop reads this *variable* before every isa comparison and dynamic cast (`isa & swift_isaMask`,
    // then `metadata[+0x90]`). Through the generic binding path the guest's slot ended up pointing at a code stub, so
    // the guest read the stub's first instruction words as the mask: `0xd280000158000080 & isa` keeps only bit 62, and
    // the next load faults at `0x4000000000000090`. Answer it with our own storage instead: Darwin arm64 uses
    // 0x007ffffffffffff8 (bits 3..54, PAC and flags masked off), and a value that keeps fewer bits can only lose
    // metadata, never gain it.
    static uint64_t g_swift_isa_mask = 0x007ffffffffffff8ull;
    m["_swift_isaMask"] = reinterpret_cast<void*>(&g_swift_isa_mask);
    // ObjC-interop casting and error boxing that the Android libswiftCore does not export (see implementations above).
    r("_swift_dynamicCastObjCClass", &app_swift_dynamic_cast_objc_class);
    r("_swift_dynamicCastObjCClassUnconditional", &app_swift_dynamic_cast_objc_class_uncond);
    // Both entry points fill a class's field-offset vector: the compiler emits initClassMetadata2 for the metadata it
    // instantiates, and updateClassMetadata2 is the resilient-layout variant. Only the first was bound, so the app's
    // own class layouts arrived with every offset zero and its initializers wrote fields over the object header.
    r("_swift_initClassMetadata2", &app_swift_update_class_metadata2);
    r("_swift_updateClassMetadata2", &app_swift_update_class_metadata2);
    r("__swift_stdlib_bridgeErrorToNSError", &app_swift_bridge_error_to_nserror);
    // ObjC's own class mask (only in the arm64e runtime; bound anyway so an optional lookup never lands on a stub).
    static uint64_t g_objc_isa_class_mask = 0x00007ffffffffff8ull;
    m["_objc_debug_isa_class_mask"] = reinterpret_cast<void*>(&g_objc_isa_class_mask);
    m["_objc_debug_isa_magic_mask"] = reinterpret_cast<void*>(&g_objc_isa_class_mask);
    // Actor isolation checks. A @MainActor job here *is* on the main thread (the run loop runs it), but the checked
    // concurrency runtime tracks the current executor through the enqueue path it owns, and a job driven by the
    // dispatcher's block callback rather than by libswift_Concurrency does not mark one. The check then takes its
    // "unexpected executor" path, which on this port walks a fake executor object and faulted inside
    // `isa & _swift_isaMask` at image+0x6908 -- the crash that kept the app on its launch screen. Answering the check
    // from the loader is the correct answer for a single-threaded UIKit app: the main thread is the main actor.
    m["_swift_task_isCurrentExecutor"] = reinterpret_cast<void*>(&swift_rt_is_current_executor);
    m["_swift_task_isCurrentExecutorWithFlags"] = reinterpret_cast<void*>(&swift_rt_is_current_executor);
    // Same class of symbol: a byte the runtime tests to decide whether an object's refcount is immortal.
    static uint32_t g_swift_immortal_refcount = 0;
    m["__swiftImmortalRefCount"] = reinterpret_cast<void*>(&g_swift_immortal_refcount);
    // ---- libc data guests read directly (they used to land on poison pages, Agent 1 request) ----
    // __DefaultRuneLocale: the Darwin LP64 _RuneLocale. Magic + encoding, one sgetrune/sputrune pair, ASCII
    // classification with the real Darwin _CTYPE_* bits, and identity case maps; ext ranges are empty and
    // everything past the cached tables is zero, which is the correct answer for an ASCII-only port.
    static uint8_t g_rune_locale[4096];
    {
        constexpr uint32_t kA = 0x00000100, kC = 0x00000200, kD = 0x00000400, kG = 0x00000800, kL = 0x00001000,
            kP = 0x00002000, kS = 0x00004000, kU = 0x00008000, kX = 0x00010000, kB = 0x00020000, kR = 0x00040000;
        memcpy(g_rune_locale, "RuneMagA", 8);
        memcpy(g_rune_locale + 8, "US-ASCII", 9);
        const int32_t invalid = -1;
        memcpy(g_rune_locale + 56, &invalid, 4);          // __invalid_rune
        auto* rt = reinterpret_cast<uint32_t*>(g_rune_locale + 64);
        auto* ml = reinterpret_cast<int32_t*>(g_rune_locale + 1088);
        auto* mu = reinterpret_cast<int32_t*>(g_rune_locale + 2112);
        for (int i = 0; i < 256; ++i) {
            ml[i] = i;
            mu[i] = i;
            uint32_t f = 0;
            if (i < 0x20 || i == 0x7F) f |= kC;
            if (i == ' ' || (i >= 0x09 && i <= 0x0D)) f |= kS | kB;
            if (i == ' ' || (i > 0x20 && i < 0x7F)) f |= kR;                 // printable
            if (i > ' ' && i < 0x7F) f |= kG;
            if (i >= 'A' && i <= 'Z') { f |= kU | kA; ml[i] = i - 'A' + 'a'; }
            if (i >= 'a' && i <= 'z') { f |= kL | kA; mu[i] = i - 'a' + 'A'; }
            if (i >= '0' && i <= '9') f |= kD;
            if ((i >= '0' && i <= '9') || (i >= 'A' && i <= 'F') || (i >= 'a' && i <= 'f')) f |= kX;
            if (i > ' ' && i < 0x7F && !((i >= 'A' && i <= 'Z') || (i >= 'a' && i <= 'z') || (i >= '0' && i <= '9')))
                f |= kP;
            rt[i] = f;
        }
    }
    m["__DefaultRuneLocale"] = reinterpret_cast<void*>(g_rune_locale);
    // __FE_DFL_ENV: the default floating-point environment, a pointer to an all-clear fenv_t.
    static uint64_t g_fe_dfl_env = 0;
    m["__FE_DFL_ENV"] = reinterpret_cast<void*>(&g_fe_dfl_env);
    // _NDR_record: the all-zeros NDR record mach_msg stubs pass by address.
    static uint32_t g_ndr_record[6] = {0};
    m["_NDR_record"] = reinterpret_cast<void*>(g_ndr_record);
    // dyld_stub_binder only runs if a lazy stub executes; the loader binds eagerly, so a nil-answer shim.
    m["dyld_stub_binder"] = reinterpret_cast<void*>(&swift_rt_null_answer);
    m["_swift_retain"] = reinterpret_cast<void*>(&swift_tag_retain);
    m["_swift_release"] = reinterpret_cast<void*>(&swift_tag_release);
    m["_swift_bridgeObjectRetain"] = reinterpret_cast<void*>(&swift_tag_retain);
    m["_swift_bridgeObjectRelease"] = reinterpret_cast<void*>(&swift_tag_release);
    r("_swift_beginAccess", &swift_rt_begin_access);
    r("_swift_endAccess", &swift_rt_end_access);
    r("_swift_unknownObjectWeakLoadStrong", &swift_rt_weak_load);
    r("_swift_unknownObjectWeakAssign", &swift_rt_weak_assign);
    r("_swift_unknownObjectWeakInit", &swift_rt_weak_init);
    r("_swift_unknownObjectWeakDestroy", &swift_rt_weak_destroy);
    for (int i = 1; i <= 28; ++i) {
        std::string ret = "_swift_retain_x" + std::to_string(i);
        std::string rel = "_swift_release_x" + std::to_string(i);
        m[ret] = swift_retain_alias_table[i];
        m[rel] = swift_release_alias_table[i];
    }
    r("__Block_copy", &app_Block_copy);
    r("__Block_release", &app_Block_release);
    r("__Block_object_assign", &app_Block_object_assign);
    r("__Block_object_dispose", &app_Block_object_dispose);
    // A block literal carries one of these as its isa. Without a class behind it every message to a stack or
    // global block answers nil, [handler copy] included.
    m["__NSConcreteStackBlock"] = reinterpret_cast<void*>(class_named("__NSStackBlock__"));
    m["__NSConcreteGlobalBlock"] = reinterpret_cast<void*>(class_named("__NSGlobalBlock__"));
    m["__NSConcreteMallocBlock"] = reinterpret_cast<void*>(class_named("__NSMallocBlock__"));
    static uintptr_t empty_cache[4] = {0}, empty_vtable[4] = {0};
    m["__objc_empty_cache"] = empty_cache;
    m["__objc_empty_vtable"] = empty_vtable;
    install_swift_runtime_hooks();
}

// ---------------------------------------------------------------------------------------------------------------
// NSObject, Protocol, blocks, zombies
// ---------------------------------------------------------------------------------------------------------------
std::string default_description(id o) {
    char buf[128];
    snprintf(buf, sizeof buf, "<%s: %p>", class_name(o->isa), static_cast<void*>(o));
    return buf;
}

void init_runtime_classes() {
    Class c = def_class("NSObject", nullptr);
    // class side (also reachable through the root metaclass -> NSObject chain for every class object)
    defc(c, "alloc", +[](id self, SEL) -> id { return alloc(reinterpret_cast<Class>(self)); });
    defc(c, "allocWithZone:", +[](id self, SEL, void*) -> id { return alloc(reinterpret_cast<Class>(self)); });
    defc(c, "new", +[](id self, SEL) -> id { return send(send(self, "alloc"), "init"); });
    defc(c, "class", +[](id self, SEL) -> id { return self; });
    defc(c, "superclass", +[](id self, SEL) -> Class { return superclass_of(reinterpret_cast<Class>(self)); });
    defc(c, "initialize", +[](id, SEL) {});
    defc(c, "load", +[](id, SEL) {});
    defc(c, "description", +[](id self, SEL) -> id { return str(class_name(reinterpret_cast<Class>(self))); });
    defc(c, "isSubclassOfClass:", +[](id self, SEL, Class o) -> bool { return is_subclass(reinterpret_cast<Class>(self), o); });
    defc(c, "instancesRespondToSelector:", +[](id self, SEL, SEL s) -> bool { return rt_class_responds(reinterpret_cast<Class>(self), s); });
    defc(c, "instanceMethodForSelector:", +[](id self, SEL, SEL s) -> IMP { return rt_class_get_method_implementation(reinterpret_cast<Class>(self), s); });
    defc(c, "conformsToProtocol:", +[](id self, SEL, uintptr_t p) -> bool { return rt_class_conforms(reinterpret_cast<Class>(self), p); });
    defc(c, "resolveInstanceMethod:", +[](id, SEL, SEL) -> bool { return false; });
    defc(c, "resolveClassMethod:", +[](id, SEL, SEL) -> bool { return false; });

    def(c, "init", +[](id self, SEL) -> id { return self; });
    def(c, "dealloc", +[](id self, SEL) { dealloc_object(self); });
    def(c, "finalize", +[](id, SEL) {});
    def(c, "retain", +[](id self, SEL) -> id { return retain(self); });
    def(c, "release", +[](id self, SEL) { release(self); });
    def(c, "autorelease", +[](id self, SEL) -> id { return autorelease(self); });
    def(c, "retainCount", +[](id self, SEL) -> NSUInteger { return static_cast<NSUInteger>(retain_count(self)); });
    def(c, "copy", +[](id self, SEL) -> id { return send(self, "copyWithZone:", static_cast<void*>(nullptr)); });
    def(c, "mutableCopy", +[](id self, SEL) -> id { return send(self, "mutableCopyWithZone:", static_cast<void*>(nullptr)); });
    def(c, "zone", +[](id, SEL) -> void* { return nullptr; });
    def(c, "self", +[](id self, SEL) -> id { return self; });
    def(c, "class", +[](id self, SEL) -> Class { return is_class_object(self) ? reinterpret_cast<Class>(self) : self->isa; });
    def(c, "superclass", +[](id self, SEL) -> Class { return superclass_of(self->isa); });
    def(c, "isProxy", +[](id, SEL) -> bool { return false; });
    def(c, "hash", +[](id self, SEL) -> NSUInteger { return reinterpret_cast<NSUInteger>(canon(self)) >> 4; });
    def(c, "isEqual:", +[](id self, SEL, id o) -> bool { return canon(self) == canon(o); });
    def(c, "description", +[](id self, SEL) -> id { return str(default_description(self)); });
    def(c, "debugDescription", +[](id self, SEL) -> id { return send(self, "description"); });
    def(c, "isKindOfClass:", +[](id self, SEL, Class k) -> bool {
        Class mine = is_class_object(self) ? class_of(self) : self->isa;
        return is_subclass(mine, k);
    });
    def(c, "isMemberOfClass:", +[](id self, SEL, Class k) -> bool { return class_of(self) == k; });
    def(c, "respondsToSelector:", +[](id self, SEL, SEL s) -> bool { return s && responds(self, s); });
    def(c, "conformsToProtocol:", +[](id self, SEL, uintptr_t p) -> bool { return rt_class_conforms(class_of(self), p); });
    def(c, "methodForSelector:", +[](id self, SEL, SEL s) -> IMP { return lookup(self, s); });
    def(c, "performSelector:", +[](id self, SEL, SEL s) -> id { return send(self, s); });
    def(c, "performSelector:withObject:", +[](id self, SEL, SEL s, id a) -> id { return send(self, s, a); });
    def(c, "performSelector:withObject:withObject:", +[](id self, SEL, SEL s, id a, id b) -> id { return send(self, s, a, b); });
    def(c, "forwardingTargetForSelector:", +[](id, SEL, SEL) -> id { return nullptr; });
    def(c, "doesNotRecognizeSelector:", +[](id self, SEL, SEL s) { log("doesNotRecognizeSelector: -[%s %s]", class_name(class_of(self)), s); });
    def(c, "copyWithZone:", +[](id self, SEL, void*) -> id { log("-[%s copyWithZone:] not implemented; retaining", class_name(class_of(self))); return retain(self); });
    def(c, "mutableCopyWithZone:", +[](id self, SEL, void*) -> id { return retain(self); });
    // KVO is not emulated
    def(c, "addObserver:forKeyPath:options:context:", +[](id, SEL, id, id, NSUInteger, void*) {});
    def(c, "removeObserver:forKeyPath:", +[](id, SEL, id, id) {});
    def(c, "removeObserver:forKeyPath:context:", +[](id, SEL, id, id, void*) {});
    def(c, "willChangeValueForKey:", +[](id, SEL, id) {});
    def(c, "didChangeValueForKey:", +[](id, SEL, id) {});

    Class proto = def_class("Protocol", "NSObject");
    def(proto, "name", +[](id self, SEL) -> id { return str(reinterpret_cast<const char*>(reinterpret_cast<uintptr_t*>(self)[1])); });

    // blocks
    Class nsblock = def_class("NSBlock", "NSObject");
    def(nsblock, "copy", +[](id self, SEL) -> id { return block_copy(self); });
    def(nsblock, "copyWithZone:", +[](id self, SEL, void*) -> id { return block_copy(self); });
    def(nsblock, "retain", +[](id self, SEL) -> id { return retain(self); });   // counts a heap block; a stack block stays as it is
    def(nsblock, "release", +[](id self, SEL) { block_release(self); });
    def(nsblock, "autorelease", +[](id self, SEL) -> id { return autorelease(self); });   // a heap block: released by the pool
    def(nsblock, "retainCount", +[](id self, SEL) -> NSUInteger { return 1; });
    def(nsblock, "invoke", +[](id self, SEL) { reinterpret_cast<void (*)(id)>(block_invoke_ptr(self))(self); });
    def_class("__NSStackBlock__", "NSBlock");
    def_class("__NSGlobalBlock__", "NSBlock");
    g_malloc_block_cls = def_class("__NSMallocBlock__", "NSBlock");

    Class z = def_class("_NSZombie_", nullptr);
    {
        std::lock_guard<std::recursive_mutex> l(g_rt);
        g_zombie = rc_of_class(z);
        g_zombie->zombie = true;
        g_zombie->meta->zombie = true;
    }
}

}  // namespace app
