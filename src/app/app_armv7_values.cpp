// Values the guest's Swift runtime hands to Objective-C code as its own NSString, NSArray, NSDictionary and NSSet
// subclasses. Native code reads the fields of its own classes, so such an object is replaced by a native copy.
#include "app.hpp"

namespace app {
namespace armv7 {
namespace {

enum class Kind { other, swift_string, string, array, dictionary, set };

uint32_t word_at(uint32_t at) { return *reinterpret_cast<const uint32_t*>(static_cast<uintptr_t>(at)); }

Kind kind_of(uint32_t isa) {
    static std::mutex mu;
    static auto* known = new std::unordered_map<uint32_t, Kind>();
    std::lock_guard<std::mutex> l(mu);
    auto it = known->find(isa);
    if (it != known->end()) return it->second;
    const uint64_t host = armv7bridge::host_class ? armv7bridge::host_class(isa) : 0;
    if (!host) return Kind::other;
    const Class c = static_cast<Class>(host);
    static const Class S = class_named("NSString"), A = class_named("NSArray"), D = class_named("NSDictionary"), T = class_named("NSSet");
    const std::string name = class_name(c);
    const Kind kind = name.find("_NSContiguousString") != std::string::npos ? Kind::swift_string
                      : is_subclass(c, S)                                  ? Kind::string
                      : is_subclass(c, A)                                  ? Kind::array
                      : is_subclass(c, D)                                  ? Kind::dictionary
                      : is_subclass(c, T)                                  ? Kind::set
                                                                           : Kind::other;
    (*known)[isa] = kind;
    return kind;
}

// Swift 2's String: base address, count with two flag bits (UTF-16 elements, a Cocoa string behind it), owner.
id swift_string(uint32_t base, uint32_t count_and_flags, uint32_t owner) {
    const uint32_t count = count_and_flags & 0x3fffffff;
    if (!base) return count && owner ? Value<id>::object(owner) : str("");
    if (count_and_flags & 0x80000000u) return str16(std::u16string(reinterpret_cast<const char16_t*>(static_cast<uintptr_t>(base)), count));
    return str(std::string(reinterpret_cast<const char*>(static_cast<uintptr_t>(base)), count));
}

std::vector<id> listed(id enumerator) {
    std::vector<id> out;
    while (id next = enumerator ? send(enumerator, "nextObject") : nullptr) out.push_back(next);
    return out;
}

}  // namespace

id native_value(uint32_t word) {
    if (const id block = native_block(word)) return block;
    if (word < 0x10000 || (word & 3)) return nullptr;
    const id guest = reinterpret_cast<id>(static_cast<uintptr_t>(word));
    if (has_header(guest)) return nullptr;                   // made by this runtime, as every host object is
    const Kind kind = kind_of(word_at(word));
    if (kind == Kind::other) return nullptr;
    if (kind == Kind::swift_string) return swift_string(word_at(word + 12), word_at(word + 16), word_at(word + 20));
    if (kind == Kind::string) {
        std::u16string text(send<NSUInteger>(guest, "length"), u'\0');
        for (size_t i = 0; i < text.size(); ++i) text[i] = static_cast<char16_t>(send<uint16_t>(guest, "characterAtIndex:", static_cast<NSUInteger>(i)));
        return str16(text);
    }
    if (kind == Kind::array) {
        std::vector<id> items;
        const NSUInteger n = send<NSUInteger>(guest, "count");
        for (NSUInteger i = 0; i < n; ++i) items.push_back(send(guest, "objectAtIndex:", i));
        return arr(items);
    }
    if (kind == Kind::dictionary) {
        id copy = dict_new(true);
        for (id key : listed(send(guest, "keyEnumerator"))) dict_set(copy, key, send(guest, "objectForKey:", key));
        return autorelease(copy);
    }
    return send_cls(class_named("NSSet"), "setWithArray:", arr(listed(send(guest, "objectEnumerator"))));
}

}  // namespace armv7
}  // namespace app
