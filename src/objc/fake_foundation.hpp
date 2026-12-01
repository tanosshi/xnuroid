// Fake Foundation / UIKit / QuartzCore / Metal objects answered by the engine-mode objc_msgSend fallback.
// Included once by android_loader.cpp after CallFrame, the image globals and objc_runtime.hpp are declared.
#pragma once

#include <dlfcn.h>
#include <unistd.h>
#include <unordered_set>

// Minimal Foundation for engine mode: one fake NSBundle and heap-allocated fake NSStrings.
// Pointers are tracked in a set (receivers can be arbitrary), so lookups never dereference unknown memory.
static thread_local double g_objc_ret_d[4];
static thread_local double g_objc_in_d[4];
extern "C" double* objc_in_d_ptr() { return g_objc_in_d; }
extern "C" double* objc_ret_d_ptr() { return g_objc_ret_d; }
static std::atomic<uint64_t> g_draws_this_frame{0};   // LOADER_DRAW_STATS
static thread_local uint64_t g_objc_in_x8;   // indirect-result pointer of the message being answered
extern "C" void objc_set_in_x8(uint64_t v) { g_objc_in_x8 = v; }
static void objc_ret_double(double v) { g_objc_ret_d[0] = v; }
static void objc_ret_float(float v) { g_objc_ret_d[0] = 0; std::memcpy(&g_objc_ret_d[0], &v, sizeof v); }
static void objc_ret_rect(double x, double y, double w, double h) { g_objc_ret_d[0] = x; g_objc_ret_d[1] = y; g_objc_ret_d[2] = w; g_objc_ret_d[3] = h; }

