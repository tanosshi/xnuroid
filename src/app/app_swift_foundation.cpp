// The Swift half of Foundation for apps running on the iOS Swift runtime: value types (Date, UUID, URL, Data, Locale,
// Calendar, ...), String helpers and the bridging between Swift collections and the loader's Objective-C Foundation.
//
// Apart from Date (a Double), UUID (16 bytes) and Data (a frozen two-word enum), these types are resilient: an app only
// learns their size from metadata, so each is carried as one retained reference to its Objective-C counterpart.
#include <algorithm>
#include <cmath>

#include "app_swift_abi.hpp"

namespace app::swift {

std::unordered_map<std::string, void*>& overlay() {
    static auto* m = new std::unordered_map<std::string, void*>;
    return *m;
}

// ---- String ----
// Second word, high nibble: 8 immortal, 4 bridged (large) / ASCII (small), 2 small, 1 foreign. First word of a large
// string: bit 60 says the UTF-8 is tail-allocated at object + 32, else the object is a __SharedStringStorage.
std::string text(String s) {
    const uint64_t d = s.object >> 60;
    if (d & 2) {
        char b[16];
        std::memcpy(b, &s, 16);
        return std::string(b, (s.object >> 56) & 15);
    }
    const uintptr_t p = s.object & 0x0FFFFFFFFFFFFFFFull;
    const size_t n = s.count & 0xFFFFFFFFFFFFull;
    if (!p) return "";
    if (d & 4 && !(s.count >> 60 & 1)) return utf8(reinterpret_cast<id>(p));
    if (s.count >> 60 & 1) return std::string(reinterpret_cast<const char*>(p + 32), n);
    return std::string(*reinterpret_cast<const char* const*>(p + 24), n);
}
String make(const std::string& s) {
    static auto fn = runtime<SWIFTCC String (*)(const char*, size_t)>("_$sSS18_uncheckedFromUTF8ySSSRys5UInt8VGFZ");
    return fn(s.data(), s.size());
}
void release_string(String s) {
    static auto fn = runtime<void (*)(uint64_t)>("_swift_bridgeObjectRelease");
    fn(s.object);
}
static std::string take(String s) { std::string t = text(s); release_string(s); return t; }
static Meta string_type() { static Meta m = meta("_$sSSN"); return m; }
std::string text_of(const void* v, Meta type) {
    if (type == string_type()) return text(*static_cast<const String*>(v));
    const auto& sub = *static_cast<const Substring*>(v);
    const std::string base = text(sub.base);
    const size_t a = std::min<size_t>(sub.start >> 16, base.size()), b = std::min<size_t>(sub.end >> 16, base.size());
    return base.substr(a, b > a ? b - a : 0);
}
static id own(id o) { return retain(o); }
static id& ref(void* p) { return *static_cast<id*>(p); }
static id ref(const void* p) { return *static_cast<id const*>(p); }

constexpr uintptr_t kStruct = 0x200, kExistential = 0x303, kObjCWrapper = 0x305;
// An existential limited to classes (bit 31 of its flags is clear) is one reference and its witness tables; AnyObject has none.
static bool class_existential(Meta t) { return t[0] == kExistential && !(t[1] & 0x80000000); }
static bool holds_object(Meta t) { return t[0] > 0x7ff || t[0] == 0 || t[0] == kObjCWrapper || (class_existential(t) && !(t[1] & 0xffffff)); }

// ---- Data ----
// __DataStorage is a native Swift class the app allocates itself (size from metadata) and initializes through us.
struct Storage { Meta isa; uint64_t refs; uint8_t* bytes; size_t length, capacity; intptr_t offset; };
static SWIFTCC void storage_destroy(SELF Storage* self) {
    static auto dealloc = runtime<void (*)(void*, size_t, size_t)>("_swift_deallocClassInstance");
    free(self->bytes);
    dealloc(self, sizeof(Storage), 15);
}
static SWIFTCC void plain_destroy(SELF uintptr_t* self) {
    static auto dealloc = runtime<void (*)(void*, size_t, size_t)>("_swift_deallocClassInstance");
    dealloc(self, reinterpret_cast<const uint32_t*>(self[0])[12], 15);
}
Meta native_class(const char* mangled, size_t size, void* destroy, const void* descriptor) {
    auto* ro = static_cast<uint32_t*>(calloc(1, 72));   // class_ro_t: a Swift root with no methods of its own
    auto* d = static_cast<uintptr_t*>(calloc(24, 8));
    ro[0] = 0x80 | 2;
    ro[1] = ro[2] = static_cast<uint32_t>(size);
    *reinterpret_cast<const char**>(&ro[6]) = mangled;
    const uintptr_t root = reinterpret_cast<uintptr_t>(darwin_dylib::symbol("_OBJC_CLASS_$__TtCs12_SwiftObject"));
    d[0] = reinterpret_cast<uintptr_t>(destroy ? destroy : reinterpret_cast<void*>(&plain_destroy));
    d[1] = reinterpret_cast<uintptr_t>(darwin_dylib::symbol("_$sBoWV"));
    d[2] = *reinterpret_cast<const uintptr_t*>(root);
    d[3] = root;
    d[6] = reinterpret_cast<uintptr_t>(ro) | 2;
    auto* w = reinterpret_cast<uint32_t*>(&d[7]);
    w[0] = 2;                                           // uses Swift refcounting
    w[2] = static_cast<uint32_t>(size);
    w[3] = 15;
    w[4] = 24 * 8;
    w[5] = 16;
    d[10] = reinterpret_cast<uintptr_t>(descriptor);
    return reinterpret_cast<Meta>(&d[2]);
}
static Meta storage_type() {
    static Meta m = native_class("_TtC10Foundation13__DataStorage", sizeof(Storage), reinterpret_cast<void*>(&storage_destroy));
    return m;
}
static Storage* storage_init(Storage* s, const void* p, size_t n) {
    s->bytes = static_cast<uint8_t*>(malloc(n ? n : 1));
    if (p) std::memcpy(s->bytes, p, n); else std::memset(s->bytes, 0, n);
    s->length = s->capacity = n;
    s->offset = 0;
    return s;
}
Data make_data(const void* p, size_t n) {
    if (!n) return {0, 0xC000000000000000ull};
    if (n <= 14) {
        Data d{0, 0};
        std::memcpy(&d, p, n);
        d.w1 |= static_cast<uint64_t>(n) << 48;
        return d;
    }
    static auto alloc_object = runtime<Storage* (*)(Meta, size_t, size_t)>("_swift_allocObject");
    Storage* s = storage_init(alloc_object(storage_type(), sizeof(Storage), 15), p, n);
    return {static_cast<uint64_t>(n) << 32, reinterpret_cast<uint64_t>(s) | 1ull << 62};
}
std::string bytes_of(Data d) {
    const unsigned tag = d.w1 >> 62;
    if (tag == 0) return std::string(reinterpret_cast<const char*>(&d), std::min<size_t>((d.w1 >> 48) & 0xff, 14));
    if (tag == 3) return "";
    const auto* s = reinterpret_cast<const Storage*>(d.w1 & 0x3FFFFFFFFFFFFFFFull);
    int64_t a = static_cast<int32_t>(d.w0), b = static_cast<int32_t>(d.w0 >> 32);
    if (tag == 2) { const auto* r = reinterpret_cast<const int64_t*>(d.w0); a = r[2]; b = r[3]; }
    return std::string(reinterpret_cast<const char*>(s->bytes) + (a - s->offset), static_cast<size_t>(b - a));
}
static id data_object(Data d) { const std::string b = bytes_of(d); return autorelease(data_new(b.data(), b.size())); }
static Data data_value(id o) { return o ? make_data(data_bytes(o), data_len(o)) : kNoData; }

SWIFT_FN("_$s10Foundation13__DataStorageCMa", Data, uintptr_t) { return {reinterpret_cast<uint64_t>(storage_type()), 0}; }
SWIFT_FN("_$s10Foundation13__DataStorageC6_bytesSvSgvg", void*, SELF Storage* s) { return s->bytes; }
SWIFT_FN("_$s10Foundation13__DataStorageC7_offsetSivg", intptr_t, SELF Storage* s) { return s->offset; }
SWIFT_FN("_$s10Foundation13__DataStorageC7_lengthSivg", size_t, SELF Storage* s) { return s->length; }
SWIFT_FN("_$s10Foundation13__DataStorageC5bytes6lengthACSVSg_Sitcfc", Storage*, const void* p, size_t n, SELF Storage* s) { return storage_init(s, p, n); }
SWIFT_FN("_$s10Foundation13__DataStorageC6lengthACSi_tcfc", Storage*, size_t n, SELF Storage* s) { return storage_init(s, nullptr, n); }
SWIFT_FN("_$s10Foundation4DataV19_bridgeToObjectiveCSo6NSDataCyF", id, Data d) { return own(data_object(d)); }
SWIFT_FN("_$s10Foundation4DataV36_unconditionallyBridgeFromObjectiveCyACSo6NSDataCSgFZ", Data, id o) { return o ? data_value(o) : make_data(nullptr, 0); }
SWIFT_FN("_$s10Foundation4DataV19base64EncodedString7optionsSSSo27NSDataBase64EncodingOptionsV_tF", String, long o, Data d) { return make(send(data_object(d), "base64EncodedStringWithOptions:", o)); }
SWIFT_FN("_$s10Foundation4DataV13base64Encoded7optionsACSgSSh_So27NSDataBase64DecodingOptionsVtcfC", Data, String s, long o) {
    id d = send(send_cls(class_named("NSData"), "alloc"), "initWithBase64EncodedString:options:", str(take(s)), o);
    const Data r = data_value(d);
    release(d);
    return r;
}
SWIFT_FN("_$s10Foundation4DataV11descriptionSSvg", String, Data d) { return make(std::to_string(bytes_of(d).size()) + " bytes"); }

// ---- errors ----
// An NSError is itself a valid Error box on Darwin.
static id make_error(const char* domain, long code, const std::string& what) {
    id info = autorelease(dict_new());
    dict_set(info, "NSLocalizedDescription", str(what));
    return send(class_named("NSError") ? cls_obj(class_named("NSError")) : nullptr, "errorWithDomain:code:userInfo:", str(domain), code, info);
}
SWIFT_FN("_$s10Foundation22_convertErrorToNSErrorySo0E0Cs0C0_pF", id, id e) {
    if (e && has_header(e) && is_kind(e, "NSError")) return own(e);
    return own(make_error("SwiftError", 1, "The operation couldn't be completed."));
}
SWIFT_FN("_$s10Foundation22_convertNSErrorToErrorys0E0_pSo0C0CSgF", id, id e) { return own(e ? e : make_error("Foundation._GenericObjCError", 0, "")); }
SWIFT_FN("_$ss5ErrorP10FoundationE20localizedDescriptionSSvg", String, Meta type, void*, SELF const void* self) {
    static auto name = runtime<SWIFTCC String (*)(Meta, bool)>("_$ss9_typeName_9qualifiedSSypXp_SbtF");
    if (holds_object(type) && is_kind(ref(self), "NSError")) return make(utf8(send(ref(self), "localizedDescription")));
    return make("The operation couldn't be completed. (" + take(name(type, true)) + ")");
}
id unavailable_error() { return own(make_error("NSURLErrorDomain", -1009, "The service is unavailable.")); }

// NSError: Error, the conformance the runtime looks up by name. "#n" is the n-th witness.
SWIFT_FN("_$sSo10CFErrorRefas5Error10FoundationMc#1", String, Meta, void*, SELF id* e) { return make(utf8(send(*e, "domain"))); }
SWIFT_FN("_$sSo10CFErrorRefas5Error10FoundationMc#2", long, Meta, void*, SELF id* e) { return send<long>(*e, "code"); }
SWIFT_FN("_$sSo10CFErrorRefas5Error10FoundationMc#3", id, Meta, void*, SELF id* e) { return own(send(*e, "userInfo")); }
SWIFT_FN("_$sSo10CFErrorRefas5Error10FoundationMc#4", id, Meta, void*, SELF id* e) { return own(*e); }
SWIFT_FN("_$s10Foundation4DataV10contentsOf7optionsAcA3URLVh_So20NSDataReadingOptionsVtKcfC", Data, const void* url, long, SELF void*, THROWS id* error) {
    std::string b;
    const std::string path = utf8(send(ref(url), "path"));
    if (read_file(path, b)) return make_data(b.data(), b.size());
    *error = own(make_error("NSCocoaErrorDomain", 260, "The file couldn't be opened because there is no such file."));
    return {0, 0};
}
SWIFT_FN("_$s10Foundation4DataV5write2to7optionsyAA3URLV_So20NSDataWritingOptionsVtKF", void, const void* url, long, Data d, SELF void*, THROWS id* error) {
    if (!send<bool>(data_object(d), "writeToFile:atomically:", send(ref(url), "path"), true))
        *error = own(make_error("NSCocoaErrorDomain", 512, "The file couldn't be saved."));
}

// ---- Date ----
static double now_ref() {
    timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return static_cast<double>(t.tv_sec) + t.tv_nsec * 1e-9 - 978307200.0;
}
struct OptionalDate { double value; uint8_t none; };
SWIFT_FN("_$s10Foundation4DateVACycfC", void, OUT double* r) { *r = now_ref(); }
SWIFT_FN("_$s10Foundation4DateV3nowACvgZ", void, OUT double* r) { *r = now_ref(); }
SWIFT_FN("_$s10Foundation4DateV11distantPastACvgZ", void, OUT double* r) { *r = -63114076800.0; }
SWIFT_FN("_$s10Foundation4DateV13distantFutureACvgZ", void, OUT double* r) { *r = 63113904000.0; }
SWIFT_FN("_$s10Foundation4DateV17timeIntervalSinceySdACF", double, const double* o, SELF const double* s) { return *s - *o; }
SWIFT_FN("_$s10Foundation4DateV20timeIntervalSinceNowSdvg", double, SELF const double* s) { return *s - now_ref(); }
SWIFT_FN("_$s10Foundation4DateV21timeIntervalSince1970Sdvg", double, SELF const double* s) { return *s + 978307200.0; }
SWIFT_FN("_$s10Foundation4DateV21timeIntervalSince1970ACSd_tcfC", void, OUT double* r, double t) { *r = t - 978307200.0; }
SWIFT_FN("_$s10Foundation4DateV026timeIntervalSinceReferenceB0Sdvg", double, SELF const double* s) { return *s; }
SWIFT_FN("_$s10Foundation4DateV026timeIntervalSinceReferenceB0SdvgZ", double) { return now_ref(); }
SWIFT_FN("_$s10Foundation4DateV18addingTimeIntervalyACSdF", void, OUT double* r, double t, SELF const double* s) { *r = *s + t; }
SWIFT_FN("_$s10Foundation4DateV8advanced2byACSd_tF", void, OUT double* r, double t, SELF const double* s) { *r = *s + t; }
SWIFT_FN("_$s10Foundation4DateV2eeoiySbAC_ACtFZ", bool, const double* a, const double* b) { return *a == *b; }
SWIFT_FN("_$s10Foundation4DateV1loiySbAC_ACtFZ", bool, const double* a, const double* b) { return *a < *b; }
SWIFT_FN("_$s10Foundation4DateV1goiySbAC_ACtFZ", bool, const double* a, const double* b) { return *a > *b; }
static id date_object(double t) { return send_cls(class_named("NSDate"), "dateWithTimeIntervalSinceReferenceDate:", t); }
SWIFT_FN("_$s10Foundation4DateV19_bridgeToObjectiveCSo6NSDateCyF", id, SELF const double* s) { return own(date_object(*s)); }
SWIFT_FN("_$s10Foundation4DateV36_unconditionallyBridgeFromObjectiveCyACSo6NSDateCSgFZ", void, OUT double* r, id d) { *r = d ? send<double>(d, "timeIntervalSinceReferenceDate") : 0; }
SWIFT_FN("_$s10Foundation4DateV11descriptionSSvg", String, SELF const double* s) { return make(describe(date_object(*s))); }

// ---- UUID ----
struct UUID { uint8_t b[16]; };
static std::string uuid_text(const UUID& u) {
    char s[37];
    const uint8_t* b = u.b;
    std::snprintf(s, sizeof s, "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X", b[0], b[1], b[2], b[3], b[4], b[5],
                  b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
    return s;
}
static bool uuid_parse(const std::string& s, UUID& u) {
    if (s.size() != 36) return false;
    size_t n = 0;
    for (size_t i = 0; i < 36;) {
        if (i == 8 || i == 13 || i == 18 || i == 23) { if (s[i++] != '-') return false; continue; }
        if (!isxdigit(static_cast<uint8_t>(s[i])) || !isxdigit(static_cast<uint8_t>(s[i + 1]))) return false;
        u.b[n++] = static_cast<uint8_t>(std::stoi(s.substr(i, 2), nullptr, 16));
        i += 2;
    }
    return n == 16;
}
SWIFT_FN("_$s10Foundation4UUIDVACycfC", void, OUT UUID* r) { arc4random_buf(r, 16); r->b[6] = (r->b[6] & 15) | 0x40; r->b[8] = (r->b[8] & 0x3f) | 0x80; }
SWIFT_FN("_$s10Foundation4UUIDV10uuidStringSSvg", String, SELF const UUID* s) { return make(uuid_text(*s)); }
SWIFT_FN("_$s10Foundation4UUIDV10uuidStringACSgSSh_tcfC", void, OUT uint8_t* r, String s) { UUID u{}; r[16] = !uuid_parse(take(s), u); std::memcpy(r, &u, 16); }
SWIFT_FN("_$s10Foundation4UUIDV2eeoiySbAC_ACtFZ", bool, const UUID* a, const UUID* b) { return !std::memcmp(a, b, 16); }
SWIFT_FN("_$s10Foundation4UUIDV19_bridgeToObjectiveCSo6NSUUIDCyF", id, SELF const UUID* s) { return send(send_cls(class_named("NSUUID"), "alloc"), "initWithUUIDString:", str(uuid_text(*s))); }
SWIFT_FN("_$s10Foundation4UUIDV36_unconditionallyBridgeFromObjectiveCyACSo6NSUUIDCSgFZ", void, OUT UUID* r, id u) { *r = UUID{}; uuid_parse(utf8(send(u, "UUIDString")), *r); }

// ---- URL ----
static id file_url(const std::string& path) { return send_cls(class_named("NSURL"), "fileURLWithPath:", str(path)); }
SWIFT_FN("_$s10Foundation3URLV6stringACSgSSh_tcfC", void, OUT id* r, String s) { *r = own(send_cls(class_named("NSURL"), "URLWithString:", str(take(s)))); }
SWIFT_FN("_$s10Foundation3URLV6string10relativeToACSgSSh_AFhtcfC", void, OUT id* r, String s, id* base) { *r = own(send_cls(class_named("NSURL"), "URLWithString:relativeToURL:", str(take(s)), *base)); }
SWIFT_FN("_$s10Foundation3URLV4pathSSvg", String, SELF id* s) { return make(utf8(send(*s, "path"))); }
SWIFT_FN("_$s10Foundation3URLV12relativePathSSvg", String, SELF id* s) { return make(utf8(send(*s, "relativePath"))); }
SWIFT_FN("_$s10Foundation3URLV14absoluteStringSSvg", String, SELF id* s) { return make(utf8(send(*s, "absoluteString"))); }
SWIFT_FN("_$s10Foundation3URLV17lastPathComponentSSvg", String, SELF id* s) { return make(utf8(send(*s, "lastPathComponent"))); }
SWIFT_FN("_$s10Foundation3URLV13pathExtensionSSvg", String, SELF id* s) { return make(utf8(send(*s, "pathExtension"))); }
SWIFT_FN("_$s10Foundation3URLV4hostSSSgvg", String, SELF id* s) { return make(send(*s, "host")); }
SWIFT_FN("_$s10Foundation3URLV6schemeSSSgvg", String, SELF id* s) { return make(send(*s, "scheme")); }
SWIFT_FN("_$s10Foundation3URLV06isFileB0Sbvg", bool, SELF id* s) { return send<bool>(*s, "isFileURL"); }
SWIFT_FN("_$s10Foundation3URLV2eeoiySbAC_ACtFZ", bool, id* a, id* b) { return obj_equal(*a, *b); }
SWIFT_FN("_$s10Foundation3URLV22appendingPathComponentyACSSF", void, OUT id* r, String c, SELF id* s) { *r = own(send(*s, "URLByAppendingPathComponent:", str(text(c)))); }
SWIFT_FN("_$s10Foundation3URLV22appendingPathComponent_11isDirectoryACSS_SbtF", void, OUT id* r, String c, bool d, SELF id* s) { *r = own(send(*s, "URLByAppendingPathComponent:isDirectory:", str(text(c)), d)); }
SWIFT_FN("_$s10Foundation3URLV22appendingPathExtensionyACSSF", void, OUT id* r, String c, SELF id* s) { *r = own(send(*s, "URLByAppendingPathExtension:", str(text(c)))); }
SWIFT_FN("_$s10Foundation3URLV25deletingLastPathComponentACyF", void, OUT id* r, SELF id* s) { *r = own(send(*s, "URLByDeletingLastPathComponent")); }
SWIFT_FN("_$s10Foundation3URLV18documentsDirectoryACvgZ", void, OUT id* r) { *r = own(file_url(sandbox_dir("Documents"))); }
SWIFT_FN("_$s10Foundation3URLV15cachesDirectoryACvgZ", void, OUT id* r) { *r = own(file_url(sandbox_dir("Library/Caches"))); }
SWIFT_FN("_$s10Foundation3URLV27applicationSupportDirectoryACvgZ", void, OUT id* r) { *r = own(file_url(sandbox_dir("Library/Application Support"))); }
SWIFT_FN("_$s10Foundation3URLV19_bridgeToObjectiveCSo5NSURLCyF", id, SELF id* s) { return own(*s); }
SWIFT_FN("_$s10Foundation3URLV36_unconditionallyBridgeFromObjectiveCyACSo5NSURLCSgFZ", void, OUT id* r, id u) { *r = own(u ? u : file_url("/")); }

// ---- Locale, Calendar, TimeZone, CharacterSet ----
// Locale.Language / LanguageCode / Region / Currency are carried as their identifier string.
static id locale_now() { return send_cls(class_named("NSLocale"), "currentLocale"); }
static id locale_part(id locale, const char* key) { return send(locale, "objectForKey:", str(key)); }
static id identifier(const std::string& s) { return str_new(s); }
SWIFT_FN("_$s10Foundation6LocaleV7currentACvgZ", void, OUT id* r) { *r = own(locale_now()); }
SWIFT_FN("_$s10Foundation6LocaleV19autoupdatingCurrentACvgZ", void, OUT id* r) { *r = own(locale_now()); }
SWIFT_FN("_$s10Foundation6LocaleV10identifierACSS_tcfC", void, OUT id* r, String s) { *r = own(send_cls(class_named("NSLocale"), "localeWithLocaleIdentifier:", str(take(s)))); }
SWIFT_FN("_$s10Foundation6LocaleV10identifierSSvg", String, SELF id* s) { return make(utf8(send(*s, "localeIdentifier"))); }
SWIFT_FN("_$s10Foundation6LocaleV2eeoiySbAC_ACtFZ", bool, id* a, id* b) { return utf8(send(*a, "localeIdentifier")) == utf8(send(*b, "localeIdentifier")); }
SWIFT_FN("_$s10Foundation6LocaleV12languageCodeSSSgvg", String, SELF id* s) { return make(locale_part(*s, "kCFLocaleLanguageCodeKey")); }
SWIFT_FN("_$s10Foundation6LocaleV12currencyCodeSSSgvg", String, SELF id* s) { return make(locale_part(*s, "currency")); }
SWIFT_FN("_$s10Foundation6LocaleV16decimalSeparatorSSSgvg", String, SELF id* s) {
    id v = locale_part(*s, "kCFLocaleDecimalSeparatorKey");
    return make(v ? utf8(v) : std::string("."));
}
SWIFT_FN("_$s10Foundation6LocaleV8languageAC8LanguageVvg", void, OUT id* r, SELF id* s) { const std::string n = utf8(send(*s, "localeIdentifier")); *r = identifier(n.substr(0, n.find_first_of("_-"))); }
SWIFT_FN("_$s10Foundation6LocaleV8LanguageV12languageCodeAC0cE0VSgvg", void, OUT id* r, SELF id* s) { *r = own(*s); }
SWIFT_FN("_$s10Foundation6LocaleV12LanguageCodeV10identifierSSvg", String, SELF id* s) { return make(utf8(*s)); }
SWIFT_FN("_$s10Foundation6LocaleV6regionAC6RegionVSgvg", void, OUT id* r, SELF id* s) { const std::string n = utf8(send(*s, "localeIdentifier")); const size_t u = n.find_first_of("_-"); *r = u == std::string::npos ? nullptr : identifier(n.substr(u + 1)); }
SWIFT_FN("_$s10Foundation6LocaleV6RegionV10identifierSSvg", String, SELF id* s) { return make(utf8(*s)); }
SWIFT_FN("_$s10Foundation6LocaleV8currencyAC8CurrencyVSgvg", void, OUT id* r, SELF id* s) { id c = locale_part(*s, "currency"); *r = c ? own(c) : identifier("USD"); }
SWIFT_FN("_$s10Foundation6LocaleV8CurrencyV10identifierSSvg", String, SELF id* s) { return make(utf8(*s)); }
SWIFT_FN("_$s10Foundation6LocaleV8CurrencyVyAESScfC", void, OUT id* r, String s) { *r = identifier(take(s)); }
SWIFT_FN("_$s10Foundation6LocaleV19_bridgeToObjectiveCSo8NSLocaleCyF", id, SELF id* s) { return own(*s); }
SWIFT_FN("_$s10Foundation6LocaleV36_unconditionallyBridgeFromObjectiveCyACSo8NSLocaleCSgFZ", void, OUT id* r, id l) { *r = own(l ? l : locale_now()); }
SWIFT_FN("_$s10Foundation8CalendarV7currentACvgZ", void, OUT id* r) { *r = own(send_cls(class_named("NSCalendar"), "currentCalendar")); }
SWIFT_FN("_$s10Foundation8CalendarV19autoupdatingCurrentACvgZ", void, OUT id* r) { *r = own(send_cls(class_named("NSCalendar"), "currentCalendar")); }
SWIFT_FN("_$s10Foundation8CalendarV19_bridgeToObjectiveCSo10NSCalendarCyF", id, SELF id* s) { return own(*s); }
SWIFT_FN("_$s10Foundation8CalendarV36_unconditionallyBridgeFromObjectiveCyACSo10NSCalendarCSgFZ", void, OUT id* r, id c) { *r = own(c); }
SWIFT_FN("_$s10Foundation8TimeZoneV19autoupdatingCurrentACvgZ", void, OUT id* r) { *r = own(send_cls(class_named("NSTimeZone"), "localTimeZone")); }
SWIFT_FN("_$s10Foundation12CharacterSetV22whitespacesAndNewlinesACvgZ", void, OUT id* r) { *r = own(send_cls(class_named("NSCharacterSet"), "whitespaceAndNewlineCharacterSet")); }
SWIFT_FN("_$s10Foundation12CharacterSetV11whitespacesACvgZ", void, OUT id* r) { *r = own(send_cls(class_named("NSCharacterSet"), "whitespaceCharacterSet")); }
SWIFT_FN("_$s10Foundation12NotificationV36_unconditionallyBridgeFromObjectiveCyACSo14NSNotificationCSgFZ", void, OUT id* r, id n) { *r = own(n); }

// ---- String helpers ----
SWIFT_FN("_$sSS10FoundationE19_bridgeToObjectiveCSo8NSStringCyF", id, String s) { return str_new(text(s)); }
SWIFT_FN("_$sSS10FoundationE36_unconditionallyBridgeFromObjectiveCySSSo8NSStringCSgFZ", String, id s) { return make(s ? utf8(s) : std::string()); }
SWIFT_FN("_$sSS10FoundationE26_forceBridgeFromObjectiveC_6resultySo8NSStringC_SSSgztFZ", void, id s, String* out) { *out = make(utf8(s)); }
SWIFT_FN("_$sSS10FoundationE34_conditionallyBridgeFromObjectiveC_6resultSbSo8NSStringC_SSSgztFZ", bool, id s, String* out) { *out = make(utf8(s)); return true; }
SWIFT_FN("_$sSo8NSStringC10FoundationE13stringLiteralABs12StaticStringV_tcfC", id, const char* p, size_t n, uint8_t) { return str_new(std::string(p, n)); }
SWIFT_FN("_$sSS10FoundationE8EncodingV4utf8ACvgZ", void, OUT uint64_t* r) { *r = 4; }
SWIFT_FN("_$sSS10FoundationE8EncodingV5asciiACvgZ", void, OUT uint64_t* r) { *r = 1; }
SWIFT_FN("_$sSS10FoundationE4data8encodingSSSgAA4DataVh_SSAAE8EncodingVtcfC", String, Data d, const void*) { return make(bytes_of(d)); }
SWIFT_FN("_$sSy10FoundationE4data5using20allowLossyConversionAA4DataVSgSSAAE8EncodingV_SbtF", Data, const void*, bool, Meta type, void*, SELF const void* s) { const std::string t = text_of(s, type); return make_data(t.data(), t.size()); }
SWIFT_FN("_$sSy10FoundationE8containsySbqd__SyRd__lF", bool, const void* o, Meta type, Meta other, void*, void*, SELF const void* s) { return text_of(s, type).find(text_of(o, other)) != std::string::npos; }
SWIFT_FN("_$sSy10FoundationE20replacingOccurrences2of4with7options5rangeSSqd___qd_0_So22NSStringCompareOptionsVSnySS5IndexVGSgtSyRd__SyRd_0_r0_lF", String, const void* of, const void* with, uint64_t options, uint64_t, uint64_t, uint8_t, Meta type, Meta a, Meta b, void*, void*, void*, SELF const void* s) {
    const std::string t = text_of(s, type);
    id r = send(str(t), "stringByReplacingOccurrencesOfString:withString:options:range:", str(text_of(of, a)), str(text_of(with, b)), options, NSRange{0, to16(t).size()});
    return make(utf8(r));
}
SWIFT_FN("_$sSy10FoundationE18trimmingCharacters2inSSAA12CharacterSetV_tF", String, id* set, Meta type, void*, SELF const void* s) { return make(utf8(send(str(text_of(s, type)), "stringByTrimmingCharactersInSet:", *set))); }
SWIFT_FN("_$sSy10FoundationE21addingPercentEncoding21withAllowedCharactersSSSgAA12CharacterSetV_tF", String, id* set, Meta type, void*, SELF const void* s) { return make(send(str(text_of(s, type)), "stringByAddingPercentEncodingWithAllowedCharacters:", *set)); }
SWIFT_FN("_$sSy10FoundationE22caseInsensitiveCompareySo18NSComparisonResultVqd__SyRd__lF", long, const void* o, Meta type, Meta other, void*, void*, SELF const void* s) { return send<long>(str(text_of(s, type)), "caseInsensitiveCompare:", str(text_of(o, other))); }
static uintptr_t array_strings(id a);
struct OptionalIndexRange { uint64_t lower, upper; uint8_t none; };
SWIFT_FN("_$sSy10FoundationE5range2of7optionsAB6localeSnySS5IndexVGSgqd___So22NSStringCompareOptionsVAiA6LocaleVSgtSyRd__lF", OptionalIndexRange, const void* of, uint64_t options, uint64_t, uint64_t, uint8_t, const void*, Meta type, Meta other, void*, void*, SELF const void* s) {
    const std::string t = text_of(s, type);
    const NSRange r = send<NSRange>(str(t), "rangeOfString:options:", str(text_of(of, other)), options);
    if (r.location == NSNotFound) return {0, 0, 1};
    const std::u16string wide = to16(t);
    const uint64_t from = to8(wide.substr(0, r.location)).size(), to = from + to8(wide.substr(r.location, r.length)).size();
    return {from << 16 | 7, to << 16 | 7, 0};           // UTF-8 offsets on character boundaries
}
SWIFT_FN("_$s10Foundation6LocaleV18preferredLanguagesSaySSGvgZ", uintptr_t) { return array_strings(send_cls(class_named("NSLocale"), "preferredLanguages")); }
SWIFT_FN("_$sSy10FoundationE4hashSivg", long, Meta type, void*, SELF const void* s) { return static_cast<long>(obj_hash(str(text_of(s, type)))); }
// String(localized:) takes its key as a LocalizationValue; only the literal form exists here.
SWIFT_FN("_$sSS10FoundationE17LocalizationValueV13stringLiteralACSS_tcfC", void, OUT id* r, String s) { *r = identifier(take(s)); }
static String localized(const std::string& key, id table, id bundle, id fallback) {
    id b = bundle ? bundle : send_cls(class_named("NSBundle"), "mainBundle");
    return make(utf8(send(b, "localizedStringForKey:value:table:", str(key), fallback, table)));
}
SWIFT_FN("_$sSS10FoundationE9localized5table6bundle6locale7commentS2SAAE17LocalizationValueV_SSSgSo8NSBundleCSgAA6LocaleVs12StaticStringVSgtcfC", String, id* key, String table, id bundle, id*) {
    const String r = localized(utf8(*key), table.object ? str(text(table)) : nullptr, bundle, nullptr);
    release(*key);
    return r;
}
SWIFT_FN("_$s10Foundation17NSLocalizedString_9tableName6bundle5value7commentS2S_SSSgSo8NSBundleCS2StF", String, String key, String table, id bundle, String value) { return localized(text(key), table.object ? str(text(table)) : nullptr, bundle, str(text(value))); }
SWIFT_FN("_$s10Foundation10NSNotFoundSivg", long) { return static_cast<long>(NSNotFound); }

// String(format:_:): every CVarArg the app passes is a number or a String/NSString held in a 40-byte existential.
struct Existential { uintptr_t buffer[3]; Meta type; void* witness; };
static const void* project(const void* buffer, Meta type) {
    if (!(vwt(type).flags & 0x20000)) return buffer;
    return static_cast<const char*>(*static_cast<void* const*>(buffer)) + ((16 + align_mask(type)) & ~align_mask(type));
}
SWIFT_FN("_$sSS10FoundationE6format_S2Sh_s7CVarArg_pdtcfC", String, String f, const uintptr_t* args) {
    const std::string fmt = take(f);
    const auto* e = reinterpret_cast<const Existential*>(args + 4);
    std::vector<uint64_t> va;
    for (size_t i = 0; i < args[2]; ++i) {
        const void* v = project(e[i].buffer, e[i].type);
        uint64_t w = 0;
        if (e[i].type == string_type()) w = reinterpret_cast<uint64_t>(str(text(*static_cast<const String*>(v))));
        else if (e[i].type == meta("_$sSfN")) { const double d = *static_cast<const float*>(v); std::memcpy(&w, &d, 8); }
        else if (e[i].type == meta("_$ss5Int32VN")) w = static_cast<uint64_t>(static_cast<int64_t>(*static_cast<const int32_t*>(v)));
        else std::memcpy(&w, v, std::min<size_t>(vwt(e[i].type).size, 8));
        va.push_back(w);
    }
    va.resize(va.size() + 8);
    return make(format(fmt, va.data()));
}

// ---- collections ----
static Meta accessor(const char* symbol) {
    using Fn = SWIFTCC Data (*)(uintptr_t);
    auto fn = reinterpret_cast<Fn>(resolve_symbol(symbol));
    return fn ? reinterpret_cast<Meta>(fn(0).w0) : nullptr;
}
static Meta known(int i) {
    static Meta m[] = {accessor("_$s10Foundation4DateVMa"), accessor("_$s10Foundation3URLVMa"), accessor("_$s10Foundation4DataVMa"), accessor("_$s10Foundation4UUIDVMa")};
    return m[i];
}
static Meta cgfloat() { static Meta m = reinterpret_cast<Meta>(resolve_symbol("_$s12CoreGraphics7CGFloatVN")); return m; }
// The nominal descriptors that Array / Dictionary / Set metadata point at, with their arguments right after.
static bool is_generic(Meta t, const char* descriptor) { return t[0] == kStruct && t[1] == reinterpret_cast<uintptr_t>(darwin_dylib::symbol(descriptor)); }

// The fixed-width integers: width in bytes (0 for any other type) and signedness.
static size_t integer_width(Meta t, bool* is_signed) {
    static const struct { Meta type; size_t width; bool is_signed; } all[] = {
        {meta("_$ss5Int64VN"), 8, true}, {meta("_$ss6UInt64VN"), 8, false}, {meta("_$ss5Int32VN"), 4, true}, {meta("_$ss6UInt32VN"), 4, false},
        {meta("_$ss5Int16VN"), 2, true}, {meta("_$ss6UInt16VN"), 2, false}, {meta("_$ss4Int8VN"), 1, true}, {meta("_$ss5UInt8VN"), 1, false}};
    for (auto& i : all) if (i.type == t) { *is_signed = i.is_signed; return i.width; }
    return 0;
}
static id array_object(uintptr_t a, Meta element);
static id dictionary_object(uintptr_t d, Meta key, Meta value);
static id set_object(uintptr_t s, Meta element);

id to_object(const void* v, Meta t) {
    if (holds_object(t) || class_existential(t)) return ref(v);
    if (t == string_type()) return str(text(*static_cast<const String*>(v)));
    if (t == meta("_$sSuN")) return num_u(*static_cast<const uint64_t*>(v));
    if (t == meta("_$sSiN")) return num_i(*static_cast<const int64_t*>(v));
    if (t == meta("_$sSdN")) return num_d(*static_cast<const double*>(v));
    if (t == meta("_$sSfN")) return num_f(*static_cast<const float*>(v));
    if (t == meta("_$sSbN")) return num_b(*static_cast<const bool*>(v));
    bool is_signed = false;
    if (const size_t width = integer_width(t, &is_signed)) {
        uint64_t word = 0;
        std::memcpy(&word, v, width);
        const int unused = static_cast<int>(64 - 8 * width);
        return is_signed ? num_i(static_cast<int64_t>(word << unused) >> unused) : num_u(word);
    }
    if (t[0] == kExistential) {
        const auto* e = static_cast<const Existential*>(v);
        return to_object(project(e->buffer, e->type), e->type);
    }
    if (is_generic(t, "_$sSaMn")) return array_object(*static_cast<const uintptr_t*>(v), reinterpret_cast<Meta>(t[2]));
    if (is_generic(t, "_$sSDMn")) return dictionary_object(*static_cast<const uintptr_t*>(v), reinterpret_cast<Meta>(t[2]), reinterpret_cast<Meta>(t[3]));
    if (is_generic(t, "_$sShMn")) return set_object(*static_cast<const uintptr_t*>(v), reinterpret_cast<Meta>(t[2]));
    if (t == cgfloat()) return num_d(*static_cast<const double*>(v));
    if (t == known(0)) return date_object(*static_cast<const double*>(v));
    if (t == known(1)) return ref(v);
    if (t == known(2)) return data_object(*static_cast<const Data*>(v));
    if (t == known(3)) return send_cls(class_named("NSUUID"), "alloc") ? str(uuid_text(*static_cast<const UUID*>(v))) : nullptr;
    // RawRepresentable keys (NSAttributedString.Key and friends) are structs around one NSString.
    if (t[0] == kStruct && vwt(t).size == 8 && (vwt(t).flags & 0x10000)) return *static_cast<const uintptr_t*>(v) ? ref(v) : nullptr;
    static auto bridge = runtime<SWIFTCC id (*)(const void*, Meta)>("_$ss27_bridgeAnythingToObjectiveCyyXlxlF");
    auto* copy = static_cast<char*>(alloca(vwt(t).size + 16));
    vwt(t).init_copy(copy, v, t);
    return autorelease(bridge(copy, t));
}

static bool is_bridged(uintptr_t word) { return word >> 62 & 1; }
static id bridged(uintptr_t word) { return reinterpret_cast<id>(word & 0x0FFFFFFFFFFFFFF8ull); }
template <class F> static void each_bucket(const uintptr_t* storage, size_t bitmap_word, F f) {
    const size_t buckets = size_t{1} << *reinterpret_cast<const uint8_t*>(&storage[4]);
    for (size_t i = 0; i < buckets; ++i)
        if (storage[bitmap_word + i / 64] >> (i % 64) & 1) f(i);
}
static id array_object(uintptr_t a, Meta element) {
    if (is_bridged(a)) return bridged(a);
    std::vector<id> items;
    a &= 0x0FFFFFFFFFFFFFF8ull;
    const size_t n = a ? reinterpret_cast<const uintptr_t*>(a)[2] : 0, first = (32 + align_mask(element)) & ~align_mask(element);
    for (size_t i = 0; i < n; ++i) {
        id o = to_object(reinterpret_cast<const char*>(a) + first + i * vwt(element).stride, element);
        items.push_back(o ? o : send_cls(class_named("NSNull"), "null"));
    }
    return arr(items);
}
static id dictionary_object(uintptr_t d, Meta key, Meta value) {
    if (is_bridged(d)) return bridged(d);
    id out = autorelease(dict_new());
    const auto* s = reinterpret_cast<const uintptr_t*>(d);
    if (!s || !s[2]) return out;
    each_bucket(s, 8, [&](size_t i) {
        id v = to_object(reinterpret_cast<const char*>(s[7]) + i * vwt(value).stride, value);
        dict_set(out, to_object(reinterpret_cast<const char*>(s[6]) + i * vwt(key).stride, key), v ? v : send_cls(class_named("NSNull"), "null"));
    });
    return out;
}
static id set_object(uintptr_t d, Meta element) {
    if (is_bridged(d)) return bridged(d);
    std::vector<id> items;
    const auto* s = reinterpret_cast<const uintptr_t*>(d);
    if (s && s[2]) each_bucket(s, 7, [&](size_t i) { items.push_back(to_object(reinterpret_cast<const char*>(s[6]) + i * vwt(element).stride, element)); });
    return send_cls(class_named("NSSet"), "setWithArray:", arr(items));
}

static uintptr_t array_value(id a, Meta element);
static uintptr_t dictionary_value(id d, Meta key, Meta value, void* hashable);
static uintptr_t set_value(id s, Meta element, void* hashable);

void from_object(id o, void* out, Meta t) {
    if (holds_object(t)) { ref(out) = own(o); return; }
    if (t == string_type()) { *static_cast<String*>(out) = make(is_string(o) ? utf8(o) : describe(o)); return; }
    if (t == meta("_$sSiN") || t == meta("_$sSuN")) { *static_cast<int64_t*>(out) = num_ival(o); return; }
    if (t == meta("_$sSdN")) { *static_cast<double*>(out) = num_dval(o); return; }
    if (t == meta("_$sSfN")) { *static_cast<float*>(out) = static_cast<float>(num_dval(o)); return; }
    if (t == meta("_$sSbN")) { *static_cast<bool*>(out) = num_ival(o) != 0; return; }
    bool is_signed = false;
    if (const size_t width = integer_width(t, &is_signed)) { const int64_t n = num_ival(o); std::memcpy(out, &n, width); return; }
    if (t[0] == kExistential) {
        // `Any` from Objective-C: the matching Swift value, so that `as? String` and friends are plain type checks.
        auto* e = static_cast<Existential*>(out);
        static Meta any_object = meta("_$syXlN");
        Meta type = any_object;
        if (is_string(o)) type = string_type();
        else if (is_number(o)) {
            const char* c = send<const char*>(o, "objCType");
            type = c && (*c == 'd' || *c == 'f') ? meta("_$sSdN") : o == num_b(true) || o == num_b(false) ? meta("_$sSbN") : meta("_$sSiN");
        } else {
            static auto class_type = runtime<Meta (*)(Class)>("_swift_getObjCClassMetadata");
            type = class_type(class_of(o));
        }
        e->type = type;
        from_object(o, e->buffer, type);
        return;
    }
    if (is_generic(t, "_$sSaMn")) { *static_cast<uintptr_t*>(out) = array_value(o, reinterpret_cast<Meta>(t[2])); return; }
    if (is_generic(t, "_$sSDMn")) { *static_cast<uintptr_t*>(out) = dictionary_value(o, reinterpret_cast<Meta>(t[2]), reinterpret_cast<Meta>(t[3]), reinterpret_cast<void*>(t[4])); return; }
    if (is_generic(t, "_$sShMn")) { *static_cast<uintptr_t*>(out) = set_value(o, reinterpret_cast<Meta>(t[2]), reinterpret_cast<void*>(t[3])); return; }
    if (t == cgfloat()) { *static_cast<double*>(out) = num_dval(o); return; }
    if (t == known(0)) { *static_cast<double*>(out) = send<double>(o, "timeIntervalSinceReferenceDate"); return; }
    if (t == known(2)) { *static_cast<Data*>(out) = data_value(o); return; }
    if (vwt(t).size == 8) { ref(out) = own(o); return; }
    std::memset(out, 0, vwt(t).size);
}
static uintptr_t array_value(id a, Meta element) {
    static auto make_array = runtime<SWIFTCC Data (*)(size_t, Meta)>("_$ss27_allocateUninitializedArrayySayxG_BptBwlF");
    const std::vector<id> items = is_array(a) ? arr_items(a) : std::vector<id>();
    const Data r = make_array(items.size(), element);
    for (size_t i = 0; i < items.size(); ++i) from_object(items[i], reinterpret_cast<char*>(r.w1) + i * vwt(element).stride, element);
    return r.w0;
}
static uintptr_t array_strings(id a) { return array_value(a, string_type()); }
static uintptr_t dictionary_value(id d, Meta key, Meta value, void* hashable) {
    static auto type = runtime<SWIFTCC Data (*)(uintptr_t, Meta, Meta, void*)>("_$sSDMa");
    static auto assign = runtime<SWIFTCC void (*)(void*, void*, Meta, SELF uintptr_t*)>("_$sSDyq_Sgxcis");
    uintptr_t out = reinterpret_cast<uintptr_t>(darwin_dylib::symbol("__swiftEmptyDictionarySingleton"));
    Meta self = reinterpret_cast<Meta>(type(0, key, value, hashable).w0);
    auto* k = static_cast<char*>(alloca(vwt(key).stride + 16));
    auto* v = static_cast<char*>(alloca(vwt(value).stride + 32));
    for (auto& [ko, vo] : is_dict(d) ? dict_entries(d) : std::vector<std::pair<id, id>>()) {
        from_object(ko, k, key);
        from_object(vo, v, value);
        vwt(value).store_tag(v, 0, 1, value);
        assign(v, k, self, &out);
    }
    return out;
}
static uintptr_t set_value(id s, Meta element, void* hashable) {
    static auto type = runtime<SWIFTCC Data (*)(uintptr_t, Meta, void*)>("_$sShMa");
    static auto insert = runtime<SWIFTCC bool (*)(void*, void*, Meta, SELF uintptr_t*)>("_$sSh6insertySb8inserted_x17memberAfterInserttxnF");
    uintptr_t out = reinterpret_cast<uintptr_t>(darwin_dylib::symbol("__swiftEmptySetSingleton"));
    Meta self = reinterpret_cast<Meta>(type(0, element, hashable).w0);
    auto* e = static_cast<char*>(alloca(vwt(element).stride + 16));
    auto* old = static_cast<char*>(alloca(vwt(element).stride + 16));
    for (id o : arr_items(send(s, "allObjects"))) {
        from_object(o, e, element);
        insert(old, e, self, &out);
        vwt(element).destroy(old, element);
    }
    return out;
}
id coding_error(long code, const char* what) { return own(make_error("NSCocoaErrorDomain", code, what)); }
bool decode_known(id json, void* out, Meta t, bool* is_known) {
    *is_known = true;
    if (t == known(0)) {
        if (is_number(json)) { *static_cast<double*>(out) = num_dval(json); return true; }
        id date = is_string(json) ? send(autorelease(send_cls(class_named("NSISO8601DateFormatter"), "new")), "dateFromString:", json) : nullptr;
        if (date) *static_cast<double*>(out) = send<double>(date, "timeIntervalSinceReferenceDate");
        return date != nullptr;
    }
    if (t == known(1)) { id url = is_string(json) ? send_cls(class_named("NSURL"), "URLWithString:", json) : nullptr; ref(out) = own(url); return url; }
    if (t == known(2)) {
        id d = is_string(json) ? autorelease(send(send_cls(class_named("NSData"), "alloc"), "initWithBase64EncodedString:options:", json, 0L)) : nullptr;
        if (d) *static_cast<Data*>(out) = data_value(d);
        return d != nullptr;
    }
    if (t == known(3)) return is_string(json) && uuid_parse(utf8(json), *static_cast<UUID*>(out));
    if (t == cgfloat()) { *static_cast<double*>(out) = num_dval(json); return is_number(json); }
    *is_known = false;
    return false;
}
id encode_known(const void* v, Meta t) {
    if (t == known(0)) return num_d(*static_cast<const double*>(v));
    if (t == known(1)) return send(ref(v), "absoluteString");
    if (t == known(2)) return send(data_object(*static_cast<const Data*>(v)), "base64EncodedStringWithOptions:", 0L);
    if (t == known(3)) return str(uuid_text(*static_cast<const UUID*>(v)));
    if (t == cgfloat()) return num_d(*static_cast<const double*>(v));
    return nullptr;
}

// _ObjectiveCBridgeable for every type above, driven by Self's metadata.
static bool converts(id o, Meta t) {
    if (!o) return false;
    if (t == string_type()) return is_string(o);
    if (t == meta("_$sSiN") || t == meta("_$sSdN") || t == meta("_$sSfN") || t == meta("_$sSbN") || t == meta("_$sSuN")) return is_number(o);
    if (bool is_signed = false; integer_width(t, &is_signed)) return is_number(o);
    if (is_generic(t, "_$sSaMn")) {
        if (!is_array(o)) return false;
        const auto element = reinterpret_cast<Meta>(t[2]);
        const auto& items = arr_items(o);
        return holds_object(element) || element[0] == kExistential || std::all_of(items.begin(), items.end(), [&](id i) { return converts(i, element); });
    }
    if (is_generic(t, "_$sSDMn")) {
        if (!is_dict(o)) return false;
        const auto key = reinterpret_cast<Meta>(t[2]), value = reinterpret_cast<Meta>(t[3]);
        for (auto& [k, v] : dict_entries(o))
            if ((!holds_object(key) && key[0] != kExistential && !converts(k, key)) || (!holds_object(value) && value[0] != kExistential && !converts(v, value))) return false;
        return true;
    }
    if (is_generic(t, "_$sShMn")) return is_kind(o, "NSSet");
    if (t == known(0)) return is_kind(o, "NSDate");
    if (t == known(1)) return is_kind(o, "NSURL");
    if (t == known(2)) return is_data(o);
    return true;
}
static SWIFTCC id bridge_to(Meta self_type, void*, SELF const void* self) { return own(to_object(self, self_type)); }
static SWIFTCC bool bridge_conditional(id source, void* result, Meta self_type, void*) {
    const bool ok = converts(source, self_type);
    if (ok) from_object(source, result, self_type);
    vwt(self_type).store_tag(result, ok ? 0 : 1, 1, self_type);
    return ok;
}
static SWIFTCC void bridge_force(id source, void* result, Meta self_type, void* w) { bridge_conditional(source, result, self_type, w); }
static SWIFTCC void bridge_unconditional(OUT void* out, id source, Meta self_type, void*) { from_object(source, out, self_type); }
void* bridge_witness(int method) {
    void* const all[] = {reinterpret_cast<void*>(&bridge_to), reinterpret_cast<void*>(&bridge_force),
                         reinterpret_cast<void*>(&bridge_conditional), reinterpret_cast<void*>(&bridge_unconditional)};
    return all[method];
}
// ---- Equatable, Hashable, Comparable, ... for any type of these modules ----
static bool one_word(Meta t) { return vwt(t).size == 8 && !(vwt(t).flags & 0x10000); }   // a plain number, not a reference
static bool values_equal(const void* a, const void* b, Meta t) {
    if (holds_object(t) || (!one_word(t) && vwt(t).size == 8)) return ref(a) == ref(b) || obj_equal(ref(a), ref(b));
    if (t == known(0) || t == cgfloat()) return *static_cast<const double*>(a) == *static_cast<const double*>(b);
    if (t == known(2)) return bytes_of(*static_cast<const Data*>(a)) == bytes_of(*static_cast<const Data*>(b));
    if (t[0] == 0x201) return static_cast<const uint32_t*>(a)[8] == static_cast<const uint32_t*>(b)[8];   // an enum's case
    return !std::memcmp(a, b, vwt(t).size);
}
static uint64_t value_hash(const void* v, Meta t) {
    if (holds_object(t) || (!one_word(t) && vwt(t).size == 8)) return obj_hash(ref(v));
    if (t == known(2)) return std::hash<std::string>()(bytes_of(*static_cast<const Data*>(v)));
    if (t[0] == 0x201) return static_cast<const uint32_t*>(v)[8];
    return std::hash<std::string_view>()(std::string_view(static_cast<const char*>(v), vwt(t).size));
}
static SWIFTCC bool any_equal(const void* a, const void* b, Meta, void*, SELF Meta t) { return values_equal(a, b, t); }
static SWIFTCC long any_hash_value(Meta t, void*, SELF const void* v) { return static_cast<long>(value_hash(v, t)); }
static SWIFTCC void any_hash_into(void* hasher, Meta t, void*, SELF const void* v) {
    static auto combine = runtime<SWIFTCC void (*)(unsigned long, SELF void*)>("_$ss6HasherV8_combineyySuF");
    combine(value_hash(v, t), hasher);
}
static SWIFTCC long any_raw_hash(long seed, Meta t, void*, SELF const void* v) {
    static auto mix = runtime<SWIFTCC long (*)(long, unsigned long)>("_$ss6HasherV5_hash4seed_S2i_SutFZ");
    return mix(seed, value_hash(v, t));
}
static double as_number(const void* v, Meta t) { return holds_object(t) || !one_word(t) ? num_dval(ref(v)) : *static_cast<const double*>(v); }
static SWIFTCC bool any_less(const void* a, const void* b, Meta, void*, SELF Meta t) { return as_number(a, t) < as_number(b, t); }
static SWIFTCC bool any_less_equal(const void* a, const void* b, Meta, void*, SELF Meta t) { return as_number(a, t) <= as_number(b, t); }
static SWIFTCC bool any_greater(const void* a, const void* b, Meta, void*, SELF Meta t) { return as_number(a, t) > as_number(b, t); }
static SWIFTCC bool any_greater_equal(const void* a, const void* b, Meta, void*, SELF Meta t) { return as_number(a, t) >= as_number(b, t); }
static SWIFTCC String any_description(Meta t, void*, SELF const void* v) { return make(describe(to_object(v, t))); }
static SWIFTCC void any_encode(void*, Meta, void*, SELF const void*, THROWS id* error) { *error = own(make_error("NSCocoaErrorDomain", 4866, "The data couldn't be written.")); }
static SWIFTCC void any_decode(OUT void*, void*, Meta, void*, SELF void*, THROWS id* error) { *error = own(make_error("NSCocoaErrorDomain", 4864, "The data couldn't be read.")); }
static SWIFTCC void any_empty(OUT uint64_t* out) { *out = 0; }
void* generic_witness(const std::string& r) {
    struct Entry { const char* part; void* fn; };
    static const Entry all[] = {
        {"Equatable.== infix", reinterpret_cast<void*>(&any_equal)}, {"Hashable.hashValue.getter", reinterpret_cast<void*>(&any_hash_value)},
        {"Hashable.hash(into:", reinterpret_cast<void*>(&any_hash_into)}, {"Hashable._rawHashValue(", reinterpret_cast<void*>(&any_raw_hash)},
        {"Comparable.< infix", reinterpret_cast<void*>(&any_less)}, {"Comparable.<= infix", reinterpret_cast<void*>(&any_less_equal)},
        {"Comparable.> infix", reinterpret_cast<void*>(&any_greater)}, {"Comparable.>= infix", reinterpret_cast<void*>(&any_greater_equal)},
        {"StringConvertible.description.getter", reinterpret_cast<void*>(&any_description)},
        {"StringConvertible.debugDescription.getter", reinterpret_cast<void*>(&any_description)},
        {"Encodable.encode(to:", reinterpret_cast<void*>(&any_encode)}, {"Decodable.init(from:", reinterpret_cast<void*>(&any_decode)},
        {"SetAlgebra.init()", reinterpret_cast<void*>(&any_empty)}, {"SetAlgebra.init<", reinterpret_cast<void*>(&any_empty)},
        {"SetAlgebra.init(", reinterpret_cast<void*>(&any_empty)}};
    for (auto& e : all) if (r.find(e.part) != std::string::npos) return e.fn;
    return nullptr;
}
// os_log(type, dso:, log:, message, args...): the app's own diagnostics. Arguments are CVarArg existentials.
SWIFT_FN("_$s2os0A4_log_3dso0B0__ySo0a1_B7_type_ta_SVSo03OS_a1_B0Cs12StaticStringVs7CVarArg_pdtF", void, uint8_t type, const void*, id, const char* format, size_t length, uint8_t, const uintptr_t* args) {
    std::string in(format, length), out;
    const size_t count = args ? args[2] : 0;
    size_t next = 0;
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] != '%') { out += in[i]; continue; }
        if (i + 1 < in.size() && in[i + 1] == '%') { out += '%'; ++i; continue; }
        if (i + 1 < in.size() && in[i + 1] == '{') i = std::min(in.find('}', i), in.size() - 1);
        while (i + 1 < in.size() && !std::isalpha(static_cast<unsigned char>(in[i + 1])) && in[i + 1] != '@') ++i;
        while (i + 1 < in.size() && std::strchr("lhqzt", in[i + 1])) ++i;
        ++i;
        if (next >= count) { out += "?"; continue; }
        const uintptr_t* e = args + 4 + 5 * next++;
        const Meta t = reinterpret_cast<Meta>(e[3]);
        const void* v = (vwt(t).flags & 0x20000) ? reinterpret_cast<const char*>(e[0]) + 16 : static_cast<const void*>(e);
        id o = to_object(v, t);
        out += o ? describe(o) : "(nil)";
    }
    log("app%s: %s", type >= 16 ? " error" : "", out.c_str());
}
SWIFT_FN("_$sSa10FoundationE19_bridgeToObjectiveCSo7NSArrayCyF", id, uintptr_t a, Meta element) { return own(array_object(a, element)); }
SWIFT_FN("_$sSa10FoundationE36_unconditionallyBridgeFromObjectiveCySayxGSo7NSArrayCSgFZ", uintptr_t, id a, Meta element) { return array_value(a, element); }
SWIFT_FN("_$sSD10FoundationE19_bridgeToObjectiveCSo12NSDictionaryCyF", id, uintptr_t d, Meta key, Meta value, void*) { return own(dictionary_object(d, key, value)); }
SWIFT_FN("_$sSD10FoundationE36_unconditionallyBridgeFromObjectiveCySDyxq_GSo12NSDictionaryCSgFZ", uintptr_t, id d, Meta key, Meta value, void* hashable) { return dictionary_value(d, key, value, hashable); }
SWIFT_FN("_$sSh10FoundationE19_bridgeToObjectiveCSo5NSSetCyF", id, uintptr_t s, Meta element, void*) { return own(set_object(s, element)); }
SWIFT_FN("_$sSh10FoundationE36_unconditionallyBridgeFromObjectiveCyShyxGSo5NSSetCSgFZ", uintptr_t, id s, Meta element, void* hashable) { return set_value(s, element, hashable); }

