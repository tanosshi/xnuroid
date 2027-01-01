// JSONDecoder / JSONEncoder for apps running on the iOS Swift runtime, plus the CryptoKit hashes and URLRequest.
//
// Codable is driven by the app's and the standard library's own conformances; what Foundation contributes is the coder
// and its containers. Here those are small value types whose witness tables (built by app_swift_synth.cpp) point at the
// functions below, working on the loader's JSON objects.
#include <cctype>
#include <cmath>

#include "app_swift_abi.hpp"

namespace app::swift {
namespace {

struct Existential { id value; uintptr_t pad[2]; Meta type; const void* witnesses; };
thread_local bool g_snake_case = false;

struct Cursor : Ext { id array = nullptr; size_t at = 0; ~Cursor() override { release(array); } };
struct Slot : Ext { std::function<void(id)> put; id current = nullptr; bool used = false; };
id cursor(id array) {
    static const Class c = def_class("_JSONCursor", "NSObject");
    id o = alloc(c);
    ext_get<Cursor>(o)->array = retain(array);
    return o;
}
id slot(std::function<void(id)> put) {
    static const Class c = def_class("_JSONSlot", "NSObject");
    id o = alloc(c);
    ext_get<Slot>(o)->put = std::move(put);
    return o;
}
void store(id s, id v) { auto* e = ext_get<Slot>(s); e->used = true; e->current = v; e->put(v); }

id null() { return send_cls(class_named("NSNull"), "null"); }
bool is_null(id o) { return !o || o == null(); }
id mismatch() { return coding_error(4864, "The data couldn't be read because it isn't in the correct format."); }
id missing() { return coding_error(4865, "The data couldn't be read because it is missing."); }

std::string key_text(const void* key, Meta type, const void* witnesses) {
    static auto get = runtime<SWIFTCC String (*)(Meta, const void*, SELF const void*)>("_$ss9CodingKeyP11stringValueSSvgTj");
    const String s = get(type, witnesses, key);
    const std::string t = text(s);
    release_string(s);
    return t;
}
std::string key_of(const void* key, Meta container) { return key_text(key, reinterpret_cast<Meta>(container[2]), reinterpret_cast<const void*>(container[3])); }
std::string camel(const std::string& s) {
    std::string out;
    bool up = false;
    for (char c : s) {
        if (c == '_' && !out.empty()) { up = true; continue; }
        out += up ? static_cast<char>(toupper(c)) : c;
        up = false;
    }
    return out;
}
id member(id dict, const std::string& key) {
    if (id v = dict_get(dict, key.c_str())) return v;
    if (g_snake_case) for (auto& [k, v] : dict_entries(dict)) if (camel(utf8(k)) == key) return v;
    return nullptr;
}

const void* witnesses_for(const char* type, const char* protocol, Meta m) {
    static auto get = runtime<const void* (*)(const void*, Meta, const void*)>("_swift_getWitnessTable");
    return get(coder_conformance(type, protocol), m, nullptr);
}
Existential box(const char* type, const char* protocol, id owned) {
    const Meta m = coder_type(type, nullptr, nullptr);
    return {owned, {}, m, witnesses_for(type, protocol, m)};
}
Existential decoder(id json) { return box("Foundation._JSONDecoder", "Swift.Decoder", retain(json ? json : null())); }

// KeyedDecodingContainer<Key> / KeyedEncodingContainer<Key> around one of our own containers
void keyed(void* out, bool decoding, id owned, Meta key, const void* key_witnesses) {
    using Init = SWIFTCC void (*)(OUT void*, id*, Meta, Meta, const void*);   // Key's conformance follows from the container's
    static auto decode = runtime<Init>("_$ss22KeyedDecodingContainerVyAByxGqd__c3KeyQyd__Rszs0abC8ProtocolRd__lufC");
    static auto encode = runtime<Init>("_$ss22KeyedEncodingContainerVyAByxGqd__c3KeyQyd__Rszs0abC8ProtocolRd__lufC");
    const char* name = decoding ? "Foundation._JSONKeyedDecoding" : "Foundation._JSONKeyedEncoding";
    const Meta m = coder_type(name, key, key_witnesses);
    const void* w = witnesses_for(name, decoding ? "Swift.KeyedDecodingContainerProtocol" : "Swift.KeyedEncodingContainerProtocol", m);
    (decoding ? decode : encode)(out, &owned, key, m, w);
}

// ---- decoding one value ----
bool decode_any(id json, void* out, Meta type, const void* witnesses, id* error) {
    bool known = false;
    if (decode_known(json, out, type, &known)) return true;
    if (known) { *error = is_null(json) ? missing() : mismatch(); return false; }
    static auto init = runtime<SWIFTCC void (*)(OUT void*, Existential*, Meta, const void*, SELF Meta, THROWS id*)>("_$sSe4fromxs7Decoder_p_tKcfCTj");
    Existential d = decoder(json);
    id failure = nullptr;
    init(out, &d, type, witnesses, type, &failure);
    if (failure) *error = failure;
    return !failure;
}
enum class As { kBool, kString, kDouble, kFloat, kInteger };
template <As A> auto scalar(id v, id* error) {
    const bool number = is_number(v);
    if constexpr (A == As::kString) {
        if (!is_string(v)) { *error = is_null(v) ? missing() : mismatch(); return String{0, 0xE000000000000000ull}; }
        return make(utf8(v));
    } else {
        const bool boolean = v == num_b(true) || v == num_b(false);
        if (!number || boolean != (A == As::kBool)) *error = is_null(v) ? missing() : mismatch();
        if constexpr (A == As::kBool) return v == num_b(true);
        else if constexpr (A == As::kDouble) return number ? num_dval(v) : 0.0;
        else if constexpr (A == As::kFloat) return number ? static_cast<float>(num_dval(v)) : 0.0f;
        else {
            if (number && num_dval(v) != std::trunc(num_dval(v))) *error = mismatch();
            return number ? num_ival(v) : int64_t{0};
        }
    }
}
template <As A> using Scalar = decltype(scalar<A>(nullptr, nullptr));

// KeyedDecodingContainerProtocol: the container is the dictionary
template <As A> SWIFTCC Scalar<A> keyed_decode(const void* key, Meta self_type, void*, SELF id* self, THROWS id* error) { return scalar<A>(member(*self, key_of(key, self_type)), error); }
SWIFTCC void keyed_decode_any(OUT void* out, Meta, const void* key, Meta type, const void* w, Meta self_type, void*, SELF id* self, THROWS id* error) {
    id v = member(*self, key_of(key, self_type));
    if (!v) { *error = missing(); return; }
    decode_any(v, out, type, w, error);
}
SWIFTCC bool keyed_contains(const void* key, Meta self_type, void*, SELF id* self) { return member(*self, key_of(key, self_type)) != nullptr; }
SWIFTCC bool keyed_decode_nil(const void* key, Meta self_type, void*, SELF id* self, THROWS id*) { return is_null(member(*self, key_of(key, self_type))); }
SWIFTCC uintptr_t keyed_all_keys(Meta self_type, void*, SELF id* self) {
    static auto make_array = runtime<SWIFTCC Data (*)(size_t, Meta)>("_$ss27_allocateUninitializedArrayySayxG_BptBwlF");
    static auto make_key = runtime<SWIFTCC void (*)(OUT void*, String, Meta, const void*, SELF Meta)>("_$ss9CodingKeyP11stringValuexSgSS_tcfCTj");
    const auto key = reinterpret_cast<Meta>(self_type[2]);
    std::vector<void*> keys;
    for (auto& [k, v] : dict_entries(*self)) {
        void* o = malloc(vwt(key).size + 32);
        make_key(o, make(g_snake_case ? camel(utf8(k)) : utf8(k)), key, reinterpret_cast<const void*>(self_type[3]), key);
        if (vwt(key).get_tag(o, 1, key)) free(o); else keys.push_back(o);
    }
    const Data r = make_array(keys.size(), key);
    for (size_t i = 0; i < keys.size(); ++i) {
        vwt(key).init_take(reinterpret_cast<char*>(r.w1) + i * vwt(key).stride, keys[i], key);
        free(keys[i]);
    }
    return r.w0;
}
SWIFTCC void keyed_nested(OUT void* out, Meta, const void* key, Meta nested, const void* w, Meta self_type, void*, SELF id* self, THROWS id* error) {
    id v = member(*self, key_of(key, self_type));
    if (!is_dict(v)) { *error = is_null(v) ? missing() : mismatch(); return; }
    keyed(out, true, retain(v), nested, w);
}
SWIFTCC void keyed_nested_unkeyed(OUT Existential* out, const void* key, Meta self_type, void*, SELF id* self, THROWS id* error) {
    id v = member(*self, key_of(key, self_type));
    if (!is_array(v)) { *error = is_null(v) ? missing() : mismatch(); return; }
    *out = box("Foundation._JSONUnkeyedDecoding", "Swift.UnkeyedDecodingContainer", cursor(v));
}
SWIFTCC void keyed_super(OUT Existential* out, Meta, void*, SELF id* self, THROWS id*) { *out = decoder(member(*self, "super")); }
SWIFTCC void keyed_super_for(OUT Existential* out, const void* key, Meta self_type, void*, SELF id* self, THROWS id*) { *out = decoder(member(*self, key_of(key, self_type))); }

// UnkeyedDecodingContainer: a cursor over the array
id peek(id* self) { auto* c = ext_get<Cursor>(*self); return c->at < arr_items(c->array).size() ? arr_items(c->array)[c->at] : nullptr; }
void advance(id* self, id* error) { if (!*error) ++ext_get<Cursor>(*self)->at; }
template <As A> SWIFTCC Scalar<A> unkeyed_decode(Meta, void*, SELF id* self, THROWS id* error) { auto r = scalar<A>(peek(self), error); advance(self, error); return r; }
SWIFTCC void unkeyed_decode_any(OUT void* out, Meta, Meta type, const void* w, Meta, void*, SELF id* self, THROWS id* error) {
    id v = peek(self);
    if (!v) { *error = missing(); return; }
    if (decode_any(v, out, type, w, error)) ++ext_get<Cursor>(*self)->at;
}
struct OptionalInt { int64_t value; uint8_t none; };
SWIFTCC OptionalInt unkeyed_count(Meta, void*, SELF id* self) { return {static_cast<int64_t>(arr_items(ext_get<Cursor>(*self)->array).size()), 0}; }
SWIFTCC bool unkeyed_at_end(Meta, void*, SELF id* self) { return !peek(self); }
SWIFTCC size_t unkeyed_index(Meta, void*, SELF id* self) { return ext_get<Cursor>(*self)->at; }
SWIFTCC bool unkeyed_decode_nil(Meta, void*, SELF id* self, THROWS id*) { id v = peek(self); if (!v || !is_null(v)) return false; ++ext_get<Cursor>(*self)->at; return true; }
SWIFTCC void unkeyed_nested(OUT void* out, Meta, Meta nested, const void* w, Meta, void*, SELF id* self, THROWS id* error) {
    id v = peek(self);
    if (!is_dict(v)) { *error = mismatch(); return; }
    advance(self, error);
    keyed(out, true, retain(v), nested, w);
}
SWIFTCC void unkeyed_nested_unkeyed(OUT Existential* out, Meta, void*, SELF id* self, THROWS id* error) {
    id v = peek(self);
    if (!is_array(v)) { *error = mismatch(); return; }
    advance(self, error);
    *out = box("Foundation._JSONUnkeyedDecoding", "Swift.UnkeyedDecodingContainer", cursor(v));
}
SWIFTCC void unkeyed_super(OUT Existential* out, Meta, void*, SELF id* self, THROWS id* error) { *out = decoder(peek(self)); advance(self, error); }

// SingleValueDecodingContainer and Decoder: the value itself
template <As A> SWIFTCC Scalar<A> single_decode(Meta, void*, SELF id* self, THROWS id* error) { return scalar<A>(*self, error); }
SWIFTCC void single_decode_any(OUT void* out, Meta, Meta type, const void* w, Meta, void*, SELF id* self, THROWS id* error) { decode_any(*self, out, type, w, error); }
SWIFTCC bool single_decode_nil(Meta, void*, SELF id* self) { return is_null(*self); }
SWIFTCC void decoder_keyed(OUT void* out, Meta, Meta key, const void* w, Meta, void*, SELF id* self, THROWS id* error) {
    if (!is_dict(*self)) { *error = is_null(*self) ? missing() : mismatch(); return; }
    keyed(out, true, retain(*self), key, w);
}
SWIFTCC void decoder_unkeyed(OUT Existential* out, Meta, void*, SELF id* self, THROWS id* error) {
    if (!is_array(*self)) { *error = is_null(*self) ? missing() : mismatch(); return; }
    *out = box("Foundation._JSONUnkeyedDecoding", "Swift.UnkeyedDecodingContainer", cursor(*self));
}
SWIFTCC void decoder_single(OUT Existential* out, Meta, void*, SELF id* self, THROWS id*) { *out = box("Foundation._JSONSingleDecoding", "Swift.SingleValueDecodingContainer", retain(*self)); }

SWIFTCC uintptr_t no_path(Meta, void*, SELF void*) { return reinterpret_cast<uintptr_t>(darwin_dylib::symbol("__swiftEmptyArrayStorage")); }
SWIFTCC uintptr_t no_info(Meta, void*, SELF void*) { return reinterpret_cast<uintptr_t>(darwin_dylib::symbol("__swiftEmptyDictionarySingleton")); }

// ---- encoding ----
bool encode_any(const void* value, Meta type, const void* witnesses, const std::function<void(id)>& put, id* error) {
    if (id o = encode_known(value, type)) { put(o); return true; }
    static auto encode = runtime<SWIFTCC void (*)(Existential*, Meta, const void*, SELF const void*, THROWS id*)>("_$sSE6encode2toys7Encoder_p_tKFTj");
    id s = slot(put);
    Existential e = box("Foundation._JSONEncoder", "Swift.Encoder", s);
    id failure = nullptr;
    encode(&e, type, witnesses, value, &failure);
    if (!failure && !ext_get<Slot>(s)->used) put(autorelease(dict_new()));
    release(s);
    if (failure) *error = failure;
    return !failure;
}
id boxed(bool v) { return num_b(v); }
id boxed(String v) { return str(text(v)); }
id boxed(double v) { return num_d(v); }
id boxed(float v) { return num_f(v); }
id boxed(int64_t v) { return num_i(v); }
id boxed(uint64_t v) { return num_u(v); }
template <class T> SWIFTCC void keyed_encode(T v, const void* key, Meta self_type, void*, SELF id* self, THROWS id*) { dict_set(*self, key_of(key, self_type).c_str(), boxed(v)); }
template <class T> SWIFTCC void unkeyed_encode(T v, Meta, void*, SELF id* self, THROWS id*) { arr_add(*self, boxed(v)); }
template <class T> SWIFTCC void single_encode(T v, Meta, void*, SELF id* self, THROWS id*) { store(*self, boxed(v)); }
SWIFTCC void keyed_encode_nil(const void* key, Meta self_type, void*, SELF id* self, THROWS id*) { dict_set(*self, key_of(key, self_type).c_str(), null()); }
SWIFTCC void unkeyed_encode_nil(Meta, void*, SELF id* self, THROWS id*) { arr_add(*self, null()); }
SWIFTCC void single_encode_nil(Meta, void*, SELF id* self, THROWS id*) { store(*self, null()); }
SWIFTCC void keyed_encode_any(const void* v, const void* key, Meta type, const void* w, Meta self_type, void*, SELF id* self, THROWS id* error) {
    encode_any(v, type, w, [d = *self, k = key_of(key, self_type)](id o) { dict_set(d, k.c_str(), o); }, error);
}
SWIFTCC void unkeyed_encode_any(const void* v, Meta type, const void* w, Meta, void*, SELF id* self, THROWS id* error) { encode_any(v, type, w, [a = *self](id o) { arr_add(a, o); }, error); }
SWIFTCC void single_encode_any(const void* v, Meta type, const void* w, Meta, void*, SELF id* self, THROWS id* error) { encode_any(v, type, w, [s = *self](id o) { store(s, o); }, error); }
id new_dict() { return autorelease(dict_new()); }
id new_array() { return autorelease(arr_new({}, true)); }
SWIFTCC void encoder_keyed(OUT void* out, Meta, Meta key, const void* w, Meta, void*, SELF id* self) {
    id d = ext_get<Slot>(*self)->current;               // a second request continues the same object
    if (!is_dict(d)) store(*self, d = new_dict());
    keyed(out, false, retain(d), key, w);
}
SWIFTCC void encoder_unkeyed(OUT Existential* out, Meta, void*, SELF id* self) {
    id a = ext_get<Slot>(*self)->current;
    if (!is_array(a)) store(*self, a = new_array());
    *out = box("Foundation._JSONUnkeyedEncoding", "Swift.UnkeyedEncodingContainer", retain(a));
}
SWIFTCC void encoder_single(OUT Existential* out, Meta, void*, SELF id* self) { *out = box("Foundation._JSONSingleEncoding", "Swift.SingleValueEncodingContainer", retain(*self)); }
SWIFTCC void keyed_encode_nested(OUT void* out, Meta, const void* key, Meta nested, const void* w, Meta self_type, void*, SELF id* self) {
    id d = new_dict();
    dict_set(*self, key_of(key, self_type).c_str(), d);
    keyed(out, false, retain(d), nested, w);
}
SWIFTCC void keyed_encode_nested_unkeyed(OUT Existential* out, const void* key, Meta self_type, void*, SELF id* self) {
    id a = new_array();
    dict_set(*self, key_of(key, self_type).c_str(), a);
    *out = box("Foundation._JSONUnkeyedEncoding", "Swift.UnkeyedEncodingContainer", retain(a));
}
Existential encoder_into(std::function<void(id)> put) { return box("Foundation._JSONEncoder", "Swift.Encoder", slot(std::move(put))); }
SWIFTCC void keyed_encode_super(OUT Existential* out, Meta, void*, SELF id* self) { *out = encoder_into([d = *self](id o) { dict_set(d, "super", o); }); }
SWIFTCC void keyed_encode_super_for(OUT Existential* out, const void* key, Meta self_type, void*, SELF id* self) { *out = encoder_into([d = *self, k = key_of(key, self_type)](id o) { dict_set(d, k.c_str(), o); }); }
SWIFTCC size_t unkeyed_encode_count(Meta, void*, SELF id* self) { return arr_items(*self).size(); }
SWIFTCC void unkeyed_encode_nested(OUT void* out, Meta, Meta nested, const void* w, Meta, void*, SELF id* self) {
    id d = new_dict();
    arr_add(*self, d);
    keyed(out, false, retain(d), nested, w);
}
SWIFTCC void unkeyed_encode_nested_unkeyed(OUT Existential* out, Meta, void*, SELF id* self) {
    id a = new_array();
    arr_add(*self, a);
    *out = box("Foundation._JSONUnkeyedEncoding", "Swift.UnkeyedEncodingContainer", retain(a));
}
SWIFTCC void unkeyed_encode_super(OUT Existential* out, Meta, void*, SELF id* self) { *out = encoder_into([a = *self](id o) { arr_add(a, o); }); }

template <class F> void* address(F f) { return reinterpret_cast<void*>(f); }
// The scalar a requirement deals in, from its mangled name: "...S2b" / "...Sb" Bool, "S2S" / "SS" String, ...
char scalar_code(const std::string& s) {
    if (s.compare(0, 2, "S2") == 0) return s[2];
    if (s[0] == 'S') return s[1];
    return s.find("UInt") < 4 ? 'u' : 'i';
}
template <template <As> class F> void* decoder_for(char c) {
    switch (c) {
        case 'b': return F<As::kBool>::get();
        case 'S': return F<As::kString>::get();
        case 'd': return F<As::kDouble>::get();
        case 'f': return F<As::kFloat>::get();
        default: return F<As::kInteger>::get();
    }
}
template <As A> struct KeyedDecode { static void* get() { return address(&keyed_decode<A>); } };
template <As A> struct UnkeyedDecode { static void* get() { return address(&unkeyed_decode<A>); } };
template <As A> struct SingleDecode { static void* get() { return address(&single_decode<A>); } };
#define ENCODER_FOR(fn, c)                                                                                          \
    ((c) == 'b' ? address(&fn<bool>) : (c) == 'S' ? address(&fn<String>) : (c) == 'd' ? address(&fn<double>)        \
     : (c) == 'f' ? address(&fn<float>) : (c) == 'u' ? address(&fn<uint64_t>) : address(&fn<int64_t>))

}  // namespace

void* codable_witness(const std::string& s) {
    auto starts = [&](const std::string& p) { return s.compare(0, p.size(), p) == 0; };
    struct Entry { const char* name; void* fn; };
    if (s.find("P10codingPathSays9CodingKey_pGvgTq") != std::string::npos) return address(&no_path);
    if (s.find("P8userInfoSD") != std::string::npos) return address(&no_info);
    static const std::string kd = "_$ss30KeyedDecodingContainerProtocolP", ud = "_$ss24UnkeyedDecodingContainerP", sd = "_$ss28SingleValueDecodingContainerP",
                             ke = "_$ss30KeyedEncodingContainerProtocolP", ue = "_$ss24UnkeyedEncodingContainerP", se = "_$ss28SingleValueEncodingContainerP";
    auto match = [&](const std::string& prefix, std::initializer_list<Entry> all) -> void* {
        for (auto& e : all) if (starts(prefix + e.name)) return e.fn;
        return nullptr;
    };
    if (starts(kd)) {
        if (starts(kd + "6decode_6forKeyqd__")) return address(&keyed_decode_any);
        if (starts(kd + "6decode_6forKey")) return s.find("Int128") != std::string::npos ? nullptr : decoder_for<KeyedDecode>(scalar_code(s.substr(kd.size() + 15)));
        return match(kd, {{"7allKeys", address(&keyed_all_keys)}, {"8contains", address(&keyed_contains)}, {"9decodeNil", address(&keyed_decode_nil)},
                          {"06nestedC0", address(&keyed_nested)}, {"013nestedUnkeyed", address(&keyed_nested_unkeyed)},
                          {"12superDecoders", address(&keyed_super)}, {"12superDecoder6", address(&keyed_super_for)}});
    }
    if (starts(ud)) {
        if (starts(ud + "6decodeyqd__")) return address(&unkeyed_decode_any);
        if (starts(ud + "6decodey")) return s.find("Int128") != std::string::npos ? nullptr : decoder_for<UnkeyedDecode>(scalar_code(s.substr(ud.size() + 8)));
        return match(ud, {{"5count", address(&unkeyed_count)}, {"7isAtEnd", address(&unkeyed_at_end)}, {"12currentIndex", address(&unkeyed_index)},
                          {"9decodeNil", address(&unkeyed_decode_nil)}, {"06nestedC0", address(&unkeyed_nested)},
                          {"06nesteda", address(&unkeyed_nested_unkeyed)}, {"12superDecoder", address(&unkeyed_super)}});
    }
    if (starts(sd)) {
        if (starts(sd + "6decodeyqd__")) return address(&single_decode_any);
        if (starts(sd + "6decodey")) return s.find("Int128") != std::string::npos ? nullptr : decoder_for<SingleDecode>(scalar_code(s.substr(sd.size() + 8)));
        return match(sd, {{"9decodeNil", address(&single_decode_nil)}});
    }
    if (starts(ke)) {
        if (starts(ke + "6encode_6forKeyyqd__")) return address(&keyed_encode_any);
        if (starts(ke + "6encode_6forKeyy") && s.find("Int128") == std::string::npos) { const char c = scalar_code(s.substr(ke.size() + 16)); return ENCODER_FOR(keyed_encode, c); }
        return match(ke, {{"9encodeNil", address(&keyed_encode_nil)}, {"06nestedC0", address(&keyed_encode_nested)}, {"013nestedUnkeyed", address(&keyed_encode_nested_unkeyed)},
                          {"12superEncoders", address(&keyed_encode_super)}, {"12superEncoder6", address(&keyed_encode_super_for)}});
    }
    if (starts(ue)) {
        if (starts(ue + "6encodeyyqd__")) return address(&unkeyed_encode_any);
        if (starts(ue + "6encodeyy") && s.find("Int128") == std::string::npos) { const char c = scalar_code(s.substr(ue.size() + 9)); return ENCODER_FOR(unkeyed_encode, c); }
        return match(ue, {{"5count", address(&unkeyed_encode_count)}, {"9encodeNil", address(&unkeyed_encode_nil)}, {"06nestedC0", address(&unkeyed_encode_nested)},
                          {"06nesteda", address(&unkeyed_encode_nested_unkeyed)}, {"12superEncoder", address(&unkeyed_encode_super)}});
    }
    if (starts(se)) {
        if (starts(se + "6encodeyyqd__")) return address(&single_encode_any);
        if (starts(se + "6encodeyy") && s.find("Int128") == std::string::npos) { const char c = scalar_code(s.substr(se.size() + 9)); return ENCODER_FOR(single_encode, c); }
        return match(se, {{"9encodeNil", address(&single_encode_nil)}});
    }
    return match("_$ss7", {{"DecoderP9container", address(&decoder_keyed)}, {"DecoderP16unkeyed", address(&decoder_unkeyed)}, {"DecoderP20single", address(&decoder_single)},
                           {"EncoderP9container", address(&encoder_keyed)}, {"EncoderP16unkeyed", address(&encoder_unkeyed)}, {"EncoderP20single", address(&encoder_single)}});
}

// ---- JSONDecoder, JSONEncoder ----
struct Coder { Meta isa; uint64_t refs; bool snake, pretty; };
SWIFT_FN("_$s10Foundation11JSONDecoderCACycfc", Coder*, SELF Coder* self) { self->snake = self->pretty = false; return self; }
SWIFT_FN("_$s10Foundation11JSONEncoderCACycfc", Coder*, SELF Coder* self) { self->snake = self->pretty = false; return self; }
SWIFT_FN("_$s10Foundation11JSONDecoderC19keyDecodingStrategyAC03KeydE0OvsTj", void, const uint32_t* v, SELF Coder* self) { self->snake = v[8] == *static_cast<const uint32_t*>(resolve_symbol("_$s10Foundation11JSONDecoderC19KeyDecodingStrategyO20convertFromSnakeCaseyA2EmFWC")); }
SWIFT_FN("_$s10Foundation11JSONDecoderC6decode_4fromxxm_AA4DataVtKSeRzlFTj", void, OUT void* out, Meta, Data d, Meta type, const void* w, SELF Coder* self, THROWS id* error) {
    const std::string b = bytes_of(d);
    id root = json_parse(reinterpret_cast<const uint8_t*>(b.data()), b.size());
    if (!root) { *error = mismatch(); return; }
    const bool before = g_snake_case;
    g_snake_case = self->snake;
    id failure = nullptr;
    if (!decode_any(root, out, type, w, &failure)) *error = failure;
    g_snake_case = before;
}
SWIFT_FN("_$s10Foundation11JSONEncoderC6encodeyAA4DataVxKSERzlFTj", Data, const void* value, Meta type, const void* w, SELF Coder* self, THROWS id* error) {
    id root = nullptr, failure = nullptr;
    std::string out;
    if (!encode_any(value, type, w, [&](id o) { root = o; }, &failure)) { *error = failure; return {0, 0}; }
    if (!json_write(root, out, self->pretty)) { *error = mismatch(); return {0, 0}; }
    return make_data(out.data(), out.size());
}

// ---- CryptoKit hashes ----
// A running hash is the message so far; digests are their bytes.
static id hash_start() { return send(send_cls(class_named("NSMutableData"), "alloc"), "init"); }
SWIFT_FN("_$s9CryptoKit6SHA256VACycfC", void, OUT id* r) { *r = hash_start(); }
SWIFT_FN("_$s9CryptoKit6SHA384VACycfC", void, OUT id* r) { *r = hash_start(); }
SWIFT_FN("_$s9CryptoKit6SHA512VACycfC", void, OUT id* r) { *r = hash_start(); }
SWIFT_FN("_$s9CryptoKit8InsecureO3MD5VAEycfC", void, OUT id* r) { *r = hash_start(); }
SWIFT_FN("_$s9CryptoKit8InsecureO4SHA1VAEycfC", void, OUT id* r) { *r = hash_start(); }
SWIFT_FN("_$s9CryptoKit12HashFunctionP6update13bufferPointerySW_tFTj", void, const uint8_t* from, const uint8_t* to, Meta, void*, SELF id* self) { if (to > from) send<void>(*self, "appendBytes:length:", from, static_cast<unsigned long>(to - from)); }
SWIFT_FN("_$s9CryptoKit12HashFunctionPAAE6update4datayqd___t10Foundation12DataProtocolRd__lF", void, const void* v, Meta, Meta type, void*, void*, SELF id* self) {
    id d = to_object(v, type);
    if (is_data(d)) send<void>(*self, "appendData:", d);
}
SWIFT_FN("_$s9CryptoKit12HashFunctionP8finalize6DigestQzyFTj", void, OUT id* r, Meta type, void*, SELF id* self) {
    using Hash = uint8_t* (*)(const void*, uint32_t, uint8_t*);
    struct Kind { const char *type, *fn; size_t size; };
    static const Kind kinds[] = {{"_$s9CryptoKit6SHA256VMa", "_CC_SHA256", 32}, {"_$s9CryptoKit6SHA384VMa", "_CC_SHA384", 48}, {"_$s9CryptoKit6SHA512VMa", "_CC_SHA512", 64},
                                 {"_$s9CryptoKit8InsecureO3MD5VMa", "_CC_MD5", 16}, {"_$s9CryptoKit8InsecureO4SHA1VMa", "_CC_SHA1", 20}};
    uint8_t digest[64] = {};
    size_t n = 32;
    for (auto& k : kinds) {
        auto accessor = reinterpret_cast<SWIFTCC Data (*)(uintptr_t)>(resolve_symbol(k.type));
        if (reinterpret_cast<Meta>(accessor(0).w0) != type) continue;
        n = k.size;
        if (auto fn = reinterpret_cast<Hash>(resolve_symbol(k.fn))) fn(data_bytes(*self), static_cast<uint32_t>(data_len(*self)), digest);
        else log("CryptoKit: %s is not available", k.fn);
    }
    *r = data_new(digest, n);
}
SWIFT_FN("_$s9CryptoKit6DigestPAAE12makeIterators08IndexingE0VySays5UInt8VGGyF", Data, Meta, void*, SELF id* self) {
    static auto make_array = runtime<SWIFTCC Data (*)(size_t, Meta)>("_$ss27_allocateUninitializedArrayySayxG_BptBwlF");
    const Data a = make_array(data_len(*self), meta("_$ss5UInt8VN"));
    std::memcpy(reinterpret_cast<void*>(a.w1), data_bytes(*self), data_len(*self));
    return {a.w0, 0};
}

// ---- URLRequest ----
static id mutable_request(id* self) {                   // value semantics: change a private copy
    id next = send(*self, "mutableCopy");
    release(*self);
    return *self = next;
}
SWIFT_FN("_$s10Foundation10URLRequestV3url11cachePolicy15timeoutIntervalAcA3URLV_So017NSURLRequestCacheE0VSdtcfC", void, OUT id* r, id* url, unsigned long policy, double timeout) {
    *r = send(send_cls(class_named("NSMutableURLRequest"), "alloc"), "initWithURL:cachePolicy:timeoutInterval:", *url, policy, timeout);
    release(*url);
}
SWIFT_FN("_$s10Foundation10URLRequestV3urlAA3URLVSgvg", void, OUT id* r, SELF id* self) { *r = retain(send(*self, "URL")); }
SWIFT_FN("_$s10Foundation10URLRequestV10httpMethodSSSgvs", void, String v, SELF id* self) { send<void>(mutable_request(self), "setHTTPMethod:", v.object ? str(text(v)) : nullptr); release_string(v); }
SWIFT_FN("_$s10Foundation10URLRequestV15timeoutIntervalSdvs", void, double v, SELF id* self) { send<void>(mutable_request(self), "setTimeoutInterval:", v); }
SWIFT_FN("_$s10Foundation10URLRequestV8httpBodyAA4DataVSgvs", void, Data d, SELF id* self) { const std::string b = bytes_of(d); send<void>(mutable_request(self), "setHTTPBody:", d.w1 == kNoData.w1 ? nullptr : autorelease(data_new(b.data(), b.size()))); }
SWIFT_FN("_$s10Foundation10URLRequestV19_bridgeToObjectiveCSo12NSURLRequestCyF", id, SELF id* self) { return retain(*self); }
SWIFT_FN("_$s10Foundation10URLRequestV36_unconditionallyBridgeFromObjectiveCyACSo12NSURLRequestCSgFZ", void, OUT id* r, id o) { *r = retain(o); }

}  // namespace app::swift
