// Swift calling convention and the iOS value layouts shared by the overlay modules (app_swift_foundation.cpp, ...).
#pragma once
#include "../loader/darwin_dylib.hpp"
#include "app.hpp"

#define SWIFTCC __attribute__((swiftcall))
#define SELF __attribute__((swift_context))             // x20
#define OUT __attribute__((swift_indirect_result))      // x8
#define THROWS __attribute__((swift_error_result))      // x21, follows SELF

namespace app::swift {

struct String { uint64_t count, object; };
struct Substring { uint64_t start, end; String base; };
struct Data { uint64_t w0, w1; };
constexpr String kNoString{0, 0};                       // Optional<String>.none
constexpr Data kNoData{0, 0xF000000000000000ull};       // Optional<Data>.none
using Meta = const uintptr_t*;                          // type metadata; its value witness table is at [-1]

struct Witnesses {
    void* (*init_buffer_copy)(void*, void*, Meta);
    void (*destroy)(void*, Meta);
    void* (*init_copy)(void*, const void*, Meta);
    void* (*assign_copy)(void*, const void*, Meta);
    void* (*init_take)(void*, void*, Meta);
    void* (*assign_take)(void*, void*, Meta);
    uint32_t (*get_tag)(const void*, uint32_t, Meta);
    void (*store_tag)(void*, uint32_t, uint32_t, Meta);
    size_t size, stride;
    uint32_t flags, extra_inhabitants;
};
inline const Witnesses& vwt(Meta m) { return *reinterpret_cast<const Witnesses*>(m[-1]); }
inline size_t align_mask(Meta m) { return vwt(m).flags & 0xff; }

std::string text(String s);
String make(const std::string& s);                      // +1
inline String make(id s) { return s ? make(utf8(s)) : kNoString; }
std::string text_of(const void* value, Meta type);      // any StringProtocol value
Data make_data(const void* p, size_t n);                // +1
std::string bytes_of(Data d);
void release_string(String s);
id to_object(const void* value, Meta type);             // +0 autoreleased; bridges a value of any type
void from_object(id o, void* out, Meta type);           // initializes *out
// Metadata of a native Swift root class with `size`-byte instances; a null `destroy` just frees the instance.
Meta native_class(const char* mangled, size_t size, void* destroy, const void* descriptor = nullptr);
void* bridge_witness(int method);                       // _ObjectiveCBridgeable: to, force, conditional, unconditional
id unavailable_error();                                 // +1 NSError for a service that does not exist here
// JSON coding (app_swift_codable.cpp): witnesses by mangled requirement, and the coder types they belong to.
void* codable_witness(const std::string& requirement_symbol);
Meta coder_type(const char* name, Meta key, const void* key_witnesses);
const void* coder_conformance(const char* type, const char* protocol);
id coding_error(long code, const char* what);           // +1
bool decode_known(id json, void* out, Meta type, bool* known);   // Foundation's own Decodable types
id encode_known(const void* value, Meta type);          // +0, null for types that encode themselves
void* generic_witness(const std::string& requirement);  // standard-protocol behaviour for any bridged type, or null
template <class F> F runtime(const char* symbol) { return reinterpret_cast<F>(darwin_dylib::symbol(symbol)); }
inline Meta meta(const char* symbol) { return reinterpret_cast<Meta>(darwin_dylib::symbol(symbol)); }

// Symbols the overlay modules implement; consulted before the Android-era shims.
std::unordered_map<std::string, void*>& overlay();
struct Export { Export(const char* name, void* fn) { overlay()[name] = fn; } };

}  // namespace app::swift

#define SW_CAT2(a, b) a##b
#define SW_CAT(a, b) SW_CAT2(a, b)
// SWIFT_FN("symbol", result, params...) { body }: one exported Swift function per source line.
#define SWIFT_FN(sym, R, ...)                                                                                     \
    static SWIFTCC R SW_CAT(sw_, __LINE__)(__VA_ARGS__);                                                          \
    static ::app::swift::Export SW_CAT(ex_, __LINE__)(sym, reinterpret_cast<void*>(&SW_CAT(sw_, __LINE__)));       \
    static SWIFTCC R SW_CAT(sw_, __LINE__)(__VA_ARGS__)
