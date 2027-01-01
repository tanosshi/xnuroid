// C library, block and dispatch entry points that armv7 apps import, plus the data symbols they read.
//
// Arguments arrive as 32-bit words in r0-r3 (iOS armv7 passes floats there too: a float in one word, a double in two).
#include "app_text.hpp"

#include <cerrno>
#include <cmath>
#include <ctime>

#include "../loader/armv7_bridge.hpp"

extern "C" int app_CalculatePerformExpression(const char* expression, int digits, int flags, char* answer);

namespace app {
void* block_invoke_ptr(id b);
id block_copy(id b);

namespace armv7 {
namespace {

uint32_t& word_at(uint32_t address) { return *reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(address)); }
uint32_t class_word(const char* name) { return host_object_handle(reinterpret_cast<uintptr_t>(class_named(name))); }
double wide(const uint32_t* r) { double v; std::memcpy(&v, r, 8); return v; }
int64_t wide_int(const uint32_t* r) { int64_t v; std::memcpy(&v, r, 8); return v; }
template <class T> void answer(uint32_t* r, T v) {
    if constexpr (std::is_same_v<T, float>) r[0] = as_word(v);
    else if constexpr (sizeof(T) == 8) std::memcpy(r, &v, 8);
    else r[0] = static_cast<uint32_t>(v);
}

// ---- C math ----
struct Float1 { const char* name; float (*fn)(float); };
struct Float2 { const char* name; float (*fn)(float, float); };
struct Double1 { const char* name; double (*fn)(double); };
struct Double2 { const char* name; double (*fn)(double, double); };
#define MATH(f) {"_" #f, &::f}
const Float1 kFloat1[] = {MATH(floorf), MATH(ceilf), MATH(roundf), MATH(truncf), MATH(fabsf), MATH(sqrtf), MATH(sinf), MATH(cosf),
                          MATH(tanf), MATH(asinf), MATH(acosf), MATH(atanf), MATH(sinhf), MATH(coshf), MATH(tanhf), MATH(asinhf),
                          MATH(acoshf), MATH(atanhf), MATH(expf), MATH(exp2f), MATH(expm1f), MATH(logf), MATH(log2f), MATH(log10f),
                          MATH(log1pf), MATH(logbf), MATH(cbrtf), MATH(erff), MATH(erfcf), MATH(tgammaf), MATH(rintf), MATH(nearbyintf)};
const Float2 kFloat2[] = {MATH(fmaxf), MATH(fminf), MATH(fmodf), MATH(hypotf), MATH(powf), MATH(atan2f), MATH(copysignf),
                          MATH(fdimf), MATH(remainderf), MATH(nextafterf), {"__swift_fmodf", &::fmodf}};
const Double1 kDouble1[] = {MATH(floor), MATH(ceil), MATH(round), MATH(trunc), MATH(fabs), MATH(sqrt), MATH(sin), MATH(cos), MATH(tan),
                            MATH(asin), MATH(acos), MATH(atan), MATH(sinh), MATH(cosh), MATH(tanh), MATH(asinh), MATH(acosh),
                            MATH(atanh), MATH(exp), MATH(exp2), MATH(expm1), MATH(log), MATH(log2), MATH(log10), MATH(log1p),
                            MATH(logb), MATH(cbrt), MATH(erf), MATH(erfc), MATH(tgamma), MATH(rint), MATH(nearbyint)};
const Double2 kDouble2[] = {MATH(fmax), MATH(fmin), MATH(fmod), MATH(hypot), MATH(pow), MATH(atan2), MATH(copysign), MATH(fdim),
                            MATH(remainder), MATH(nextafter)};
#undef MATH

using Call = void (*)(uint32_t* r);
std::unordered_map<std::string, Call>& calls() {
    static auto* table = new std::unordered_map<std::string, Call>();
    return *table;
}

bool math(const std::string& name, uint32_t* r) {
    static const auto* index = [] {
        auto* t = new std::unordered_map<std::string, std::pair<int, const void*>>();
        for (const auto& f : kFloat1) (*t)[f.name] = {1, &f};
        for (const auto& f : kFloat2) (*t)[f.name] = {2, &f};
        for (const auto& f : kDouble1) (*t)[f.name] = {3, &f};
        for (const auto& f : kDouble2) (*t)[f.name] = {4, &f};
        return t;
    }();
    const auto it = index->find(name);
    if (it == index->end()) return false;
    const void* f = it->second.second;
    switch (it->second.first) {
        case 1: answer(r, static_cast<const Float1*>(f)->fn(as_float(r[0]))); break;
        case 2: answer(r, static_cast<const Float2*>(f)->fn(as_float(r[0]), as_float(r[1]))); break;
        case 3: answer(r, static_cast<const Double1*>(f)->fn(wide(r))); break;
        default: answer(r, static_cast<const Double2*>(f)->fn(wide(r), wide(r + 2))); break;
    }
    return true;
}

// ---- blocks ----
// A guest block: isa, flags, reserved, invoke, descriptor, captures. Its descriptor: reserved, size, then the copy and
// dispose helpers when flags say so, then the type encoding.
enum : uint32_t { kNeedsFree = 1u << 24, kHasHelpers = 1u << 25, kIsGlobal = 1u << 28, kHasSignature = 1u << 30 };
enum : uint32_t { kFieldObject = 3, kFieldBlock = 7, kFieldByref = 8 };

uint32_t copy_guest_block(uint32_t block) {
    if (!block) return 0;
    const uint32_t flags = word_at(block + 4), descriptor = word_at(block + 16);
    if (flags & (kIsGlobal | kNeedsFree)) return block;
    const uint32_t size = word_at(descriptor + 4);
    const uint32_t copy = armv7bridge::allocate(size);
    if (!copy) return 0;
    std::memcpy(&word_at(copy), &word_at(block), size);
    word_at(copy) = class_word("__NSMallocBlock__");
    word_at(copy + 4) = flags | kNeedsFree;
    if (flags & kHasHelpers) {
        uint32_t none[16] = {};
        armv7bridge::send_words(word_at(descriptor + 8), copy, block, nullptr, 0, none, 0);
    }
    return copy;
}

// A __block variable: isa, forwarding, flags, size, then the value.
uint32_t move_byref(uint32_t byref) {
    const uint32_t current = word_at(byref + 4);
    if (word_at(current + 8) & kNeedsFree) return current;
    const uint32_t size = word_at(byref + 12), copy = armv7bridge::allocate(size);
    if (!copy) return byref;
    std::memcpy(&word_at(copy), &word_at(byref), size);
    word_at(copy + 8) |= kNeedsFree;
    word_at(copy + 4) = copy;
    word_at(byref + 4) = copy;
    return copy;
}

void assign_capture(uint32_t* r) {
    uint32_t value = r[1];
    switch (r[2] & 0x1f) {
        case kFieldObject: if (value) retain(Value<id>::object(value)); break;
        case kFieldBlock: value = copy_guest_block(value); break;
        case kFieldByref: if (value) value = move_byref(value); break;
        default: break;
    }
    word_at(r[0]) = value;
}

uint32_t call_guest_block(uint32_t block, const uint32_t* words, int count, uint32_t* result) {
    armv7bridge::send_words(word_at(block + 12), block, count ? words[0] : 0, words + 1, std::max(0, count - 1), result, 0);
    return result[0];
}

// The native block standing for a guest one.
struct NativeDescriptor { unsigned long reserved, size; };
struct NativeBlock {
    uintptr_t isa;
    int32_t flags, reserved;
    uint64_t (*invoke)(NativeBlock*, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, double, double, double,
                       double, double, double, double, double);
    const NativeDescriptor* descriptor;
    uint32_t guest;
};

const char* skip_type(const char* t) {
    while (*t && std::strchr("rnNoORV", *t)) ++t;
    if (*t == '^') return skip_type(t + 1);
    if (*t == '{' || *t == '(' || *t == '[') {
        int depth = 0;
        do { if (std::strchr("{([", *t)) ++depth; else if (std::strchr("})]", *t)) --depth; ++t; } while (*t && depth);
    } else if (*t == '@') {
        ++t;
        if (*t == '?') { ++t; if (*t == '<') while (*t && *t++ != '>') {} }
        else if (*t == '"') { ++t; while (*t && *t++ != '"') {} }
    } else if (*t) {
        ++t;
    }
    while (*t >= '0' && *t <= '9') ++t;
    return t;
}

const char* signature_text(uint32_t block) {
    const uint32_t flags = word_at(block + 4), descriptor = word_at(block + 16);
    if (!(flags & kHasSignature)) return "v@?";
    const uint32_t text = word_at(descriptor + (flags & kHasHelpers ? 16 : 8));
    return text ? reinterpret_cast<const char*>(static_cast<uintptr_t>(text)) : "v@?";
}

uint64_t invoke_guest(NativeBlock* self, uint64_t x1, uint64_t x2, uint64_t x3, uint64_t x4, uint64_t x5, uint64_t x6, uint64_t x7,
                      double d0, double d1, double d2, double d3, double d4, double d5, double d6, double d7) {
    const uint64_t integers[] = {x1, x2, x3, x4, x5, x6, x7};
    const double reals[] = {d0, d1, d2, d3, d4, d5, d6, d7};
    size_t next_integer = 0, next_real = 0;
    auto integer = [&] { return next_integer < 7 ? integers[next_integer++] : 0; };
    auto real = [&] { return next_real < 8 ? reals[next_real++] : 0.0; };
    uint32_t words[kMaxWords] = {};
    int count = 0;
    struct Out { void* native; uint32_t guest; };
    std::vector<Out> outs;
    const char* const text = signature_text(self->guest);
    const char* t = skip_type(text);
    for (t = skip_type(t); *t && count + 4 < kMaxWords; t = skip_type(t)) {
        const char* k = t;
        while (*k && std::strchr("rnNoORV", *k)) ++k;
        if (*k == '{') {
            const char* const end = skip_type(t);
            for (const char* f = k; f < end && count < kMaxWords; ++f) {
                if (*f == '{') while (f < end && *f != '=') ++f;       // past the name
                else if (*f == 'f') words[count++] = as_word(real());
                else if (std::strchr("iIlL", *f)) { const uint64_t v = integer(); words[count++] = v == NSNotFound ? kNotFound32 : static_cast<uint32_t>(v); }
            }
        } else if (*k == 'f') {
            words[count++] = as_word(real());
        } else if (*k == 'd') {
            const double v = real();
            std::memcpy(words + count, &v, 8);
            count += 2;
        } else if (*k == 'q' || *k == 'Q') {
            const uint64_t v = integer();
            std::memcpy(words + count, &v, 8);
            count += 2;
        } else if (*k == '@' || *k == '#') {
            words[count++] = host_object_handle(integer());
        } else if (*k == '^' || *k == '*') {                       // BOOL * is '*' where BOOL is signed char
            const uint64_t at = integer();
            if (at >> 32) {
                thread_local uint32_t scratch[4] = {};
                const size_t slot = outs.size() & 3;
                if (!scratch[slot]) scratch[slot] = armv7bridge::allocate(8);
                std::memcpy(&word_at(scratch[slot]), reinterpret_cast<void*>(at), *k == '*' || k[1] == 'c' || k[1] == 'B' ? 1 : 4);
                outs.push_back({reinterpret_cast<void*>(at), scratch[slot]});
                words[count++] = scratch[slot];
            } else {
                words[count++] = static_cast<uint32_t>(at);
            }
        } else {
            words[count++] = static_cast<uint32_t>(integer());
        }
    }
    uint32_t result[16] = {};
    call_guest_block(self->guest, words, count, result);
    for (const Out& o : outs) *static_cast<uint8_t*>(o.native) = static_cast<uint8_t>(word_at(o.guest));   // BOOL *stop
    if (*text == '@') return reinterpret_cast<uint64_t>(Value<id>::object(result[0]));
    if (*text == 'q' || *text == 'Q') return static_cast<uint64_t>(wide_int(result));
    return static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(result[0])));
}