// kind 1 = bundle, 2 = string, 3 = Metal property bag, 4 = framework bundle, 5 = generic object, 6 = singleton,
// 7 = foreign class object, 8 = UIKit/QuartzCore/Foundation object with real state (see fake_uikit_message).
struct FakeObjcObj {
    int kind; std::string s;
    std::unordered_map<std::string, uint64_t> props;   // property bag: set<Name>: / <name>
    void* mem = nullptr; size_t len = 0;               // MTLBuffer storage
    std::vector<uint64_t> handlers;                    // command buffer completed/scheduled handler blocks
    std::vector<uint64_t> items;                       // NSArray elements, NSDictionary/NSMapTable keys, subviews
    std::vector<uint64_t> values;                      // NSDictionary/NSMapTable values (parallel to items)
    unsigned long mutations = 0;                       // fast-enumeration mutation counter
    double rect[4] = {0, 0, 0, 0};                     // UIView frame (origin, size) / CGSize in rect[2..3]
    // Lifetime (Metal objects, kind 3): Cocoa reference counting; at zero the object is destroyed a few frames later.
    std::atomic<int> refs{1};
    bool parent_owned = false;   // created as a property of another object, which holds its reference
    bool borrowed_mem = false;   // mem belongs to the guest (newBufferWithBytesNoCopy:)
    uint8_t gltype = 0;          // what props["#gl"] points to (mtl_gles.hpp)
    bool counted = false;        // a non-Metal object under retain/release (strings handed out +0)
    const char* born = nullptr;  // LOADER_MEM_LOG: interned selector that created it (leak attribution)
    bool frame_pooled = false;   // already queued on the frame pool, so a nested unwind cannot release it twice
    // Released to zero but still answering: the guest holds raw pointers it never retains, so the object is destroyed
    // only once no message has used it for a grace period (see fake_reap_graves).
    bool dead = false;
    bool buried = false;   // already listed in g_graves (a revive and second release must not queue it twice)
    std::atomic<uint64_t> last_touch{0};   // presented frame of the newest message that reached this object
};
// Presented-frame counter (advanced by mtl_gles.hpp): drives autorelease lifetimes and the zombie grace below.
static std::atomic<uint64_t> g_present_count{0};
// Render and job threads send messages too, so the registry is locked; objects themselves are per-thread in practice.
static std::mutex g_fake_mu;
static std::unordered_map<void*, FakeObjcObj*> g_fake_objc;
static size_t fake_object_count() {
    std::lock_guard<std::mutex> l(g_fake_mu);
    return g_fake_objc.size();
}
static FakeObjcObj* fake_lookup(uint64_t p) {
    std::lock_guard<std::mutex> l(g_fake_mu);
    auto it = g_fake_objc.find(reinterpret_cast<void*>(p));
    return it == g_fake_objc.end() ? nullptr : it->second;
}
// LOADER_FAKE_HANDLE_SIZE: bytes behind each fake object handle (debug aid for guest writes into fakes)
static size_t fake_handle_size() {
    static const size_t n = getenv("LOADER_FAKE_HANDLE_SIZE") ? strtoull(getenv("LOADER_FAKE_HANDLE_SIZE"), nullptr, 10) : 32;
    return n;
}
// Objects created while one message is answered (shim_objc_msgSend decides which of them it returns +0).
static thread_local std::vector<uint64_t> t_created;
static thread_local int t_msg_depth = 0;
// LOADER_MEM_LOG=1: which fake objects are created, so a registry that keeps growing can be attributed to the class
// that keeps being made instead of guessed at.
static std::atomic<uint64_t> g_fake_made{0};
static std::atomic<uint64_t> g_metal_made{0}, g_metal_released{0};   // LOADER_MEM_LOG accounting for kind-3 stand-ins
static std::mutex g_fake_names_mu;
static std::unordered_map<std::string, uint64_t> g_fake_names;
// LOADER_MEM_LOG: handles the guest may still hold after the object behind them was reaped. If the allocator hands a
// dead handle's address to a new fake, the guest's stale pointer silently retargets another class' object; that is the
// failure mode LOADER_FAKE_NO_FREE changes, so it is worth naming when it happens. Guarded by g_fake_mu.
static std::unordered_map<void*, std::pair<int, std::string>> g_fake_freed;
// Handles are recycled, but only inside their own family: the guest keeps raw pointers it never retains (a mesh it named
// once, a layer, a dictionary it parsed), so a reaped address must never come back as a different kind of object. It did:
// a released "OutlineMesh" string's slot was handed to a Metal bag, and the guest's next message to that pointer read a
// property bag as a string (measured: NaN mesh bounds and a Signal 11 in the guest's mesh code). A stale pointer to a
// recycled family member gets a valid object of that family (and, for a string, ideally the same text again); a stale
// pointer whose family has no spare resolves to no object at all, which the shims answer as nil. Guarded by g_fake_mu.
static std::unordered_map<std::string, std::vector<void*>> g_fake_spare;
static size_t g_fake_spare_total = 0;
static constexpr size_t kFakeSpareMax = 32768;   // ~1 MB of handles kept for reuse; the rest are really freed
static thread_local const char* t_answer_sel = nullptr;   // selector being answered (LOADER_MEM_LOG)
// LOADER_MEM_LOG: keep an interned selector name, so a live object can say which message made it long after the
// std::string the message was dispatched with is gone.
static bool fake_mem_log() { static const bool on = getenv("LOADER_MEM_LOG") != nullptr; return on; }
static const char* fake_intern_born(const char* s) {
    static std::mutex mu;
    static std::unordered_set<std::string> names;   // node-based: the pointer stays valid as the set grows
    std::lock_guard<std::mutex> l(mu);
    return names.insert(s && *s ? s : "-").first->c_str();
}
static void fake_count_make(int kind, const std::string& s) {
    g_fake_made.fetch_add(1);
    if (!getenv("LOADER_MEM_LOG")) return;
    char key[192];
    Dl_info info{};
    const uintptr_t base = dladdr(reinterpret_cast<void*>(&fake_count_make), &info) ? reinterpret_cast<uintptr_t>(info.dli_fbase) : 0;
    const uintptr_t ra = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
    std::snprintf(key, sizeof key, "%d:%.20s<-%s ra=%#lx", kind, s.c_str(), t_answer_sel ? t_answer_sel : "-",
                  static_cast<unsigned long>(base ? ra - base : ra));
    std::lock_guard<std::mutex> l(g_fake_names_mu);
    ++g_fake_names[key];
}
// LOADER_OBJC_MISSING=1: name every selector an inert stand-in (kind 5 generic object, kind 6 singleton) answers nil
// to, once per class/selector with a count. Those answers are silent data holes: a property or factory the engine asks
// for and never gets is what a NaN parameter set or an empty JSON string looks like from the guest side.
static bool fake_missing_log() { static const bool on = getenv("LOADER_OBJC_MISSING") != nullptr; return on; }
static void fake_log_missing(const std::string& cls, const std::string& sel) {
    if (!fake_missing_log()) return;
    static std::mutex mu;
    static std::unordered_map<std::string, uint64_t> seen;
    static std::atomic<uint64_t> total{0};
    std::lock_guard<std::mutex> l(mu);
    const std::string key = cls + " " + sel;
    uint64_t& n = seen[key];
    if (n++ == 0) std::fprintf(stderr, "[MISSING] %s %s\n", cls.c_str(), sel.c_str());
    if (total.fetch_add(1) > 200000) seen.clear();   // bounded: the map only has to survive a run this long
}
static size_t fake_metal_pool_size();
static void fake_dump_live_counts() {
    std::unordered_map<std::string, uint64_t> live, live3;
    {
        std::lock_guard<std::mutex> l(g_fake_mu);
        for (const auto& kv : g_fake_objc) {
            ++live[std::to_string(kv.second->kind) + ":" + kv.second->s.substr(0, 24)];
            if (kv.second->kind == 3) ++live3[kv.second->born && *kv.second->born ? kv.second->born : "-"];
        }
    }
    std::vector<std::pair<uint64_t, std::string>> top;
    top.reserve(live.size());
    for (const auto& kv : live) top.push_back({kv.second, kv.first});
    std::sort(top.begin(), top.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    for (size_t i = 0; i < top.size() && i < 8; ++i)
        std::fprintf(stderr, "[MEM]   live %-28s %llu\n", top[i].second.c_str(),
                     static_cast<unsigned long long>(top[i].first));
    // Metal stand-ins that are still alive, by the message that created them: the one number that says which selector
    // leaks when the registry keeps growing.
    std::vector<std::pair<uint64_t, std::string>> leaks;
    leaks.reserve(live3.size());
    for (const auto& kv : live3) leaks.push_back({kv.second, kv.first});
    std::sort(leaks.begin(), leaks.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    for (size_t i = 0; i < leaks.size() && i < 6; ++i)
        std::fprintf(stderr, "[MEM]   leak3 %-30s %llu\n", leaks[i].second.c_str(),
                     static_cast<unsigned long long>(leaks[i].first));
    std::fflush(stderr);
}
static void fake_dump_make_counts() {
    std::vector<std::pair<uint64_t, std::string>> top;
    {
        std::lock_guard<std::mutex> l(g_fake_names_mu);
        for (const auto& kv : g_fake_names) top.push_back({kv.second, kv.first});
    }
    std::sort(top.begin(), top.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    std::fprintf(stderr, "[MEM] fakes made total=%llu metal_pool=%zu metal made=%llu released=%llu\n",
                 static_cast<unsigned long long>(g_fake_made.load()), fake_metal_pool_size(),
                 static_cast<unsigned long long>(g_metal_made.load()),
                 static_cast<unsigned long long>(g_metal_released.load()));
    for (size_t i = 0; i < top.size() && i < 8; ++i)
        std::fprintf(stderr, "[MEM]   made %-24s %llu\n", top[i].second.c_str(),
                     static_cast<unsigned long long>(top[i].first));
    std::fflush(stderr);
}
static void fake_queue_frame(uint64_t h);   // fake_foundation.hpp: frame-scoped autorelease, defined with the pools
// The family a recycled handle may come back in. Kind alone is not enough: the guest reads strings back for their
// contents (car parameters, mesh and layer names), so an address only comes back with the same text it had, and
// descriptors/UIKit objects also need their class (a stale UIView must not answer a dictionary's selectors). Metal bags
// are only ever asked property questions, so their (short) class name is enough. A pointer whose exact family has no
// spare resolves to no object at all, which the shims answer as nil.
static std::string fake_spare_key(int kind, const std::string& s) {
    if (kind == 3) return std::to_string(kind) + "\x1f" + s;
    // Long strings (shader sources) are keyed by their first bytes plus length: two copies of a source are the same
    // family, and the key stays small.
    return std::to_string(kind) + "\x1f" + s.substr(0, 96) + "\x1f" + std::to_string(s.size());
}
static uint64_t fake_make(int kind, const std::string& s) {
    fake_count_make(kind, s);
    if (kind == 3) g_metal_made.fetch_add(1);
    auto* o = new FakeObjcObj{kind, s};
    void* handle = nullptr;
    {
        std::lock_guard<std::mutex> l(g_fake_mu);
        auto sp = g_fake_spare.find(fake_spare_key(kind, s));
        if (sp != g_fake_spare.end() && !sp->second.empty()) {
            handle = sp->second.back();
            sp->second.pop_back();
            --g_fake_spare_total;
            std::memset(handle, 0, fake_handle_size());
        } else {
            handle = calloc(1, fake_handle_size());   // a real, distinct, non-null address to hand to the guest
        }
        g_fake_objc[handle] = o;
        if (fake_mem_log()) {
            auto f = g_fake_freed.find(handle);
            if (f != g_fake_freed.end()) {
                std::fprintf(stderr, "[REUSE] addr %p was freed as kind=%d \"%s\", now kind=%d \"%s\"\n", handle,
                             f->second.first, f->second.second.substr(0, 48).c_str(), kind, s.substr(0, 48).c_str());
                g_fake_freed.erase(f);
            }
        }
    }
    if (kind == 5 && s.compare(0, 3, "MTL") == 0) {
        // A Metal descriptor class allocates an object nobody owns for long: the renderer makes a render pass descriptor
        // every frame and never releases it, so as an immortal generic object it pinned every buffer it held for the
        // whole run (22,506 descriptors and 82,985 Metal bags behind them). Keep its messages exactly as they were, but
        // give it the frame lifetime every other Metal object has.
        o->counted = true;
        fake_queue_frame(reinterpret_cast<uint64_t>(handle));
    } else if (t_msg_depth) {
        t_created.push_back(reinterpret_cast<uint64_t>(handle));
    } else if (kind == 2) {
        // A string built outside any message (a C helper, a host callback) is owned by nobody: give it the frame
        // lifetime an autoreleased string would get rather than keeping it forever.
        o->counted = true;
        fake_queue_frame(reinterpret_cast<uint64_t>(handle));
    }
    if (fake_mem_log()) o->born = fake_intern_born(t_answer_sel);
    return reinterpret_cast<uint64_t>(handle);
}
// One kind-7 class object per foreign class name, shared by NSClassFromString, objc_getClass and the bound
// _OBJC_CLASS_$_ imports, so class identity comparisons (isKindOfClass:, ==) work.
static uint64_t fake_class_named(const std::string& name) {
    static std::mutex mu;
    static std::unordered_map<std::string, uint64_t> classes;
    std::lock_guard<std::mutex> l(mu);
    auto it = classes.find(name);
    if (it == classes.end()) it = classes.emplace(name, fake_make(7, name)).first;
    return it->second;
}
// Reads an NSString argument: one of our fake strings, or a compile-time @"..." literal (__NSConstantString:
// isa, flags, char* data, length) living in the loaded guest image.
static bool objc_string_value(uint64_t p, std::string& out) {
    if (!p) return false;
    if (FakeObjcObj* f = fake_lookup(p)) {
        if (f->kind != 2) return false;
        out = f->s;
        return true;
    }
    uint64_t base = reinterpret_cast<uint64_t>(g_loaded_image_base);
    uint64_t end = base + g_loaded_image_size;
    if (p < base || p + 32 > end) return false;
    const bool utf16 = (*reinterpret_cast<uint32_t*>(p + 8) & 0x10) != 0;   // __kCFIsUnicode: a literal with non-ASCII text
    uint64_t data = *reinterpret_cast<uint64_t*>(p + 16);
    uint64_t len = *reinterpret_cast<uint64_t*>(p + 24);   // bytes, or UTF-16 code units
    if (data < base || data >= end || len > 4096 || data + len * (utf16 ? 2 : 1) > end) return false;
    if (!utf16) {
        out.assign(reinterpret_cast<const char*>(data), static_cast<size_t>(len));
        return true;
    }
    out.clear();
    auto unit = [&](uint64_t i) { uint16_t u; std::memcpy(&u, reinterpret_cast<const void*>(data + i * 2), 2); return u; };
    for (uint64_t i = 0; i < len; ++i) {
        uint32_t c = unit(i);
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < len && unit(i + 1) >= 0xDC00 && unit(i + 1) < 0xE000) {
            c = 0x10000 + ((c - 0xD800) << 10) + (unit(i + 1) - 0xDC00);
            ++i;
        }
        if (c < 0x80) out += static_cast<char>(c);
        else if (c < 0x800) { out += static_cast<char>(0xC0 | (c >> 6)); out += static_cast<char>(0x80 | (c & 0x3F)); }
        else if (c < 0x10000) { out += static_cast<char>(0xE0 | (c >> 12)); out += static_cast<char>(0x80 | ((c >> 6) & 0x3F)); out += static_cast<char>(0x80 | (c & 0x3F)); }
        else { out += static_cast<char>(0xF0 | (c >> 18)); out += static_cast<char>(0x80 | ((c >> 12) & 0x3F)); out += static_cast<char>(0x80 | ((c >> 6) & 0x3F)); out += static_cast<char>(0x80 | (c & 0x3F)); }
    }
    return true;
}
// kind 3 = generic fake Metal object (device, queue, buffer, texture, library, ...): capability queries say yes,
// factory selectors (new*/make*) return another fake, everything else is nil/0.
static uint64_t fake_metal_object() { return fake_make(3, "mtl"); }
static FakeObjcObj* fake_metal_bag(uint64_t* handle_out = nullptr) {
    uint64_t h = fake_make(3, "mtl");
    if (handle_out) *handle_out = h;
    return fake_lookup(h);
}

// ---- lifetime of Metal objects ----
// Retain/release/autorelease follow Cocoa rules for kind-3 objects and for strings returned +0; other fakes are immortal. A property holds a
// reference to its value when the key is public or one of the internal owning keys below.
static void mtl_gles_destroy(FakeObjcObj* o);   // mtl_gles.hpp: frees the GL object behind props["#gl"]
static bool owning_key(const std::string& k) {
    if (k.empty() || (k.size() > 2 && k.compare(k.size() - 2, 2, "#d") == 0)) return false;
    if (k[0] != '#') return true;
    return k.compare(0, 4, "#obj") == 0 || k == "#viewOf" || k == "#library" || k == "#options";
}
static FakeObjcObj* fake_counted(uint64_t h) {
    FakeObjcObj* o = h ? fake_lookup(h) : nullptr;
    return o && (o->kind == 3 || o->counted) ? o : nullptr;
}
// Every fake keeps a count, so references taken before an object becomes counted (native stores while the message
// that creates it is still running) are not lost; only counted objects and Metal objects die at zero.
static void fake_retain(uint64_t h) {
    FakeObjcObj* o = h ? fake_lookup(h) : nullptr;
    if (!o) return;
    // A zombie the guest retains again is genuinely owned: it leaves the grave list and lives on normal counting.
    if (o->refs.fetch_add(1) == 0) o->dead = false;
}
// LOADER_FAKE_LIFE / the zombie grace: the guest sends messages to objects whose count already reached zero (measured:
// a render pass's attachment bags for a few frames after its descriptor is gone). The registry keeps answering them and
// the grace period decides when nothing can be using them any more.
static void fake_touch(uint64_t h) {
    if (!h) return;
    std::lock_guard<std::mutex> l(g_fake_mu);
    auto it = g_fake_objc.find(reinterpret_cast<void*>(h));
    if (it != g_fake_objc.end() && it->second->dead)
        it->second->last_touch.store(g_present_count.load(std::memory_order_relaxed), std::memory_order_relaxed);
}
struct Grave { FakeObjcObj* obj; void* handle; uint64_t frame; };
// LOADER_FAKE_LIFE: remember dead Metal objects so later messages to them are reported (shim_objc_msgSend).
static bool fake_life_debug() { static const bool on = getenv("LOADER_FAKE_LIFE") != nullptr; return on; }
static std::unordered_map<uint64_t, std::string> g_fake_born, g_fake_dead;
static std::mutex g_grave_mu;
static std::vector<Grave> g_graves;
static std::atomic<uint64_t> g_guest_msgs{0};      // every guest -> host message dispatch (activity meter)
static std::mutex g_sel_mu;                       // LOADER_SELECTOR_COUNTS
static std::unordered_map<std::string, uint64_t> g_sel_counts;
static std::atomic<int> g_drawable_count{3};       // CAMetalLayer pool size (fake_uikit.hpp); LOADER_PRESENT_CTL can change it
// LOADER_FAKE_NO_FREE: nothing is ever released or reaped, the lifetime behaviour of the build before the frame pools.
// A guest crash that disappears with this set is a lifetime bug in the fake layer (a handle freed while the guest still
// uses it), which is how the level-entry Signal 11 was narrowed down.
static bool fake_no_free() { static const bool on = getenv("LOADER_FAKE_NO_FREE") != nullptr; return on; }
// LOADER_FAKE_ORPHAN_FREE=1: also give the extra objects a factory message makes (not the one it returns) the frame's
// lifetime. Off by default: a bag an attachment container owns can be pooled here and released again when the container
// dies, and the double release cost a render pass its texture (Scudo double-free, then a crash in the engine).
static bool fake_orphan_free() { static const bool on = getenv("LOADER_FAKE_ORPHAN_FREE") != nullptr; return on; }
static void fake_release(uint64_t h) {
    if (fake_no_free()) return;
    FakeObjcObj* o = h ? fake_lookup(h) : nullptr;
    if (o && o->kind == 3) g_metal_released.fetch_add(1);
    if (!o || o->dead || o->refs.fetch_sub(1) != 1 || (o->kind != 3 && !o->counted)) return;
    // Count reached zero: the object is no longer owned, but it is not freed yet. Freeing here made the guest send
    // messages to released handles (it keeps raw pointers to Metal bags without retaining them), which cost a render
    // pass its texture and crashed the engine a few minutes in. It becomes a zombie: the registry keeps answering it,
    // and fake_reap_graves destroys it once the guest has not used it for kZombieGrace frames.
    o->dead = true;
    o->last_touch.store(g_present_count.load(std::memory_order_relaxed), std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> l(g_grave_mu);
        if (!o->buried) {   // revived and released again: one grave per object, or the reaper frees it twice
            o->buried = true;
            g_graves.push_back({o, reinterpret_cast<void*>(h), g_present_count.load()});
        }
        if (fake_life_debug()) g_fake_dead[h] = (g_fake_born.count(h) ? g_fake_born[h] : std::string("?")) + " \"" + o->s.substr(0, 60) + "\"";
    }
}
// Presented frames an unowned object keeps answering after its last use. Long enough for a render pass to finish with
// the attachment bags its descriptor built (a few frames), short enough that the registry stays bounded (~1,200 bags a
// second in, a few thousand alive out) whatever the guest forgets to release.
static uint64_t fake_zombie_grace() {
    static const uint64_t n = getenv("LOADER_FAKE_GRACE") ? strtoull(getenv("LOADER_FAKE_GRACE"), nullptr, 10) : 180;
    return n;
}
// Called once per presented frame by the renderer (a thread with a GL context).
static void fake_reap_graves() {
    std::vector<Grave> due;
    {
        std::lock_guard<std::mutex> l(g_grave_mu);
        const uint64_t now = g_present_count.load();
        const uint64_t grace = fake_zombie_grace();
        for (size_t i = 0; i < g_graves.size();) {
            FakeObjcObj* o = g_graves[i].obj;
            if (!o->dead) {   // retained again by the guest: it is owned, so it lives on normal counting
                o->buried = false;
                g_graves[i] = g_graves.back(); g_graves.pop_back(); continue;
            }
            const uint64_t touched = o->last_touch.load(std::memory_order_relaxed);
            if (now >= g_graves[i].frame + 3 && now > touched + grace) {
                due.push_back(g_graves[i]); g_graves[i] = g_graves.back(); g_graves.pop_back();
            } else ++i;
        }
    }
    for (Grave& g : due) {
        // Whatever this object owned is now unowned as well; fake_release turns each child into its own zombie.
        std::vector<uint64_t> children;
        for (auto& kv : g.obj->props)
            if (owning_key(kv.first)) children.push_back(kv.second);
        if (g.obj->kind != 3) {
            children.insert(children.end(), g.obj->items.begin(), g.obj->items.end());
            children.insert(children.end(), g.obj->values.begin(), g.obj->values.end());
        }
        {
            std::lock_guard<std::mutex> l(g_fake_mu);
            g_fake_objc.erase(g.handle);
            if (fake_mem_log()) {
                // A non-Metal fake dying is rare and always worth naming; Metal bags churn every frame, so only their
                // addresses are remembered (the [REUSE] line prints the class that lost the address).
                if (g.obj->kind != 3)
                    std::fprintf(stderr, "[REAP] kind=%d \"%s\" born=%s\n", g.obj->kind, g.obj->s.substr(0, 48).c_str(),
                                 g.obj->born && *g.obj->born ? g.obj->born : "-");
                if (g_fake_freed.size() > 20000) g_fake_freed.clear();
                g_fake_freed[g.handle] = {g.obj->kind, g.obj->s};
            }
            if (!fake_life_debug()) {
                if (g_fake_spare_total < kFakeSpareMax) {
                    g_fake_spare[fake_spare_key(g.obj->kind, g.obj->s)].push_back(g.handle);
                    ++g_fake_spare_total;
                } else {
                    free(g.handle);   // the family's spare list is full: this address really goes away
                }
            }   // fake_life_debug keeps dead addresses allocated, so a reused one is never mistaken for a live object
        }
        mtl_gles_destroy(g.obj);
        if (g.obj->mem && !g.obj->borrowed_mem) free(g.obj->mem);
        delete g.obj;
        for (uint64_t c : children) fake_release(c);
    }
}
// Values copied wholesale from another bag (descriptor -> object) get their own references.
static void fake_retain_owned_props(FakeObjcObj* o) {
    for (auto& kv : o->props)
        if (owning_key(kv.first)) fake_retain(kv.second);
}
// Stores an object-valued property, holding a reference to the new value and dropping the old one.
static void fake_set_prop(FakeObjcObj* o, const std::string& key, uint64_t value) {
    auto it = o->props.find(key);
    const uint64_t old = it != o->props.end() ? it->second : 0;
    if (it != o->props.end() && old == value) return;   // 0 must still be stored: Metal defaults are often non-zero
    bool own = owning_key(key);
    if (own) fake_retain(value);
    o->props[key] = value;
    if (own && old) fake_release(old);
}

// Autorelease pools, per thread. A pool token is the stack height at push (+1 so it is never 0).
static thread_local std::vector<uint64_t> t_autorelease;
// Metal stand-ins (kind 3) are autoreleased on whatever thread the renderer runs on, and only the loop's own thread pops
// a pool: queueing them per thread left every command buffer, drawable and encoder this engine makes alive until the
// process died (measured: ~1,250 objects a second, the whole process out of memory in minutes). They are pooled by the
// presented frame instead, which is the lifetime the engine gives them anyway, and works from any thread.
static std::mutex g_metal_pool_mu;
static std::vector<std::pair<uint64_t, uint64_t>> g_metal_pool;   // (object, g_present_count when autoreleased)
// Thread that runs the UIKit loop. Pools of other threads are never popped by it, so their autoreleased objects are put
// on the frame pool above instead (that also covers Metal stand-ins, whose life the engine scopes to the frame anyway).
static std::atomic<int> g_loop_tid{0};
static void fake_autorelease(uint64_t h) {
    FakeObjcObj* o = h ? fake_lookup(h) : nullptr;
    if (!o) return;
    const bool loop_thread = g_loop_tid.load() == gettid();
    if (o->kind == 3 || !loop_thread) {
        std::lock_guard<std::mutex> l(g_metal_pool_mu);
        g_metal_pool.push_back({h, g_present_count.load()});
        return;
    }
    if (o->counted) t_autorelease.push_back(h);
}
// Drained once per frame by the run loop: stand-ins autoreleased during the frame just finished are dropped now. Their
// memory is still released a few presented frames later (fake_release) so a thread that was using one mid-frame is safe.
static void fake_queue_frame(uint64_t h) {
    std::lock_guard<std::mutex> l(g_metal_pool_mu);
    g_metal_pool.push_back({h, g_present_count.load()});
}
static size_t fake_metal_pool_size() {
    std::lock_guard<std::mutex> l(g_metal_pool_mu);
    return g_metal_pool.size();
}
static void fake_set_loop_thread() { g_loop_tid.store(gettid()); }
static void fake_drain_metal_pool() {
    std::vector<uint64_t> due;
    {
        std::lock_guard<std::mutex> l(g_metal_pool_mu);
        const uint64_t now = g_present_count.load();
        for (size_t i = 0; i < g_metal_pool.size();) {
            if (now > g_metal_pool[i].second) {
                due.push_back(g_metal_pool[i].first);
                g_metal_pool[i] = g_metal_pool.back();
                g_metal_pool.pop_back();
            } else {
                ++i;
            }
        }
    }
    for (uint64_t h : due) fake_release(h);
}
static uint64_t fake_pool_push() { return t_autorelease.size() + 1; }
static void fake_pool_pop(uint64_t token) {
    size_t keep = token ? static_cast<size_t>(token - 1) : 0;
    while (t_autorelease.size() > keep) {
        uint64_t h = t_autorelease.back();
        t_autorelease.pop_back();
        fake_release(h);
    }
}
// Cocoa method families that return +1 (owned) results; everything else returns +0 (autoreleased).
static bool returns_retained(const std::string& sel) {
    for (const char* fam : {"alloc", "new", "copy", "mutableCopy", "init"}) {
        size_t n = std::strlen(fam);
        if (sel.compare(0, n, fam) == 0 && (sel.size() == n || !std::islower(static_cast<unsigned char>(sel[n])))) return true;
    }
    return false;
}
// A Metal object or string made while answering a +0 selector is owned by the current autorelease pool, unless a
// parent holds it. Strings returned +1 stay immortal: the native stores below did not always retain them.
// +0 class factories of NSArray/NSDictionary/NSSet/NSNumber; their results are never cached by this loader.
static bool collection_factory(const std::string& sel) {
    if (sel == "set") return true;
    for (const char* p : {"array", "dictionary", "setWith", "numberWith"}) {
        size_t n = std::strlen(p);
        if (sel.compare(0, n, p) == 0 && (sel.size() == n || sel[n] == ':' || std::isupper(static_cast<unsigned char>(sel[n])))) return true;
    }
    return false;
}
static void fake_autorelease_fresh(uint64_t ret, size_t mark, const std::string& sel) {
    // Fresh strings made while answering this message are pooled even when the message returns something else (a cached
    // copy, or an object built earlier): those were never released, and the renderer names a mesh every frame.
    if (!returns_retained(sel)) {
        for (size_t i = mark; i < t_created.size(); ++i) {
            FakeObjcObj* c = fake_lookup(t_created[i]);
            if (!c || c->kind != 2 || c->parent_owned || c->counted) continue;
            c->counted = true;
            fake_autorelease(t_created[i]);
        }
    }
    // A factory message can build more than the object it returns (a second Metal bag behind the answer, a descriptor
    // copy). Nothing owns those: the message's autorelease pool would, so give them the frame's lifetime. Left in
    // t_created they were simply forgotten, and the title screen grew by ~21 Metal bags a frame (~0.23 MB/s) until the
    // process ran out of memory. Objects another object holds (refs > 1) or that a descriptor owns stay untouched.
    if (fake_orphan_free()) {
        for (size_t i = mark; i < t_created.size(); ++i) {
            const uint64_t h = t_created[i];
            if (h == ret) continue;
            FakeObjcObj* c = fake_lookup(h);
            if (!c || c->kind != 3 || c->parent_owned || c->frame_pooled || c->refs.load() != 1) continue;
            c->frame_pooled = true;
            fake_autorelease(h);
        }
    }
    if (!ret || t_created.size() == mark) return;
    if (std::find(t_created.begin() + mark, t_created.end(), ret) == t_created.end()) return;
    FakeObjcObj* o = fake_lookup(ret);
    if (!o) return;
    if (fake_life_debug()) { std::lock_guard<std::mutex> l(g_grave_mu); g_fake_born[ret] = sel; }
    if ((o->kind == 2 || (o->kind == 8 && collection_factory(sel))) && !o->parent_owned && !returns_retained(sel)) o->counted = true;
    if (!o->counted && o->kind != 3) return;
    if (!o->parent_owned && !returns_retained(sel) && !o->frame_pooled) {
        o->frame_pooled = true;
        fake_autorelease(ret);
    }
}
static std::string lower_first(const std::string& s) {
    std::string r = s;
    if (!r.empty() && r[0] >= 'A' && r[0] <= 'Z') r[0] = static_cast<char>(r[0] + 32);
    return r;
}
static size_t colon_count(const std::string& s) { size_t n = 0; for (char c : s) n += c == ':'; return n; }
static void run_block(uint64_t block, uint64_t arg) {
    if (!block) return;
    void* inv = *reinterpret_cast<void**>(block + 16);   // Block_layout.invoke
    if (inv) reinterpret_cast<void (*)(uint64_t, uint64_t)>(inv)(block, arg);
}
// Metal objects are property bags: set<Name>: stores, <name> reads back, new*/make* create more bags, buffers own real
// memory, descriptors carry their values into the textures made from them, command buffers fire their handlers.
static bool mtl_gles_message(CallFrame& frame, const std::string& sel, FakeObjcObj* self);   // mtl_gles.hpp

static bool fake_metal_message(CallFrame& frame, const std::string& sel) {
    FakeObjcObj* self = fake_lookup(frame.x[0]);
    auto starts = [&](const char* p) { return sel.compare(0, std::strlen(p), p) == 0; };
    const size_t colons = colon_count(sel);
    const bool is_class = self && (self->kind == 7 || self->s.compare(0, 6, "class:") == 0);

    // LOADER_DUMP_MSL=<dir>: write every runtime-compiled Metal Shading Language source to <dir>/<n>.metal
    if (sel == "newLibraryWithSource:options:error:") {
        static const char* dir = getenv("LOADER_DUMP_MSL");
        static std::atomic<int> n{0};
        std::string src;
        if (dir && objc_string_value(frame.x[2], src)) {
            std::string path = std::string(dir) + "/" + std::to_string(n++) + ".metal";
            if (FILE* fp = fopen(path.c_str(), "wb")) { fwrite(src.data(), 1, src.size(), fp); fclose(fp); }
        }
    }
    // LOADER_DRAW_STATS=1: draws per presented frame, every 60 presents
    if (sel.compare(0, 4, "draw") == 0 && sel.find("Primitives") != std::string::npos) {
        static const bool on = getenv("LOADER_DRAW_STATS") != nullptr;
        if (on) ++g_draws_this_frame;
    }

    if (mtl_gles_message(frame, sel, self)) return true;

    // MTLRenderPassDescriptor attachments: guest code indexes colorAttachments[0] and sets its texture plus the
    // load/store actions, and begin_pass() reads them back through child(). Answering nil leaves the pass without the
    // drawable's texture as a render target, so Unity renders offscreen and never presents the drawable.
    if (self && (sel == "colorAttachments" || sel == "depthAttachment" || sel == "stencilAttachment")) {
        auto cached = self->props.find(sel);
        uint64_t arr = cached != self->props.end() ? cached->second : 0;
        if (!arr) {
            FakeObjcObj* a = fake_metal_bag(&arr);
            // The container is made as this descriptor's property, so its creation reference belongs to the descriptor:
            // fake_release hands it back (and releases every bag the container handed out) when the descriptor dies.
            // Retaining it here too left the count one high, which made the descriptor's attachments and everything
            // reachable from them immortal: the title screen leaked ~15 Metal bags a frame that way (~0.15 MB/s).
            a->parent_owned = true;
            // LOADER_FAKE_ATTACH_OWN=1: the creation reference is the descriptor's, so the container (and the attachment
            // bags it hands out) dies with the descriptor. Without it the extra retain makes them immortal: the
            // measured title-screen leak.
            // LOADER_FAKE_ATTACH_KEEP=1 restores the old extra retain (immortal containers) for a bisect.
            if (getenv("LOADER_FAKE_ATTACH_KEEP")) fake_retain(arr);
            self->props[sel] = arr;
        }
        frame.ret_x0 = arr;
        return true;
    }

    // class-style constructors for descriptors
    if (sel == "texture2DDescriptorWithPixelFormat:width:height:mipmapped:" || sel == "textureCubeDescriptorWithPixelFormat:size:mipmapped:" ||
        sel == "textureBufferDescriptorWithPixelFormat:width:usage:") {
        uint64_t h; FakeObjcObj* d = fake_metal_bag(&h);
        d->props["pixelFormat"] = frame.x[2];
        d->props["width"] = frame.x[3];
        // mipmapped:YES means the full chain for that size: 1 + floor(log2(largest side))
        auto full_chain = [](uint64_t side) { uint64_t n = 1; for (; side > 1; side >>= 1) ++n; return n; };
        if (sel[7] == '2') { d->props["height"] = frame.x[4]; d->props["textureType"] = 2; d->props["mipmapLevelCount"] = (frame.x[5] & 0xff) ? full_chain(std::max(frame.x[3], frame.x[4])) : 1; }
        else if (sel[7] == 'C') { d->props["height"] = frame.x[3]; d->props["textureType"] = 5; d->props["mipmapLevelCount"] = (frame.x[4] & 0xff) ? full_chain(frame.x[3]) : 1; }
        d->props["depth"] = 1; d->props["arrayLength"] = 1; d->props["sampleCount"] = 1;
        frame.ret_x0 = h; return true;
    }
    // kind 5 descriptors (MTLRenderPipelineDescriptor, MTLDepthStencilDescriptor, ... created with +new) must store
    // their properties too: without setVertexFunction:/setFragmentFunction: every pipeline is built empty and
    // nothing draws.
    if (self && !is_class && (self->kind == 3 || self->kind == 5)) {
        if (sel == "name") { frame.ret_x0 = fake_make(2, self->s == "device" ? "FakeGPU" : "fake"); return true; }
        if (sel == "description") { frame.ret_x0 = fake_make(2, "FakeMetalObject"); return true; }
        if (sel == "retain") { fake_retain(frame.x[0]); frame.ret_x0 = frame.x[0]; return true; }
        if (sel == "release") { fake_release(frame.x[0]); frame.ret_x0 = 0; return true; }
        if (sel == "autorelease") { fake_autorelease(frame.x[0]); frame.ret_x0 = frame.x[0]; return true; }
        if (sel == "copy" || sel == "copyWithZone:" || sel == "mutableCopy") { fake_retain(frame.x[0]); frame.ret_x0 = frame.x[0]; return true; }   // shared, +1
        if (sel == "self" || sel == "alloc" || sel == "allocWithZone:" || starts("init")) { frame.ret_x0 = frame.x[0]; return true; }
        if (sel == "contents") { frame.ret_x0 = reinterpret_cast<uint64_t>(self->mem); return true; }
        if (sel == "length") { frame.ret_x0 = self->len; return true; }
        // buffers
        if (sel == "newBufferWithLength:options:") {
            uint64_t h; FakeObjcObj* b = fake_metal_bag(&h);
            b->len = frame.x[2]; b->mem = calloc(1, b->len ? b->len : 1); b->props["storageMode"] = (frame.x[3] >> 4) & 0xF;
            frame.ret_x0 = h; return true;
        }
        if (sel == "newBufferWithBytes:length:options:") {
            uint64_t h; FakeObjcObj* b = fake_metal_bag(&h);
            b->len = frame.x[3]; b->mem = calloc(1, b->len ? b->len : 1);
            if (frame.x[2] && b->len) std::memcpy(b->mem, reinterpret_cast<const void*>(frame.x[2]), b->len);
            frame.ret_x0 = h; return true;
        }
        if (sel == "newBufferWithBytesNoCopy:length:options:deallocator:") {
            uint64_t h; FakeObjcObj* b = fake_metal_bag(&h);
            b->len = frame.x[3]; b->mem = reinterpret_cast<void*>(frame.x[2]);
            b->borrowed_mem = true;
            frame.ret_x0 = h; return true;
        }
        // textures made from a descriptor / another texture inherit its values
        if (starts("newTextureWithDescriptor:") || starts("newTextureViewWithPixelFormat:")) {
            uint64_t h; FakeObjcObj* t = fake_metal_bag(&h);
            FakeObjcObj* src = starts("newTextureViewWithPixelFormat:") ? self : fake_lookup(frame.x[2]);
            if (src) { t->props = src->props; fake_retain_owned_props(t); }
            if (starts("newTextureViewWithPixelFormat:")) t->props["pixelFormat"] = frame.x[2];
            frame.ret_x0 = h; return true;
        }
        // command buffers
        if (sel == "addCompletedHandler:" || sel == "addScheduledHandler:") { self->handlers.push_back(reinterpret_cast<uint64_t>(heap_block_copy(reinterpret_cast<void*>(frame.x[2])))); return true; }
        if (sel == "commit" || sel == "waitUntilCompleted" || sel == "waitUntilScheduled") {
            if (sel == "commit") {
                std::vector<uint64_t> hs;
                hs.swap(self->handlers);
                for (uint64_t blk : hs) run_block(blk, frame.x[0]);
            }
            return true;
        }
        if (sel == "status") { frame.ret_x0 = 4; return true; }                        // MTLCommandBufferStatusCompleted
        if (sel == "error") { frame.ret_x0 = 0; return true; }
        if (sel == "objectAtIndexedSubscript:") {
            std::string key = "#obj" + std::to_string(frame.x[2]);
            auto it = self->props.find(key);
            if (it == self->props.end() || !it->second) {   // descriptor arrays never hand out nil, even after a nil store
                uint64_t h;
                fake_metal_bag(&h)->parent_owned = true;
                it = self->props.insert_or_assign(key, h).first;
            }
            frame.ret_x0 = it->second; return true;
        }
        if (sel == "setObject:atIndexedSubscript:") { fake_set_prop(self, "#obj" + std::to_string(frame.x[3]), frame.x[2]); return true; }
        // property bag: setFoo: / foo
        if (starts("set") && colons == 1) {
            std::string key = lower_first(sel.substr(3, sel.size() - 4));
            fake_set_prop(self, key, frame.x[2]);
            uint64_t bits; std::memcpy(&bits, &g_objc_in_d[0], 8);
            self->props[key + "#d"] = bits;
            return true;
        }
        if (colons == 0) {
            auto it = self->props.find(sel);
            if (it != self->props.end()) {
                frame.ret_x0 = it->second;
                auto dt = self->props.find(sel + "#d");
                if (dt != self->props.end()) { double d; std::memcpy(&d, &dt->second, 8); objc_ret_double(d); }
                return true;
            }
            // object-valued properties are created on first read
            static const char* const objprops[] = {"Descriptor", "Attachments", "Attachment", "Layouts", "Attributes", "Descriptors",
                                                   "Buffers", "Layout", "Options", "attributes", "layouts"};
            for (const char* suf : objprops) {
                size_t n = std::strlen(suf);
                if (sel.size() >= n && sel.compare(sel.size() - n, n, suf) == 0) {
                    uint64_t h;
                    fake_metal_bag(&h)->parent_owned = true;
                    self->props[sel] = h; frame.ret_x0 = h; return true;
                }
            }
        }
    }
    if (starts("supports") || sel == "isDepth24Stencil8PixelFormatSupported" || sel == "areProgrammableSamplePositionsSupported") {
        frame.ret_x0 = 1; return true;
    }
    // descriptor classes: +new, +alloc, +xxxDescriptor, +renderPassDescriptor ...
    if (is_class || (self == nullptr)) {
        if (sel == "new" || sel == "alloc" || sel == "allocWithZone:" || sel.find("Descriptor") != std::string::npos ||
            sel == "defaultCompileOptions" || sel == "renderPassDescriptor") {
            // LOADER_MEM_LOG: a message to nil must answer nil; when one does not, the object it invents is owned by a
            // receiver that never existed, so nobody can ever release it. Name the caller so the leak is attributable.
            if (!self && fake_mem_log()) {
                static std::mutex nil_mu;
                static int nil_new = 0;
                std::lock_guard<std::mutex> l(nil_mu);
                if (nil_new < 8) {
                    ++nil_new;
                    std::fprintf(stderr, "[MEM] %s sent to a nil receiver lr=%#lx\n", sel.c_str(),
                                 static_cast<unsigned long>(frame.lr - reinterpret_cast<uint64_t>(g_loaded_image_base)));
                    std::fflush(stderr);
                }
            }
            uint64_t h; fake_metal_bag(&h); frame.ret_x0 = h; return true;
        }
    }
    if (starts("new") || starts("make") || starts("heap") || sel == "device" || sel == "commandBuffer" ||
        sel == "commandBufferWithDescriptor:" ||   // iOS 14+: a nil command buffer means Unity never encodes a frame
        sel == "commandBufferWithUnretainedReferences" || sel == "blitCommandEncoder" ||
        starts("renderCommandEncoderWith") || sel == "computeCommandEncoder" || sel == "parallelRenderCommandEncoderWithDescriptor:" ||
        sel == "commandQueue" || sel == "nextDrawable" || sel == "texture" || sel == "drawable") {
        uint64_t h; fake_metal_bag(&h);
        if (self) { FakeObjcObj* n = fake_lookup(h); n->props["#parent"] = frame.x[0]; }
        frame.ret_x0 = h; return true;
    }
    if (sel == "maxBufferLength" || sel == "recommendedMaxWorkingSetSize" || sel == "maxTextureSize") { frame.ret_x0 = 0x40000000ull; return true; }
    if (sel == "registryID") { frame.ret_x0 = 1; return true; }
    return false;
}

static bool fake_uikit_message(CallFrame& frame, const std::string& sel);   // fake_uikit.hpp

static bool fake_foundation(CallFrame& frame, const std::string& sel) {
    struct SelScope {
        const char* prev;
        explicit SelScope(const std::string& s) : prev(t_answer_sel) { t_answer_sel = s.c_str(); }
        ~SelScope() { t_answer_sel = prev; }
    } sel_scope(sel);
    if (sel == "retain" || sel == "release" || sel == "autorelease" || sel == "copy" || sel == "copyWithZone:" || sel == "mutableCopy") {
        FakeObjcObj* c = fake_counted(frame.x[0]);
        if (c && c->kind != 3) {
            if (sel == "release") { fake_release(frame.x[0]); frame.ret_x0 = 0; return true; }
            if (sel == "autorelease") fake_autorelease(frame.x[0]);
            else fake_retain(frame.x[0]);
            frame.ret_x0 = frame.x[0];
            return true;
        }
    }
    // Metal stand-ins must report the protocols a real Metal object adopts: Unity asks conformsToProtocol: on every
    // resource it binds, and a NO answer sends it down a fallback path for an object that really is a texture.
    if (sel == "conformsToProtocol:") {
        FakeObjcObj* who = fake_lookup(frame.x[0]);
        const char* pn = frame.x[2] ? *reinterpret_cast<const char**>(frame.x[2] + 8) : nullptr;
        const std::string proto = pn ? pn : "?";
        const bool yes = proto.rfind("MTL", 0) == 0 || proto == "NSObject" || proto == "NSCopying";
        static std::mutex mu;
        static std::unordered_set<std::string> seen;
        bool first;
        {
            std::lock_guard<std::mutex> l(mu);
            first = seen.insert((who ? who->s : std::string("?")) + " -> " + proto).second;
        }
        if (first)
            fprintf(stderr, "[OBJC] conformsToProtocol: %s / %s -> %d\n", who ? who->s.c_str() : "?", proto.c_str(),
                    yes ? 1 : 0);
        frame.ret_x0 = yes ? 1 : 0;
        return true;
    }
    if (fake_uikit_message(frame, sel)) return true;
    FakeObjcObj* self = fake_lookup(frame.x[0]);
    // --- foreign class objects (kind 7: _OBJC_CLASS_$_UIDevice, ...) ---
    if (self && self->kind == 7) {
        const std::string& cls = self->s;
        if (cls.compare(0, 3, "MTL") == 0 && fake_metal_message(frame, sel)) return true;
        if (sel == "stringWithFormat:") {   // variadic: keep the (unformatted) format string, enough for labels/logging
            std::string f;
            frame.ret_x0 = objc_string_value(frame.x[2], f) ? fake_make(2, f) : fake_make(2, "");
            return true;
        }
        if (sel == "alloc" || sel == "allocWithZone:" || sel == "new") { frame.ret_x0 = fake_make(5, cls); return true; }
        if (sel == "class" || sel == "self" || sel == "retain") { frame.ret_x0 = frame.x[0]; return true; }
        if (sel == "instancesRespondToSelector:" || sel == "respondsToSelector:") {
            std::string q;
            const char* qs = reinterpret_cast<const char*>(frame.x[2]);
            if (qs) q = qs;
            // Only claim the selectors this loader actually emulates.
            static const char* const yes[] = {"systemVersion", "currentDevice", "mainScreen", "sharedApplication", "processInfo",
                                              "nativeScale", "maximumFramesPerSecond", "nativeBounds", nullptr};
            bool ok = false;
            for (const char* const* y = yes; *y; ++y) if (q == *y) ok = true;
            frame.ret_x0 = ok;
            return true;
        }
        if (sel == "isSubclassOfClass:" || sel == "isKindOfClass:") { frame.ret_x0 = 0; return true; }
        if (sel == "name" || sel == "description") { frame.ret_x0 = fake_make(2, cls); return true; }
        // fall through: class-level singletons such as +currentDevice are handled below
    }
    // --- UIKit / Foundation singletons (kind 6, name in s) ---
    if (sel == "currentDevice" || sel == "mainScreen" || sel == "sharedApplication" || sel == "processInfo" ||
        sel == "currentLocale" || sel == "preferredLanguages") {
        static std::unordered_map<std::string, uint64_t> singles;
        const char* nm = sel == "currentDevice" ? "UIDevice" : sel == "mainScreen" ? "UIScreen" :
                         sel == "sharedApplication" ? "UIApplication" : sel == "processInfo" ? "NSProcessInfo" : "NSLocale";
        auto it = singles.find(nm);
        if (it == singles.end()) it = singles.emplace(nm, fake_make(6, nm)).first;
        frame.ret_x0 = it->second;
        return true;
    }
    if (self && self->kind == 6) {
        const std::string& cls = self->s;
        if (cls == "UIDevice") {
            if (sel == "systemVersion") { frame.ret_x0 = fake_make(2, "16.0"); return true; }
            if (sel == "systemName") { frame.ret_x0 = fake_make(2, "iOS"); return true; }
            if (sel == "model" || sel == "localizedModel") { frame.ret_x0 = fake_make(2, "iPhone"); return true; }
            if (sel == "name") { frame.ret_x0 = fake_make(2, "iPhone"); return true; }
            if (sel == "identifierForVendor") { frame.ret_x0 = fake_make(5, "uuid"); return true; }
            if (sel == "userInterfaceIdiom") { frame.ret_x0 = 0; return true; }       // UIUserInterfaceIdiomPhone
            if (sel == "orientation") { frame.ret_x0 = 1; return true; }              // portrait
            if (sel == "isMultitaskingSupported") { frame.ret_x0 = 1; return true; }
            if (sel == "batteryLevel") { objc_ret_float(1.0f); return true; }
            if (sel == "batteryState") { frame.ret_x0 = 2; return true; }
        } else if (cls == "UIScreen") {
            if (sel == "bounds" || sel == "applicationFrame") { objc_ret_rect(0, 0, screen::kWidth, screen::g_height); return true; }
            if (sel == "nativeBounds") { objc_ret_rect(0, 0, screen::kWidth * screen::kScale, screen::g_height * screen::kScale); return true; }
            if (sel == "scale" || sel == "nativeScale") { objc_ret_double(screen::kScale); return true; }
            if (sel == "maximumFramesPerSecond") { frame.ret_x0 = 60; return true; }
            if (sel == "brightness") { objc_ret_double(0.5); return true; }
        } else if (cls == "UIApplication") {
            if (sel == "applicationState") { frame.ret_x0 = 0; return true; }           // active
            if (sel == "statusBarOrientation") { frame.ret_x0 = 1; return true; }
            if (sel == "isIdleTimerDisabled") { frame.ret_x0 = 0; return true; }
        } else if (cls == "NSProcessInfo") {
            if (sel == "physicalMemory") { frame.ret_x0 = 6ull << 30; return true; }
            if (sel == "processorCount" || sel == "activeProcessorCount") {
                const char* n = getenv("LOADER_CPU_COUNT");   // see loader_cpu_count(): race-diagnosis override
                long v = n ? strtol(n, nullptr, 10) : 0;
                frame.ret_x0 = v > 0 ? static_cast<uint64_t>(v) : 8;
                return true;
            }
            if (sel == "isLowPowerModeEnabled") { frame.ret_x0 = 0; return true; }
            // Same monotonic clock as CACurrentMediaTime and the display-link timestamps: iOS answers seconds since
            // boot here, and a constant (this used to be 1000.0) puts every uptime-based animation and the media clock
            // on different bases.
            if (sel == "systemUptime") { objc_ret_double(app::now_s()); return true; }
            if (sel == "processName") { frame.ret_x0 = fake_make(2, "UnityFramework"); return true; }
        }
        bool keep = sel == "retain" || sel == "autorelease" || sel == "self";
        if (!keep) fake_log_missing(cls, sel);
        frame.ret_x0 = keep ? frame.x[0] : 0;
        return true;
    }
    if (self && self->kind == 5) {      // generic foreign object (NSMutableArray, UIView, ...): inert, answers nil/0
        // Metal descriptors are not inert: their properties (pipeline state, depth/stencil, and the render pass
        // attachments that carry the drawable's texture) are read back by begin_pass(). Answering nil made Unity
        // render offscreen and never present the drawable.
        if (self->s.compare(0, 3, "MTL") == 0 && fake_metal_message(frame, sel)) return true;
        bool keep = sel.compare(0, 4, "init") == 0 || sel == "retain" || sel == "autorelease" || sel == "self" || sel == "copy" ||
                    sel == "mutableCopy" || sel == "alloc";
        if (!keep) fake_log_missing(self->s, sel);
        frame.ret_x0 = keep ? frame.x[0] : 0;
        return true;
    }
    if (self && self->kind == 3) {
        if (fake_metal_message(frame, sel)) return true;
        frame.ret_x0 = 0;
        return true;
    }
    if (sel == "bundleWithPath:" || sel == "bundleForClass:" || sel == "bundleWithIdentifier:") {
        std::string path;
        if (objc_string_value(frame.x[2], path) && path.find("/System/Library/") != std::string::npos) {
            fprintf(stderr, "[OBJC] framework bundle %s -> fake, load succeeds\n", path.c_str());
            frame.ret_x0 = fake_make(4, path);   // kind 4 = Apple framework bundle: load succeeds
            return true;
        }
    }
    if (self && self->kind == 4) {
        if (sel == "load") { frame.ret_x0 = 1; return true; }
        if (sel == "isLoaded") { frame.ret_x0 = 1; return true; }
        if (sel == "unload") { frame.ret_x0 = 0; return true; }
        frame.ret_x0 = 0;
        return true;
    }
    if (sel == "mainBundle") {
        static uint64_t bundle = fake_make(1, game_dir());
        frame.ret_x0 = bundle;
        return true;
    }
    if (sel == "stringWithUTF8String:" || sel == "stringWithCString:encoding:") {
        const char* c = reinterpret_cast<const char*>(frame.x[2]);
        frame.ret_x0 = c ? fake_make(2, c) : 0;
        return true;
    }
    if (self && self->kind == 1) {
        if (sel == "bundlePath" || sel == "resourcePath" || sel == "executablePath" || sel == "privateFrameworksPath") {
            frame.ret_x0 = fake_make(2, self->s);
            return true;
        }
        if (sel == "bundleIdentifier") { frame.ret_x0 = fake_make(2, "com.fake.game"); return true; }
    }
    if (self && self->kind == 2) {
        if (sel == "UTF8String" || sel == "cString" || sel == "fileSystemRepresentation" || sel == "lossyCString") {
            frame.ret_x0 = reinterpret_cast<uint64_t>(self->s.c_str());
            return true;
        }
        if (sel == "length") { frame.ret_x0 = self->s.size(); return true; }
        if (sel == "stringByAppendingPathComponent:") {
            std::string a;
            frame.ret_x0 = objc_string_value(frame.x[2], a) ? fake_make(2, self->s + "/" + a) : 0;
            return true;
        }
        if (sel == "isEqualToString:") {
            std::string a;
            frame.ret_x0 = objc_string_value(frame.x[2], a) && a == self->s;
            return true;
        }
        if (sel == "description" || sel == "copy" || sel == "retain" || sel == "autorelease") { frame.ret_x0 = frame.x[0]; return true; }
    }
    return false;
}

extern "C" void* native_mtl_create_system_default_device() {
    static uint64_t dev = [] {
        uint64_t h = fake_make(3, "device");
        fake_lookup(h)->refs = 1 << 30;
        return h;
    }();
    return reinterpret_cast<void*>(dev);
}

// LOADER_FAKE_LIFE: report a message whose receiver or first arguments are dead fakes.
static void fake_life_check(const CallFrame& frame, const std::string& sel) {
    if (!fake_life_debug()) return;
    std::lock_guard<std::mutex> l(g_grave_mu);
    for (int a = 0; a < 4; ++a) {
        auto it = g_fake_dead.find(frame.x[a == 0 ? 0 : a + 1]);
        if (it != g_fake_dead.end())
            printf("[DEAD] %s arg%d is dead (born %s) lr=%#llx\n", sel.c_str(), a, it->second.c_str(),
                   static_cast<unsigned long long>(frame.lr - reinterpret_cast<uint64_t>(g_loaded_image_base)));
    }
}

// ARC and MRC entry points (objc_retain, objc_storeStrong, objc_setProperty, ...), bound by register_objc_runtime_natives.
extern "C" {
uint64_t native_objc_retain(uint64_t x) { fake_retain(x); return x; }
void native_objc_release(uint64_t x) { fake_release(x); }
uint64_t native_objc_autorelease(uint64_t x) { fake_autorelease(x); return x; }
uint64_t native_objc_retain_autorelease(uint64_t x) { fake_retain(x); fake_autorelease(x); return x; }
uint64_t native_objc_pool_push() { return fake_pool_push(); }
void native_objc_pool_pop(uint64_t token) { fake_pool_pop(token); }
void native_objc_store_strong(uint64_t* addr, uint64_t v) {
    if (!addr || *addr == v) return;
    uint64_t old = *addr;
    fake_retain(v);
    *addr = v;
    fake_release(old);
}
uint64_t native_objc_load_weak_retained(uint64_t* addr) { return native_objc_retain(addr ? *addr : 0); }
uint64_t native_objc_get_property(uint64_t self, void*, int64_t off, bool atomic) {
    uint64_t v = self ? *reinterpret_cast<uint64_t*>(self + off) : 0;
    return atomic ? native_objc_retain_autorelease(v) : v;
}
void native_objc_set_property(uint64_t self, void*, uint64_t v, int64_t off) {
    if (self) native_objc_store_strong(reinterpret_cast<uint64_t*>(self + off), v);
}
}
