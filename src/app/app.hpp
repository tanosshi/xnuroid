// App mode: running a plain Objective-C iOS app (no Unity), e.g. an iOS 5/6-era OpenGL ES 1.1 game.
//
// The guest's own classes are registered from the image and dispatched by a real (if small) Objective-C runtime.
// Foundation, UIKit, QuartzCore, OpenGLES, OpenAL, CoreGraphics and friends are native classes and functions
// implemented here. Every object our runtime allocates carries a 16-byte header in front of its isa:
//   [magic u32][refcount i32][Ext* ext][isa][guest ivars...]
// Native classes keep their state in the Ext (so a guest subclass of UIView keeps its ivars at their compiled
// offsets and never collides with ours). Objects inside the image (constant strings, global blocks) and class
// objects are immortal.
#pragma once
#include <typeinfo>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include "../loader/armv7_bridge.hpp"

struct AppObj { uintptr_t isa; };
typedef AppObj* id;
typedef const char* SEL;
typedef void* IMP;
typedef uintptr_t Class;
typedef bool BOOL;
typedef long NSInteger;
typedef unsigned long NSUInteger;

struct CGPoint { double x, y; };
struct CGSize { double width, height; };
struct CGRect { CGPoint origin; CGSize size; };
struct NSRange { NSUInteger location, length; };
struct CGAffineTransform { double a, b, c, d, tx, ty; };
constexpr NSUInteger NSNotFound = 0x7fffffffffffffffUL;

