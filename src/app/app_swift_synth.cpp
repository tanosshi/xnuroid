// Stand-ins for the Swift modules that only exist inside iOS (SwiftUI, Foundation's overlay, StoreKit, Combine, ...).
//
// The guest imports two kinds of symbols from them. Descriptors, metadata and conformances are data the Swift runtime
// walks, so they are built here in the documented ABI layout from what the mangled name says: nothing in them is a
// guess about behaviour, only identity ("a struct called Foundation.Date"). Functions without an implementation get a
// stub that returns the empty value of their declared type ("" / [] / nil / 0) rather than raw zero registers.
//
// All records live in one arena because the ABI links them with 32-bit relative references.
#include <sys/mman.h>

#include <algorithm>
#include <cctype>
#include <map>
#include <mutex>

#include "../loader/darwin_dylib.hpp"
#include "app.hpp"
#include "app_swift_abi.hpp"

extern "C" void native_guest_free(void* p);

namespace app {
namespace {

constexpr size_t kArenaSize = 8u << 20, kCodeOffset = 6u << 20;
uint8_t *g_arena, *g_next, *g_code;
std::recursive_mutex g_mu;

struct Protocol { uint8_t* descriptor = nullptr; uint8_t* requirements = nullptr; std::vector<std::string> names; };
struct Type { uint8_t* descriptor = nullptr; void* metadata = nullptr; void* accessor = nullptr; };
std::map<std::string, Protocol> g_protocols;
std::map<std::string, Type> g_types;
std::map<std::string, void*> g_made, g_modules;
std::map<std::string, std::string> g_conformances;   // imported conformance descriptors, demangled

uint8_t* take(size_t n, size_t align = 8) {
    g_next = reinterpret_cast<uint8_t*>((reinterpret_cast<uintptr_t>(g_next) + align - 1) & ~(align - 1));
    uint8_t* p = g_next;
    g_next += n;
    if (g_next > g_arena + kCodeOffset) { log("swift synth: arena exhausted"); abort(); }
    return p;
}
void rel(void* field, const void* target) {
    *static_cast<int32_t*>(field) = target ? static_cast<int32_t>(static_cast<const uint8_t*>(target) - static_cast<uint8_t*>(field)) : 0;
}
// A relative reference to something outside the arena goes through a pointer slot and is tagged in bit 0.
void rel_indirect(void* field, const void* target) {
    auto* slot = reinterpret_cast<const void**>(take(8));
    *slot = target;
    rel(field, slot);
    *static_cast<int32_t*>(field) |= 1;
}
const char* text(const std::string& s) {
    auto* p = take(s.size() + 1, 1);
    std::memcpy(p, s.c_str(), s.size() + 1);
    return reinterpret_cast<const char*>(p);
}
void* code(std::initializer_list<uint32_t> ins, std::initializer_list<uint64_t> literals) {
    const size_t n = ((ins.size() + 1) & ~size_t{1}) * 4, total = n + literals.size() * 8;
    if (g_code + total > g_arena + kArenaSize) { log("swift synth: code arena exhausted"); abort(); }
    uint8_t* p = g_code;
    g_code += total;
    std::copy(ins.begin(), ins.end(), reinterpret_cast<uint32_t*>(p));
    std::copy(literals.begin(), literals.end(), reinterpret_cast<uint64_t*>(p + n));
    __builtin___clear_cache(reinterpret_cast<char*>(p), reinterpret_cast<char*>(p + total));
    return p;
}

std::string demangle(const std::string& symbol) {
    using Fn = char* (*)(const char*, size_t, char*, size_t*, uint32_t);
    static const Fn fn = reinterpret_cast<Fn>(darwin_dylib::symbol("_swift_demangle"));
    if (!fn) return "";
    const char* name = symbol.c_str() + 1;
    char* out = fn(name, symbol.size() - 1, nullptr, nullptr, 0);
    std::string s = out ? out : "";
    if (out) native_guest_free(out);   // the runtime allocates from the guest heap
    return s;
}
bool strip(std::string& s, const char* prefix) {
    const size_t n = std::strlen(prefix);
    if (s.compare(0, n, prefix) != 0) return false;
    s.erase(0, n);
    return true;
}
bool ends(const std::string& s, const char* suffix) {
    const size_t n = std::strlen(suffix);
    return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
}
// "(extension in Foundation):__C.NSTimer.TimerPublisher" and "Foundation.Date" -> {"Foundation", "TimerPublisher"}
void split(std::string path, std::string& module, std::string& name) {
    if (strip(path, "(extension in ")) {
        const size_t e = path.find("):");
        module = path.substr(0, e);
    } else module = path.substr(0, path.find('.'));
    path = path.substr(0, path.find('<'));
    name = path.substr(path.rfind('.') + 1);
}

void* module_descriptor(const std::string& name) {
    void*& m = g_modules[name];
    if (!m) {
        auto* d = take(12, 4);
        *reinterpret_cast<uint32_t*>(d) = 0x40;   // kind module, unique
        rel(d + 8, text(name));
        m = d;
    }
    return m;
}

// ---- protocols ----
// ProtocolDescriptor {flags, parent, name, signature requirements, requirements, associated type names} followed by
// {flags, default implementation} per requirement. A requirement's index is its witness-table slot minus one.
Protocol& protocol(const std::string& path) {
    Protocol& p = g_protocols[path];
    if (p.descriptor) return p;
    std::string module, name;
    split(path, module, name);
    const size_t n = p.names.size();
    auto* d = take(24 + 8 * n, 8);
    auto* w = reinterpret_cast<uint32_t*>(d);
    w[0] = 0x10043;   // kind protocol, unique, not class-constrained
    rel(d + 4, module_descriptor(module));
    rel(d + 8, text(name));
    w[4] = static_cast<uint32_t>(n);
    std::string associated;
    p.descriptor = d;
    p.requirements = d + 24;
    for (size_t i = 0; i < n; ++i) {
        std::string s = p.names[i];
        uint32_t kind = 1 | 0x10;
        if (strip(s, "base conformance descriptor for ")) kind = 0;
        else if (strip(s, "associated type descriptor for ")) {
            kind = 7;
            associated += (associated.empty() ? "" : " ") + s.substr(s.rfind('.') + 1);
        } else if (strip(s, "associated conformance descriptor for ")) kind = 8;
        else if (s.find(".getter") != std::string::npos) kind = 3 | 0x10;
        else if (s.find(".setter") != std::string::npos) kind = 4 | 0x10;
        else if (s.find(".init(") != std::string::npos) kind = 2;
        *reinterpret_cast<uint32_t*>(p.requirements + 8 * i) = kind;
    }
    if (!associated.empty()) rel(d + 20, text(associated));
    return p;
}

// ---- nominal types ----
// What the imports reveal about a type: how many generic parameters it has and what they must conform to.
struct Shape { size_t params = 0; std::vector<std::pair<char, std::string>> conforms; bool known = false; };
std::map<std::string, Shape> g_shapes;
std::map<std::string, char> g_kinds;   // V struct, O enum, C class

std::string without_arguments(const std::string& path) {
    std::string out;
    int depth = 0;
    for (char c : path) {
        if (c == '<') ++depth;
        if (!depth) out += c;
        if (c == '>' && depth) --depth;
    }
    return out;
}
// Every "Module.Type<A, B>.Nested" in a demangled name contributes its parameter counts.
void learn_shapes(const std::string& d) {
    for (size_t i = 0; i < d.size(); ++i) {
        if (d[i] != '<' || !i || !(isalnum(static_cast<uint8_t>(d[i - 1])) || d[i - 1] == '_')) continue;
        size_t from = i;
        while (from && (isalnum(static_cast<uint8_t>(d[from - 1])) || strchr("._", d[from - 1]))) --from;
        size_t args = 1, end = i + 1;
        bool plain = true;
        for (int depth = 1; end < d.size() && depth; ++end) {
            if (d[end] == '<' || d[end] == '(' || d[end] == '[') ++depth;
            else if (d[end] == ')' || d[end] == ']' || (d[end] == '>' && d[end - 1] != '-')) --depth;
            else if (d[end] == ',' && depth == 1) ++args;
            if (!d.compare(end, 7, " where ")) plain = false;
        }
        const std::string path = d.substr(from, i - from);
        if (!plain || path.find('.') == std::string::npos) continue;
        Shape& s = g_shapes[path];
        s.params = std::max(s.params, args);
        for (size_t at = end; at < d.size() && d[at] == '.';) {
            size_t stop = at + 1;
            while (stop < d.size() && (isalnum(static_cast<uint8_t>(d[stop])) || d[stop] == '_')) ++stop;
            if (!isupper(static_cast<uint8_t>(d[at + 1]))) break;
            Shape& nested = g_shapes[without_arguments(d.substr(from, stop - from))];
            nested.params = std::max(nested.params, args);
            at = stop;
        }
    }
}
// "protocol conformance descriptor for <A, B where A: Combine.Publisher> Combine.Publishers.Map<A, B> : ..."
void learn_signature(std::string d) {
    if (!strip(d, "protocol conformance descriptor for <")) return;
    const size_t where = d.find(" where "), close = d.find("> ");
    const size_t colon = d.find(" : ", close);
    if (close == std::string::npos || colon == std::string::npos) return;
    Shape& s = g_shapes[without_arguments(d.substr(close + 2, colon - close - 2))];
    std::vector<std::pair<char, std::string>> conforms;
    if (where < close) {
        std::string list = d.substr(where + 7, close - where - 7) + ", ";
        for (size_t at; (at = list.find(", ")) != std::string::npos; list.erase(0, at + 2))
            if (list.size() > 3 && list[1] == ':') conforms.push_back({list[0], list.substr(3, at - 3)});
    }
    // a conditional conformance adds requirements the type itself does not have
    if (!s.known || conforms.size() < s.conforms.size()) s.conforms = conforms;
    s.known = true;
}

// Data's two words own a storage object unless the value is inline or empty.
uint64_t data_owner(const void* v) {
    const auto* w = static_cast<const uint64_t*>(v);
    const unsigned tag = w[1] >> 62;
    return tag == 1 || tag == 2 ? w[1] & 0x3FFFFFFFFFFFFFFFull : 0;
}
void data_retain(const void* v, int by) {
    static auto retain = swift::runtime<void* (*)(uint64_t)>("_swift_retain");
    static auto release = swift::runtime<void (*)(uint64_t)>("_swift_release");
    for (uint64_t o : {data_owner(v), static_cast<const uint64_t*>(v)[1] >> 62 == 2 ? *static_cast<const uint64_t*>(v) : 0})
        if (o) { if (by > 0) retain(o); else release(o); }
}
void data_destroy(void* v, swift::Meta) { data_retain(v, -1); }
void* data_init_copy(void* d, const void* s, swift::Meta) { data_retain(s, 1); std::memcpy(d, s, 16); return d; }
void* data_buffer_copy(void* d, void* s, swift::Meta m) { return data_init_copy(d, s, m); }
void* data_assign_copy(void* d, const void* s, swift::Meta) { data_retain(s, 1); data_retain(d, -1); std::memmove(d, s, 16); return d; }
void* data_init_take(void* d, void* s, swift::Meta) { std::memcpy(d, s, 16); return d; }
void* data_assign_take(void* d, void* s, swift::Meta) { data_retain(d, -1); std::memcpy(d, s, 16); return d; }
uint32_t data_get_tag(const void* v, uint32_t, swift::Meta) { return static_cast<const uint64_t*>(v)[1] >> 60 == 15 ? 1 : 0; }
void data_store_tag(void* v, uint32_t which, uint32_t, swift::Meta) { if (which) *static_cast<swift::Data*>(v) = swift::kNoData; }

// Enums of other modules: 32 payload bytes and the case number. Payloads are moved bitwise and never released.
constexpr size_t kEnumPayload = 32;
struct EnumWitnesses { swift::Witnesses base; uint32_t (*tag)(const void*, swift::Meta); void (*project)(void*, swift::Meta); void (*inject)(void*, uint32_t, swift::Meta); };
void enum_destroy(void*, swift::Meta) {}
void* enum_copy(void* d, const void* s, swift::Meta) { std::memmove(d, s, kEnumPayload + 8); return d; }
void* enum_take(void* d, void* s, swift::Meta m) { return enum_copy(d, s, m); }
// Value buffers hold three words, so a copied existential keeps the payload in a box of its own.
void* enum_buffer(void* d, void* s, swift::Meta) {
    static auto retain = swift::runtime<void* (*)(void*)>("_swift_retain");
    void* box = *static_cast<void**>(s);
    *static_cast<void**>(d) = retain(box);
    return static_cast<char*>(box) + 16;
}
uint32_t enum_get_single(const void* v, uint32_t cases, swift::Meta) {
    const uint32_t t = *reinterpret_cast<const uint32_t*>(static_cast<const char*>(v) + kEnumPayload + 4);
    return t <= cases ? t : 0;
}
void enum_store_single(void* v, uint32_t which, uint32_t, swift::Meta) { *reinterpret_cast<uint32_t*>(static_cast<char*>(v) + kEnumPayload + 4) = which; }
uint32_t enum_tag(const void* v, swift::Meta) { return *reinterpret_cast<const uint32_t*>(static_cast<const char*>(v) + kEnumPayload); }
void enum_project(void*, swift::Meta) {}
void enum_inject(void* v, uint32_t tag, swift::Meta) {
    auto* w = reinterpret_cast<uint32_t*>(static_cast<char*>(v) + kEnumPayload);
    w[0] = tag;
    w[1] = 0;
}
const void* value_witnesses(const std::string& path, bool is_enum) {
    static const swift::Witnesses data{data_buffer_copy, data_destroy, data_init_copy, data_assign_copy, data_init_take, data_assign_take,
                                       data_get_tag, data_store_tag, 16, 16, 7, 1};
    static const EnumWitnesses enumeration{{enum_buffer, enum_destroy, enum_copy, enum_copy, enum_take, enum_take, enum_get_single,
                                            enum_store_single, kEnumPayload + 8, kEnumPayload + 8, 7 | 0x20000 | 0x200000, 0x7fffffff},
                                           enum_tag, enum_project, enum_inject};
    if (is_enum) return &enumeration;
    if (path == "Foundation.Data") return &data;
    if (path == "Foundation.UUID") return darwin_dylib::symbol("_$sBi128_WV");
    auto has = [&](const char* part) { return path.find(part) != std::string::npos; };
    // one plain word; everything else is carried as one retainable object reference
    const bool word = path == "Foundation.Date" || path == "CoreGraphics.CGFloat" || has("Dispatch") || has("String.Encoding") ||
                      has("SchedulerOptions") || has("SchedulerTimeType") || path == "os.OSSignpostID" || has("OutputFormatting");
    return darwin_dylib::symbol(word ? "_$sBi64_WV" : "_$sBOWV");
}
extern "C" void* app_synth_instantiate(const uint8_t* descriptor, const uintptr_t* arguments, const void*, const std::string* path) {
    const bool is_class = (*reinterpret_cast<const uint32_t*>(descriptor) & 31) == 16, is_enum = (*reinterpret_cast<const uint32_t*>(descriptor) & 31) == 18;
    const auto* header = reinterpret_cast<const uint16_t*>(descriptor + (is_class ? 44 : 28) + 8);
    const size_t n = header[2];
    if (is_class) {
        auto* m = const_cast<uintptr_t*>(swift::native_class(strdup(("_TtSynth." + *path).c_str()), 128, nullptr, descriptor));
        std::copy(arguments, arguments + n, m + 10);
        return m;
    }
    auto* m = static_cast<uintptr_t*>(calloc(3 + n + 1, 8));
    m[0] = reinterpret_cast<uintptr_t>(value_witnesses(*path, is_enum));
    m[1] = is_enum ? 0x201 : 0x200;
    m[2] = reinterpret_cast<uintptr_t>(descriptor);
    std::copy(arguments, arguments + n, m + 3);
    return m + 1;
}
// Accessor of a generic type: up to three key arguments in registers, more behind a pointer.
extern "C" swift::Data app_synth_access(uintptr_t request, uintptr_t a, uintptr_t b, uintptr_t c, const uint8_t* descriptor) {
    static auto get = swift::runtime<SWIFTCC swift::Data (*)(uintptr_t, const void*, const void*)>("_swift_getGenericMetadata");
    const bool is_class = (*reinterpret_cast<const uint32_t*>(descriptor) & 31) == 16;
    const size_t n = reinterpret_cast<const uint16_t*>(descriptor + (is_class ? 44 : 28) + 8)[2];
    const uintptr_t args[3] = {a, b, c};
    return get(request, n > 3 ? reinterpret_cast<const void*>(a) : args, descriptor);
}
void* runtime_protocol(const std::string& name);

Type& nominal(std::string path, char kind) {
    path = without_arguments(path);
    if (auto k = g_kinds.find(path); k != g_kinds.end()) kind = k->second;
    Type& t = g_types[path];
    if (t.descriptor) return t;
    std::string module, name;
    split(path, module, name);
    const bool is_enum = kind == 'O', is_class = kind == 'C';
    Shape shape;
    if (auto it = g_shapes.find(path); it != g_shapes.end()) shape = it->second;
    std::vector<std::pair<char, void*>> conforms;
    for (auto& [param, proto] : shape.conforms)
        if (void* pd = runtime_protocol(proto)) conforms.push_back({param, pd});
    const std::string parent = path.substr(0, path.rfind('.'));
    const bool nested = g_shapes.count(parent) && g_shapes[parent].params;
    const void* context = nested ? nominal(parent, 'V').descriptor : static_cast<uint8_t*>(module_descriptor(module));

    const size_t fixed = is_class ? 44 : 28, generic = shape.params ? 16 + ((shape.params + 3) & ~size_t{3}) + 12 * conforms.size() : 0;
    auto* d = take(fixed + generic, 8);
    t.descriptor = d;
    const uint32_t base_kind = is_class ? 16 : is_enum ? 18 : 17;
    *reinterpret_cast<uint32_t*>(d) = base_kind | 0x40 | (shape.params ? 0x80 : 0);
    rel(d + 4, context);
    rel(d + 8, text(name));
    const size_t keys = shape.params + conforms.size();
    if (is_class) {
        auto* w = reinterpret_cast<uint32_t*>(d);
        w[6] = 2;
        w[7] = static_cast<uint32_t>(10 + keys);
        w[8] = static_cast<uint32_t>(keys);
    }
    if (shape.params) {
        uint8_t* h = d + fixed;
        rel(h, take(16 * 8, 16));                       // instantiation cache
        auto* pattern = take(5 * 4, 4);
        // ldr x3, #16; ldr x17, #20; br x17
        rel(pattern, code({0x58000083u, 0x580000B1u, 0xD61F0220u, 0xD503201Fu},
                          {reinterpret_cast<uint64_t>(new std::string(path)), reinterpret_cast<uint64_t>(&app_synth_instantiate)}));
        rel(h + 4, pattern);
        auto* counts = reinterpret_cast<uint16_t*>(h + 8);
        counts[0] = static_cast<uint16_t>(shape.params);
        counts[1] = static_cast<uint16_t>(conforms.size());
        counts[2] = static_cast<uint16_t>(keys);
        std::memset(h + 16, 0x80, shape.params);
        uint8_t* r = h + 16 + ((shape.params + 3) & ~size_t{3});
        for (auto& [param, pd] : conforms) {
            *reinterpret_cast<uint32_t*>(r) = 0x80;     // protocol requirement, passed as a key argument
            const int i = param - 'A';
            rel(r + 4, text(i == 0 ? "x" : i == 1 ? "q_" : "q" + std::to_string(i - 2) + "_"));
            rel_indirect(r + 8, pd);
            r += 12;
        }
        // ldr x4, #16; ldr x17, #20; br x17
        t.accessor = code({0x58000084u, 0x580000B1u, 0xD61F0220u, 0xD503201Fu},
                          {reinterpret_cast<uint64_t>(d), reinterpret_cast<uint64_t>(&app_synth_access)});
        rel(d + 12, t.accessor);
        return t;
    }
    if (is_class) t.metadata = const_cast<uintptr_t*>(swift::native_class(text("_TtSynth." + path), 128, nullptr, d));
    else {
        auto* m = reinterpret_cast<uintptr_t*>(take(4 * 8, 16));
        m[0] = reinterpret_cast<uintptr_t>(value_witnesses(path, is_enum));
        m[1] = is_enum ? 0x201 : 0x200;
        m[2] = reinterpret_cast<uintptr_t>(d);
        t.metadata = m + 1;
    }
    // accessor(request) -> {metadata, complete}:  ldr x0, #16; mov x1, #0; ret
    t.accessor = code({0x58000080u, 0xD2800001u, 0xD65F03C0u, 0xD503201Fu}, {reinterpret_cast<uint64_t>(t.metadata)});
    rel(d + 12, t.accessor);
    return t;
}
char kind_before(const std::string& symbol, size_t suffix) {
    for (size_t i = symbol.size() - suffix; i-- > 0;)
        if (symbol[i] == 'V' || symbol[i] == 'O' || symbol[i] == 'C') return symbol[i];
    return 'V';
}

// ---- function stubs ----
struct StubResult { const char* name; uint64_t x0, x1, indirect; };   // read by app_synth_enter (app_msgsend.s)
extern "C" void app_synth_enter();
void* synth_stub(const char* name, uint64_t x0, uint64_t x1, bool indirect) {
    auto* r = new StubResult{name, x0, x1, indirect};
    // ldr x16, #16; ldr x17, #20; br x17
    return code({0x58000090u, 0x580000B1u, 0xD61F0220u, 0xD503201Fu},
                {reinterpret_cast<uint64_t>(r), reinterpret_cast<uint64_t>(&app_synth_enter)});
}
// "method descriptor for static Swift.Equatable.== infix(A, A) -> Swift.Bool", by the address of its record.
std::string requirement_symbol(const uint32_t* record) {
    static const auto all = [] {
        std::unordered_map<const void*, std::string> m;
        for (auto& e : darwin_dylib::exports_ending("Tq")) m[e.second] = e.first;
        return m;
    }();
    auto it = all.find(record);
    return it == all.end() ? "" : it->second;
}
void* empty_result(const std::string& symbol, const std::string& signature);
void* synth_stub(const char* name, uint64_t x0, uint64_t x1, bool indirect);

// ---- conformances ----
// "protocol conformance descriptor for Foundation.Date : Swift.Hashable in Foundation"
// A protocol by demangled name: the app's imports first, then the runtime's own exports.
void* runtime_protocol(const std::string& proto) {
    if (g_protocols.count(proto)) return protocol(proto).descriptor;
    static const auto runtime = [] {
        std::unordered_map<std::string, void*> m;
        for (auto& e : darwin_dylib::exports_ending("Mp")) {
            std::string n = demangle(e.first);
            if (strip(n, "protocol descriptor for ")) m[n] = e.second;
        }
        return m;
    }();
    auto it = runtime.find(proto);
    return it != runtime.end() ? it->second : nullptr;
}
// Associated types are stored as tagged mangled names, resolved against the conforming type's own arguments. "@" stands
// for a symbolic reference to Combine.Publisher, "{Module.Type}" for one to that type.
const char* mangled(const std::string& pattern) {
    std::vector<std::pair<char, const uint8_t*>> parts;
    for (size_t i = 0; i < pattern.size(); ++i) {
        if (pattern[i] == '@') parts.push_back({1, protocol("Combine.Publisher").descriptor});
        else if (pattern[i] == '{') {
            const size_t end = pattern.find('}', i);
            parts.push_back({1, nominal(pattern.substr(i + 1, end - i - 1), 'V').descriptor});
            i = end;
        } else parts.push_back({pattern[i], nullptr});
    }
    auto* p = take(parts.size() * 5 + 2, 2);
    uint8_t* out = p;
    for (auto& [c, target] : parts) {
        *out++ = static_cast<uint8_t>(c);
        if (!target) continue;
        const int32_t offset = static_cast<int32_t>(target - out);
        std::memcpy(out, &offset, 4);
        out += 4;
    }
    return reinterpret_cast<const char*>(p) + 1;
}
const char* associated_type(const std::string& type, const std::string& name) {
    struct Entry { const char *type, *output, *failure; };
    static const char kUp[] = "6Output@Qz", kUpFailure[] = "7Failure@Qz", kNever[] = "s5NeverO";
    static const Entry table[] = {
        {"Combine.AnyPublisher", "x", "q_"}, {"Combine.PassthroughSubject", "x", "q_"}, {"Combine.CurrentValueSubject", "x", "q_"},
        {"Combine.Published.Publisher", "x", kNever}, {"Combine.ObservableObjectPublisher", "yt", kNever},
        {"Combine.Publishers.Map", "q_", kUpFailure}, {"Combine.Publishers.CompactMap", "q_", kUpFailure},
        {"Combine.Publishers.RemoveDuplicates", kUp, kUpFailure}, {"Combine.Publishers.Drop", kUp, kUpFailure},
        {"Combine.Publishers.ReceiveOn", kUp, kUpFailure}, {"Combine.Publishers.Throttle", kUp, kUpFailure},
        {"Combine.Publishers.Autoconnect", kUp, kUpFailure}, {"Combine.Publishers.CombineLatest", "6Output@Qz_6Output@Qy_t", kUpFailure},
        {"TimerPublisher", "{Foundation.Date}", kNever}, {"NSNotificationCenter.Publisher", "{Foundation.Notification}", kNever}};
    for (auto& e : table)
        if (type == e.type || ends(type, (std::string(".") + e.type).c_str())) {
            if (name == "Output") return mangled(e.output);
            if (name == "Failure") return mangled(e.failure);
        }
    if (name == "Key" && type.compare(0, 20, "Foundation._JSONKeye") == 0) return mangled("x");
    // asynchronous sequences
    struct Stream { const char *type, *element, *failure; };
    static const Stream streams[] = {
        {"StoreKit.Transaction.Transactions", "{StoreKit.VerificationResult}y{StoreKit.Transaction}G", kNever},
        {"StoreKit.Storefront.Storefronts", "{StoreKit.Storefront}", kNever}, {"StoreKit.PurchaseIntent.PurchaseIntents", "{StoreKit.PurchaseIntent}", kNever},
        {"StoreKit.Message.Messages", "{StoreKit.Message}", kNever}, {"NSFileHandle.AsyncBytes", "s5UInt8V", "s5Error_p"},
        {"NSURLSession.AsyncBytes", "s5UInt8V", "s5Error_p"}, {"Foundation.AsyncLineSequence", "SS", "s5Error_p"}};
    for (auto& e : streams) {
        const size_t at = type.find(e.type);
        if (at == std::string::npos) continue;
        if (name == "AsyncIterator") return mangled("{" + type + ".AsyncIterator}");
        if (name == "Element") return mangled(e.element);
        if (name == "Failure") return mangled(e.failure);
    }
    return nullptr;
}
extern "C" const void* app_synth_associated_conformance(const void* type, const void*, const void*, const void* proto) {
    static auto conforms = swift::runtime<const void* (*)(const void*, const void*)>("_swift_conformsToProtocol");
    const void* table = conforms(type, proto);
    if (trace_enabled("SWIFT_SYNTH")) {
        const auto* w = static_cast<void* const*>(table);
        log("swift synth: %p : %p -> %p [%p %p %p %p %p %p]", type, proto, table, w ? w[0] : nullptr, w ? w[1] : nullptr, w ? w[2] : nullptr, w ? w[3] : nullptr, w ? w[4] : nullptr, w ? w[5] : nullptr);
    }
    return table;
}
void* associated_conformance(const std::string& requirement) {   // "... for Combine.Publisher.Combine.Publisher.Failure: Swift.Error"
    void* pd = runtime_protocol(requirement.substr(requirement.rfind(": ") + 2));
    if (!pd) return nullptr;
    // tagged reference to an access function: 0xFF, 0x07, relative address
    auto* p = take(8, 2);
    p[0] = 0xFF;
    p[1] = 7;
    const int32_t offset = static_cast<int32_t>(static_cast<uint8_t*>(code({0x58000083u, 0x580000B1u, 0xD61F0220u, 0xD503201Fu},
        {reinterpret_cast<uint64_t>(pd), reinterpret_cast<uint64_t>(&app_synth_associated_conformance)})) - (p + 2));
    std::memcpy(p + 2, &offset, 4);
    return p + 1;
}
// ---- async functions ----
// An async function is called through {relative code address, context size}. It finishes by jumping to the resume
// function stored in its context (x22 + 8), with any error in x20; one that just returns leaves its caller suspended.
void* async_record(void* entry) {
    auto* r = take(8, 4);
    rel(r, entry);
    reinterpret_cast<uint32_t*>(r)[1] = 64;
    return r;
}
void* never_resumes() {                                 // a stream that has no events
    static void* record = async_record(code({0xD65F03C0u, 0xD503201Fu}, {}));
    return record;
}
extern "C" void* app_synth_async_error(const char* name) {
    log("swift async stub: %s", name);
    return swift::unavailable_error();
}
void* finishes_empty(const std::string& symbol, const std::string& signature) {
    const std::string r = signature.substr(signature.rfind("-> ") + 3);
    const bool throws = signature.find(" async throws ") != std::string::npos;
    const char* name = strdup(symbol.c_str());
    if (throws)
        // stp x22, x30, [sp, #-16]!; ldr x0, name; ldr x17, fn; blr x17; ldp x22, x30, [sp], #16; mov x20, x0; ldr x1, [x22, #8]; br x1
        return async_record(code({0xA9BF7BF6u, 0x580000E0u, 0x58000111u, 0xD63F0220u, 0xA8C17BF6u, 0xAA0003F4u, 0xF94006C1u, 0xD61F0020u},
                                 {reinterpret_cast<uint64_t>(name), reinterpret_cast<uint64_t>(&app_synth_async_error)}));
    if (ends(r, "?"))
        // an absent value: null reference, or the "none" word of an enum:  str xzr, [x0]; (mov w9, #1; str w9, [x0, #36]); ldr x1, [x22, #8]; br x1
        return async_record(r.find("VerificationResult") != std::string::npos
                                ? code({0xF900001Fu, 0x52800029u, 0xB9002409u, 0xF94006C1u, 0xD61F0020u}, {})
                                : code({0xF900001Fu, 0xF94006C1u, 0xD61F0020u}, {}));
    return async_record(code({0xD2800000u, 0xF94006C1u, 0xD61F0020u}, {}));
}

void* conformance(const std::string& symbol, std::string s);
// The witness table for `type : protocol` when the app itself imports that conformance, else an empty one.
void* base_table(const std::string& type, const void* protocol_descriptor) {
    auto name = [](const void* descriptor) {
        const char* field = static_cast<const char*>(descriptor) + 8;
        return std::string(field + *reinterpret_cast<const int32_t*>(field));
    };
    const char* parent = static_cast<const char*>(protocol_descriptor) + 4;
    const int32_t at = *reinterpret_cast<const int32_t*>(parent);
    const void* module = (at & 1) ? *reinterpret_cast<const void* const*>(parent + (at & ~1)) : parent + at;
    const std::string wanted = type + " : " + name(module) + "." + name(protocol_descriptor);
    for (auto& [symbol, demangled] : g_conformances) {
        const size_t pos = demangled.find(wanted);
        if (pos == std::string::npos || demangled.compare(pos + wanted.size(), 4, " in ") != 0) continue;
        const auto* f = static_cast<const int32_t*>(swift_synth_symbol(symbol));
        return const_cast<char*>(reinterpret_cast<const char*>(f + 2) + f[2]);
    }
    return take(8 * 32);
}
void* conformance(const std::string& symbol, std::string s) {
    strip(s, "protocol conformance descriptor for ");
    strip(s, "protocol witness table for ");
    if (s[0] == '<') s = s.substr(s.find("> ") + 2);
    const size_t colon = s.find(" : "), in = s.rfind(" in ");
    if (colon == std::string::npos) return nullptr;
    const std::string type = s.substr(0, colon), proto = s.substr(colon + 3, in == std::string::npos ? in : in - colon - 3);
    void* pd = runtime_protocol(proto);
    if (!pd) pd = protocol(proto).descriptor;
    const uint32_t n = reinterpret_cast<uint32_t*>(pd)[4];
    auto* table = reinterpret_cast<void**>(take(8 * (n + 1), 8));
    auto* c = take(28, 8);
    const std::string plain = without_arguments(type);
    rel_indirect(c, pd);
    if (type.compare(0, 4, "__C.") == 0 && type.find('.', 4) == std::string::npos && ends(type, "Object")) {
        rel(c + 4, text(type.substr(4)));
        *reinterpret_cast<uint32_t*>(c + 12) = 2u << 3;   // an Objective-C class, referenced by name
    } else {
        rel(c + 4, nominal(type, 'V').descriptor);
        if (g_shapes.count(plain) && g_shapes[plain].params) {
            // one table per instantiation: the runtime caches resolved associated types in it
            *reinterpret_cast<uint32_t*>(c + 12) = 1u << 17;
            reinterpret_cast<uint16_t*>(c + 16)[0] = static_cast<uint16_t>(n + 1);
            reinterpret_cast<uint16_t*>(c + 16)[1] = 1;
            rel(c + 24, take(16 * 8, 16));
        }
    }
    rel(c + 8, table);
    table[0] = c;
    const auto* records = reinterpret_cast<const uint32_t*>(pd) + 6;
    const uint32_t signature = reinterpret_cast<uint32_t*>(pd)[3];
    const auto* requirement = records + signature * 3;
    const int32_t names_at = reinterpret_cast<const int32_t*>(pd)[5];
    const std::string names = names_at ? static_cast<const char*>(pd) + 20 + names_at : "";
    size_t type_index = 0;
    for (uint32_t i = 1; i <= n; ++i) {
        const uint32_t what = requirement[2 * i - 2] & 15;
        const std::string req = g_protocols.count(proto) ? g_protocols[proto].names[i - 1] : "";
        std::string associated = req.substr(req.rfind('.') + 1);
        if (what == 7 && req.empty()) {                 // the runtime's own protocol lists the names in order
            size_t from = 0;
            for (size_t k = type_index++; k && from != std::string::npos; --k) from = names.find(' ', from + 1);
            associated = from == std::string::npos ? "" : names.substr(from ? from + 1 : 0);
            associated = associated.substr(0, associated.find(' '));
        }
        if (requirement[2 * i - 2] & 0x20) table[i] = never_resumes();
        else if (proto == "Swift.AsyncSequence" && what == 8) table[i] = associated_conformance(": Swift.AsyncIteratorProtocol");
        else if (what == 8 && plain.compare(0, 20, "Foundation._JSONKeye") == 0) table[i] = associated_conformance(": Swift.CodingKey");
        else if (proto == "Swift.AsyncSequence" && what == 1) table[i] = synth_stub(strdup(symbol.c_str()), 0, 0, true);
        else if (what == 7) {
            if (const char* m = associated_type(plain, associated)) table[i] = const_cast<char*>(m);
        } else if (what == 8 && !req.empty()) table[i] = associated_conformance(req);
        if (what == 0 || table[i]) continue;
        const std::string mangled_member = req.empty() ? requirement_symbol(requirement + 2 * i - 2) : "";
        const std::string member = mangled_member.empty() ? req : demangle(mangled_member);
        if (!mangled_member.empty() && (table[i] = swift::codable_witness(mangled_member))) continue;
        if (!swift::overlay().count(symbol + "#" + std::to_string(i))) table[i] = swift::generic_witness(member);
        // the protocol's own default implementation, where it has one
        const int32_t* fallback = reinterpret_cast<const int32_t*>(requirement + 2 * i - 1);
        if (!table[i] && *fallback && req.empty()) table[i] = const_cast<char*>(reinterpret_cast<const char*>(fallback) + *fallback);
        if (!table[i]) table[i] = empty_result(symbol + "#" + std::to_string(i), member);
    }
    // Inherited protocols come first, in the order of the signature's protocol requirements on Self.
    uint32_t base = 1;
    for (uint32_t k = 0; k < signature && base <= n; ++k) {
        const int32_t* r = reinterpret_cast<const int32_t*>(records + 3 * k);
        if ((r[0] & 0x1f) != 0 || (requirement[2 * base - 2] & 15) != 0) continue;
        const char* target = reinterpret_cast<const char*>(r + 2) + (r[2] & ~3);
        const void* inherited = (r[2] & 1) ? *reinterpret_cast<const void* const*>(target) : target;
        table[base++] = base_table(type, inherited);
    }
    return symbol.size() > 2 && ends(symbol, "WP") ? static_cast<void*>(table) : c;
}

extern "C" void app_synth_note(const char* name) {
    static std::mutex mu;
    static std::unordered_map<const char*, int> seen;
    std::lock_guard<std::mutex> l(mu);
    if (seen[name]++ == 0) log("swift stub: %s", name);
}

std::string result_type(const std::string& s) {
    size_t at = s.rfind(" -> ");
    if (at != std::string::npos) return s.substr(at + 4);
    at = s.rfind(" : ");
    return at != std::string::npos ? s.substr(at + 3) : "";
}
void* empty_result(const std::string& symbol, const std::string& signature) {
    auto real = swift::overlay().find(symbol);   // witnesses ("<conformance>#<n>") an overlay module implements
    if (real != swift::overlay().end()) return real->second;
    uint64_t x0 = 0, x1 = 0, indirect = 0;
    const std::string r = signature.find(".setter : ") == std::string::npos ? result_type(signature) : "";
    auto starts = [&](const char* p) { return r.compare(0, std::strlen(p), p) == 0; };
    if (r == "Swift.String") x1 = 0xE000000000000000ull;
    else if (ends(r, "?")) indirect = 0;
    else if (starts("[") || starts("Swift.Dictionary<") || starts("Swift.Array<") || starts("Swift.Set<")) {
        const bool dictionary = starts("Swift.Dictionary<") || (starts("[") && r.find(" : ") != std::string::npos);
        const char* e = dictionary ? "__swiftEmptyDictionarySingleton" : starts("Swift.Set<") ? "__swiftEmptySetSingleton" : "__swiftEmptyArrayStorage";
        x0 = reinterpret_cast<uint64_t>(darwin_dylib::symbol(e));
    } else if (auto it = g_types.find(r); it != g_types.end() || starts("SwiftUI.") || starts("Foundation.") || starts("StoreKit.")) {
        // Opaque structs of other modules come back through x8; objects come back in x0.
        const bool object = it != g_types.end() && it->second.metadata && *static_cast<uintptr_t*>(it->second.metadata) > 0x800;
        if (r == "Foundation.Data") x1 = 0xC000000000000000ull;   // Data's empty representation, returned directly
        else indirect = !object;
    }
    const char* name = strdup(symbol.c_str());
    return synth_stub(name, x0, x1, indirect != 0);
}

}  // namespace

}  // namespace app
namespace app::swift {
Meta coder_type(const char* name, Meta key, const void* key_witnesses) {
    std::lock_guard<std::recursive_mutex> l(g_mu);
    Type& t = nominal(name, 'V');
    if (!key) return static_cast<Meta>(t.metadata);
    using Accessor = SWIFTCC Data (*)(uintptr_t, Meta, const void*);
    return reinterpret_cast<Meta>(reinterpret_cast<Accessor>(t.accessor)(0, key, key_witnesses).w0);
}
const void* coder_conformance(const char* type, const char* protocol) {
    std::lock_guard<std::recursive_mutex> l(g_mu);
    void*& c = g_made[std::string(type) + ":" + protocol];
    if (!c) c = conformance(std::string(type) + "Mc", std::string(type) + " : " + protocol + " in Foundation");
    return c;
}
}  // namespace app::swift
namespace app {
// Value types that Foundation makes convertible to Objective-C classes. Registered with the runtime, these drive every
// `as? String`, `as AnyObject` and collection bridge, including the ones inside the standard library.
static void register_bridging() {
    struct Bridge { const char *descriptor, *type, *object; bool generic; };
    static const Bridge bridges[] = {
        {"_$sSSMn", "", "So8NSStringC", false}, {"_$sSiMn", "", "So8NSNumberC", false}, {"_$sSdMn", "", "So8NSNumberC", false},
        {"_$sSfMn", "", "So8NSNumberC", false}, {"_$sSbMn", "", "So8NSNumberC", false}, {"_$sSuMn", "", "So8NSNumberC", false},
        {"_$sSaMn", "", "So7NSArrayC", true}, {"_$sSDMn", "", "So12NSDictionaryC", true}, {"_$sShMn", "", "So5NSSetC", true},
        {"", "CoreGraphics.CGFloat", "So8NSNumberC", false}, {"", "Foundation.Date", "So6NSDateC", false}, {"", "Foundation.Data", "So6NSDataC", false},
        {"", "Foundation.URL", "So5NSURLC", false}, {"", "Foundation.UUID", "So6NSUUIDC", false}, {"", "Foundation.Locale", "So8NSLocaleC", false}};
    const void* pd = darwin_dylib::symbol("_$ss21_ObjectiveCBridgeableMp");
    const uint32_t n = reinterpret_cast<const uint32_t*>(pd)[4];
    const auto* requirement = reinterpret_cast<const uint32_t*>(pd) + 6 + 3 * reinterpret_cast<const uint32_t*>(pd)[3];
    std::vector<void*> made;
    for (auto& b : bridges) {
        auto* table = reinterpret_cast<void**>(take(8 * (n + 1), 8));
        auto* c = take(28, 8);
        rel_indirect(c, pd);
        auto* slot = reinterpret_cast<const void**>(take(8));
        *slot = *b.descriptor ? darwin_dylib::symbol(b.descriptor) : nominal(b.type, 'V').descriptor;
        rel(c + 4, slot);
        rel(c + 8, table);
        *reinterpret_cast<uint32_t*>(c + 12) = 1u << 3 | (b.generic ? 1u << 17 : 0);   // indirect reference to the type
        if (b.generic) {
            reinterpret_cast<uint16_t*>(c + 16)[0] = static_cast<uint16_t>(n + 1);
            reinterpret_cast<uint16_t*>(c + 16)[1] = 1;
            rel(c + 24, take(16 * 8, 16));
        }
        table[0] = c;
        int method = 0;
        for (uint32_t i = 1; i <= n; ++i) {
            if ((requirement[2 * i - 2] & 15) == 7) table[i] = const_cast<char*>(mangled(b.object));
            else if (method < 4) table[i] = swift::bridge_witness(method++);
        }
        made.push_back(c);
    }
    for (auto& [symbol, demangled] : g_conformances) {
        made.push_back(swift_synth_symbol(symbol));
        std::string type = demangled;
        strip(type, "protocol conformance descriptor for ");
        if (type[0] == '<') type = type.substr(type.find("> ") + 2);
        const size_t at = type.find(" : Swift.AsyncSequence in ");
        if (at == std::string::npos) continue;
        const std::string iterator = without_arguments(type.substr(0, at)) + ".AsyncIterator : Swift.AsyncIteratorProtocol in ";
        bool imported = false;
        for (auto& other : g_conformances) imported |= other.second.find(iterator) != std::string::npos;
        if (!imported) made.push_back(conformance(symbol + ".AsyncIterator", iterator + "Foundation"));
    }
    auto* records = reinterpret_cast<int32_t*>(take(4 * made.size(), 4));
    for (size_t i = 0; i < made.size(); ++i) rel(records + i, made[i]);
    swift::runtime<void (*)(const void*, const void*)>("_swift_registerProtocolConformances")(records, records + made.size());
    log("swift synth: registered %zu conformances", made.size());
}

void prepare_swift_synth(const std::vector<std::string>& imports) {
    std::lock_guard<std::recursive_mutex> l(g_mu);
    if (!darwin_swift() || g_arena) return;
    void* p = mmap(nullptr, kArenaSize, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) { log("swift synth: no arena"); return; }
    g_arena = g_next = static_cast<uint8_t*>(p);
    g_code = g_arena + kCodeOffset;
    // Requirement slots have to be numbered before the first descriptor is handed out.
    std::vector<std::string> requirements;
    for (auto& s : imports) {
        if (s.compare(0, 3, "_$s") != 0 || darwin_dylib::symbol(s)) continue;
        const std::string d = demangle(s);
        learn_shapes(d);
        if (ends(s, "Mc")) learn_signature(d);
        for (auto [suffix, prefix] : {std::pair{"Mn", "nominal type descriptor for "}, {"Ma", "type metadata accessor for "}, {"N", "type metadata for "}})
            if (std::string path = d; ends(s, suffix) && strip(path, prefix)) g_kinds[without_arguments(path)] = kind_before(s, std::strlen(suffix));
        if (ends(s, "Mc")) g_conformances[s] = demangle(s);
        if (ends(s, "Mp") || ends(s, "TL")) {
            std::string d = demangle(s);
            if (strip(d, "protocol descriptor for ") || strip(d, "protocol requirements base descriptor for ")) g_protocols[d];
        } else if (ends(s, "Tq") || ends(s, "Tl") || ends(s, "Tn") || ends(s, "Tb")) requirements.push_back(demangle(s));
    }
    size_t orphan = 0;
    for (auto& r : requirements) {
        std::string path = r.substr(r.find(" for ") + 5);
        strip(path, "static ");
        Protocol* owner = nullptr;
        size_t best = 0;
        for (auto& [name, proto] : g_protocols)
            if (name.size() > best && path.compare(0, name.size(), name) == 0 && (path[name.size()] == '.' || path[name.size()] == ':')) {
                owner = &proto;
                best = name.size();
            }
        if (owner) owner->names.push_back(r);
        else { ++orphan; if (getenv("LOADER_SWIFT_META_TRACE")) log("swift synth: no protocol for %s", r.c_str()); }
    }
    for (auto& [name, proto] : g_protocols) std::sort(proto.names.begin(), proto.names.end());
    // never referenced by name in an app, yet every publisher's conformance has to answer them
    if (g_protocols.count("Combine.Publisher"))
        for (const char* r : {"_$s6Output7Combine9PublisherPTl", "_$s7Failure7Combine9PublisherPTl", "_$s7Combine9PublisherP7FailureAC_s5ErrorTn"})
            g_protocols["Combine.Publisher"].names.push_back(demangle(r));
    for (auto& [name, proto] : g_protocols) std::sort(proto.names.begin(), proto.names.end());
    for (const char* keyed : {"Foundation._JSONKeyedDecoding", "Foundation._JSONKeyedEncoding"}) g_shapes[keyed] = {1, {{'A', "Swift.CodingKey"}}, true};
    register_bridging();
    log("swift synth: %zu protocols, %zu requirements (%zu of other kinds), arena %p", g_protocols.size(), requirements.size(), orphan, static_cast<void*>(g_arena));
}

void* swift_synth_symbol(const std::string& symbol) {
    std::lock_guard<std::recursive_mutex> l(g_mu);
    if (!g_arena || symbol.compare(0, 3, "_$s") != 0) return nullptr;
    auto it = g_made.find(symbol);
    if (it != g_made.end()) return it->second;
    std::string d = demangle(symbol);
    void* out = nullptr;
    if (ends(symbol, "Mp") && strip(d, "protocol descriptor for ")) out = protocol(d).descriptor;
    else if (ends(symbol, "TL") && strip(d, "protocol requirements base descriptor for ")) out = protocol(d).requirements - 8;
    else if (ends(symbol, "Ma") && strip(d, "type metadata accessor for ")) out = nominal(d, kind_before(symbol, 2)).accessor;
    else if (ends(symbol, "Mn") && strip(d, "nominal type descriptor for ")) out = nominal(d, kind_before(symbol, 2)).descriptor;
    else if (ends(symbol, "N") && strip(d, "type metadata for ")) out = nominal(d, kind_before(symbol, 1)).metadata;
    else if (ends(symbol, "Mc") || ends(symbol, "WP")) out = conformance(symbol, d);
    else if (ends(symbol, "Tq") || ends(symbol, "Tl") || ends(symbol, "Tn") || ends(symbol, "Tb")) {
        for (auto& [name, proto] : g_protocols) {
            auto at = std::find(proto.names.begin(), proto.names.end(), d);
            if (at != proto.names.end()) out = protocol(name).requirements + 8 * (at - proto.names.begin());
        }
    } else if (ends(symbol, "WC")) {   // enum case discriminator: a per-type ordinal
        static std::map<std::string, uint32_t> next;
        auto* p = reinterpret_cast<uint32_t*>(take(8));
        *p = next[d.substr(0, d.rfind('.'))]++;
        out = p;
    }
    if (!out && ends(symbol, "Tu")) out = symbol.find("AsyncIteratorV4next") != std::string::npos ? never_resumes() : finishes_empty(symbol, d);
    if (!out) out = empty_result(symbol, d);
    return g_made[symbol] = out;
}

}  // namespace app
