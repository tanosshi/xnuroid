// App mode entry points called by the loader (android_loader.cpp):
//   app::prepare()         register every native class and build the C-symbol map  (before dyld binds)
//   app::resolve_symbol()  a bound import -> a native function / data / class, or nullptr to fall through
//   app::boot(info)        register the guest's own classes and categories, then run +load
//   app::run_main(entry)   call the guest main(), which calls UIApplicationMain and never returns
#include "app.hpp"
#include <cxxabi.h>
#include <exception>
#include <unwind.h>
#include "app_swift_abi.hpp"
#include "../loader/darwin_dylib.hpp"

#include <dlfcn.h>
#include <fcntl.h>
#include <setjmp.h>   // sigjmp_buf: the LOADER_KEEP_ALIVE fault guard around the guest launch
#include <ftw.h>
#include <sys/stat.h>
#include <unistd.h>

#include <mutex>

void* trace_call_stub(void* target, const char* name);   // android_loader.cpp

namespace app {
static std::string describe_address(uintptr_t pc) {
    Dl_info i{};
    char b[512];
    if (dladdr(reinterpret_cast<void*>(pc), &i) && i.dli_fname)
        std::snprintf(b, sizeof b, "%s+%#lx (%s)", i.dli_fname, static_cast<unsigned long>(pc - reinterpret_cast<uintptr_t>(i.dli_fbase)), i.dli_sname ? i.dli_sname : "?");
    else std::snprintf(b, sizeof b, "%#lx", static_cast<unsigned long>(pc));
    return b;
}

void run_loads();                                 // app_runtime.cpp
void boot_guest(const ImageInfo& info);           // app_runtime.cpp
bool override_method(const char* cls, const char* sel, bool class_method, IMP imp);
void register_guest_protocols(uintptr_t list, uintptr_t size);
void init_nib();                                  // app_nib.cpp
void apply_game_patches();                        // app_patches.cpp
void* gl_resolve(const char* name);               // app_gl.cpp
void init_metal();                                // app_metal.cpp
void* metal_resolve(const char* name);
void init_data_asset();                           // app_cg.cpp

namespace {

std::once_flag g_prepared;
std::unordered_map<std::string, void*>* g_symbols;

// The iOS arm64 Swift runtime from a swift.org toolchain (usr/lib/swift/iphoneos). It shares the guest's ABI: String
// and class-metadata layout, ObjC interop, refcounting. Where it is installed the Android build below is not used.
bool g_guest_32bit = false;
const char* darwin_runtime_dir() {
    if (g_guest_32bit) return nullptr;
    static const char* const dir = [] () -> const char* {
        const char* env = getenv("LOADER_SWIFT_IOS_DIR");
        const char* d = env ? env : "/data/local/tmp/swiftrt_ios";
        return access((std::string(d) + "/libswiftCore.dylib").c_str(), R_OK) == 0 ? d : nullptr;
    }();
    return dir;
}

// The device has no arm64 Swift runtime of its own. A real Android aarch64 Swift 6.2 runtime (libswiftCore.so and
// friends) is pushed next to the loader and dlopen'ed here; guest imports mangled as $s... resolve straight into it
// with the arm64 Swift ABI intact. Loader-provided shims still win where they exist (dispatch overlay, concurrency
// stubs, ObjC bridging helpers the Linux runtime does not export).
struct SwiftRuntime {
    void* core = nullptr;
    void* concurrency = nullptr;
    bool tried = false;
    void open() {
        if (tried || darwin_runtime_dir()) return;
        tried = true;
        const char* dir = getenv("LOADER_SWIFT_RUNTIME_DIR");
        const std::string d = dir ? dir : "/data/local/tmp/swiftrt";
        auto load = [&](const char* n) -> void* {
            const std::string p = d + "/" + n;
            void* h = dlopen(p.c_str(), RTLD_NOW | RTLD_GLOBAL);
            if (h) log("swift runtime: loaded %s", p.c_str());
            else log("swift runtime: %s failed: %s", p.c_str(), dlerror());
            return h;
        };
        // MainActor's executor is the libdispatch main queue: without it every Task { } the SwiftUI/UIKit code starts
        // simply queues a job that nobody ever drains, and viewDidLoad's UI builder never runs. Load the real
        // libdispatch first so libswift_Concurrency wires its main executor to _dispatch_main_q.
        load("libc++_shared.so");
        load("libBlocksRuntime.so");
        load("libdispatch.so");
        core = load("libswiftCore.so");
        concurrency = load("libswift_Concurrency.so");
        if (core) {
            load("libswiftSwiftOnoneSupport.so");
            load("libswift_StringProcessing.so");
            load("libswiftObservation.so");
            load("libswiftSynchronization.so");
            load("libswiftDispatch.so");   // Dispatch overlay metadata + DispatchQueue.main
        }
        install_concurrency_hooks();
    }
    // Every MainActor job the guest's Task { } produces lands here. Logging proves the concurrency runtime is alive
    // and whether the main queue is the only thing standing between viewDidLoad and its UI builder.
    void install_concurrency_hooks() {
        if (!concurrency) return;
        if (void** hook = reinterpret_cast<void**>(dlsym(concurrency, "swift_task_enqueueMainExecutor_hook"))) {
            *hook = reinterpret_cast<void*>(&main_executor_hook);
            log("concurrency: main executor hook installed");
        } else log("concurrency: main executor hook missing");
    }
    static void main_executor_hook(void* job, void* orig) {
        log("concurrency: MainActor job %p", job);
        reinterpret_cast<void (*)(void*)>(orig)(job);
    }
    void* find(const char* name) {
        if (darwin_runtime_dir()) return darwin_dylib::symbol(name[0] == '_' ? name : std::string("_") + name);
        open();
        const char* bare = name[0] == '_' ? name + 1 : name;
        for (void* h : {core, concurrency}) {
            if (!h) continue;
            if (void* p = dlsym(h, bare)) return p;
            if (void* p = dlsym(h, name)) return p;
        }
        return nullptr;
    }
};
SwiftRuntime g_swift_runtime;

// neuter crash reporters / analytics the title bundles: they fork Mach exception servers, spin network threads and
// read /proc in ways that only waste time in a single-player port. The classes still exist (so +[Class method]
// calls succeed); these high-traffic entry points just return quietly.
// A method that ignores its arguments and returns nil/zero, to make an analytics/ad SDK entry point inert.
static id sdk_nop(id, SEL, ...) { return nullptr; }

void disable_sdk_noise() {
    if (getenv("LOADER_APP_KEEP_SDKS")) return;
    // Bundled crash reporters, analytics and ad networks spin background threads, Mach exception servers and
    // network/file I/O that a single-player Android port neither needs nor can satisfy. Stub their launch-time
    // entry points so the classes still exist (so the game's calls succeed) but do nothing.
    auto nop = reinterpret_cast<IMP>(&sdk_nop);
    struct { const char* cls; const char* sel; bool cls_method; } k[] = {
        {"Flurry", "startSession:", true}, {"Flurry", "startSession:withOptions:", true}, {"Flurry", "startSession:withCrashReporting:", true},
        {"Flurry", "logEvent:", true}, {"Flurry", "logEvent:withParameters:", true}, {"Flurry", "logEvent:timed:", true},
        {"Flurry", "logEvent:withParameters:timed:", true}, {"Flurry", "endTimedEvent:withParameters:", true},
        {"Flurry", "logError:message:exception:", true}, {"Flurry", "logError:message:error:", true},
        {"Flurry", "setCrashReportingEnabled:", true}, {"Flurry", "logAllPageViews:", true}, {"Flurry", "setSessionReportsOnCloseEnabled:", true},
        {"FlurryImpl", "startSession:", true}, {"FlurryImpl", "startSession:", false},
        {"Crashlytics", "startWithAPIKey:", true}, {"Crashlytics", "startWithAPIKey:afterDelay:", true},
        {"Crashlytics", "sharedInstance", true}, {"Crashlytics", "setDelegate:", true}, {"Crashlytics", "setCrashReportingEnabled:", true},
        {"Fabric", "with:", true},
        {"Chartboost", "startWithAppId:appSignature:delegate:", true}, {"Chartboost", "cacheInterstitial:", true},
        {"Chartboost", "showInterstitial:", true}, {"Chartboost", "cacheMoreApps:", true}, {"Chartboost", "showMoreApps:", true},
        {"Chartboost", "cacheRewardedVideo:", true}, {"Chartboost", "showRewardedVideo:", true},
    };
    int n = 0;
    for (auto& e : k) if (override_method(e.cls, e.sel, e.cls_method, nop)) ++n;
    log("neutered %d analytics/ad SDK entry points (LOADER_APP_KEEP_SDKS to keep)", n);
}

void build_symbols() {
    g_symbols = new std::unordered_map<std::string, void*>();
    register_runtime_symbols(*g_symbols);
    register_foundation_symbols(*g_symbols);
    register_foundation2_symbols(*g_symbols);
    register_uikit_symbols(*g_symbols);
    register_gl_symbols(*g_symbols);
    register_audio_symbols(*g_symbols);
    register_cg_symbols(*g_symbols);
    register_misc_symbols(*g_symbols);
    register_system_app_symbols(*g_symbols);
    register_darwin_symbols(*g_symbols);
}

}  // namespace

// register_foundation_symbols is split across the two Foundation files; the second has nothing extra, so the
// Foundation C symbols (NSString constants, etc.) live here alongside the global error-domain names.
static id* nsstr_const(const char* v) { id* slot = new id; *slot = str_new(v); return slot; }
extern "C" void app_th_NSLog();                   // app_foundation.cpp (variadic thunk)
extern "C" void app_NSLogv(id, void*);
void register_foundation_symbols(std::unordered_map<std::string, void*>& m) {
    m["_NSLog"] = reinterpret_cast<void*>(&app_th_NSLog);
    m["_NSLogv"] = reinterpret_cast<void*>(&app_NSLogv);
    for (const char* n : {"NSLocalizedDescriptionKey", "NSLocalizedFailureReasonErrorKey", "NSLocalizedRecoverySuggestionErrorKey",
                          "NSUnderlyingErrorKey", "NSFilePathErrorKey", "NSURLErrorKey", "NSURLErrorFailingURLErrorKey", "NSURLErrorFailingURLStringErrorKey",
                          "NSErrorFailingURLStringKey", "NSErrorFailingURLKey", "NSStringEncodingErrorKey",
                          "NSCocoaErrorDomain", "NSPOSIXErrorDomain", "NSOSStatusErrorDomain", "NSMachErrorDomain", "NSURLErrorDomain",
                          "NSStreamSocketSecurityLevelKey", "NSStreamDataWrittenToMemoryStreamKey", "NSStreamFileCurrentOffsetKey",
                          "NSFileSize", "NSFileType", "NSFileModificationDate", "NSFileCreationDate", "NSFilePosixPermissions", "NSFileSystemSize",
                          "NSFileSystemFreeSize", "NSFileTypeDirectory", "NSFileTypeRegular", "NSFileProtectionKey", "NSFileProtectionNone",
                          "NSFileProtectionComplete", "NSDefaultRunLoopMode", "NSRunLoopCommonModes",
                          "NSMetadataQueryDidFinishGatheringNotification", "NSMetadataQueryDidUpdateNotification", "NSMetadataItemFSNameKey",
                          "NSMetadataItemURLKey", "NSMetadataQueryUbiquitousDataScope", "NSMetadataQueryUbiquitousDocumentsScope",
                          "NSURLAuthenticationMethodServerTrust", "NSURLIsDirectoryKey", "NSURLNameKey", "NSURLFileSizeKey", "NSURLContentModificationDateKey",
                          "NSKeyValueChangeNewKey", "NSKeyValueChangeOldKey", "NSKeyValueChangeKindKey",
                          "NSLocaleCountryCode", "NSLocaleCurrencyCode", "NSLocaleLanguageCode", "NSLocaleIdentifier", "NSGregorianCalendar",
                          "NSBuddhistCalendar", "NSChineseCalendar", "NSHebrewCalendar", "NSISO8601Calendar", "NSIndianCalendar",
                          "NSIslamicCalendar", "NSIslamicCivilCalendar", "NSJapaneseCalendar", "NSPersianCalendar", "NSRepublicOfChinaCalendar",
                          "NSWeekCalendarUnit", "NSCurrentLocaleDidChangeNotification", "NSUbiquitousKeyValueStoreDidChangeExternallyNotification",
                          "NSUserDefaultsDidChangeNotification", "UIApplicationOpenURLOptionsAnnotationKey", "UIApplicationOpenURLOptionsSourceApplicationKey",
                          "UIKeyboardDidChangeFrameNotification", "UITextFieldTextDidEndEditingNotification", "UITextInputCurrentInputModeDidChangeNotification",
                          "UITextContentTypeOneTimeCode", "AVAudioSessionCategoryAmbient", "AVAudioSessionCategoryAudioProcessing",
                          "AVAudioSessionCategoryMultiRoute", "AVAudioSessionCategoryPlayAndRecord", "AVAudioSessionCategoryPlayback",
                          "AVAudioSessionCategoryRecord", "AVAudioSessionCategorySoloAmbient", "AVAudioSessionInterruptionNotification",
                          "AVAudioSessionInterruptionTypeKey", "AVAudioSessionMediaServicesWereResetNotification", "AVAudioSessionPortBluetoothHFP",
                          "AVAudioSessionPortBuiltInReceiver", "AVAudioSessionRouteChangeNotification", "AVAudioSessionRouteChangePreviousRouteKey",
                          "AVAudioSessionRouteChangeReasonKey", "AVAudioTimePitchAlgorithmTimeDomain", "AVAudioTimePitchAlgorithmVarispeed",
                          "AVLayerVideoGravityResizeAspect", "AVLayerVideoGravityResizeAspectFill", "AVMediaTypeAudio", "AVMediaTypeVideo",
                          "AVPlayerItemDidPlayToEndTimeNotification", "AVPlayerItemFailedToPlayToEndTimeErrorKey", "AVPlayerItemFailedToPlayToEndTimeNotification",
                          "AVPlayerItemPlaybackStalledNotification", "AVURLAssetPreferPreciseDurationAndTimingKey",
                          "kCVImageBufferPixelAspectRatioHorizontalSpacingKey", "kCVImageBufferPixelAspectRatioKey", "kCVImageBufferPixelAspectRatioVerticalSpacingKey",
                          "kCVPixelBufferHeightKey", "kCVPixelBufferIOSurfacePropertiesKey", "kCVPixelBufferMetalCompatibilityKey",
                          "kCVPixelBufferPixelFormatTypeKey", "kCVPixelBufferWidthKey", "kCMFormatDescriptionExtension_Depth",
                          "kCTFontFamilyNameAttribute", "kCTFontNameAttribute", "kCTFontStyleNameAttribute", "kCTFontSymbolicTrait",
                          "kCTFontTraitsAttribute", "kCTFontURLAttribute"})
        m[std::string("_") + n] = nsstr_const(n);
    // KVO change dictionary keys have short values of their own, which observers look up
    // The empty-collection singletons an @[] / @{} literal loads: the slot the guest reads has to hold a real object.
    static id ns_array0 = nullptr, ns_dict0 = nullptr;
    if (!ns_array0) ns_array0 = retain(arr_new({}, true));
    if (!ns_dict0) ns_dict0 = retain(dict_new(false));
    m["___NSArray0__"] = &ns_array0;
    m["___NSDictionary0__"] = &ns_dict0;
    m["_NSKeyValueChangeKindKey"] = nsstr_const("kind");
    m["_NSKeyValueChangeNewKey"] = nsstr_const("new");
    m["_NSKeyValueChangeOldKey"] = nsstr_const("old");
    m["_NSKeyValueChangeIndexesKey"] = nsstr_const("indexes");
    m["_NSKeyValueChangeNotificationIsPriorKey"] = nsstr_const("notificationIsPrior");
    // NSFoundationVersionNumber: iOS 8.x (so version checks behave like the shipping OS)
    static double fvn = 1144.17;
    m["_NSFoundationVersionNumber"] = &fvn;
}

void prepare() {
    std::call_once(g_prepared, [] {
        // An escaping C++ exception (a noexcept violation, a throwing destructor) reaches std::terminate, whose
        // default is abort(). Report it and, when a recovery point is armed, let the guard take over instead.
        std::set_terminate([] {
            const std::type_info* t = abi::__cxa_current_exception_type();
            std::string what;
            if (std::exception_ptr e = std::current_exception()) {
                try { std::rethrow_exception(e); } catch (const std::exception& x) { what = x.what(); } catch (...) {}
            }
            log("std::terminate called: %s %s", t ? t->name() : "no exception", what.c_str());
            for (_Unwind_Ptr pc : [] {
                     std::vector<_Unwind_Ptr> v;
                     _Unwind_Backtrace([](_Unwind_Context* c, void* out) {
                         auto& l = *static_cast<std::vector<_Unwind_Ptr>*>(out);
                         l.push_back(_Unwind_GetIP(c));
                         return l.size() < 24 ? _URC_NO_REASON : _URC_END_OF_STACK;
                     }, &v);
                     return v;
                 }())
                log("  from %s", describe_address(pc).c_str());
            if (recover_to_loop()) return;
            abort();
        });
        init_runtime_classes();
        init_foundation();
        init_foundation2();
        init_cg();          // UIImage lives here, before UIKit references it
        init_uikit();
        init_text();        // TextKit: subclasses NSMutableAttributedString, so it follows UIKit
        init_nib();
        init_data_asset();
        init_metal();
        init_gl();
        init_audio();
        init_av();
        init_misc();
        build_symbols();
        log("app mode ready: native classes and %zu C symbols registered", g_symbols->size());
    });
}

// A framework class we do not implement: on iOS a weak-linked class missing at runtime is simply absent, and code
// that uses it anyway gets nil from every message. A stub class (with the closest UIKit base by name) keeps that
// behavior while letting alloc/init and superclass wiring work.
static Class stub_class(const char* name) {
    if (Class c = class_named(name)) return c;
    std::string n = name;
    auto ends = [&](const char* s) { size_t k = strlen(s); return n.size() >= k && n.compare(n.size() - k, k, s) == 0; };
    const char* super = ends("GestureRecognizer") ? "UIGestureRecognizer" : ends("ViewController") ? "UIViewController"
                        : ends("Layer") ? "CALayer" : ends("View") ? "UIView" : "NSObject";
    if (!class_named(super)) super = "NSObject";
    log("stub class %s : %s", name, super);
    return def_class(strdup(name), super);
}

extern "C" void* app_swift_struct_metadata();
extern "C" void* app_swift_metadata_accessor(void* metadata);

extern "C" void* loader_resolve_import(const char* name);   // android_loader.cpp
extern "C" void* native_guest_malloc(size_t n);
extern "C" void native_guest_free(void* p);
extern "C" int native_guest_posix_memalign(void** out, size_t align, size_t n);
// The dylibs' inlined C++ frees with operator delete what the Apple-layout std::string shims allocated on the guest
// heap, so their operator new/delete have to be that heap too.
static void* swift_operator_new(size_t n) { return native_guest_malloc(n ? n : 1); }
static void* swift_operator_new_aligned(size_t n, size_t align) {
    void* p = nullptr;
    return native_guest_posix_memalign(&p, align < 16 ? 16 : align, n ? n : 1) == 0 ? p : nullptr;
}
// The runtime looks up Foundation's half of error bridging with Darwin's pseudo-handles (RTLD_NEXT .. RTLD_MAIN_ONLY).
static void* swift_dylib_dlsym(void* handle, const char* name) {
    const intptr_t h = reinterpret_cast<intptr_t>(handle);
    if (!name || h > 0 || h < -5) return name ? dlsym(handle, name) : nullptr;
    const std::string n = std::string("_") + name;
    if (void* p = darwin_dylib::symbol(n)) return p;
    return std::strncmp(name, "$s", 2) == 0 ? resolve_symbol(n) : dlsym(RTLD_DEFAULT, name);
}
// Task.sleep's timer. The runtime builds the dispatch_time_t itself instead of calling dispatch_time(): 24 MHz ticks, with
// the top bit set for the continuous clock (Darwin id 4) and clear for the suspending one (8).
static void swift_dispatch_after_f(uint64_t when, void* queue, void* context, void (*fn)(void*)) {
    static auto after = reinterpret_cast<decltype(&swift_dispatch_after_f)>(loader_resolve_import("_dispatch_after_f"));
    const bool continuous = when >> 63;
    timespec ts{};
    clock_gettime(continuous ? CLOCK_MONOTONIC_RAW : CLOCK_MONOTONIC, &ts);
    const double deadline = static_cast<double>(when & ~(1ull << 63)) * 125 / 3 * 1e-9, now = ts.tv_sec + ts.tv_nsec * 1e-9;
    after(static_cast<uint64_t>((now_s() + std::max(0.0, deadline - now)) * 1e9), queue, context, fn);
}
static void* resolve_for_swift_dylib(const std::string& n) {
    static const std::unordered_map<std::string, void*> own = {
        {"_dlsym", reinterpret_cast<void*>(&swift_dylib_dlsym)},
        {"_dispatch_after_f", reinterpret_cast<void*>(&swift_dispatch_after_f)},
        {"__Znwm", reinterpret_cast<void*>(&swift_operator_new)},
        {"__ZnwmSt11align_val_t", reinterpret_cast<void*>(&swift_operator_new_aligned)},
        {"__ZdlPvm", reinterpret_cast<void*>(&native_guest_free)},
        {"__ZdlPvmSt11align_val_t", reinterpret_cast<void*>(&native_guest_free)},
    };
    auto it = own.find(n);
    return it != own.end() ? it->second : loader_resolve_import(n.c_str());
}
static void load_darwin_swift() {
    static bool started = false;
    if (started || !darwin_runtime_dir()) return;
    started = true;
    darwin_dylib::load_all(darwin_runtime_dir(),
                           {"libswiftCore.dylib", "libswift_Concurrency.dylib", "libswift_Builtin_float.dylib",
                            "libswiftSwiftOnoneSupport.dylib", "libswift_RegexParser.dylib", "libswift_StringProcessing.dylib", "libswiftRegexBuilder.dylib",
                            "libswiftObservation.dylib", "libswiftSynchronization.dylib", "libswiftDistributed.dylib"},
                           resolve_for_swift_dylib);
}
void set_guest_32bit() { g_guest_32bit = true; }   // armv7 images bring their own Swift runtime
bool darwin_swift() { return !darwin_dylib::images().empty(); }

void start_swift_runtime() {
    if (!darwin_swift()) return;
    bind_native_swift_refcounting(darwin_dylib::symbol("_swift_retain"), darwin_dylib::symbol("_swift_release"));
    for (auto* im : darwin_dylib::images()) {
        ImageInfo ai;
        ai.base = reinterpret_cast<uintptr_t>(im->base);
        ai.size = im->size;
        ai.slide = im->slide;
        auto set = [&](const char* n, uintptr_t& at, uintptr_t& size) {
            if (auto* s = im->section(n)) { at = s->addr; size = s->size; }
        };
        set("__objc_classlist", ai.classlist, ai.classlist_size);
        set("__objc_catlist", ai.catlist, ai.catlist_size);
        set("__objc_selrefs", ai.selrefs, ai.selrefs_size);
        set("__objc_protolist", ai.protolist, ai.protolist_size);
        add_image_range(ai.base, ai.base + ai.size);
        if (ai.protolist) register_guest_protocols(ai.protolist, ai.protolist_size);
        register_image(ai);
    }
}

void* resolve_symbol(const std::string& name) {
    prepare();
    load_darwin_swift();
    if (void* p = darwin_dylib::symbol(name)) return p;
    if (darwin_swift()) {
        auto o = swift::overlay().find(name);
        if (o != swift::overlay().end()) return o->second;
    }
    auto it = g_symbols->find(name);
    // the Android runtime's stand-in metadata has the wrong shape here; app_swift_synth.cpp builds the real thing
    const bool metadata = name.size() > 5 && name.rfind("_$s", 0) == 0 && (name.compare(name.size() - 2, 2, "Ma") == 0 || name.compare(name.size() - 2, 2, "Mn") == 0);
    if (it != g_symbols->end() && !(metadata && darwin_swift())) return it->second;
    // Objective-C class / metaclass descriptors -> our native class objects
    if (name.rfind("_OBJC_CLASS_$_", 0) == 0) {
        return reinterpret_cast<void*>(stub_class(name.c_str() + 14));
    }
    if (name.rfind("_OBJC_METACLASS_$_", 0) == 0) {
        return reinterpret_cast<void*>(metaclass_of(stub_class(name.c_str() + 18)));
    }
    // Compile-time @"..." string literals (__NSCFConstantString instances in the image) bind their isa to this
    // symbol; point it at the real constant-string class so messages to literals dispatch.
    if (name == "___CFConstantStringClassReference") return reinterpret_cast<void*>(class_named("__NSCFConstantString"));
    if (name == "_OBJC_EHTYPE_$_NSException" || name == "_OBJC_EHTYPE_id") { static uint64_t t[8] = {0}; return t; }
    if (void* p = name.size() > 1 ? metal_resolve(name.c_str() + 1) : nullptr) return p;
    // dynamically looked-up GL entry points (the game resolves some through dlsym/NSAddressOfSymbol)
    if (name.rfind("_gl", 0) == 0 || name.rfind("_egl", 0) == 0) {
        if (void* p = gl_resolve(name.c_str() + 1)) {
            static const bool trace = trace_enabled("glcall");
            return trace ? trace_call_stub(p, name.c_str() + 1) : p;
        }
    }
    // Swift ABI symbols from the side-loaded Android aarch64 runtime.
    if (name.rfind("_$s", 0) == 0 || name.rfind("_swift_", 0) == 0) {
        if (void* p = g_swift_runtime.find(name.c_str())) return p;
        if (void* p = swift_synth_symbol(name)) return p;
        // Foundation overlay type metadata (libswiftFoundation is Darwin-only): answer the accessor with a plain
        // eight-byte value layout so the guest's bridging keeps running instead of aborting on an unresolved import.
        if (name.size() > 2 && name.rfind("Ma", name.size() - 2) != std::string::npos)
            return app_swift_metadata_accessor(app_swift_struct_metadata());
    }
    return nullptr;
}

void* swift_runtime_symbol(const char* name) { return name ? g_swift_runtime.find(name) : nullptr; }

// With all-files access the host passes the shared storage root (LOADER_SHARED_STORAGE); the app's Documents then
// live in <root>/xnuroid/<display name>, where the user can reach them (like an iOS app's folder in Files). The
// first time, whatever the app already had in its private Documents is copied there.
static std::string g_copy_from, g_copy_to;
static int copy_entry(const char* path, const struct stat*, int type, struct FTW*) {
    std::string out = g_copy_to + (path + g_copy_from.size());
    if (type == FTW_D) { mkdir(out.c_str(), 0775); return 0; }
    if (type != FTW_F) return 0;
    int in = open(path, O_RDONLY | O_CLOEXEC), o = open(out.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0664);
    char buf[1 << 16];
    ssize_t n;
    while (in >= 0 && o >= 0 && (n = read(in, buf, sizeof buf)) > 0) if (write(o, buf, static_cast<size_t>(n)) != n) break;
    if (in >= 0) close(in);
    if (o >= 0) close(o);
    return 0;
}
static void choose_documents_dir() {
    const char* root = getenv("LOADER_SHARED_STORAGE");
    if (!root || !*root) return;
    id info = info_dictionary();
    log("Info.plist: REVENUECAT_APPGROUP=%s keys=%ld",
        utf8(dict_get(info, "REVENUECAT_APPGROUP")).c_str(),
        static_cast<long>(send<NSUInteger>(info, "count")));
    std::string name = utf8(dict_get(info, "CFBundleDisplayName"));
    if (name.empty()) name = utf8(dict_get(info, "CFBundleName"));
    if (name.empty()) name = "App";
    for (char& c : name) if (c == '/' || c == ':') c = '_';
    std::string base = std::string(root) + "/xnuroid", dir = base + "/" + name;
    struct stat st;
    bool fresh = stat(dir.c_str(), &st) != 0;
    mkdir(base.c_str(), 0775);
    mkdir(dir.c_str(), 0775);
    if (access(dir.c_str(), W_OK) != 0) { log("documents: %s is not writable, keeping them private", dir.c_str()); return; }
    if (fresh) {
        g_copy_from = sandbox_dir("Documents");
        g_copy_to = dir;
        nftw(g_copy_from.c_str(), copy_entry, 16, FTW_PHYS);
    }
    set_documents_dir(dir);
    log("documents: %s%s", dir.c_str(), fresh ? " (private documents copied)" : "");
}

void boot(const ImageInfo& info) {
    prepare();
    choose_documents_dir();
    tlv_setup(info);
    if (info.protolist) register_guest_protocols(info.protolist, info.protolist_size);
    // boot_guest (app_runtime.cpp) reads class/category/selector sections and wires superclasses to the native
    // classes already bound into the image by dyld; the guest classes must exist before we can neuter any.
    start_swift_runtime();
    boot_guest(info);
    darwin_dylib::run_initializers();
    disable_sdk_noise();
    apply_game_patches();
}

[[noreturn]] void run_main(void* entry, int argc, char** argv) {
    log("calling guest main() at %p", entry);
    swift_set_command_line(argc, argv);
    // The launch sequence is guest code: with LOADER_KEEP_ALIVE a fault inside it (a bad nib, a missing Swift ABI
    // entry) still leaves a live run loop behind, so the window the app managed to build is presented and touchable.
    sigjmp_buf jb;
    const bool guarded = fault_guard_arm(&jb);
    if (guarded && sigsetjmp(jb, 1) != 0) {
        fault_guard_disarm();
        log("launch faulted; entering the run loop with whatever the app built");
        run_loop_forever();
    }
    run_loads();
    auto main_fn = reinterpret_cast<int (*)(int, char**)>(entry);
    int rc = main_fn(argc, argv);
    log("guest main() returned %d (unexpected; UIApplicationMain should not return)", rc);
    run_loop_forever();
}

}  // namespace app
