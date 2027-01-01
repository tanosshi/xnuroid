// App mode: the rest of the frameworks an iOS 5/6 game links but a single-player Android port does not need to be
// online for — CoreFoundation toll-free bridging, the keychain (backed by a sandbox plist), SystemConfiguration
// reachability (always "reachable"), CoreMotion/accelerometer (fed by Android sensors when present), and inert
// GameKit / StoreKit / iAd / analytics classes so the game's own calls succeed without a network.
#include "app.hpp"

#include <android/sensor.h>
#include <android/looper.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <map>
#include <set>

namespace app {

void post_note(const char* name, id object, id info);

namespace {

// ---------------------------------------------------------------------------------------------------------------
// CoreFoundation (toll-free bridged to the Foundation objects)
// ---------------------------------------------------------------------------------------------------------------
id g_cfbundle;   // the main bundle, reused as the CFBundle handle

}  // namespace

}  // namespace app

using namespace app;

extern "C" {

// memory
static id cf_retain(id o) { return retain(o); }
static void cf_release(id o) { release(o); }
static long cf_retain_count(id o) { return 1; }
static id cf_autorelease(id o) { return autorelease(o); }
static unsigned long cf_hash(id o) { return obj_hash(o); }
static bool cf_equal(id a, id b) { return a == b || obj_equal(a, b); }
static id cf_copy_description(id o) { return o ? retain(send(o, "description")) : str_new("(null)"); }
// CFTypeIDs: arbitrary but distinct per toll-free bridged kind, so CFGetTypeID(x) == CFStringGetTypeID() style checks work
enum : long { kTidOther = 1, kTidNull = 16, kTidSet = 17, kTidDict = 18, kTidArray = 19, kTidData = 20, kTidBool = 21, kTidNumber = 22,
              kTidString = 7, kTidURL = 29, kTidUUID = 38, kTidDate = 42 };
static long cf_get_type_id(id o) {
    if (!o) return 0;
    static const std::pair<const char*, long> kinds[] = {{"NSString", kTidString}, {"NSDictionary", kTidDict}, {"NSArray", kTidArray},
                                                         {"NSData", kTidData}, {"NSNumber", kTidNumber}, {"NSDate", kTidDate}, {"NSURL", kTidURL},
                                                         {"NSSet", kTidSet}, {"NSNull", kTidNull}, {"NSUUID", kTidUUID}};
    for (const auto& k : kinds)
        if (is_kind(o, k.first)) {
            if (k.second == kTidNumber && (o == num_b(true) || o == num_b(false))) return kTidBool;
            return k.second;
        }
    return kTidOther;
}

// CFPropertyListCreateDeepCopy: containers rebuilt with copied contents (mutable, a superset of every option)
static id deep_copy(id o, long options) {
    if (is_kind(o, "NSDictionary")) {
        id d = send_cls(class_named("NSMutableDictionary"), "new");
        id keys = send(o, "allKeys");
        for (unsigned long i = 0, n = send<unsigned long>(keys, "count"); i < n; ++i) {
            id k = send(keys, "objectAtIndex:", i);
            id v = deep_copy(send(o, "objectForKey:", k), options);
            send<void>(d, "setObject:forKey:", v, k);
            release(v);
        }
        return d;
    }
    if (is_kind(o, "NSArray")) {
        id a = send_cls(class_named("NSMutableArray"), "new");
        for (unsigned long i = 0, n = send<unsigned long>(o, "count"); i < n; ++i) {
            id v = deep_copy(send(o, "objectAtIndex:", i), options);
            send<void>(a, "addObject:", v);
            release(v);
        }
        return a;
    }
    return send(o, options == 2 && (is_kind(o, "NSString") || is_kind(o, "NSData")) ? "mutableCopy" : "copy");
}
static id cf_property_list_deep_copy(void*, id plist, long options) { return plist ? deep_copy(plist, options) : nullptr; }

// %XX decoding; escapes of characters in `keep` stay as they are. A NULL `keep` means nothing is decoded.
static id cf_url_unescape(void*, id str, id keep, uint32_t) {
    if (!str) return nullptr;
    if (!keep) return retain(send(str, "copy"));
    std::string in = utf8(str), kept = utf8(keep), out;
    auto hexv = [](char c) { return c >= '0' && c <= '9' ? c - '0' : (c | 32) >= 'a' && (c | 32) <= 'f' ? (c | 32) - 'a' + 10 : -1; };
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size() && hexv(in[i + 1]) >= 0 && hexv(in[i + 2]) >= 0) {
            char c = static_cast<char>(hexv(in[i + 1]) * 16 + hexv(in[i + 2]));
            if (kept.find(c) == std::string::npos) { out += c; i += 2; continue; }
        }
        out += in[i];
    }
    return str_new(out);
}

// CFUUIDBytes is 16 bytes returned in x0/x1
struct UuidBytes { uint8_t b[16]; };
static UuidBytes cf_uuid_get_bytes(id u) {
    UuidBytes r{};
    if (u) send<void>(u, "getUUIDBytes:", r.b);
    return r;
}

// CFString
static long cf_string_get_length(id s) { return static_cast<long>(u16(s).size()); }
static uint16_t cf_string_get_char(id s, long i) { const auto& u = u16(s); return i >= 0 && static_cast<size_t>(i) < u.size() ? u[i] : 0; }
static const char* cf_string_get_cstr_ptr(id s, uint32_t) { return is_string(s) ? cstr(s) : nullptr; }
static bool cf_string_get_cstr(id s, char* buf, long size, uint32_t) {
    if (!is_string(s)) return false;
    std::string u = utf8(s);
    if (static_cast<long>(u.size()) + 1 > size) return false;
    std::memcpy(buf, u.c_str(), u.size() + 1);
    return true;
}
// CFStringEncoding -> NSStringEncoding. external: with a byte order mark, as CFString writes the plain UTF-16 and
// UTF-32 encodings only when asked for the external representation.
static NSUInteger cf_to_ns_encoding(uint32_t cf, bool external = true) {
    switch (cf) {
        case 0x08000100: return 4;                            // UTF-8
        case 0x0600: return 1;                                // ASCII
        case 0x0201: return 5;                                // ISO Latin 1
        case 0x0500: return 12;                               // Windows Latin 1
        case 0: return 30;                                    // MacRoman
        case 0x0100: return external ? 10 : 0x94000100;       // UTF-16
        case 0x0c000100: return external ? 0x8c000100 : 0x9c000100;   // UTF-32
        default: return cf | 0x80000000u;                     // UTF-16/32 with a fixed byte order: the same number, top bit set
    }
}
// Converts as many characters of the range as fit in the buffer (all of them without one); returns that count and
// stores the bytes they take. Engines read strings out this way into their own UTF-32 or UTF-16 arrays.
static long cf_string_get_bytes(id s, NSRange r, uint32_t enc, uint8_t, bool external, uint8_t* buf, long max, long* used) {
    if (used) *used = 0;
    if (!is_string(s)) return 0;
    const NSUInteger len = send<NSUInteger>(s, "length"), ns_enc = cf_to_ns_encoding(enc, external);
    if (r.location > len) return 0;
    NSUInteger count = std::min(r.length, len - r.location);
    for (;;) {
        id d = send(send(s, "substringWithRange:", NSRange{r.location, count}), "dataUsingEncoding:", ns_enc);
        const long bytes = static_cast<long>(data_len(d));
        if (!buf || bytes <= max || !count) {
            if (buf && bytes <= max) std::memcpy(buf, data_bytes(d), static_cast<size_t>(bytes));
            if (used) *used = !buf || bytes <= max ? bytes : 0;
            return static_cast<long>(!buf || bytes <= max ? count : 0);
        }
        count = std::min<NSUInteger>(count - 1, count * static_cast<NSUInteger>(std::max<long>(max, 0)) / static_cast<NSUInteger>(bytes));
    }
}
static id cf_string_create_with_cstr(void*, const char* c, uint32_t) { return c ? str_new(c) : nullptr; }
static id cf_string_create_with_bytes(void*, const uint8_t* b, long n, uint32_t enc, bool) {
    if (!b || n < 0) return nullptr;
    if (enc == 0x08000100 || enc == 0x0600) return str_new(std::string(reinterpret_cast<const char*>(b), n));
    return send(send_cls(class_named("NSString"), "alloc"), "initWithBytes:length:encoding:", static_cast<const void*>(b), static_cast<NSUInteger>(n),
                cf_to_ns_encoding(enc));   // +1 (create rule)
}
static id cf_string_create_copy(void*, id s) { return s ? str16_new(u16(s)) : nullptr; }
static id cf_string_create_mutable(void*, long) { return str16_new(u"", true); }
static void cf_string_append(id s, id a) { if (is_string(s)) send<void>(s, "appendString:", a); }
static long cf_string_compare(id a, id b, uint32_t opts) { return send<long>(a, "compare:options:", b, static_cast<NSUInteger>(opts)); }