// ---- dispatch ----
id shared_queue() {
    static id queue = retain(alloc(class_named("NSObject")));
    return queue;
}
int64_t now_ns() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000000ll + t.tv_nsec;
}
void run_later(uint32_t block, double delay) {
    const uint32_t copy = copy_guest_block(block);
    if (copy) post_main([copy] { uint32_t result[16] = {}; call_guest_block(copy, nullptr, 0, result); }, delay);
}

using Calls = std::remove_reference_t<decltype(calls())>;
uint32_t stacked(const uint32_t* r, int i) { return word_at(r[13] + 4u * static_cast<uint32_t>(i)); }
char* bytes_at(uint32_t at) { return reinterpret_cast<char*>(static_cast<uintptr_t>(at)); }

// ---- libc++'s std::string on armv7: three words, or up to 10 characters in place ----
struct CxxString {
    uint32_t at;
    bool is_long() const { return word_at(at) & 1; }
    uint32_t size() const { return is_long() ? word_at(at + 4) : static_cast<uint8_t>(*bytes_at(at)) >> 1; }
    char* data() const { return is_long() ? bytes_at(word_at(at + 8)) : bytes_at(at + 1); }
    uint32_t room() const { return is_long() ? (word_at(at) & ~1u) - 1 : 10; }
    void set_size(uint32_t n) const {
        if (is_long()) word_at(at + 4) = n; else *bytes_at(at) = static_cast<char>(n << 1);
        data()[n] = 0;
    }
    void reserve(uint32_t n) const {
        if (n <= room()) return;
        const uint32_t size_now = size(), whole = (std::max(n, 2 * room()) + 16) & ~15u, block = armv7bridge::allocate(whole);
        std::memcpy(bytes_at(block), data(), size_now + 1);
        word_at(at) = whole | 1;
        word_at(at + 4) = size_now;
        word_at(at + 8) = block;
    }
    void clear() const { word_at(at) = word_at(at + 4) = word_at(at + 8) = 0; }
    void append(const char* p, uint32_t n) const {
        const std::string copy(p, n);                                  // `p` may point into this string
        const uint32_t from = size();
        reserve(from + n);
        std::memcpy(data() + from, copy.data(), n);
        set_size(from + n);
    }
    void append(uint32_t n, char c) const { const std::string s(n, c); append(s.data(), n); }
};

