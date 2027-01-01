// Messages between armv7 guest code and native methods, marshalled by the C++ type of each method (app_armv7_abi.hpp).
#include "app.hpp"

#include <strings.h>

namespace app {
namespace armv7 {
namespace {

std::unordered_map<IMP, const Signature*>& signatures() {
    static auto* table = new std::unordered_map<IMP, const Signature*>();
    return *table;
}
std::mutex g_signatures_mu;

// The selector's keyword in front of argument `part`, or the whole selector for the result.
std::string keyword(SEL s, int part) {
    std::string text = s ? s : "";
    for (int i = 0; i < part; ++i) {
        const size_t colon = text.find(':');
        text = colon == std::string::npos ? std::string() : text.substr(colon + 1);
    }
    if (part >= 0) text = text.substr(0, text.find(':'));
    for (char& c : text) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return text;
}
bool mentions(SEL s, int part, std::initializer_list<const char*> words) {
    const std::string k = keyword(s, part);
    for (const char* w : words) if (k.find(w) != std::string::npos) return true;
    return false;
}

}  // namespace

void note_signature(IMP imp, const Signature* signature) {
    std::lock_guard<std::mutex> l(g_signatures_mu);
    signatures()[imp] = signature;
}
const Signature* signature_of(IMP imp) {
    std::lock_guard<std::mutex> l(g_signatures_mu);
    auto it = signatures().find(imp);
    return it == signatures().end() ? nullptr : it->second;
}

bool wide_double(SEL s, int part) { return mentions(s, part, {"time", "interval", "duration", "delay", "double"}); }
bool wide_integer(SEL s, int part) { return mentions(s, part, {"longlong", "int64", "expectedcontentlength", "offsetinfile", "fileoffset"}); }
bool names_selector(SEL s, int part) { return mentions(s, part, {"selector", "action"}); }

uint32_t guest_text(const char* text) {
    const uint64_t at = reinterpret_cast<uint64_t>(text);
    if (at >> 32 == 0) return static_cast<uint32_t>(at);
    static std::mutex mu;
    static auto* copies = new std::unordered_map<std::string, uint32_t>();
    std::lock_guard<std::mutex> l(mu);
    uint32_t& copy = (*copies)[text];
    if (!copy && armv7bridge::allocate) {
        const size_t n = std::strlen(text) + 1;
        copy = armv7bridge::allocate(static_cast<uint32_t>(n));
        if (copy) std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(copy)), text, n);
    }
    return copy;
}

namespace {

// Answers a guest message from the native method it resolves to. `above` is the class a [super ...] is written in.
armv7bridge::Reply reply(uint32_t receiver, const char* selector, uint64_t above, uint32_t buffer, const uint32_t* words,
                         uint32_t* result) {
    id self = reinterpret_cast<id>(host_object_pointer(receiver));
    if (!self || !selector || !*selector) return armv7bridge::Reply::unknown;
    const SEL s = sel(selector);
    IMP imp = above ? lookup_super(static_cast<Class>(above), s) : lookup(self, s);
    if (!above && !(imp && armv7bridge::is_imp && armv7bridge::is_imp(reinterpret_cast<uint64_t>(imp))))
        if (const id value = native_value(receiver)) { self = value; imp = lookup(self, s); }
    if (!imp) return armv7bridge::Reply::unknown;
    if (armv7bridge::is_imp && armv7bridge::is_imp(reinterpret_cast<uint64_t>(imp))) {
        result[0] = static_cast<uint32_t>(reinterpret_cast<uint64_t>(imp));
        return armv7bridge::Reply::guest_method;
    }
    const Signature* signature = signature_of(imp);
    if (!signature || signature->buffer != (buffer != 0)) return armv7bridge::Reply::unknown;
    uint32_t out[8] = {};
    signature->call(imp, self, s, words, out);
    if (buffer) std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(buffer)), out, signature->result_words * 4u);
    else { result[0] = out[0]; result[1] = out[1]; }
    return armv7bridge::Reply::answered;
}

const bool g_installed = [] { armv7bridge::reply = &reply; return true; }();

}  // namespace
}  // namespace armv7
}  // namespace app