namespace app {

// ---- logging ----
void log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
bool trace_enabled(const char* what);   // LOADER_APP_TRACE=objc,gl,al,...

// ---- runtime ----
struct Ext { virtual ~Ext() {} };
struct RClass;

SEL sel(const char* name);                       // canonical selector pointer
// The 32-bit guest keeps raw object pointers in its own registers and ivars and its retain/release are answered by
// the interpreter, so this runtime's reference count never sees those references. Freeing a host object the guest
// still points at turns it into a header with 0xdeadbeef in it ("bad isa 0x20000000deadbe"), so the armv7 host main
// keeps every object alive for the whole run.
void set_no_free(bool on);
Class class_named(const char* name);             // 0 if unknown
Class class_of(id obj);                          // isa (instances) / metaclass (class objects); tagged pointers resolved by tag
bool is_tagged_pointer(const void* obj);         // Darwin tagged NSNumber/NSString/NSDate/NSIndexPath: bit 63 set
Class tagged_pointer_class(const void* obj);     // the class a tagged pointer stands for
Class superclass_of(Class c);
const char* class_name(Class c);
bool is_class_object(id obj);
// Guest classes are registered under their image address too: objects of such a class carry that address as their
// isa, because Swift-generated code compares `self.isa` with its own metadata pointer.
void set_guest_identity(Class host, uint32_t guest);
bool is_meta(Class c);
bool is_subclass(Class c, Class of);
bool is_kind(id obj, Class of);
bool is_kind(id obj, const char* class_name);
IMP lookup(id obj, SEL s);                       // never null; misses return a nil-returning stub
IMP lookup_noforward(id obj, SEL s);             // null when the receiver does not implement s
bool responds(id obj, SEL s);
IMP method_imp(id obj, SEL s);
IMP nil_imp();
uint32_t instance_size(Class c);

id alloc(Class c);                               // +1, zeroed, isa set
id alloc_extra(Class c, size_t extra);           // +1, with `extra` bytes after the ivars
bool try_retain(id o);                          // retains unless o is being deallocated
id retain(id o);
void release(id o);
id autorelease(id o);
int32_t retain_count(id o);
void dealloc_object(id o);                       // NSObject -dealloc: drops Ext, associations, memory
bool has_header(id o);
Ext*& ext_slot(id o);                            // only for objects with a header
// The Ext of an object, only when the slot holds a pointer this process can actually dereference: a guest 32-bit word
// or a tagged value in that slot used to reach dynamic_cast, which then died inside libc++abi's type_info walk.
Ext* ext_checked(id o);
template <class T> T* ext_as(id o) { return o && has_header(o) ? dynamic_cast<T*>(ext_checked(o)) : nullptr; }
// One record per (object, Ext type) for objects whose slot already belongs to another subsystem: the Ext is kept, the
// requested record is minted beside it. Answers null only for an object that carries no header at all.
Ext* ext_side(id o, const void* type, Ext* (*make)());
// Lookup-only counterpart of ext_side: the record it minted, or null. Never creates.
Ext* ext_side_find(id o, const void* type);
template <class T> T* ext_get(id o) {             // the Ext of type T, created on first use
    if (!o || !has_header(o)) return nullptr;
    Ext*& e = ext_slot(o);
    if (T* t = dynamic_cast<T*>(ext_checked(o))) return t;
    if (!e) { T* t = new T(); e = t; return t; }
    return nullptr;
}
void* pool_push();
void pool_pop(void* token);

// native classes
Class def_class(const char* name, const char* super_name, uint32_t instance_size = 8);
void def(Class c, const char* sel_name, IMP imp);          // instance method
void defc(Class c, const char* sel_name, IMP imp);         // class method
template <class F> inline void def(Class c, const char* s, F f) { def(c, s, reinterpret_cast<IMP>(f)); }
template <class F> inline void defc(Class c, const char* s, F f) { defc(c, s, reinterpret_cast<IMP>(f)); }
Class metaclass_of(Class c);

// message sends from native code (receiver nil -> zero value). SEL is const char*, so the selector may be a
// string literal or an already-interned selector; sel() canonicalizes either.
template <class T> inline uint64_t arg_bits(T v) {
    if constexpr (std::is_pointer_v<T>) return reinterpret_cast<uint64_t>(v);
    else if constexpr (std::is_integral_v<T> || std::is_enum_v<T>) return static_cast<uint64_t>(v);
    else return 0;
}
template <class R> inline R from_bits(uint64_t v) {
    if constexpr (std::is_pointer_v<R>) return reinterpret_cast<R>(v);
    else if constexpr (std::is_integral_v<R> || std::is_enum_v<R>) return static_cast<R>(v);
    else if constexpr (std::is_floating_point_v<R>) return static_cast<R>(v);
    else return R();
}

// Messages whose IMP is 32-bit guest code go through the armv7 interpreter instead of a native call. Arguments are
// limited to two register-sized values (self and _cmd occupy the first two guest registers).
template <class R = id, class... A>
inline R send(id obj, const char* name, A... a) {
    if (!obj) return R();
    SEL s = sel(name);
    IMP imp = lookup(obj, s);
    if (armv7bridge::is_imp && armv7bridge::send && armv7bridge::is_imp(reinterpret_cast<uint64_t>(imp))) {
        if constexpr (sizeof...(A) <= 2 && ((sizeof(A) <= 8 && (std::is_arithmetic_v<A> || std::is_pointer_v<A>)) && ...)) {
            uint64_t bits[2] = {0, 0};
            int i = 0;
            ((bits[i++] = arg_bits(a)), ...);
            return from_bits<R>(armv7bridge::send(reinterpret_cast<uint64_t>(imp), reinterpret_cast<uint64_t>(obj),
                                                  reinterpret_cast<uint64_t>(s), bits, static_cast<int>(sizeof...(A))));
        } else {
            return R();
        }
    }
    return reinterpret_cast<R (*)(id, SEL, A...)>(imp)(obj, s, a...);
}
template <class R = id, class... A>
inline R send_cls(Class c, const char* name, A... a) { return send<R, A...>(reinterpret_cast<id>(c), name, a...); }
inline id cls_obj(Class c) { return reinterpret_cast<id>(c); }
// calls the superclass implementation (start the search above `from`)
IMP lookup_super(Class from, SEL s);
template <class R = id, class... A>
inline R send_super(id obj, Class from, const char* name, A... a) {
    SEL s = sel(name);
    IMP imp = lookup_super(from, s);
    if (!obj || !imp) return R();
    // The superclass implementation can be guest code (a Swift class inheriting from another): it cannot be called
    // natively, so run it in the 32-bit interpreter exactly like send() does.
    if (armv7bridge::is_imp && armv7bridge::send && armv7bridge::is_imp(reinterpret_cast<uint64_t>(imp))) {
        if constexpr (sizeof...(A) <= 2 && ((sizeof(A) <= 8 && (std::is_arithmetic_v<A> || std::is_pointer_v<A>)) && ...)) {
            uint64_t bits[2] = {0, 0};
            int i = 0;
            ((bits[i++] = arg_bits(a)), ...);
            return from_bits<R>(armv7bridge::send(reinterpret_cast<uint64_t>(imp), reinterpret_cast<uint64_t>(obj),
                                                  reinterpret_cast<uint64_t>(s), bits, static_cast<int>(sizeof...(A))));
        } else {
            return R();
        }
    }
    return reinterpret_cast<R (*)(id, SEL, A...)>(imp)(obj, s, a...);
}
// explicit no-arg variant to send a SEL already in hand without extra template plumbing
template <class R = id>
inline R send_sel(id obj, SEL s) {
    if (!obj) return R();
    return reinterpret_cast<R (*)(id, SEL)>(lookup(obj, s))(obj, s);
}

// guest image
bool in_image(const void* p);
void set_image_range(uintptr_t lo, uintptr_t hi);
uintptr_t image_base();

// ---- strings (NSString / CFString) ----
bool is_string(id o);
std::string utf8(id s);                          // "" for nil / non-strings
const std::u16string& u16(id s);                 // empty for nil
id str(const std::string& utf8);                 // autoreleased NSString
id str_new(const std::string& utf8);             // +1
id str16(const std::u16string& s);               // autoreleased
id str16_new(const std::u16string& s, bool mutable_ = false);
const char* cstr(id s);                          // UTF-8 kept alive with the string
// Same bytes, but in memory the guest can read. The armv7 loader installs the arena allocator through
// app_set_guest_alloc; without it this falls back to cstr() (there is no guest to read the answer).
const char* guest_cstr(id s);
extern "C" void app_set_guest_alloc(uint32_t (*fn)(uint32_t));
// Installed by the armv7 interpreter: arms its store watch on one instance field (class/offset selected by env).
extern "C" void app_armv7_arm_ivar_watch(uint32_t addr) __attribute__((weak));
std::u16string to16(const std::string& s);
std::string to8(const std::u16string& s);
std::string describe(id o);                      // -description as UTF-8
// printf-style formatting with %@; args are consecutive 8-byte Darwin variadic slots
std::string format(const std::string& fmt, const uint64_t* va);

// ---- numbers / values ----
bool is_number(id o);
id num_i(int64_t v);
id num_u(uint64_t v);
id num_d(double v);
id num_f(float v);
id num_b(bool v);
int64_t num_ival(id o);
double num_dval(id o);
id value_bytes(const void* p, size_t n, const char* objctype);

// ---- collections ----
bool is_array(id o);
bool is_dict(id o);
id arr_new(const std::vector<id>& items, bool mutable_ = false);   // retains items, +1
id arr(const std::vector<id>& items);                              // autoreleased
const std::vector<id>& arr_items(id a);
void arr_add(id a, id o);
id dict_new(bool mutable_ = true);                                 // +1
id dict_get(id d, id key);
id dict_get(id d, const char* key);
void dict_set(id d, id key, id value);
void dict_set(id d, const char* key, id value);
std::vector<std::pair<id, id>> dict_entries(id d);
bool obj_equal(id a, id b);
size_t obj_hash(id a);

// ---- data ----
bool is_data(id o);
id data_new(const void* p, size_t n);            // +1 copy
id data_new_nocopy(void* p, size_t n, bool free_when_done);
const uint8_t* data_bytes(id d);
size_t data_len(id d);

// ---- property lists ----
id plist_parse(const uint8_t* p, size_t n, bool mutable_containers);   // +1 or nil
bool plist_write_xml(id root, std::string& out);
bool plist_write_binary(id root, std::string& out);
id json_parse(const uint8_t* p, size_t n);                             // +1 or nil
bool json_write(id root, std::string& out, bool pretty);

// ---- environment ----
std::string bundle_dir();                        // the .app directory
const std::vector<std::string>& localization_dirs(const std::string& bundle);   // "", then its .lproj directories
id read_strings_file(const std::string& path);                                 // nil when unreadable
bool is_float_number(id number);
std::string sandbox_dir(const char* sub);        // writable container subdirectory, created on demand
void set_documents_dir(const std::string& dir);  // put the container's Documents elsewhere (before the app runs)
std::string remap_path(const std::string& p);    // guest absolute paths -> device paths
id info_dictionary();                            // parsed Info.plist (immortal)
bool read_file(const std::string& path, std::string& out);

// ---- run loop (app_foundation2.cpp) ----
void post_main(std::function<void()> fn, double delay_s = 0);          // thread-safe
bool on_main_thread();
double now_s();                                  // monotonic seconds
uint64_t timer_add(double delay_s, double interval_s, std::function<void()> fn);   // interval 0 = one-shot
void timer_remove(uint64_t timer);
void timer_set_next(uint64_t timer, double delay_s);
void run_loop_once(double max_wait_s);           // main thread: run due work, waiting up to max_wait_s
[[noreturn]] void run_loop_forever();
void mark_main_thread();
// LOADER_KEEP_ALIVE=1: a fault inside a guest callback (dispatch block, timer, frame hook, Swift concurrency job)
// abandons that callback and returns to the run loop instead of ending the process. Called from the signal handler
// and from the std::terminate handler.
bool recover_to_loop();
// Runs one guest callback under its own recovery point; false means it faulted and the caller should carry on with the
// next one instead of losing the sequence (a whole UIKit layout pass is not worth discarding over one bad send).
bool guarded_call(const char* what, const std::function<void()>& fn);
// True when a fault would be recovered (a guard is armed); call before recover_to_loop(), which never returns.
bool recovery_armed();
// Records the pc and fault address of the fault the recovery point is about to abandon, so the log names it.
void note_fault(uint64_t pc, uint64_t fault);
// A recovery point for one host-side call that runs guest code (nib instantiation, the launch sequence). Arm it inside
// the function that owns the sigjmp_buf, then sigsetjmp it; `recover_to_loop` jumps back there. Only when
// LOADER_KEEP_ALIVE is set. `fault_guard_arm` answers false when recovery is off, so the call runs unguarded.
bool fault_guard_arm(void* jb);
// Names the last recovered fault (pc, module + offset, fault address): the generic guard line alone does not say where.
void log_last_fault(const char* where);
// Recorded by the signal handler while the faulting stack is still live: the return addresses of the frames that led to
// the fault, replayed by the recovery point's log line (see guarded() in app_foundation2.cpp).
void reset_fault_frames();
void note_fault_frame(uint64_t addr);
void fault_guard_disarm();
void add_dealloc_hook(void (*hook)(id));
void set_frame_hook(void (*hook)());             // called once per main-loop pass (touch delivery)
void run_loop_wake();                            // ends the main loop's current sleep (any thread)
// spawns a thread that can run guest code (Apple TSD bound, autorelease pool)
void spawn_thread(std::function<void()> fn, const char* name = nullptr);

// ---- paths, drawing contexts and the CoreGraphics rasterizer (app_cg.cpp) ----
// A path in user space, attached to whatever object the app made a UIBezierPath or CGPath out of.
void path_move(id p, CGPoint pt);
void path_line(id p, CGPoint pt);
void path_curve(id p, CGPoint c1, CGPoint c2, CGPoint to);
void path_quad(id p, CGPoint c, CGPoint to);
void path_arc(id p, double cx, double cy, double r, double a0, double a1, bool clockwise);
void path_rect(id p, CGRect r);
void path_ellipse(id p, CGRect r);
void path_round_rect(id p, CGRect r, double radius);
void path_close(id p);
void path_clear(id p);
bool path_empty(id p);
// An offscreen bitmap context (autoreleased) whose bitmap holds `scale` pixels per point.
id cg_bitmap_context(int w, int h, double scale);
// Its pixels, top-down premultiplied RGBA, for the compositor.
bool cg_context_pixels(id ctx, const uint8_t** rgba, int* w, int* h);
id cg_context_image(id ctx);     // autoreleased CGImage of what the context holds
id cg_path_new();                // autoreleased mutable CGPath
void cg_fill_path_obj(id ctx, id path, bool evenodd, const double col[4], double alpha);
void cg_stroke_path_obj(id ctx, id path, const double col[4], double line_width, double alpha);
void cg_clip_path_obj(id ctx, id path, bool evenodd);
id cg_color(double r, double g, double b, double a);   // autoreleased CGColor carrying its components
bool cg_color_components(id c, double out[4]);         // its four components (false when `c` is not a CGColor)
// UIGraphics: the context stack UIKit drawing goes to (UILabel/UIImageView/UIView, image contexts).
id uigraphics_begin(CGSize size, double scale);        // pushes a top-left-origin context of size*scale pixels
id uigraphics_current();
id uigraphics_end();                                    // pops; autoreleased UIImage of the drawing, or nil
void uigraphics_push(id ctx);
void uigraphics_pop();

// ---- registration hooks for each module ----
void init_runtime_classes();     // app_runtime.cpp: NSObject, blocks
void init_foundation();          // app_foundation.cpp
void init_foundation2();         // app_foundation2.cpp
void init_uikit();               // app_uikit.cpp
void init_text();                // app_text.cpp: NSTextStorage / NSLayoutManager / NSTextContainer
void init_scenekit();            // app_scenekit.cpp: SceneKit stand-ins + LOADER_FAKE_CALC_UI tree
void init_gl();                  // app_gl.cpp
void init_audio();               // app_audio.cpp
void init_av();       // app_av.cpp: AVPlayer, AVAudioPlayer
void init_cg();                  // app_cg.cpp
void init_misc();                // app_misc.cpp
void register_c_symbols(std::unordered_map<std::string, void*>& m);   // every module adds its C functions/data
void register_runtime_symbols(std::unordered_map<std::string, void*>& m);
void register_foundation_symbols(std::unordered_map<std::string, void*>& m);
void register_foundation2_symbols(std::unordered_map<std::string, void*>& m);
void register_uikit_symbols(std::unordered_map<std::string, void*>& m);
// Answers an unresolved Swift framework getter whose zero answer would hand the caller a malformed value (a String, or
// a one-word reference wrapper). Returns true when it wrote the return registers.
bool swift_value_answer(const char* sym, uint64_t* regs, uint64_t* ret0, uint64_t* ret1);
void register_gl_symbols(std::unordered_map<std::string, void*>& m);
void register_audio_symbols(std::unordered_map<std::string, void*>& m);
void register_cg_symbols(std::unordered_map<std::string, void*>& m);
void register_misc_symbols(std::unordered_map<std::string, void*>& m);
void register_darwin_symbols(std::unordered_map<std::string, void*>& m);   // app_darwin.cpp
void* data_constant(const std::string& name);   // an unresolved framework data import, made an NSString constant
void register_crypto_symbols(std::unordered_map<std::string, void*>& m);   // CommonCrypto (app_crypto.cpp)

// iOS version reported to the app ("15.0"), and packed as 0xMMMMmmpp for availability checks (app_darwin.cpp)
const std::string& ios_version();
uint32_t ios_version_packed();

}  // namespace app