uint32_t error_cell() {                                                 // the guest's errno
    static const uint32_t cell = armv7bridge::allocate(4);
    return cell;
}

void fill_strings(Calls& c) {
    const std::string name = "__ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE";
    c[name + "6__initEPKcm"] = [](uint32_t* r) { const CxxString s{r[0]}; const std::string from(bytes_at(r[1]), r[2]); s.clear(); s.append(from.data(), r[2]); };
    c[name + "6__initEmc"] = [](uint32_t* r) { const CxxString s{r[0]}; s.clear(); s.append(r[1], static_cast<char>(r[2])); };
    c[name + "C1ERKS5_"] = [](uint32_t* r) { const CxxString s{r[0]}, o{r[1]}; s.clear(); s.append(o.data(), o.size()); };
    c[name + "D1Ev"] = [](uint32_t*) {};
    c[name + "aSERKS5_"] = [](uint32_t* r) { if (r[0] == r[1]) return; const CxxString s{r[0]}, o{r[1]}; s.set_size(0); s.append(o.data(), o.size()); };
    c[name + "6appendEPKc"] = [](uint32_t* r) { CxxString{r[0]}.append(bytes_at(r[1]), static_cast<uint32_t>(std::strlen(bytes_at(r[1])))); };
    c[name + "6appendEPKcm"] = [](uint32_t* r) { CxxString{r[0]}.append(bytes_at(r[1]), r[2]); };
    c[name + "9push_backEc"] = [](uint32_t* r) { CxxString{r[0]}.append(1, static_cast<char>(r[1])); };
    c[name + "7reserveEm"] = [](uint32_t* r) { CxxString{r[0]}.reserve(r[1]); };
    c[name + "6resizeEmc"] = [](uint32_t* r) {
        const CxxString s{r[0]};
        if (r[1] > s.size()) s.append(r[1] - s.size(), static_cast<char>(r[2])); else s.set_size(r[1]);
    };
    c["__ZNKSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE7compareEPKc"] = [](uint32_t* r) {
        const CxxString s{r[0]};
        r[0] = static_cast<uint32_t>(std::string(s.data(), s.size()).compare(bytes_at(r[1])));
    };
    c["_CFStringFindWithOptions"] = [](uint32_t* r) {                  // (string, wanted, range, options, result)
        const NSRange found = send<NSRange>(Value<id>::object(r[0]), "rangeOfString:options:range:", Value<id>::object(r[1]),
                                            static_cast<NSUInteger>(stacked(r, 0)), NSRange{r[2], r[3]});
        const bool any = found.location != NSNotFound;
        if (const uint32_t out = stacked(r, 1); out && any) { word_at(out) = static_cast<uint32_t>(found.location); word_at(out + 4) = static_cast<uint32_t>(found.length); }
        r[0] = any;
    };
    c["_CFSetGetValues"] = [](uint32_t* r) {
        uint32_t at = r[1];
        for (id v : arr_items(send(Value<id>::object(r[0]), "allObjects"))) { word_at(at) = host_object_handle(reinterpret_cast<uintptr_t>(v)); at += 4; }
    };
    c["_objc_storeStrong"] = [](uint32_t* r) { word_at(r[0]) = r[1]; };
    c["_objc_autoreleasePoolPush"] = [](uint32_t* r) { r[0] = 0; };
    c["_newlocale"] = [](uint32_t* r) { r[0] = 1; };                   // only ever "C"
    c["_freelocale"] = [](uint32_t* r) { r[0] = 0; };
    c["___error"] = [](uint32_t* r) { r[0] = error_cell(); };
    c["_CalculatePerformExpression"] = [](uint32_t* r) {
        r[0] = static_cast<uint32_t>(app_CalculatePerformExpression(bytes_at(r[0]), static_cast<int>(r[1]), static_cast<int>(r[2]), bytes_at(r[3])));
    };
    c["_strtod_l"] = [](uint32_t* r) {
        char* end = nullptr;
        errno = 0;
        const double v = std::strtod(bytes_at(r[0]), &end);
        if (errno) word_at(error_cell()) = static_cast<uint32_t>(errno);
        if (r[1]) word_at(r[1]) = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(end));
        std::memcpy(r, &v, 8);
    };
}