// CFDictionary / CFArray (bridged)
static id cf_dict_get_value(id d, id k) { return dict_get(d, k); }
static bool cf_dict_get_value_if(id d, id k, const void** out) { id v = dict_get(d, k); if (out) *out = v; return v != nullptr; }
static long cf_dict_get_count(id d) { return static_cast<long>(send<NSUInteger>(d, "count")); }
static id cf_dict_create_mutable(void*, long, const void*, const void*) { return dict_new(true); }
static id cf_dict_create(void*, const void** keys, const void** vals, long n, const void*, const void*) {
    id d = dict_new(true);
    for (long i = 0; i < n; ++i) dict_set(d, reinterpret_cast<id>(const_cast<void*>(keys[i])), reinterpret_cast<id>(const_cast<void*>(vals[i])));
    return d;
}
static void cf_dict_set_value(id d, id k, id v) { if (is_dict(d)) dict_set(d, k, v); }
static void cf_dict_add_value(id d, id k, id v) { if (is_dict(d) && !dict_get(d, k)) dict_set(d, k, v); }
static void cf_dict_remove_value(id d, id k) { if (is_dict(d)) send<void>(d, "removeObjectForKey:", k); }
static bool cf_dict_contains(id d, id k) { return dict_get(d, k) != nullptr; }
static id cf_array_create_mutable(void*, long, const void*) { return arr_new({}, true); }
static id cf_array_create(void*, const void** vals, long n, const void*) {
    std::vector<id> v;
    for (long i = 0; i < n; ++i) v.push_back(reinterpret_cast<id>(const_cast<void*>(vals[i])));
    return arr_new(v, true);
}
static long cf_array_get_count(id a) { return static_cast<long>(arr_items(a).size()); }
static id cf_array_get_value(id a, long i) { const auto& v = arr_items(a); return i >= 0 && static_cast<size_t>(i) < v.size() ? v[i] : nullptr; }
static void cf_array_append(id a, id v) { arr_add(a, v); }
static bool cf_array_contains(id a, NSRange, id v) { return send<bool>(a, "containsObject:", v); }

// CFData
static const uint8_t* cf_data_get_ptr(id d) { return data_bytes(d); }
static long cf_data_get_length(id d) { return static_cast<long>(data_len(d)); }
static id cf_data_create(void*, const uint8_t* b, long n) { return data_new(b, n); }

// CFNumber
static id cf_number_create(void*, int type, const void* v) {
    // CFNumberType: 1 SInt8, 2 SInt16, 3 SInt32, 4 SInt64, 5 Float32, 6 Float64, 7 char, 8 short, 9 int, 10 long,
    // 11 long long, 12 float, 13 double, 14 CFIndex, 15 NSInteger, 16 CGFloat
    switch (type) {
        case 1: case 7: return retain(num_i(*static_cast<const int8_t*>(v)));
        case 2: case 8: return retain(num_i(*static_cast<const int16_t*>(v)));
        case 3: case 9: return retain(num_i(*static_cast<const int32_t*>(v)));
        case 5: case 12: return retain(num_f(*static_cast<const float*>(v)));
        case 6: case 13: case 16: return retain(num_d(*static_cast<const double*>(v)));
        default: return retain(num_i(*static_cast<const long long*>(v)));
    }
}
static bool cf_number_get_value(id n, int type, void* out) {
    switch (type) {   // exactly as wide as the caller's variable
        case 1: case 7: *static_cast<int8_t*>(out) = static_cast<int8_t>(num_ival(n)); break;
        case 2: case 8: *static_cast<int16_t*>(out) = static_cast<int16_t>(num_ival(n)); break;
        case 3: case 9: *static_cast<int32_t*>(out) = static_cast<int32_t>(num_ival(n)); break;
        case 5: case 12: *static_cast<float*>(out) = static_cast<float>(num_dval(n)); break;
        case 6: case 13: case 16: *static_cast<double*>(out) = num_dval(n); break;
        default: *static_cast<long long*>(out) = num_ival(n); break;
    }
    return true;
}
static bool cf_number_is_float(id n) { const char* t = is_number(n) ? send<const char*>(n, "objCType") : "q"; return t && (t[0] == 'f' || t[0] == 'd'); }

// CFBundle
static id cf_bundle_get_main() { return g_cfbundle; }
static id cf_bundle_get_info_value(id, id key) { return dict_get(info_dictionary(), key); }
static id cf_bundle_copy_bundle_url(id) { return retain(send_cls(class_named("NSURL"), "fileURLWithPath:", str(bundle_dir()))); }
static id cf_bundle_copy_resources_url(id) { return retain(send_cls(class_named("NSURL"), "fileURLWithPath:", str(bundle_dir()))); }
static id cf_bundle_copy_resource_url(id, id name, id type, id) {
    id p = send(send_cls(class_named("NSBundle"), "mainBundle"), "pathForResource:ofType:", name, type);
    return p ? retain(send_cls(class_named("NSURL"), "fileURLWithPath:", p)) : nullptr;
}
static id cf_bundle_get_identifier(id) { return dict_get(info_dictionary(), "CFBundleIdentifier"); }

// CFURL
static id cf_url_create_with_string(void*, id s, id) { return s ? retain(send_cls(class_named("NSURL"), "URLWithString:", s)) : nullptr; }
static id cf_url_create_with_path(void*, id path, int, bool) { return retain(send_cls(class_named("NSURL"), "fileURLWithPath:", path)); }
static id cf_url_create_from_filesystem(void*, const uint8_t* p, long n, bool) { return retain(send_cls(class_named("NSURL"), "fileURLWithPath:", str(std::string(reinterpret_cast<const char*>(p), n)))); }
static id cf_url_copy_path(id u) { return retain(send(u, "path")); }
static bool cf_url_get_fs_rep(id u, bool, uint8_t* buf, long max) {
    std::string p = utf8(send(u, "path"));
    if (static_cast<long>(p.size()) + 1 > max) return false;
    std::memcpy(buf, p.c_str(), p.size() + 1);
    return true;
}
static id cf_url_create_string_by_adding_escapes(void*, id s, id, id, uint32_t) { return retain(send(s, "stringByAddingPercentEscapesUsingEncoding:", 4)); }

// CFRunLoop
static id cf_runloop_get_current() { return send_cls(class_named("NSRunLoop"), "currentRunLoop"); }
static id cf_runloop_get_main() { return send_cls(class_named("NSRunLoop"), "mainRunLoop"); }
static void cf_runloop_run() { send<void>(cf_runloop_get_current(), "run"); }
static int cf_runloop_run_in_mode(id, double seconds, bool) {
    id until = send_cls(class_named("NSDate"), "dateWithTimeIntervalSinceNow:", seconds);
    send<bool>(cf_runloop_get_current(), "runMode:beforeDate:", str("kCFRunLoopDefaultMode"), until);
    return 2;
}
static void cf_runloop_add_timer(id, id, id) {}
static void cf_runloop_stop(id) {}
static void cf_runloop_wakeup(id) {}
static void cf_noop_vp(void*) {}
static void cf_noop_vpvp(void*, const void*) {}

// CFPreferences -> NSUserDefaults
static id cf_prefs_copy(id key, id) { return retain(send(send_cls(class_named("NSUserDefaults"), "standardUserDefaults"), "objectForKey:", key)); }
static void cf_prefs_set(id key, id value, id) { send<void>(send_cls(class_named("NSUserDefaults"), "standardUserDefaults"), "setObject:forKey:", value, key); }
static bool cf_prefs_sync(id) { return send<bool>(send_cls(class_named("NSUserDefaults"), "standardUserDefaults"), "synchronize"); }

// CFLocale / timing
static id cf_locale_copy_current() { return retain(send_cls(class_named("NSLocale"), "currentLocale")); }
static id cf_locale_get_value(id, id) { return nullptr; }
static double cf_absolute_time() { return send<double>(send_cls(class_named("NSDate"), "self"), "timeIntervalSinceReferenceDate"); }
static id cf_uuid_create(void*) { return retain(send_cls(class_named("NSUUID"), "UUID")); }
static id cf_uuid_create_string(void*, id u) { return u ? retain(send(u, "UUIDString")) : nullptr; }
static id cf_timezone_copy_system() { return retain(send_cls(class_named("NSTimeZone"), "systemTimeZone")); }

// CFStream bound to a socket: unused (no network), report failure
static void cf_stream_pair(void*, id, void**, void**) {}
static bool cf_stream_open(void*) { return false; }
static long cf_stream_status(void*) { return 4; }   // errorOccurred
static void cf_stream_set_prop(void*, id, id) {}

}  // extern "C"

// ---------------------------------------------------------------------------------------------------------------
// keychain (Security.framework) backed by a sandbox plist
// ---------------------------------------------------------------------------------------------------------------
namespace {
std::mutex g_keychain_mu;
id g_keychain;   // array of item dictionaries
std::string keychain_path() { return sandbox_dir("Library") + "/keychain.plist"; }
void keychain_load() {
    if (g_keychain) return;
    std::string data;
    if (read_file(keychain_path(), data)) g_keychain = plist_parse(reinterpret_cast<const uint8_t*>(data.data()), data.size(), true);
    if (!is_array(g_keychain)) { release(g_keychain); g_keychain = arr_new({}, true); }
}
void keychain_save() {
    std::string out;
    if (!plist_write_binary(g_keychain, out)) return;
    FILE* f = fopen(keychain_path().c_str(), "wb");
    if (!f) return;
    fwrite(out.data(), 1, out.size(), f);
    fclose(f);
}
bool item_matches(id item, id query) {
    for (auto& kv : dict_entries(query)) {
        // match class and attributes (account, service, generic, ...); skip return/match/value options and the
        // accessibility attribute, which do not identify an item
        std::string k = utf8(kv.first);
        if (k.empty() || k.compare(0, 2, "r_") == 0 || k.compare(0, 2, "m_") == 0 || k.compare(0, 2, "v_") == 0) continue;
        if (k == "accc" || k == "pdmn") continue;
        id have = dict_get(item, kv.first);
        if (!have || !obj_equal(have, kv.second)) return false;
    }
    return true;
}
}