// ---- numbers and NSObject ----
SWIFT_FN("_$sSd10FoundationE19_bridgeToObjectiveCSo8NSNumberCyF", id, double v) { return own(num_d(v)); }
SWIFT_FN("_$s12CoreGraphics7CGFloatV10FoundationE19_bridgeToObjectiveCSo8NSNumberCyF", id, double v) { return own(num_d(v)); }
SWIFT_FN("_$sSf10FoundationE19_bridgeToObjectiveCSo8NSNumberCyF", id, float v) { return own(num_f(v)); }
SWIFT_FN("_$sSi10FoundationE19_bridgeToObjectiveCSo8NSNumberCyF", id, long v) { return own(num_i(v)); }
SWIFT_FN("_$sSo8NSObjectC10ObjectiveCE2eeoiySbAB_ABtFZ", bool, id a, id b) { return a == b || send<bool>(a, "isEqual:", b); }
SWIFT_FN("_$sSo8NSObjectC10ObjectiveCE9hashValueSivg", long, SELF id s) { return send<long>(s, "hash"); }
SWIFT_FN("_$sSo8NSObjectC10ObjectiveCE4hash4intoys6HasherVz_tF", void, void* hasher, SELF id s) {
    static auto combine = runtime<SWIFTCC void (*)(unsigned long, SELF void*)>("_$ss6HasherV8_combineyySuF");
    combine(send<unsigned long>(s, "hash"), hasher);
}
SWIFT_FN("_$sSo8NSObjectC10ObjectiveCE13_rawHashValue4seedS2i_tF", long, long seed, SELF id s) {
    static auto mix = runtime<SWIFTCC long (*)(long, unsigned long)>("_$ss6HasherV5_hash4seed_S2i_SutFZ");
    return mix(seed, send<unsigned long>(s, "hash"));
}

}  // namespace app::swift