void fill_calls() {
    auto& c = calls();
    c["__Block_copy"] = [](uint32_t* r) { r[0] = copy_guest_block(r[0]); };
    c["__Block_release"] = [](uint32_t* r) { r[0] = 0; };
    c["__Block_object_assign"] = &assign_capture;
    c["__Block_object_dispose"] = [](uint32_t* r) { r[0] = 0; };
    c["_dispatch_async"] = [](uint32_t* r) { run_later(r[1], 0); };
    c["_dispatch_after"] = [](uint32_t* r) { run_later(r[3], std::max(0.0, (wide_int(r) - now_ns()) * 1e-9)); };
    fill_strings(c);
    c["_dispatch_once"] = [](uint32_t* r) {
        if (word_at(r[0]) == ~0u) return;
        word_at(r[0]) = ~0u;
        uint32_t result[16] = {};
        call_guest_block(r[1], nullptr, 0, result);
    };
    c["_dispatch_sync"] = [](uint32_t* r) { uint32_t result[16] = {}; call_guest_block(r[1], nullptr, 0, result); };
    c["_dispatch_time"] = [](uint32_t* r) { const int64_t when = wide_int(r); answer(r, (when ? when : now_ns()) + wide_int(r + 2)); };
    c["_dispatch_get_global_queue"] = [](uint32_t* r) { r[0] = host_object_handle(reinterpret_cast<uintptr_t>(shared_queue())); };
    c["_dispatch_queue_create"] = c["_dispatch_get_global_queue"];
    c["_dispatch_get_current_queue"] = c["_dispatch_get_global_queue"];

    // 64-bit integer helpers of compiler-rt.
    c["___divdi3"] = [](uint32_t* r) { const int64_t d = wide_int(r + 2); answer(r, d ? (d == -1 ? static_cast<int64_t>(0 - static_cast<uint64_t>(wide_int(r))) : wide_int(r) / d) : int64_t{0}); };
    c["___moddi3"] = [](uint32_t* r) { const int64_t d = wide_int(r + 2); answer(r, d && d != -1 ? wide_int(r) % d : int64_t{0}); };
    c["___udivdi3"] = [](uint32_t* r) { const uint64_t d = wide_int(r + 2); answer(r, d ? static_cast<uint64_t>(wide_int(r)) / d : uint64_t{0}); };
    c["___umoddi3"] = [](uint32_t* r) { const uint64_t d = wide_int(r + 2); answer(r, d ? static_cast<uint64_t>(wide_int(r)) % d : uint64_t{0}); };
    c["___modsi3"] = [](uint32_t* r) { const auto d = static_cast<int32_t>(r[1]); r[0] = d && d != -1 ? static_cast<uint32_t>(static_cast<int32_t>(r[0]) % d) : 0; };
    c["___udivsi3"] = [](uint32_t* r) { r[0] = r[1] ? r[0] / r[1] : 0; };
    c["___floatdidf"] = [](uint32_t* r) { answer(r, static_cast<double>(wide_int(r))); };
    c["___floatundidf"] = [](uint32_t* r) { answer(r, static_cast<double>(static_cast<uint64_t>(wide_int(r)))); };
    c["___floatdisf"] = [](uint32_t* r) { answer(r, static_cast<float>(wide_int(r))); };
    c["___floatundisf"] = [](uint32_t* r) { answer(r, static_cast<float>(static_cast<uint64_t>(wide_int(r)))); };
    c["___fixdfdi"] = [](uint32_t* r) { answer(r, static_cast<int64_t>(wide(r))); };
    c["___fixunsdfdi"] = [](uint32_t* r) { answer(r, static_cast<uint64_t>(wide(r))); };
    c["___fixsfdi"] = [](uint32_t* r) { answer(r, static_cast<int64_t>(as_float(r[0]))); };
    c["___fixunssfdi"] = [](uint32_t* r) { answer(r, static_cast<uint64_t>(as_float(r[0]))); };
    c["___fpclassifyf"] = [](uint32_t* r) { const float v = as_float(r[0]); r[0] = std::isnan(v) ? 1 : std::isinf(v) ? 2 : v == 0 ? 3 : std::isnormal(v) ? 4 : 5; };
    c["___fpclassifyd"] = [](uint32_t* r) { const double v = wide(r); r[0] = std::isnan(v) ? 1 : std::isinf(v) ? 2 : v == 0 ? 3 : std::isnormal(v) ? 4 : 5; };
    c["_ldexp"] = [](uint32_t* r) { answer(r, std::ldexp(wide(r), static_cast<int32_t>(r[2]))); };
    c["_ldexpf"] = [](uint32_t* r) { answer(r, std::ldexp(as_float(r[0]), static_cast<int32_t>(r[1]))); };

    c["_CFStringGetLength"] = [](uint32_t* r) { r[0] = static_cast<uint32_t>(send<NSUInteger>(Value<id>::object(r[0]), "length")); };
    c["_CFStringGetCharacterAtIndex"] = [](uint32_t* r) { r[0] = send<unsigned short>(Value<id>::object(r[0]), "characterAtIndex:", static_cast<NSUInteger>(r[1])); };
    c["_CFStringGetCharacters"] = [](uint32_t* r) {
        const id text = Value<id>::object(r[0]);
        auto* out = reinterpret_cast<uint16_t*>(static_cast<uintptr_t>(r[3]));
        for (uint32_t i = 0; out && i < r[2]; ++i) out[i] = send<unsigned short>(text, "characterAtIndex:", static_cast<NSUInteger>(r[1] + i));
    };
    c["_CFStringGetCString"] = [](uint32_t* r) {
        const std::string text = utf8(Value<id>::object(r[0]));
        const bool fits = r[1] && text.size() < r[2];
        if (fits) std::memcpy(&word_at(r[1]), text.c_str(), text.size() + 1);
        r[0] = fits;
    };
    c["_CFStringCreateMutableCopy"] = [](uint32_t* r) { r[0] = host_object_handle(reinterpret_cast<uintptr_t>(send<id>(Value<id>::object(r[2]), "mutableCopy"))); };
    c["_CFStringCreateWithSubstring"] = [](uint32_t* r) {
        const NSRange range{r[2], r[3]};
        r[0] = host_object_handle(reinterpret_cast<uintptr_t>(retain(send<id>(Value<id>::object(r[1]), "substringWithRange:", range))));
    };
    c["_CFStringCompare"] = [](uint32_t* r) { r[0] = static_cast<uint32_t>(send<NSInteger>(Value<id>::object(r[0]), "compare:options:", Value<id>::object(r[1]), static_cast<NSUInteger>(r[2]))); };
}