extern "C" {
static int sec_item_copy(id query, id* result) {
    std::lock_guard<std::mutex> l(g_keychain_mu);
    keychain_load();
    std::vector<id> hits;
    for (id item : arr_items(g_keychain)) if (item_matches(item, query)) hits.push_back(item);
    if (hits.empty()) { if (result) *result = nullptr; return -25300; }   // errSecItemNotFound
    bool want_data = dict_get(query, "r_Data") != nullptr;
    bool want_attrs = dict_get(query, "r_Attributes") != nullptr;
    id limit = dict_get(query, "m_Limit");
    bool one = !limit || utf8(limit) == "m_LimitOne";
    auto item_result = [&](id item) -> id {
        if (want_attrs) return item;   // the attribute dictionary (it carries v_Data too)
        id d = dict_get(item, "v_Data");
        return d ? d : item;
    };
    if (result) {
        if (one) *result = retain(item_result(hits[0]));
        else { std::vector<id> v; for (id h : hits) v.push_back(item_result(h)); *result = retain(arr(v)); }
    }
    return 0;
}
static int sec_item_add(id attrs, id* result) {
    std::lock_guard<std::mutex> l(g_keychain_mu);
    keychain_load();
    for (id item : arr_items(g_keychain)) if (item_matches(item, attrs)) return -25299;   // errSecDuplicateItem
    id item = send(attrs, "mutableCopy");
    arr_add(g_keychain, item);
    release(item);
    keychain_save();
    if (result) *result = nullptr;
    return 0;
}
static int sec_item_update(id query, id changes) {
    std::lock_guard<std::mutex> l(g_keychain_mu);
    keychain_load();
    bool any = false;
    for (id item : arr_items(g_keychain))
        if (item_matches(item, query)) { for (auto& kv : dict_entries(changes)) dict_set(item, kv.first, kv.second); any = true; }
    if (!any) return -25300;
    keychain_save();
    return 0;
}
static int sec_item_delete(id query) {
    std::lock_guard<std::mutex> l(g_keychain_mu);
    keychain_load();
    std::vector<id> keep;
    bool any = false;
    for (id item : arr_items(g_keychain)) { if (item_matches(item, query)) any = true; else keep.push_back(item); }
    if (!any) return -25300;
    send<void>(g_keychain, "setArray:", arr(keep));
    keychain_save();
    return 0;
}
static int sec_zero() { return 0; }
static int sec_trust_evaluate(void*, uint32_t* result) { if (result) *result = 4; return 0; }   // kSecTrustResultProceed
static int sec_random(void*, size_t n, void* bytes) { auto* p = static_cast<uint8_t*>(bytes); for (size_t i = 0; i < n; ++i) p[i] = static_cast<uint8_t>(arc4random()); return 0; }

// SystemConfiguration reachability: always reachable
static void* scr_create_with_name(void*, const char*) { return reinterpret_cast<void*>(0x5c); }
static void* scr_create_with_address(void*, const void*) { return reinterpret_cast<void*>(0x5c); }
static bool scr_get_flags(void*, uint32_t* flags) { if (flags) *flags = 2; return true; }   // kSCNetworkReachabilityFlagsReachable
static bool scr_set_callback(void*, void*, void*) { return true; }
static bool scr_schedule(void*, void*, const void*) { return true; }
static bool scr_unschedule(void*, void*, const void*) { return true; }
static bool scr_set_dispatch(void*, void*) { return true; }

}  // extern "C"

