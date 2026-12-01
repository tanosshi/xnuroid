// App mode entry points called by the loader (android_loader.cpp):
//   app::prepare()         register every native class and build the C-symbol map  (before dyld binds)
//   app::resolve_symbol()  a bound import -> a native function / data / class, or nullptr to fall through
//   app::boot(info)        register the guest's own classes and categories, then run +load
//   app::run_main(entry)   call the guest main(), which calls UIApplicationMain and never returns
#include "app.hpp"

#include <dlfcn.h>
#include <fcntl.h>
#include <setjmp.h>   // sigjmp_buf: the LOADER_KEEP_ALIVE fault guard around the guest launch
#include <ftw.h>
#include <sys/stat.h>
#include <unistd.h>

#include <mutex>

namespace app {

void run_loads();                                 // app_runtime.cpp
void boot_guest(const ImageInfo& info);           // app_runtime.cpp
bool override_method(const char* cls, const char* sel, bool class_method, IMP imp);
void register_guest_protocols(uintptr_t list, uintptr_t size);
void init_nib();                                  // app_nib.cpp
void apply_game_patches();                        // app_patches.cpp
void* gl_resolve(const char* name);               // app_gl.cpp

namespace {

std::once_flag g_prepared;
std::unordered_map<std::string, void*>* g_symbols;

// The device has no arm64 Swift runtime of its own. A real Android aarch64 Swift 6.2 runtime (libswiftCore.so and
// friends) is pushed next to the loader and dlopen'ed here; guest imports mangled as $s... resolve straight into it
// with the arm64 Swift ABI intact. Loader-provided shims still win where they exist (dispatch overlay, concurrency
// stubs, ObjC bridging helpers the Linux runtime does not export).
struct SwiftRuntime {
    void* core = nullptr;
    void* concurrency = nullptr;
    bool tried = false;
    void open() {
        if (tried) return;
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
            log("std::terminate called");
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

void* resolve_symbol(const std::string& name) {
    prepare();
    auto it = g_symbols->find(name);
    if (it != g_symbols->end()) return it->second;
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
    // dynamically looked-up GL entry points (the game resolves some through dlsym/NSAddressOfSymbol)
    if (name.rfind("_gl", 0) == 0 || name.rfind("_egl", 0) == 0) {
        if (void* p = gl_resolve(name.c_str() + 1)) return p;
    }
    // Swift ABI symbols from the side-loaded Android aarch64 runtime.
    if (name.rfind("_$s", 0) == 0 || name.rfind("_swift_", 0) == 0) {
        if (void* p = g_swift_runtime.find(name.c_str())) return p;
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
    boot_guest(info);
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