bool system_call(const char* name, uint32_t* r) {
    static const bool filled = (fill_calls(), true);
    (void)filled;
    if (const auto it = calls().find(name); it != calls().end()) { it->second(r); return true; }
    return graphics_call(name, r) || math(name, r);
}

uint32_t g_application_cell = 0;

uint32_t cell(std::initializer_list<uint32_t> words) {
    const uint32_t at = armv7bridge::allocate(static_cast<uint32_t>(words.size() * 4));
    uint32_t next = at;
    if (at) for (const uint32_t w : words) { word_at(next) = w; next += 4; }
    return at;
}

// Data symbols whose 32-bit layout differs from the native one.
uint32_t system_data(const char* symbol) {
    const std::string s = symbol;
    if (s == "__NSConcreteStackBlock") return class_word("__NSStackBlock__");
    if (s == "__NSConcreteMallocBlock") return class_word("__NSMallocBlock__");
    if (s == "_UIEdgeInsetsZero" || s == "_CGRectZero") return cell({0, 0, 0, 0});
    if (s == "_CGPointZero" || s == "_CGSizeZero") return cell({0, 0});
    if (s == "_CGRectNull") return cell({as_word(INFINITY), as_word(INFINITY), 0, 0});
    if (s == "_CGRectInfinite") return cell({as_word(-8.98847e+37), as_word(-8.98847e+37), as_word(1.79769e+38), as_word(1.79769e+38)});
    if (s == "_CGAffineTransformIdentity") return cell({as_word(1), 0, 0, as_word(1), 0, 0});
    if (s == "_UIViewNoIntrinsicMetric" || s == "_UITableViewAutomaticDimension") return cell({as_word(-1)});
    if (s == "___stack_chk_guard") return cell({0x5afe57ac});
    if (s == "__dispatch_main_q") return host_object_handle(reinterpret_cast<uintptr_t>(shared_queue()));
    if (s == "_UIApp") {
        if (!g_application_cell) g_application_cell = cell({0});
        return g_application_cell;
    }
    return 0;
}

