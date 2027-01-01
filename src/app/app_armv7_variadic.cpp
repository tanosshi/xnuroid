// Variadic messages sent by 32-bit guest code. A guest passes its extra arguments as 32-bit words (64-bit integers and
// doubles as two, unaligned); the native bodies read one 64-bit slot per argument, so the format says how to widen them.
#include "app.hpp"

#include <cstdlib>

#include "app_armv7_abi.hpp"

extern "C" {
#define BODY(R, thunk, body) void thunk(); R body(id self, SEL s, id first, const uint64_t* va);
BODY(id, app_th_stringWithFormat, app_impl_stringWithFormat)
BODY(id, app_th_initWithFormat, app_impl_initWithFormat)
BODY(id, app_th_stringByAppendingFormat, app_impl_stringByAppendingFormat)
BODY(void, app_th_appendFormat, app_impl_appendFormat)
BODY(id, app_th_arrayWithObjects, app_impl_arrayWithObjects)
BODY(id, app_th_initWithObjects, app_impl_initWithObjects)
BODY(id, app_th_setWithObjects, app_impl_setWithObjects)
BODY(id, app_th_dictionaryWithObjectsAndKeys, app_impl_dictionaryWithObjectsAndKeys)
BODY(id, app_th_initWithObjectsAndKeys, app_impl_initWithObjectsAndKeys)
#undef BODY
id app_initWithFormat_arguments(id self, SEL s, id format, const uint64_t* va);
id app_initWithFormat_locale_arguments(id self, SEL s, id format, id locale, const uint64_t* va);
}

namespace app::armv7 {
namespace {

enum class Kind { word, sign, wide, real, object };

// The kind of every argument `format` consumes, in the order of the argument list.
std::vector<Kind> kinds(const std::string& format) {
    std::vector<Kind> out;
    auto note = [&](size_t at, Kind k) { if (out.size() <= at) out.resize(at + 1, Kind::word); out[at] = k; };
    size_t next = 0;
    for (const char* p = format.c_str(); *p; ++p) {
        if (*p != '%') continue;
        if (*++p == '%') continue;
        char* end = nullptr;
        size_t position = 0;
        if (const unsigned long n = std::strtoul(p, &end, 10); n && end && *end == '$') { position = n; p = end + 1; }
        int longs = 0;
        for (; *p && std::strchr("-+ #0'123456789.*hlqLzjt", *p); ++p) {
            if (*p == '*') note(next++, Kind::sign);
            else if (*p == 'l') ++longs;
            else if (*p == 'q' || *p == 'j') longs = 2;
        }
        if (!*p) break;
        const Kind kind = *p == '@' ? Kind::object : std::strchr("fFeEgGaA", *p) ? Kind::real : longs > 1 ? Kind::wide
                          : std::strchr("diD", *p) ? Kind::sign : Kind::word;
        note(position ? position - 1 : next++, kind);
    }
    return out;
}

std::vector<uint64_t> widen(const std::string& format, const uint32_t* words) {
    std::vector<uint64_t> slots;
    for (const Kind k : kinds(format)) {
        uint64_t v = *words++;
        if (k == Kind::wide || k == Kind::real) v |= static_cast<uint64_t>(*words++) << 32;
        else if (k == Kind::sign) v = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(v)));
        else if (k == Kind::object) v = reinterpret_cast<uint64_t>(Value<id>::object(static_cast<uint32_t>(v)));
        slots.push_back(v);
    }
    slots.push_back(0);
    return slots;
}
std::vector<uint64_t> until_nil(const uint32_t* words) {
    std::vector<uint64_t> slots;
    for (; *words && slots.size() < armv7bridge::kFrameWords; ++words) slots.push_back(reinterpret_cast<uint64_t>(Value<id>::object(*words)));
    slots.insert(slots.end(), 2, 0);
    return slots;
}

template <auto Body, bool Format> void call(IMP, id self, SEL s, const uint32_t* words, uint32_t* result) {
    const id first = Value<id>::object(words[0]);
    const std::vector<uint64_t> slots = Format ? widen(utf8(first), words + 1) : until_nil(words[0] ? words + 1 : words);
    if constexpr (std::is_void_v<decltype(Body(self, s, first, nullptr))>) Body(self, s, first, slots.data());
    else Value<id>::write(result, Body(self, s, first, slots.data()), s, -1);
}
// -initWithFormat:arguments: and -initWithFormat:locale:arguments: take the guest's va_list, a pointer to its words.
template <int List> void call_list(IMP, id self, SEL s, const uint32_t* words, uint32_t* result) {
    const id format = Value<id>::object(words[0]);
    const auto* list = reinterpret_cast<const uint32_t*>(static_cast<uintptr_t>(words[List]));
    const std::vector<uint64_t> slots = list ? widen(utf8(format), list) : std::vector<uint64_t>(1, 0);
    Value<id>::write(result, app_impl_initWithFormat(self, s, format, slots.data()), s, -1);
}

template <class F> void note_call(F* imp, void (*how)(IMP, id, SEL, const uint32_t*, uint32_t*)) {
    note_signature(reinterpret_cast<IMP>(imp), new Signature{how, armv7bridge::kFrameWords, 1, false});
}

const bool g_noted = [] {
    note_call(&app_th_stringWithFormat, &call<&app_impl_stringWithFormat, true>);
    note_call(&app_th_initWithFormat, &call<&app_impl_initWithFormat, true>);
    note_call(&app_th_stringByAppendingFormat, &call<&app_impl_stringByAppendingFormat, true>);
    note_call(&app_th_appendFormat, &call<&app_impl_appendFormat, true>);
    note_call(&app_th_arrayWithObjects, &call<&app_impl_arrayWithObjects, false>);
    note_call(&app_th_initWithObjects, &call<&app_impl_initWithObjects, false>);
    note_call(&app_th_setWithObjects, &call<&app_impl_setWithObjects, false>);
    note_call(&app_th_dictionaryWithObjectsAndKeys, &call<&app_impl_dictionaryWithObjectsAndKeys, false>);
    note_call(&app_th_initWithObjectsAndKeys, &call<&app_impl_initWithObjectsAndKeys, false>);
    note_call(&app_initWithFormat_arguments, &call_list<1>);
    note_call(&app_initWithFormat_locale_arguments, &call_list<2>);
    return true;
}();

}  // namespace
}  // namespace app::armv7
