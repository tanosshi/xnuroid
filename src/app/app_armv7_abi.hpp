// The iOS armv7 calling convention, derived from the C++ types of the methods and messages themselves.
//
// 32-bit guest code passes every argument as consecutive 32-bit words (r2, r3, then the stack; r3 first when the result
// comes back through a buffer), floats included. CGFloat is a float there, NSInteger and pointers are 32 bits, and every
// aggregate is returned through a buffer. def() records how to call each native method that way, and send() packs a
// message for a guest implementation the same way.
#pragma once

#include <cstdint>
#include <cstring>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "../loader/armv7_bridge.hpp"

namespace app {
uint32_t host_object_handle(uintptr_t native);
uintptr_t host_object_pointer(uint32_t handle);
SEL sel(const char* name);

namespace armv7 {

template <class T> constexpr size_t size_of() { if constexpr (std::is_arithmetic_v<T> || std::is_enum_v<T>) return sizeof(T); else return 0; }

struct Signature {
    void (*call)(IMP imp, id self, SEL s, const uint32_t* words, uint32_t* result);
    uint8_t argument_words;   // at most
    uint8_t result_words;
    bool buffer;              // the result is an aggregate, returned through a buffer
};
void note_signature(IMP imp, const Signature* signature);
const Signature* signature_of(IMP imp);

// double and 64-bit integers: the C++ type is the same for CGFloat and NSTimeInterval, and for NSUInteger and
// uint64_t, so the selector decides. `part` is the argument's index, -1 the result.
bool wide_double(SEL s, int part);
bool wide_integer(SEL s, int part);
bool names_selector(SEL s, int part);
id native_block(uint32_t word);          // the native block for a guest block, null for any other value
id native_value(uint32_t word);          // the same for the guest's own strings and collections as well
void publish_application(id application);   // fills in the guest's UIApp
bool graphics_call(const std::string& name, uint32_t* r);   // a CoreGraphics or CoreText function, r = the guest registers
uint32_t guest_text(const char* text);   // a copy of a C string that guest code can read

inline float as_float(uint32_t w) { float f; std::memcpy(&f, &w, 4); return f; }
inline uint32_t as_word(double v) { const float f = static_cast<float>(v); uint32_t w; std::memcpy(&w, &f, 4); return w; }
constexpr uint32_t kNotFound32 = 0x7fffffff;

struct Reader { const uint32_t* at; SEL selector; int part; };

// Converts one type; `read` consumes words, `write` produces them and answers how many.
template <class T, class = void> struct Value { static constexpr bool known = false; static constexpr int words = 0; };

template <class T> constexpr bool is_word_integer = (std::is_integral_v<T> || std::is_enum_v<T>) && size_of<T>() <= 4;
template <class T> struct Value<T, std::enable_if_t<is_word_integer<T>>> {
    static constexpr bool known = true, aggregate = false;
    static constexpr int words = 1;
    static T read(Reader& r) {
        const uint32_t w = *r.at++;
        if constexpr (std::is_same_v<T, bool>) return (w & 0xff) != 0;
        else return static_cast<T>(w);
    }
    static int write(uint32_t* out, T v, SEL, int) { out[0] = static_cast<uint32_t>(v); return 1; }
};
template <class T> constexpr bool is_long_integer = (std::is_integral_v<T> || std::is_enum_v<T>) && size_of<T>() == 8;
template <class T> struct Value<T, std::enable_if_t<is_long_integer<T>>> {
    static constexpr bool known = true, aggregate = false;
    static constexpr int words = 2;
    static constexpr bool always_wide = std::is_same_v<T, long long> || std::is_same_v<T, unsigned long long>;
    static T read(Reader& r) {
        const uint32_t w = *r.at++;
        if (always_wide || wide_integer(r.selector, r.part)) return static_cast<T>(w | static_cast<uint64_t>(*r.at++) << 32);
        if (w == kNotFound32) return static_cast<T>(NSNotFound);
        if constexpr (std::is_unsigned_v<T>) {
            // Class has the same C++ type as NSUInteger; an address of guest class metadata is never a count.
            if (w > 0xffff && armv7bridge::host_class) if (const uint64_t c = armv7bridge::host_class(w)) return static_cast<T>(c);
            return static_cast<T>(w);
        } else {
            return static_cast<T>(static_cast<int32_t>(w));
        }
    }
    static int write(uint32_t* out, T v, SEL s, int part) {
        const uint64_t u = static_cast<uint64_t>(v);
        if (always_wide || wide_integer(s, part)) { out[0] = static_cast<uint32_t>(u); out[1] = static_cast<uint32_t>(u >> 32); return 2; }
        out[0] = u == NSNotFound ? kNotFound32 : static_cast<uint32_t>(u);
        return 1;
    }
};
template <> struct Value<float> {
    static constexpr bool known = true, aggregate = false;
    static constexpr int words = 1;
    static float read(Reader& r) { return as_float(*r.at++); }
    static int write(uint32_t* out, float v, SEL, int) { out[0] = as_word(v); return 1; }
};
template <> struct Value<double> {
    static constexpr bool known = true, aggregate = false;
    static constexpr int words = 2;
    static double read(Reader& r) {
        if (!wide_double(r.selector, r.part)) return as_float(*r.at++);
        double v;
        std::memcpy(&v, r.at, 8);
        r.at += 2;
        return v;
    }
    static int write(uint32_t* out, double v, SEL s, int part) {
        if (!wide_double(s, part)) { out[0] = as_word(v); return 1; }
        std::memcpy(out, &v, 8);
        return 2;
    }
};
template <> struct Value<id> {
    static constexpr bool known = true, aggregate = false;
    static constexpr int words = 1;
    static id object(uint32_t w) {
        if (w > 0xffff && armv7bridge::host_class) if (const uint64_t c = armv7bridge::host_class(w)) return reinterpret_cast<id>(c);
        if (const id value = native_value(w)) return value;
        return reinterpret_cast<id>(host_object_pointer(w));
    }
    static id read(Reader& r) { return object(*r.at++); }
    static int write(uint32_t* out, id v, SEL, int) { out[0] = host_object_handle(reinterpret_cast<uintptr_t>(v)); return 1; }
};
template <> struct Value<const char*> {
    static constexpr bool known = true, aggregate = false;
    static constexpr int words = 1;
    static const char* read(Reader& r) {
        auto* p = reinterpret_cast<const char*>(static_cast<uintptr_t>(*r.at++));
        return p && names_selector(r.selector, r.part) ? sel(p) : p;
    }
    static int write(uint32_t* out, const char* v, SEL, int) { out[0] = guest_text(v); return 1; }
};

// An aggregate of CGFloats or NSUIntegers, in declaration order.
template <class T, class Field> struct Aggregate {
    static constexpr bool known = true, aggregate = true;
    static constexpr int words = sizeof(T) / sizeof(Field);
    static T read(Reader& r) {
        Field f[words];
        for (Field& v : f) {
            const uint32_t w = *r.at++;
            if constexpr (std::is_same_v<Field, double>) v = as_float(w);
            else v = w == kNotFound32 ? NSNotFound : w;
        }
        T out;
        std::memcpy(static_cast<void*>(&out), f, sizeof out);
        return out;
    }
    static int write(uint32_t* out, const T& v, SEL, int) {
        Field f[words];
        std::memcpy(f, &v, sizeof f);
        for (int i = 0; i < words; ++i) {
            if constexpr (std::is_same_v<Field, double>) out[i] = as_word(f[i]);
            else out[i] = f[i] == NSNotFound ? kNotFound32 : static_cast<uint32_t>(f[i]);
        }
        return words;
    }
};
template <> struct Value<CGPoint> : Aggregate<CGPoint, double> {};
template <> struct Value<CGSize> : Aggregate<CGSize, double> {};
template <> struct Value<CGRect> : Aggregate<CGRect, double> {};
template <> struct Value<CGAffineTransform> : Aggregate<CGAffineTransform, double> {};
template <> struct Value<NSRange> : Aggregate<NSRange, NSUInteger> {};

// One argument of a native method: pointers to values whose size differs get a native copy that is written back.
template <class T, class = void> struct Argument {
    static constexpr bool known = Value<T>::known;
    static constexpr int words = Value<T>::words;
    T value{};
    void read(Reader& r) { value = Value<T>::read(r); }
    T get() { return value; }
    void finish(SEL) {}
};
template <class T> constexpr bool is_resized = std::is_same_v<T, id> || std::is_same_v<T, double> || is_long_integer<T> ||
                                               std::is_same_v<T, CGPoint> || std::is_same_v<T, CGSize> ||
                                               std::is_same_v<T, CGRect> || std::is_same_v<T, NSRange>;
template <class T> struct Argument<T*, std::enable_if_t<!std::is_const_v<T> && is_resized<T>>> {
    static constexpr bool known = true;
    static constexpr int words = 1;
    uint32_t* guest = nullptr;
    T value{};
    void read(Reader& r) {
        guest = reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(*r.at++));
        if (!guest) return;
        if constexpr (std::is_same_v<T, id>) value = nullptr;   // an out parameter need not be initialized
        else { Reader v{guest, r.selector, r.part}; value = Value<T>::read(v); }
    }
    T* get() { return guest ? &value : nullptr; }
    void finish(SEL s) { if (guest) Value<T>::write(guest, value, s, 0); }
};
// C arrays of objects: -initWithObjects:count: and -initWithObjects:forKeys:count:. The count follows the arrays.
template <class T> struct Argument<T*, std::enable_if_t<std::is_same_v<T, const id>>> {
    static constexpr bool known = true;
    static constexpr int words = 1;
    std::vector<id> objects;
    void read(Reader& r) {
        auto* guest = reinterpret_cast<const uint32_t*>(static_cast<uintptr_t>(*r.at++));
        const uint32_t count = r.at[0] < 0x10000 ? r.at[0] : r.at[1];
        if (!guest || count >= 0x10000) return;
        for (uint32_t i = 0; i < count; ++i) objects.push_back(Value<id>::object(guest[i]));
    }
    const id* get() { return objects.data(); }
    void finish(SEL) {}
};
template <class T> constexpr bool is_plain = std::is_void_v<T> || std::is_function_v<T> || (std::is_arithmetic_v<T> && size_of<T>() <= 4);
template <class T> struct Argument<T*, std::enable_if_t<is_plain<std::remove_const_t<T>> && !std::is_same_v<T, const char>>> {
    static constexpr bool known = true;
    static constexpr int words = 1;
    T* value = nullptr;
    void read(Reader& r) { value = reinterpret_cast<T*>(static_cast<uintptr_t>(*r.at++)); }
    T* get() { return value; }
    void finish(SEL) {}
};

template <class R, class... A> struct Method {
    static constexpr bool known = (Argument<A>::known && ... && true) && (std::is_void_v<R> || Value<R>::known);
    static constexpr int argument_words = (Argument<A>::words + ... + 0);
    template <size_t... I>
    static void invoke(IMP imp, id self, SEL s, const uint32_t* words, uint32_t* result, std::index_sequence<I...>) {
        std::tuple<Argument<A>...> args;
        Reader r{words, s, 0};
        ((r.part = static_cast<int>(I), std::get<I>(args).read(r)), ...);
        (void)r;
        auto fn = reinterpret_cast<R (*)(id, SEL, A...)>(imp);
        if constexpr (std::is_void_v<R>) {
            fn(self, s, std::get<I>(args).get()...);
            (std::get<I>(args).finish(s), ...);
        } else {
            const R v = fn(self, s, std::get<I>(args).get()...);
            (std::get<I>(args).finish(s), ...);
            Value<R>::write(result, v, s, -1);
        }
    }
    static void call(IMP imp, id self, SEL s, const uint32_t* words, uint32_t* result) {
        invoke(imp, self, s, words, result, std::index_sequence_for<A...>());
    }
    static const Signature* signature() {
        if constexpr (std::is_void_v<R>) { static const Signature v{&call, argument_words, 0, false}; return &v; }
        else { static const Signature v{&call, argument_words, Value<R>::words, Value<R>::aggregate}; return &v; }
    }
};
template <class R, class... A> void note(R (*f)(id, SEL, A...)) {
    if constexpr (Method<R, A...>::known) note_signature(reinterpret_cast<IMP>(f), Method<R, A...>::signature());
}

// ---- a message from native code to a guest implementation ----
constexpr int kMaxWords = 16;
// An out parameter: the guest writes to a cell in its own memory and layout, and the value is copied back afterwards.
struct Cell { void* host; uint32_t* guest; void (*copy_back)(const Cell&, SEL); };
struct Writer {
    uint32_t words[kMaxWords];
    int count = 0;
    SEL selector;
    int part = 0;
    Cell cells[4];
    int cell_count = 0;
    static inline int cells_in_use = 0;   // nested calls stack their cells
    ~Writer() { cells_in_use -= cell_count; }
    uint32_t* cell() {
        constexpr int kCells = 256, kCellWords = 4;
        static const uint32_t memory = armv7bridge::allocate ? armv7bridge::allocate(kCells * kCellWords * 4) : 0;
        if (!memory || cell_count == 4 || cells_in_use >= kCells) return nullptr;
        ++cell_count;
        return reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(memory)) + kCellWords * cells_in_use++;
    }
};
template <class T> bool push_cell(Writer& w, T* v) {
    uint32_t* guest = v ? w.cell() : nullptr;
    if (!guest) return false;
    Value<T>::write(guest, *v, w.selector, 0);
    w.cells[w.cell_count - 1] = {v, guest, +[](const Cell& c, SEL s) {
        Reader r{c.guest, s, 0};
        *static_cast<T*>(c.host) = Value<T>::read(r);
    }};
    w.words[w.count++] = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(guest));
    return true;
}
template <class T> void push(Writer& w, T v) {
    if (w.count + 6 > kMaxWords) return;
    uint32_t* at = w.words + w.count;
    if constexpr (Value<T>::known) {
        w.count += Value<T>::write(at, v, w.selector, w.part);
    } else if constexpr (std::is_pointer_v<T>) {
        using Pointee = std::remove_pointer_t<T>;
        if constexpr (!std::is_const_v<Pointee> && is_resized<Pointee>)
            if (push_cell(w, v)) { ++w.part; return; }
        const uint64_t p = reinterpret_cast<uint64_t>(v);
        *at = p >> 32 ? 0 : static_cast<uint32_t>(p);   // native memory above 4 GB cannot be named by the guest
        ++w.count;
    } else if constexpr (std::is_null_pointer_v<T>) {
        *at = 0;
        ++w.count;
    } else {
        static_assert(sizeof(T) % 8 == 0, "aggregate without an armv7 layout");
        w.count += sizeof(T) / 8;
    }
    ++w.part;
}
template <class R, class... A> R send_guest(IMP imp, id self, SEL s, A... a) {
    Writer w;
    w.selector = s;
    (push(w, a), ...);
    uint32_t result[16] = {};
    int buffer_words = 0;
    if constexpr (!std::is_void_v<R>) if constexpr (Value<R>::known) if (Value<R>::aggregate) buffer_words = Value<R>::words;
    armv7bridge::send_words(reinterpret_cast<uint64_t>(imp), host_object_handle(reinterpret_cast<uintptr_t>(self)),
                            reinterpret_cast<uint64_t>(s), w.words, w.count, result, buffer_words);
    for (int i = 0; i < w.cell_count; ++i) w.cells[i].copy_back(w.cells[i], s);
    if constexpr (std::is_void_v<R>) return;
    else if constexpr (Value<R>::known) { Reader r{result, s, -1}; return Value<R>::read(r); }
    else if constexpr (std::is_pointer_v<R>) return reinterpret_cast<R>(static_cast<uintptr_t>(result[0]));
    else return R();
}

}  // namespace armv7
}  // namespace app