const bool g_installed = [] {
    armv7bridge::system_call = &system_call;
    armv7bridge::system_data = &system_data;
    return true;
}();

}  // namespace

void publish_application(id application) {
    if (g_application_cell) word_at(g_application_cell) = host_object_handle(reinterpret_cast<uintptr_t>(application));
}

id native_block(uint32_t word) {
    if (word < 0x10000 || (word & 3)) return nullptr;
    static const uint32_t stack = class_word("__NSStackBlock__"), global = class_word("__NSGlobalBlock__"),
                          heap = class_word("__NSMallocBlock__");
    const uint32_t isa = word_at(word);
    // A native block's second word is the high half of its isa.
    if (!isa || (isa != stack && isa != global && isa != heap) || !word_at(word + 4)) return nullptr;
    const uint32_t guest = copy_guest_block(word);
    if (!guest) return nullptr;
    static std::mutex mu;
    static auto* made = new std::unordered_map<uint32_t, id>();
    std::lock_guard<std::mutex> l(mu);
    id& native = (*made)[guest];
    if (!native) {
        static const NativeDescriptor descriptor{0, sizeof(NativeBlock)};
        NativeBlock local{reinterpret_cast<uintptr_t>(class_named("__NSStackBlock__")), 0, 0, &invoke_guest, &descriptor, guest};
        native = block_copy(reinterpret_cast<id>(&local));
    }
    return native;
}

}  // namespace armv7
}  // namespace app