// Naked thunk for a native method/function with Darwin variadic arguments: on entry sp points at the first
// variadic slot, which is passed to IMPL as an extra argument in register x<REG>.
#define APP_VARIADIC(NAME, IMPL, REG)                                                      \
    extern "C" __attribute__((naked)) void NAME() {                                        \
        asm volatile("mov x" #REG ", sp\n\tb " #IMPL);                                     \
    }

// Loader-facing entry points (android_loader.cpp)
namespace app {
// A UIImage's decoded pixels (premultiplied RGBA8, top-down), for the software compositor. app_cg.cpp.
bool uiimage_bitmap(id img, const uint8_t** rgba, int* w, int* h);

struct ImageInfo {
    uintptr_t base = 0, size = 0;
    int64_t slide = 0;
    uintptr_t classlist = 0, classlist_size = 0;
    uintptr_t catlist = 0, catlist_size = 0;
    uintptr_t nlclslist = 0, nlclslist_size = 0;
    uintptr_t nlcatlist = 0, nlcatlist_size = 0;
    uintptr_t selrefs = 0, selrefs_size = 0;
    uintptr_t methname = 0, methname_size = 0;
    uintptr_t protolist = 0, protolist_size = 0;
    uintptr_t tlv_start = 0, tlv_size = 0;          // thread-local template (__thread_data + __thread_bss)
    uintptr_t tlv_data = 0, tlv_data_size = 0;      // its initialized part
};
void tlv_setup(const ImageInfo& info);           // app_darwin.cpp
void register_image(const ImageInfo& info);       // selectors, classes and categories of one mapped image
void add_image_range(uintptr_t lo, uintptr_t hi); // in_image() answers true for it
void set_guest_32bit();                           // before anything else resolves: never use the arm64 iOS runtime
bool darwin_swift();                              // the iOS build of the Swift runtime is loaded
void prepare_swift_synth(const std::vector<std::string>& imports);   // app_swift_synth.cpp
void* swift_synth_symbol(const std::string& symbol);
void bind_native_swift_refcounting(void* retain, void* release);
void start_swift_runtime();                       // register its classes and run its initializers
void prepare();                                   // register native classes + C symbols (idempotent)
void* resolve_symbol(const std::string& name);    // null if app mode does not provide it
void boot(const ImageInfo& info);                 // after binds: register classes, attach categories, +load
void swift_set_command_line(int argc, char** argv);   // what the guest's CommandLine.argc/unsafeArgv answer
void low_arena_ranges(void (*fn)(uint64_t, uint64_t));   // replay the host's below-4GB blocks (app_runtime.cpp)
uint32_t normalize_object_handle(uint32_t v);            // strip a stale low tag bit from a guest object handle
// A host object above 4 GB cannot cross into 32-bit guest code as its own address: the low half of that pointer is not an
// object at all. These box such a pointer into a low-arena proxy and resolve it back, so every reference the guest holds
// names something real and every reference that comes back names the object the host knows.
uint32_t host_object_handle(uintptr_t native);           // box a host pointer (identity below 4 GB / for 0)
uintptr_t host_object_pointer(uint32_t handle);          // resolve a boxed pointer back to the host object
bool host_object_is_proxy(uint32_t handle);              // true when the handle is a box, not a real guest pointer
// Which 32-bit values guest code can name itself (its own images, heap, stack). Host code uses this to decide whether a
// host object crosses the boundary as its own address or must be boxed, so `fits in 32 bits` is never taken as `the
// guest can dereference it`.
void set_guest_address_predicate(bool (*fn)(uint32_t));
// Read-only window onto guest memory for diagnostics: the loader answers a 32-bit read at a guest address.
void set_guest_u32_reader(bool (*fn)(uint32_t, uint32_t*));
void* swift_runtime_symbol(const char* name);          // dlsym into the side-loaded Android Swift runtime
[[noreturn]] void run_main(void* entry, int argc, char** argv);
std::string bundle_executable(const std::string& bundle);   // CFBundleExecutable from Info.plist, "" if none
}  // namespace app