namespace app {

// ---------------------------------------------------------------------------------------------------------------
// CoreMotion (fed from Android sensors when available, otherwise zero)
// ---------------------------------------------------------------------------------------------------------------
bool screen_landscape();                                                    // app_uikit.cpp
extern "C" int host_display_rotation() __attribute__((weak));               // android_app.cpp (APK only)
namespace {
ASensorManager* g_sensor_mgr = nullptr;
const ASensor* g_accel = nullptr;
ASensorEventQueue* g_queue = nullptr;
double g_accel_x = 0, g_accel_y = 0, g_accel_z = -1;   // guest device frame, g, gravity included
double g_grav_x = 0, g_grav_y = 0, g_grav_z = -1;      // low-passed: CMDeviceMotion.gravity
std::mutex g_accel_mu;

// Android reports the reaction to gravity (flat on a table: z = +9.8 m/s^2) along the axes of the display's natural
// orientation; iOS reports gravity itself in g (flat: z = -1) along the device's portrait axes. The reading is turned
// into current-screen axes with the display rotation, then into the device axes implied by the interface orientation
// the guest is told (LandscapeRight, home button on the right, or portrait).
void to_guest_frame(const ASensorVector& a, double& x, double& y, double& z) {
    const bool land = screen_landscape();
    int r = host_display_rotation ? host_display_rotation() : -1;
    if (r < 0) r = land ? 1 : 0;   // unknown (adb shell): a portrait-natural panel turned to the guest's orientation
    double sx, sy;
    switch (r & 3) {
        case 0: sx = a.x; sy = a.y; break;
        case 1: sx = -a.y; sy = a.x; break;
        case 2: sx = -a.x; sy = -a.y; break;
        default: sx = a.y; sy = -a.x; break;
    }
    constexpr double g = 9.80665;
    if (land) { x = -sy / g; y = sx / g; }   // LandscapeRight: device +x points up the screen, +y to its left
    else { x = -sx / g; y = -sy / g; }
    z = -a.z / g;
    // LOADER_APP_TILT=swapxy,flipx,flipy,flipz: for sensors mounted against the Android convention
    static const int fix = [] {
        const char* t = getenv("LOADER_APP_TILT");
        if (!t) return 0;
        return (std::strstr(t, "flipx") ? 1 : 0) | (std::strstr(t, "flipy") ? 2 : 0) | (std::strstr(t, "flipz") ? 4 : 0) |
               (std::strstr(t, "swapxy") ? 8 : 0);
    }();
    if (fix & 8) std::swap(x, y);
    if (fix & 1) x = -x;
    if (fix & 2) y = -y;
    if (fix & 4) z = -z;
}

void sensor_poll() {
    if (!g_queue) return;
    ASensorEvent e;
    std::lock_guard<std::mutex> l(g_accel_mu);
    while (ASensorEventQueue_getEvents(g_queue, &e, 1) > 0) {
        to_guest_frame(e.acceleration, g_accel_x, g_accel_y, g_accel_z);
        static bool logged = false;
        if (!logged) {
            logged = true;
            log("motion: rotation %d, android (%.2f %.2f %.2f) m/s^2 -> guest (%.2f %.2f %.2f) g",
                host_display_rotation ? host_display_rotation() : -1, e.acceleration.x, e.acceleration.y, e.acceleration.z,
                g_accel_x, g_accel_y, g_accel_z);
        }
        g_grav_x += 0.1 * (g_accel_x - g_grav_x);
        g_grav_y += 0.1 * (g_accel_y - g_grav_y);
        g_grav_z += 0.1 * (g_accel_z - g_grav_z);
    }
    static const bool trace = getenv("LOADER_APP_LOG_MOTION") != nullptr;
    static double next = 0;
    if (trace && now_s() >= next) {
        next = now_s() + 0.5;
        log("motion: guest (%.2f %.2f %.2f) atan2(y,x) %.0f deg", g_accel_x, g_accel_y, g_accel_z, std::atan2(g_accel_y, g_accel_x) * 180 / M_PI);
    }
}
bool sensor_start(double hz) {
    if (!g_sensor_mgr) {
#if __ANDROID_API__ >= 26
        g_sensor_mgr = ASensorManager_getInstanceForPackage("com.xnuroid.loader");
#else
        g_sensor_mgr = ASensorManager_getInstance();
#endif
        if (!g_sensor_mgr) return false;
        g_accel = ASensorManager_getDefaultSensor(g_sensor_mgr, ASENSOR_TYPE_ACCELEROMETER);
        g_queue = ASensorManager_createEventQueue(g_sensor_mgr, ALooper_forThread() ? ALooper_forThread() : ALooper_prepare(0), 3, nullptr, nullptr);
    }
    if (!g_accel || !g_queue) return false;
    ASensorEventQueue_enableSensor(g_queue, g_accel);
    int us = hz > 0 ? static_cast<int>(1e6 / hz) : 16666;
    ASensorEventQueue_setEventRate(g_queue, g_accel, us);
    return true;
}
}  // namespace

struct AccelDataExt : app::Ext { double x = 0, y = 0, z = -1, gx = 0, gy = 0, gz = -1; };
static void init_coremotion() {
    Class MM = def_class("CMMotionManager", "NSObject");
    struct MotExt : Ext { bool accel = false, device = false; double interval = 1.0 / 60; uint64_t timer = 0; };
    def(MM, "setAccelerometerUpdateInterval:", +[](id self, SEL, double i) { ext_get<MotExt>(self)->interval = i; });
    def(MM, "accelerometerUpdateInterval", +[](id self, SEL) -> double { return ext_get<MotExt>(self)->interval; });
    def(MM, "setDeviceMotionUpdateInterval:", +[](id self, SEL, double i) { ext_get<MotExt>(self)->interval = i; });
    def(MM, "setGyroUpdateInterval:", +[](id, SEL, double) {});
    def(MM, "isAccelerometerAvailable", +[](id, SEL) -> bool { return true; });
    def(MM, "isDeviceMotionAvailable", +[](id, SEL) -> bool { return true; });
    def(MM, "isGyroAvailable", +[](id, SEL) -> bool { return false; });
    def(MM, "isMagnetometerAvailable", +[](id, SEL) -> bool { return false; });
    def(MM, "isAccelerometerActive", +[](id self, SEL) -> bool { return ext_get<MotExt>(self)->accel; });
    def(MM, "isDeviceMotionActive", +[](id self, SEL) -> bool { return ext_get<MotExt>(self)->device; });
    def(MM, "startAccelerometerUpdates", +[](id self, SEL) { ext_get<MotExt>(self)->accel = sensor_start(1 / ext_get<MotExt>(self)->interval); });
    def(MM, "startDeviceMotionUpdates", +[](id self, SEL) { ext_get<MotExt>(self)->device = sensor_start(1 / ext_get<MotExt>(self)->interval); });
    def(MM, "stopAccelerometerUpdates", +[](id self, SEL) {
        ext_get<MotExt>(self)->accel = false;
        std::lock_guard<std::mutex> l(g_accel_mu);
        if (g_queue && g_accel) ASensorEventQueue_disableSensor(g_queue, g_accel);
    });
    def(MM, "stopDeviceMotionUpdates", +[](id self, SEL) { ext_get<MotExt>(self)->device = false; });
    def(MM, "stopGyroUpdates", +[](id, SEL) {});
    auto read = [](id mgr, const char* which) -> id {
        sensor_poll();
        std::lock_guard<std::mutex> l(g_accel_mu);
        Class dc = class_named(std::strcmp(which, "accel") == 0 ? "CMAccelerometerData" : "CMDeviceMotion");
        id d = autorelease(alloc(dc));
        auto* e = ext_get<AccelDataExt>(d);
        e->x = g_accel_x; e->y = g_accel_y; e->z = g_accel_z;
        e->gx = g_grav_x; e->gy = g_grav_y; e->gz = g_grav_z;
        (void)mgr;
        return d;
    };
    static decltype(read) s_read = read;
    def(MM, "accelerometerData", +[](id self, SEL) -> id { return ext_get<MotExt>(self)->accel ? s_read(self, "accel") : nullptr; });
    def(MM, "deviceMotion", +[](id self, SEL) -> id { return ext_get<MotExt>(self)->device ? s_read(self, "motion") : nullptr; });
    def(MM, "setShowsDeviceMovementDisplay:", +[](id, SEL, bool) {});
    def(MM, "startAccelerometerUpdatesToQueue:withHandler:", +[](id self, SEL, id, id) { ext_get<MotExt>(self)->accel = sensor_start(1 / ext_get<MotExt>(self)->interval); });

    struct Accel3 { double x, y, z; };
    Class AD = def_class("CMAccelerometerData", "NSObject");
    def(AD, "acceleration", +[](id self, SEL) -> Accel3 { auto* e = ext_get<AccelDataExt>(self); return {e->x, e->y, e->z}; });
    def(AD, "timestamp", +[](id, SEL) -> double { return now_s(); });
    Class DM = def_class("CMDeviceMotion", "NSObject");
    def(DM, "userAcceleration", +[](id self, SEL) -> Accel3 { auto* e = ext_get<AccelDataExt>(self); return {e->x - e->gx, e->y - e->gy, e->z - e->gz}; });
    def(DM, "gravity", +[](id self, SEL) -> Accel3 { auto* e = ext_get<AccelDataExt>(self); return {e->gx, e->gy, e->gz}; });
    def(DM, "rotationRate", +[](id, SEL) -> Accel3 { return {0, 0, 0}; });
}

// ---------------------------------------------------------------------------------------------------------------
// GameKit / StoreKit / iAd / analytics: present and inert (no accounts, no network, no purchases)
// ---------------------------------------------------------------------------------------------------------------
// ---------------------------------------------------------------------------------------------------------------
// StoreKit. There is no App Store on Android, so by default nothing can be bought (canMakePayments is NO).
// LOADER_APP_OFFLINE_STORE=1 replaces it with a local store: product requests answer with every identifier the
// app asks for, and payments complete immediately (owned products persist in the sandbox and come back on
// restore). LOADER_APP_OFFLINE_STORE=own_all also delivers every requested product as purchased, so an app whose
// store has gone away (a delisted game) gets the content it already ships through its own purchase handling.
// ---------------------------------------------------------------------------------------------------------------
namespace {
int store_mode() {
    const char* e = getenv("LOADER_APP_OFFLINE_STORE");
    if (!e || !*e || !std::strcmp(e, "0")) return 0;
    return std::strcmp(e, "own_all") == 0 ? 2 : 1;
}
struct ProductExt : Ext { id ident = nullptr; ~ProductExt() override { release(ident); } };
struct ResponseExt : Ext { id products = nullptr, invalid = nullptr; ~ResponseExt() override { release(products); release(invalid); } };
struct RequestExt : Ext { id ids = nullptr, delegate = nullptr; ~RequestExt() override { release(ids); } };
struct PaymentExt : Ext { id ident = nullptr; long qty = 1; ~PaymentExt() override { release(ident); } };
struct TxExt : Ext { id payment = nullptr, ident = nullptr, date = nullptr, original = nullptr; long state = 0; ~TxExt() override { release(payment); release(ident); release(date); release(original); } };

std::mutex g_store_mu;
std::vector<id> g_store_observers;            // not retained, like SKPaymentQueue
std::set<std::string> g_store_granted;         // own_all deliveries made this session
id g_store_queue;

std::string owned_path() { return sandbox_dir("Library") + "/xnuroid_store.plist"; }
std::set<std::string> owned_load() {
    std::set<std::string> s;
    std::string data;
    if (read_file(owned_path(), data)) {
        id a = plist_parse(reinterpret_cast<const uint8_t*>(data.data()), data.size(), false);
        for (id x : arr_items(a)) s.insert(utf8(x));
        release(a);
    }
    return s;
}
void owned_add(const std::string& ident) {
    std::set<std::string> s = owned_load();
    if (!s.insert(ident).second) return;
    std::vector<id> v;
    for (auto& x : s) v.push_back(str(x));
    std::string out;
    if (plist_write_xml(arr(v), out)) {
        if (FILE* f = fopen(owned_path().c_str(), "wb")) { fwrite(out.data(), 1, out.size(), f); fclose(f); }
    }
}
id make_payment(id ident) {
    id p = autorelease(alloc(class_named("SKPayment")));
    ext_get<PaymentExt>(p)->ident = retain(ident);
    return p;
}
id make_tx(id payment, long state, id original) {
    id t = autorelease(alloc(class_named("SKPaymentTransaction")));
    auto* e = ext_get<TxExt>(t);
    e->payment = retain(payment);
    e->state = state;
    e->ident = retain(send(send_cls(class_named("NSUUID"), "UUID"), "UUIDString"));
    e->date = retain(send_cls(class_named("NSDate"), "date"));
    e->original = retain(original);
    return t;
}
void deliver(const std::vector<id>& txs) {
    if (txs.empty()) return;
    std::vector<id> obs;
    { std::lock_guard<std::mutex> l(g_store_mu); obs = g_store_observers; }
    id list = arr(txs);
    for (id o : obs)
        if (responds(o, sel("paymentQueue:updatedTransactions:"))) send<void>(o, "paymentQueue:updatedTransactions:", g_store_queue, list);
}
}  // namespace

static void init_storekit() {
    Class PQ = def_class("SKPaymentQueue", "NSObject");
    g_store_queue = alloc(PQ);
    defc(PQ, "defaultQueue", +[](id, SEL) -> id { return g_store_queue; });
    defc(PQ, "canMakePayments", +[](id, SEL) -> bool { return store_mode() != 0; });
    def(PQ, "addTransactionObserver:", +[](id, SEL, id o) {
        std::lock_guard<std::mutex> l(g_store_mu);
        if (o && std::find(g_store_observers.begin(), g_store_observers.end(), o) == g_store_observers.end()) g_store_observers.push_back(o);
    });
    def(PQ, "removeTransactionObserver:", +[](id, SEL, id o) {
        std::lock_guard<std::mutex> l(g_store_mu);
        g_store_observers.erase(std::remove(g_store_observers.begin(), g_store_observers.end(), o), g_store_observers.end());
    });
    def(PQ, "transactions", +[](id, SEL) -> id { return arr({}); });
    def(PQ, "finishTransaction:", +[](id, SEL, id) {});
    def(PQ, "addPayment:", +[](id, SEL, id payment) {
        if (!payment) return;
        std::string ident = utf8(ext_get<PaymentExt>(payment)->ident);
        log("StoreKit: purchase %s (%s)", ident.c_str(), store_mode() ? "offline store: granted" : "no store: failed");
        retain(payment);
        post_main([payment, ident] {
            long state = store_mode() ? 1 : 2;   // Purchased / Failed
            if (state == 1) owned_add(ident);
            deliver({make_tx(payment, state, nullptr)});
            release(payment);
        }, 0.3);
    });
    def(PQ, "restoreCompletedTransactions", +[](id, SEL) {
        post_main([] {
            std::vector<id> txs;
            if (store_mode())
                for (auto& ident : owned_load()) {
                    id p = make_payment(str(ident));
                    txs.push_back(make_tx(p, 3, make_tx(p, 1, nullptr)));   // Restored, with its original purchase
                }
            log("StoreKit: restore -> %zu transactions", txs.size());
            deliver(txs);
            std::vector<id> obs;
            { std::lock_guard<std::mutex> l(g_store_mu); obs = g_store_observers; }
            for (id o : obs)
                if (responds(o, sel("paymentQueueRestoreCompletedTransactionsFinished:"))) send<void>(o, "paymentQueueRestoreCompletedTransactionsFinished:", g_store_queue);
        }, 0.3);
    });

    Class PR = def_class("SKRequest", "NSObject");
    def(PR, "setDelegate:", +[](id self, SEL, id d) { ext_get<RequestExt>(self)->delegate = d; });
    def(PR, "delegate", +[](id self, SEL) -> id { return ext_get<RequestExt>(self)->delegate; });
    def(PR, "cancel", +[](id self, SEL) { ext_get<RequestExt>(self)->delegate = nullptr; });
    Class PRQ = def_class("SKProductsRequest", "SKRequest");
    def(PRQ, "initWithProductIdentifiers:", +[](id self, SEL, id ids) -> id { ext_get<RequestExt>(self)->ids = send(ids, "copy"); return self; });
    def(PRQ, "start", +[](id self, SEL) {
        retain(self);
        post_main([self] {
            auto* e = ext_get<RequestExt>(self);
            id d = e->delegate;
            std::vector<id> products, invalid;
            std::vector<std::string> grant;
            for (id ident : arr_items(send(e->ids, "allObjects"))) {
                if (!store_mode()) { invalid.push_back(ident); continue; }
                id p = autorelease(alloc(class_named("SKProduct")));
                ext_get<ProductExt>(p)->ident = retain(ident);
                products.push_back(p);
                std::lock_guard<std::mutex> l(g_store_mu);
                if (store_mode() == 2 && g_store_granted.insert(utf8(ident)).second) grant.push_back(utf8(ident));
            }
            id resp = autorelease(alloc(class_named("SKProductsResponse")));
            auto* re = ext_get<ResponseExt>(resp);
            re->products = retain(arr(products));
            re->invalid = retain(arr(invalid));
            log("StoreKit: product request -> %zu products, %zu invalid", products.size(), invalid.size());
            if (responds(d, sel("productsRequest:didReceiveResponse:"))) send<void>(d, "productsRequest:didReceiveResponse:", self, resp);
            if (responds(d, sel("requestDidFinish:"))) send<void>(d, "requestDidFinish:", self);
            if (!grant.empty()) {
                // own_all: hand every product over through the app's own purchase handler
                std::vector<id> txs;
                for (auto& ident : grant) { owned_add(ident); txs.push_back(make_tx(make_payment(str(ident)), 1, nullptr)); }
                log("StoreKit: own_all granted %zu products", txs.size());
                deliver(txs);
            }
            release(self);
        }, 0.2);
    });
    Class RR = def_class("SKReceiptRefreshRequest", "SKRequest");
    def(RR, "initWithReceiptProperties:", +[](id self, SEL, id) -> id { return self; });
    def(RR, "start", +[](id self, SEL) {
        id d = ext_get<RequestExt>(self)->delegate;
        if (responds(d, sel("requestDidFinish:"))) send<void>(d, "requestDidFinish:", self);
    });

    Class P = def_class("SKProduct", "NSObject");
    def(P, "productIdentifier", +[](id self, SEL) -> id { return ext_get<ProductExt>(self)->ident; });
    def(P, "localizedTitle", +[](id self, SEL) -> id { return ext_get<ProductExt>(self)->ident; });
    def(P, "localizedDescription", +[](id, SEL) -> id { return str(""); });
    def(P, "price", +[](id, SEL) -> id { return send_cls(class_named("NSDecimalNumber"), "zero"); });
    def(P, "priceLocale", +[](id, SEL) -> id { return send_cls(class_named("NSLocale"), "currentLocale"); });
    def(P, "isDownloadable", +[](id, SEL) -> bool { return false; });
    def(P, "downloadContentLengths", +[](id, SEL) -> id { return arr({}); });
    Class RS = def_class("SKProductsResponse", "NSObject");
    def(RS, "products", +[](id self, SEL) -> id { return ext_get<ResponseExt>(self)->products; });
    def(RS, "invalidProductIdentifiers", +[](id self, SEL) -> id { return ext_get<ResponseExt>(self)->invalid; });

    Class PM = def_class("SKPayment", "NSObject");
    defc(PM, "paymentWithProduct:", +[](id, SEL, id product) -> id { return make_payment(send(product, "productIdentifier")); });
    defc(PM, "paymentWithProductIdentifier:", +[](id, SEL, id ident) -> id { return make_payment(ident); });
    def(PM, "productIdentifier", +[](id self, SEL) -> id { return ext_get<PaymentExt>(self)->ident; });
    def(PM, "quantity", +[](id self, SEL) -> long { return ext_get<PaymentExt>(self)->qty; });
    def(PM, "requestData", +[](id, SEL) -> id { return nullptr; });
    def(PM, "applicationUsername", +[](id, SEL) -> id { return nullptr; });
    def(PM, "copyWithZone:", +[](id self, SEL, void*) -> id { return retain(self); });
    def(PM, "mutableCopyWithZone:", +[](id self, SEL, void*) -> id {
        id m = alloc(class_named("SKMutablePayment"));
        ext_get<PaymentExt>(m)->ident = retain(ext_get<PaymentExt>(self)->ident);
        return m;
    });
    Class MP = def_class("SKMutablePayment", "SKPayment");
    def(MP, "setProductIdentifier:", +[](id self, SEL, id i) { auto* e = ext_get<PaymentExt>(self); release(e->ident); e->ident = send(i, "copy"); });
    def(MP, "setQuantity:", +[](id self, SEL, long q) { ext_get<PaymentExt>(self)->qty = q; });
    def(MP, "setRequestData:", +[](id, SEL, id) {});
    def(MP, "setApplicationUsername:", +[](id, SEL, id) {});

    Class T = def_class("SKPaymentTransaction", "NSObject");
    def(T, "payment", +[](id self, SEL) -> id { return ext_get<TxExt>(self)->payment; });
    def(T, "transactionState", +[](id self, SEL) -> long { return ext_get<TxExt>(self)->state; });
    def(T, "transactionIdentifier", +[](id self, SEL) -> id { return ext_get<TxExt>(self)->ident; });
    def(T, "transactionDate", +[](id self, SEL) -> id { return ext_get<TxExt>(self)->date; });
    def(T, "originalTransaction", +[](id self, SEL) -> id { return ext_get<TxExt>(self)->original; });
    def(T, "transactionReceipt", +[](id, SEL) -> id { return autorelease(data_new("offline", 7)); });
    def(T, "error", +[](id self, SEL) -> id {
        if (ext_get<TxExt>(self)->state != 2) return nullptr;
        return send_cls(class_named("NSError"), "errorWithDomain:code:userInfo:", str("SKErrorDomain"), 0L, static_cast<id>(nullptr));
    });
    def(T, "downloads", +[](id, SEL) -> id { return arr({}); });
    def_class("SKStoreProductViewController", "UIViewController");
}

// Unity's Apple.GameKit package does not message Objective-C: it P/Invokes a small C plugin whose symbols
// (_GKAccessPoint_GetShared and friends) are undefined imports of UnityFramework. An unresolved import answers 0, so
// Apple.GameKit.GKAccessPoint.Shared was null and Menu_TitleMenu.OnDidShow dereferenced it. Answer the C API instead.
static id g_gk_access_point = nullptr;
static long g_gk_access_point_location = 0;
static id g_gk_local_player = nullptr;   // GKLocalPlayer, for the plugin's _GKLocalPlayer_GetLocal

// Whether an address the guest handed us as a callback really is code: a plugin may pass its player object first, and
// calling that would fault instead of completing the login.
void* block_invoke_ptr(id b);   // app_runtime.cpp: a block's invoke pointer (guest code for guest blocks)
// A block layout can only be read when the pointer is mapped readable; the plugin passes the loader's fake-nil object
// (0x8000000000000001) first, and dereferencing that was a SIGSEGV at address 0.
static bool is_readable_address(void* p) {
    const auto target = reinterpret_cast<uintptr_t>(p);
    if (target < 0x10000 || target >= 0x0000800000000000ULL) return false;
    std::FILE* f = std::fopen("/proc/self/maps", "r");
    if (!f) return false;
    char line[512];
    bool readable = false;
    while (std::fgets(line, sizeof line, f)) {
        unsigned long long lo = 0, hi = 0;
        char perms[8] = {};
        if (std::sscanf(line, "%llx-%llx %7s", &lo, &hi, perms) != 3) continue;
        if (target >= lo && target < hi) { readable = perms[0] == 'r'; break; }
    }
    std::fclose(f);
    return readable;
}
static bool is_code_address(void* p) {
    if (!p || reinterpret_cast<uintptr_t>(p) < 0x1000) return false;
    std::FILE* f = std::fopen("/proc/self/maps", "r");
    if (!f) return false;
    char line[512];
    bool code = false;
    const auto target = reinterpret_cast<uintptr_t>(p);
    while (std::fgets(line, sizeof line, f)) {
        unsigned long long lo = 0, hi = 0;
        char perms[8] = {};
        if (std::sscanf(line, "%llx-%llx %7s", &lo, &hi, perms) != 3) continue;
        if (target >= lo && target < hi) { code = perms[2] == 'x'; break; }
    }
    std::fclose(f);
    return code;
}
struct GkFrame { double x, y, width, height; };

static void init_services() {
    void* nil_v = nullptr;
    (void)nil_v;
    // GameKit
    Class LP = def_class("GKLocalPlayer", "NSObject");
    static id local = alloc(LP);
    g_gk_local_player = local;
    defc(LP, "localPlayer", +[](id, SEL) -> id { return local; });
    def(LP, "isAuthenticated", +[](id, SEL) -> bool { return false; });
    def(LP, "authenticated", +[](id, SEL) -> bool { return false; });
    def(LP, "playerID", +[](id, SEL) -> id { return nullptr; });
    def(LP, "alias", +[](id, SEL) -> id { return nullptr; });
    def(LP, "displayName", +[](id, SEL) -> id { return nullptr; });
    def(LP, "setAuthenticateHandler:", +[](id, SEL, id block) {
        // tell the game authentication failed, as a signed-out device would
        if (!block) return;
        extern void* app_block_copy_public(id); (void)app_block_copy_public;
    });
    def(LP, "authenticateHandler", +[](id, SEL) -> id { return nullptr; });
    def(LP, "authenticateWithCompletionHandler:", +[](id, SEL, id) {});
    def(LP, "loadFriendsWithCompletionHandler:", +[](id, SEL, id) {});
    def(LP, "registerListener:", +[](id, SEL, id) {});
    // GKAccessPoint: the game touches it as soon as a menu finishes showing (Menu_TitleMenu.OnDidShow) and dereferences
    // the result, so a nil shared instance was a NullReferenceException in managed code. Hand out one inert instance.
    Class GKP = def_class("GKAccessPoint", "NSObject");
    static id access_point = alloc(GKP);
    g_gk_access_point = access_point;
    auto access_point_shared = +[](id, SEL) -> id {
        if (getenv("LOADER_SERVICES_LOG")) fprintf(stderr, "[SVC] GKAccessPoint shared -> %p\n", static_cast<void*>(access_point));
        return access_point;
    };
    defc(GKP, "sharedAccessPoint", access_point_shared);
    defc(GKP, "shared", access_point_shared);   // Swift's `shared` reaches ObjC under either name depending on the SDK
    def(GKP, "isActive", +[](id, SEL) -> bool { return false; });
    def(GKP, "setActive:", +[](id, SEL, bool) {});
    def(GKP, "setIsActive:", +[](id, SEL, bool) {});
    def(GKP, "location", +[](id, SEL) -> long { return 0; });
    def(GKP, "setLocation:", +[](id, SEL, long) {});
    def(GKP, "isPresentingGameCenter", +[](id, SEL) -> bool { return false; });
    def(GKP, "triggerAccessPointWithHandler:", +[](id, SEL, id) {});
    def(GKP, "triggerAccessPointWithState:handler:", +[](id, SEL, long, id) {});
    def_class("GKGameCenterViewController", "UIViewController");
    Class GKS = def_class("GKScore", "NSObject");
    def(GKS, "initWithLeaderboardIdentifier:", +[](id self, SEL, id) -> id { return self; });
    def(GKS, "initWithCategory:", +[](id self, SEL, id) -> id { return self; });
    def(GKS, "setValue:", +[](id, SEL, long long) {});
    def(GKS, "reportScoreWithCompletionHandler:", +[](id, SEL, id) {});
    defc(GKS, "reportScores:withCompletionHandler:", +[](id, SEL, id, id) {});
    Class GKA = def_class("GKAchievement", "NSObject");
    def(GKA, "initWithIdentifier:", +[](id self, SEL, id) -> id { return self; });
    def(GKA, "setPercentComplete:", +[](id, SEL, double) {});
    def(GKA, "reportAchievementWithCompletionHandler:", +[](id, SEL, id) {});
    defc(GKA, "reportAchievements:withCompletionHandler:", +[](id, SEL, id, id) {});
    for (const char* n : {"GKMatchRequest", "GKTurnBasedMatchmakerViewController", "GKTurnBasedEventHandler", "GKPlayer", "GKLeaderboard", "GKAchievementViewController",
                          "GKLeaderboardViewController", "GKMatchmakerViewController"})
        def_class(n, "NSObject");

    init_storekit();

    // iAd / ads (Chartboost, Flurry, AdColony et al. are the guest's own classes; leave them to run, but neuter
    // the Apple ad classes they may fall back to)
    Class ADB = def_class("ADBannerView", "UIView");
    def(ADB, "setDelegate:", +[](id, SEL, id) {});
    def(ADB, "isBannerLoaded", +[](id, SEL) -> bool { return false; });
    def_class("ADInterstitialAd", "NSObject");

    // MessageUI / social share controllers: unavailable
    Class MFM = def_class("MFMailComposeViewController", "UIViewController");
    defc(MFM, "canSendMail", +[](id, SEL) -> bool { return false; });
    Class MFMsg = def_class("MFMessageComposeViewController", "UIViewController");
    defc(MFMsg, "canSendText", +[](id, SEL) -> bool { return false; });
    Class SLC = def_class("SLComposeViewController", "UIViewController");
    defc(SLC, "isAvailableForServiceType:", +[](id, SEL, id) -> bool { return false; });
    defc(SLC, "composeViewControllerForServiceType:", +[](id self, SEL, id) -> id { return autorelease(alloc(reinterpret_cast<Class>(self))); });

    // MPMusicPlayer / MediaPlayer movie player: no media
    Class MP = def_class("MPMoviePlayerController", "NSObject");
    def(MP, "initWithContentURL:", +[](id self, SEL, id) -> id { return self; });
    for (const char* s : {"play", "stop", "pause", "prepareToPlay"}) def(MP, s, +[](id, SEL) {});
    def(MP, "view", +[](id, SEL) -> id { return autorelease(send(send_cls(class_named("UIView"), "alloc"), "initWithFrame:", CGRect{{0, 0}, {0, 0}})); });
    def(MP, "setControlStyle:", +[](id, SEL, long) {});
    def(MP, "setScalingMode:", +[](id, SEL, long) {});

    // Reachability wrappers built on SCNetworkReachability already return reachable; some games use a bundled
    // Reachability class (their own) and ask the shared instance — leave those to the guest's code.
}

// ---------------------------------------------------------------------------------------------------------------
// bits of libSystem the game may reach that bionic lacks or names differently are handled by the loader; here we
// only add a few Darwin-named helpers the app layer itself wants callable by name.
// ---------------------------------------------------------------------------------------------------------------
extern "C" void app_th_appendFormat();                     // app_foundation.cpp: thunks that collect Darwin variadic arguments
extern "C" void app_th_cfCreateWithFormat();

void init_misc() {
    g_cfbundle = send_cls(class_named("NSBundle"), "mainBundle");
    init_coremotion();
    init_services();
}

void register_misc_symbols(std::unordered_map<std::string, void*>& m) {
    auto r = [&](const char* n, auto f) { m[n] = reinterpret_cast<void*>(f); };
    // Apple.GameKit native plugin: the access point is inert, but every member has to answer so the managed side
    // never dereferences a null game-center object.
    r("_GKAccessPoint_GetShared", +[]() -> id { return g_gk_access_point; });
    // Unity's GameCenter plugin. JellyCar's startup sequence logs into Game Center before it installs its save-file
    // provider and leaves its boot scene, and the login only ends through this callback: unanswered, the game sits on
    // its loading card until the host force-advances the scene, which skips the provider setup and every save load
    // then fails with FileResult.NoHandler. Answer as a device with no Game Center account does (false, an error).
    // The plugin's C API is Authenticate(player, callback, context): callback is the native entry point of a managed
    // delegate (it forwards to Apple.GameKit.GKLocalPlayer::OnAuthenticate, which wraps its second argument as the
    // native player handle and invokes the continuation stored in `context`), so the delegate object arrives in the
    // third register and the old two-argument handler silently dropped it.
    r("_GKLocalPlayer_Authenticate", +[](void* a0, void* a1, void* a2, void* a3) {
        if (getenv("LOADER_SERVICES_LOG"))
            fprintf(stderr, "[SVC] GKLocalPlayer authenticate a0=%p a1=%p a2=%p a3=%p\n", a0, a1, a2, a3);
        void* code = is_code_address(a1) ? a1 : (is_code_address(a2) ? a2 : (is_code_address(a3) ? a3 : nullptr));
        // the delegate/continuation the plugin has to hand back: the first readable, non-code argument
        id context = nullptr;
        for (void* c : {a2, a3}) {
            if (is_readable_address(c) && !is_code_address(c)) { context = reinterpret_cast<id>(c); break; }
        }
        if (code && context) {
            if (getenv("LOADER_SERVICES_LOG"))
                fprintf(stderr, "[SVC] GKLocalPlayer authenticate -> call callback %p context=%p player=null\n",
                        code, static_cast<void*>(context));
            // (context, GKLocalPlayer*): a null player is the signed-out answer and completes the await.
            reinterpret_cast<void (*)(id, id)>(code)(context, nullptr);
            return;
        }
        if (code && is_code_address(a1)) {
            if (getenv("LOADER_SERVICES_LOG"))
                fprintf(stderr, "[SVC] GKLocalPlayer authenticate -> call callback without context %p\n", code);
            reinterpret_cast<void (*)(id, id)>(code)(nullptr, nullptr);
            return;
        }
        if (getenv("LOADER_SERVICES_LOG"))
            fprintf(stderr, "[SVC] GKLocalPlayer authenticate -> no callback found\n");
    });
    r("_GKLocalPlayer_GetIsAuthenticated", +[]() -> bool { return false; });
    r("_GKLocalPlayer_GetLocal", +[]() -> id { return g_gk_local_player; });
    r("_GKLocalPlayer_GetIsUnderage", +[]() -> bool { return false; });
    r("_GKLocalPlayer_GetIsMultiplayerGamingRestricted", +[]() -> bool { return true; });
    r("_GKLocalPlayer_GetIsPersonalizedCommunicationRestricted", +[]() -> bool { return true; });
    r("_GKAccessPoint_GetLocation", +[]() -> long { return g_gk_access_point_location; });
    r("_GKAccessPoint_SetLocation", +[](long v) { g_gk_access_point_location = v; });
    r("_GKAccessPoint_GetIsActive", +[]() -> bool { return false; });
    r("_GKAccessPoint_SetIsActive", +[](bool) {});
    r("_GKAccessPoint_GetIsPresentingGameCenter", +[]() -> bool { return false; });
    r("_GKAccessPoint_GetIsVisible", +[]() -> bool { return false; });
    r("_GKAccessPoint_GetShowHighlights", +[]() -> bool { return false; });
    r("_GKAccessPoint_SetShowHighlights", +[](bool) {});
    r("_GKAccessPoint_Trigger", +[](long, id) {});
    r("_GKAccessPoint_GetFrameInScreenCoordinates", +[]() -> GkFrame { return GkFrame{0, 0, 0, 0}; });
    r("_GKAccessPoint_GetFrameInUnitCoordinates", +[]() -> GkFrame { return GkFrame{0, 0, 0, 0}; });
    // CoreFoundation
    // kCFBooleanTrue/False are CFBooleanRef globals; toll-free bridging makes the NSNumber singletons stand in.
    static id cf_true = num_b(true), cf_false = num_b(false);
    m["_kCFBooleanTrue"] = &cf_true;
    m["_kCFBooleanFalse"] = &cf_false;
    r("_CFRetain", &cf_retain);
    r("_CFRelease", &cf_release);
    r("_CFGetRetainCount", &cf_retain_count);
    r("_CFAutorelease", &cf_autorelease);
    r("_CFHash", &cf_hash);
    r("_CFEqual", &cf_equal);
    r("_CFCopyDescription", &cf_copy_description);
    r("_CFGetTypeID", &cf_get_type_id);
    r("_CFStringGetTypeID", +[]() -> long { return kTidString; });
    r("_CFDictionaryGetTypeID", +[]() -> long { return kTidDict; });
    r("_CFArrayGetTypeID", +[]() -> long { return kTidArray; });
    r("_CFDataGetTypeID", +[]() -> long { return kTidData; });
    r("_CFNumberGetTypeID", +[]() -> long { return kTidNumber; });
    r("_CFBooleanGetTypeID", +[]() -> long { return kTidBool; });
    r("_CFDateGetTypeID", +[]() -> long { return kTidDate; });
    r("_CFURLGetTypeID", +[]() -> long { return kTidURL; });
    r("_CFSetGetTypeID", +[]() -> long { return kTidSet; });
    r("_CFNullGetTypeID", +[]() -> long { return kTidNull; });
    r("_CFUUIDGetTypeID", +[]() -> long { return kTidUUID; });
    r("_CFMakeCollectable", +[](id o) -> id { return o; });
    r("_CFPropertyListCreateDeepCopy", &cf_property_list_deep_copy);
    r("_CFURLCreateStringByReplacingPercentEscapes", &cf_url_unescape);
    r("_CFURLCreateStringByReplacingPercentEscapesUsingEncoding", &cf_url_unescape);
    r("_CFUUIDGetUUIDBytes", &cf_uuid_get_bytes);
    r("_CFStringGetLength", &cf_string_get_length);
    // The Core Foundation form of the same lookup NSBundle answers, over the tables parsed from the bundle's .lproj
    // directories (binary plist and old-style ASCII alike).
    extern id cf_bundle_copy_localized_string(id, id, id, id);
    r("_CFBundleCopyLocalizedString", &cf_bundle_copy_localized_string);
    r("_CFStringGetCharacterAtIndex", &cf_string_get_char);
    r("_CFStringGetCStringPtr", &cf_string_get_cstr_ptr);
    r("_CFStringGetCString", &cf_string_get_cstr);
    r("_CFStringGetBytes", &cf_string_get_bytes);
    r("_CFStringConvertEncodingToNSStringEncoding", +[](uint32_t cf) -> NSUInteger { return cf_to_ns_encoding(cf); });
    r("_CFStringCreateWithCString", &cf_string_create_with_cstr);
    r("_CFStringCreateWithBytes", &cf_string_create_with_bytes);
    r("_CFStringCreateCopy", &cf_string_create_copy);
    r("_CFStringCreateMutable", &cf_string_create_mutable);
    r("_CFStringAppend", &cf_string_append);
    r("_CFStringAppendFormat", &app_th_appendFormat);
    r("_CFStringCreateWithFormat", &app_th_cfCreateWithFormat);
    r("_CFStringHasPrefix", +[](id s, id p) -> bool { return send<bool>(s, "hasPrefix:", p); });
    r("_CFStringHasSuffix", +[](id s, id p) -> bool { return send<bool>(s, "hasSuffix:", p); });
    r("_CFStringCreateWithSubstring", +[](id, id s, NSRange at) -> id { return retain(send(s, "substringWithRange:", at)); });
    r("_CFStringGetCharactersPtr", +[](id) -> const uint16_t* { return nullptr; });           // "use CFStringGetCharacters"
    r("_CFStringGetMaximumSizeForEncoding", +[](long n, uint32_t encoding) -> long { return n * (encoding == 0x08000100 ? 3 : encoding == 0x100 ? 2 : 1); });
    r("_CFStringAppendCharacters", +[](id s, const uint16_t* c, long n) { send<void>(s, "appendString:", send_cls(class_named("NSString"), "stringWithCharacters:length:", c, static_cast<NSUInteger>(n))); });
    r("_CFNotificationCenterGetLocalCenter", +[]() -> id { return send_cls(class_named("NSNotificationCenter"), "defaultCenter"); });
    r("_CFNetworkCopySystemProxySettings", +[]() -> id { return dict_new(); });
    r("_digittoint", +[](int c) -> int { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : 0; });
    r("_CGRectFromString", +[](id s) -> CGRect { CGRect q{{0, 0}, {0, 0}}; if (sscanf(utf8(s).c_str(), "{{%lf, %lf}, {%lf, %lf}}", &q.origin.x, &q.origin.y, &q.size.width, &q.size.height) != 4) q = {{0, 0}, {0, 0}}; return q; });
    r("_CGSizeFromString", +[](id s) -> CGSize { CGSize z{0, 0}; if (sscanf(utf8(s).c_str(), "{%lf, %lf}", &z.width, &z.height) != 2) z = {0, 0}; return z; });
    r("_NSStringFromCGRect", +[](CGRect q) -> id { char b[160]; snprintf(b, sizeof b, "{{%.17g, %.17g}, {%.17g, %.17g}}", q.origin.x, q.origin.y, q.size.width, q.size.height); return str(b); });
    r("_NSStringFromCGSize", +[](CGSize z) -> id { char b[80]; snprintf(b, sizeof b, "{%.17g, %.17g}", z.width, z.height); return str(b); });
    struct CMTime { int64_t value; int32_t scale; uint32_t flags; int64_t epoch; };
    struct CMTimeRange { CMTime start, length; };
    static auto seconds = [](CMTime t) { return t.flags & 1 && t.scale ? static_cast<double>(t.value) / t.scale : std::nan(""); };
    static auto common = [](CMTime a, CMTime b, int sign) -> CMTime {
        if (!(a.flags & b.flags & 1)) return {0, 0, 0, 0};
        if (a.scale == b.scale) return {a.value + sign * b.value, a.scale, 1, a.epoch};
        const int32_t scale = std::max(a.scale, b.scale);
        return {std::llround((seconds(a) + sign * seconds(b)) * scale), scale, 1, a.epoch};
    };
    r("_CMTimeMake", +[](int64_t v, int32_t s) -> CMTime { return {v, s, 1, 0}; });
    r("_CMTimeMakeWithSeconds", +[](double t, int32_t s) -> CMTime { return {std::llround(t * s), s, 1, 0}; });
    r("_CMTimeGetSeconds", +[](CMTime t) -> double { return seconds(t); });
    r("_CMTimeCompare", +[](CMTime a, CMTime b) -> int32_t { const double x = seconds(a), y = seconds(b); return x < y ? -1 : x > y; });
    r("_CMTimeAdd", +[](CMTime a, CMTime b) -> CMTime { return common(a, b, 1); });
    r("_CMTimeSubtract", +[](CMTime a, CMTime b) -> CMTime { return common(a, b, -1); });
    r("_CMTimeRangeGetEnd", +[](CMTimeRange a) -> CMTime { return common(a.start, a.length, 1); });
    r("_CFStringCompare", &cf_string_compare);
    r("_CFStringGetSystemEncoding", +[]() -> uint32_t { return 0x08000100; });
    r("_CFDictionaryGetValue", &cf_dict_get_value);
    r("_CFDictionaryGetValueIfPresent", &cf_dict_get_value_if);
    r("_CFDictionaryGetCount", &cf_dict_get_count);
    r("_CFDictionaryCreateMutable", &cf_dict_create_mutable);
    r("_CFDictionaryCreate", &cf_dict_create);
    r("_CFDictionarySetValue", &cf_dict_set_value);
    r("_CFDictionaryAddValue", &cf_dict_add_value);
    r("_CFDictionaryRemoveValue", &cf_dict_remove_value);
    r("_CFDictionaryContainsKey", &cf_dict_contains);
    r("_CFArrayCreateMutable", &cf_array_create_mutable);
    r("_CFArrayCreate", &cf_array_create);
    r("_CFArrayGetCount", &cf_array_get_count);
    r("_CFArrayGetValueAtIndex", &cf_array_get_value);
    r("_CFArrayAppendValue", &cf_array_append);
    r("_CFArrayContainsValue", &cf_array_contains);
    r("_CFDataGetBytePtr", &cf_data_get_ptr);
    r("_CFDataGetLength", &cf_data_get_length);
    r("_CFDataCreate", &cf_data_create);
    r("_CFNumberCreate", &cf_number_create);
    r("_CFNumberGetValue", &cf_number_get_value);
    r("_CFNumberIsFloatType", &cf_number_is_float);
    r("_CFBundleGetMainBundle", &cf_bundle_get_main);
    r("_CFBundleGetValueForInfoDictionaryKey", &cf_bundle_get_info_value);
    r("_CFBundleGetInfoDictionary", +[](id) -> id { return info_dictionary(); });
    r("_CFBundleCopyBundleURL", &cf_bundle_copy_bundle_url);
    r("_CFBundleCopyResourcesDirectoryURL", &cf_bundle_copy_resources_url);
    r("_CFBundleCopyResourceURL", &cf_bundle_copy_resource_url);
    r("_CFBundleGetIdentifier", &cf_bundle_get_identifier);
    r("_CFURLCreateWithString", &cf_url_create_with_string);
    r("_CFURLCreateWithFileSystemPath", &cf_url_create_with_path);
    r("_CFURLCreateFromFileSystemRepresentation", &cf_url_create_from_filesystem);
    r("_CFURLCopyPath", &cf_url_copy_path);
    r("_CFURLGetFileSystemRepresentation", &cf_url_get_fs_rep);
    r("_CFURLCreateStringByAddingPercentEscapes", &cf_url_create_string_by_adding_escapes);
    r("_CFRunLoopGetCurrent", &cf_runloop_get_current);
    r("_CFRunLoopGetMain", &cf_runloop_get_main);
    r("_CFRunLoopRun", &cf_runloop_run);
    r("_CFRunLoopRunInMode", &cf_runloop_run_in_mode);
    r("_CFRunLoopAddTimer", &cf_runloop_add_timer);
    r("_CFRunLoopAddSource", &cf_runloop_add_timer);
    r("_CFRunLoopStop", &cf_runloop_stop);
    r("_CFRunLoopWakeUp", &cf_runloop_wakeup);
    r("_CFRunLoopTimerInvalidate", &cf_noop_vp);
    r("_CFPreferencesCopyAppValue", &cf_prefs_copy);
    r("_CFPreferencesSetAppValue", &cf_prefs_set);
    r("_CFPreferencesAppSynchronize", &cf_prefs_sync);
    r("_CFLocaleCopyCurrent", &cf_locale_copy_current);
    r("_CFLocaleGetValue", &cf_locale_get_value);
    r("_CFAbsoluteTimeGetCurrent", &cf_absolute_time);
    r("_CFUUIDCreate", &cf_uuid_create);
    r("_CFUUIDCreateString", &cf_uuid_create_string);
    r("_CFTimeZoneCopySystem", &cf_timezone_copy_system);
    r("_CFStreamCreateBoundPair", &cf_stream_pair);
    r("_CFReadStreamOpen", &cf_stream_open);
    r("_CFWriteStreamOpen", &cf_stream_open);
    r("_CFReadStreamSetProperty", &cf_stream_set_prop);
    r("_CFWriteStreamSetProperty", &cf_stream_set_prop);
    // Security
    r("_SecItemCopyMatching", &sec_item_copy);
    r("_SecItemAdd", &sec_item_add);
    r("_SecItemUpdate", &sec_item_update);
    r("_SecItemDelete", &sec_item_delete);
    r("_SecTrustEvaluate", &sec_trust_evaluate);
    r("_SecTrustSetAnchorCertificates", &sec_zero);
    r("_SecTrustSetAnchorCertificatesOnly", &sec_zero);
    r("_SecCertificateCreateWithData", +[](void*, id) -> void* { return nullptr; });
    r("_SecRandomCopyBytes", &sec_random);
    // SystemConfiguration
    r("_SCNetworkReachabilityCreateWithName", &scr_create_with_name);
    r("_SCNetworkReachabilityCreateWithAddress", &scr_create_with_address);
    r("_SCNetworkReachabilityGetFlags", &scr_get_flags);
    r("_SCNetworkReachabilitySetCallback", &scr_set_callback);
    r("_SCNetworkReachabilityScheduleWithRunLoop", &scr_schedule);
    r("_SCNetworkReachabilityUnscheduleFromRunLoop", &scr_unschedule);
    r("_SCNetworkReachabilitySetDispatchQueue", &scr_set_dispatch);
    // CF string-constant globals the guest reads (NSString* bridged)
    auto cfstr = [&](const char* n, const char* v) { id* slot = new id; *slot = str_new(v); m[std::string("_") + n] = slot; };
    cfstr("kCFRunLoopDefaultMode", "kCFRunLoopDefaultMode");
    cfstr("kCFRunLoopCommonModes", "kCFRunLoopCommonModes");
    cfstr("kCFBundleVersionKey", "CFBundleVersion");
    cfstr("kCFBundleIdentifierKey", "CFBundleIdentifier");
    cfstr("kCFBundleNameKey", "CFBundleName");
    cfstr("kCFBundleExecutableKey", "CFBundleExecutable");
    cfstr("kCFLocaleCountryCode", "kCFLocaleCountryCode");
    cfstr("kCFLocaleLanguageCode", "kCFLocaleLanguageCode");
    cfstr("kCFLocaleCurrencyCode", "kCFLocaleCurrencyCode");
    cfstr("kCFLocaleScriptCode", "kCFLocaleScriptCode");
    // keychain / Security constant keys (NSString-keyed dictionaries)
    for (const char* n : {"kSecClass", "kSecClassGenericPassword", "kSecClassInternetPassword", "kSecAttrAccount", "kSecAttrService", "kSecAttrGeneric",
                          "kSecAttrAccessGroup", "kSecAttrAccessible", "kSecAttrAccessibleWhenUnlocked", "kSecAttrAccessibleAfterFirstUnlock",
                          "kSecAttrAccessibleAlways", "kSecValueData", "kSecReturnData", "kSecReturnAttributes", "kSecReturnRef", "kSecMatchLimit",
                          "kSecMatchLimitOne", "kSecMatchLimitAll", "kSecAttrLabel", "kSecAttrDescription", "kSecAttrSynchronizable"}) {
        // the first character after 'kSec' encodes the kind so the keychain matcher can tell keys apart
        std::string key = n[4] == 'C' ? "clas" : std::string("a") + static_cast<char>(tolower(n[4])) + static_cast<char>(tolower(n[5]));
        if (!std::strcmp(n, "kSecValueData")) key = "v_Data";
        else if (!std::strcmp(n, "kSecReturnData")) key = "r_Data";
        else if (!std::strcmp(n, "kSecReturnAttributes")) key = "r_Attributes";
        else if (!std::strcmp(n, "kSecReturnRef")) key = "r_Ref";
        else if (!std::strcmp(n, "kSecMatchLimit")) key = "m_Limit";
        else if (!std::strcmp(n, "kSecMatchLimitOne")) key = "m_LimitOne";
        else if (!std::strcmp(n, "kSecMatchLimitAll")) key = "m_LimitAll";
        else if (!std::strcmp(n, "kSecClass")) key = "aclass";
        else if (!std::strncmp(n, "kSecClass", 9)) key = std::string("class_") + (n + 9);
        else if (!std::strcmp(n, "kSecAttrAccount")) key = "acct";
        else if (!std::strcmp(n, "kSecAttrService")) key = "svce";
        else if (!std::strcmp(n, "kSecAttrGeneric")) key = "gena";
        else if (!std::strncmp(n, "kSecAttrAccessible", 18)) key = "pdmn";
        else if (!std::strncmp(n, "kSecAttr", 8)) key = std::string("a_") + (n + 8);
        id* slot = new id;
        *slot = str_new(key.c_str());
        m[std::string("_") + n] = slot;
    }
}

}  // namespace app
