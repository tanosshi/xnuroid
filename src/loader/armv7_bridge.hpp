// Bridge between the host Objective-C runtime and 32-bit guest code.
//
// The armv7 loader owns the interpreter, so it registers the hooks below while it runs. The host side (app.hpp's
// send()) routes a message to the interpreter when the resolved IMP lives in guest code, and app_uikit registers the
// guest's classes so the host can look them up by name. Everything is a plain function pointer so the header stays
// usable from both the Android build and the device-free host runner.
#pragma once

#include <cstdint>

namespace armv7bridge {

// True when an IMP address belongs to 32-bit guest code (and therefore must not be called natively).
inline bool (*is_imp)(uint64_t imp) = nullptr;
// Calls a guest method: args are the message arguments after (self, sel), packed as 64-bit slots.
inline uint64_t (*send)(uint64_t imp, uint64_t self, uint64_t sel, const uint64_t* args, int nargs) = nullptr;
// The same with the message already laid out for the guest: `words` follow (self, sel) in the registers and the stack.
// An aggregate result of `buffer_words` words, else r0 and r1, lands in `result`.
inline void (*send_words)(uint64_t imp, uint32_t self, uint64_t sel, const uint32_t* words, int count, uint32_t* result,
                          int buffer_words) = nullptr;
// A guest message answered by the native method it resolves to, marshalled by that method's C++ type. `above` is the
// class a [super ...] is written in, or 0; `buffer` is where an aggregate result goes, or 0. For a guest_method,
// result[0] is the implementation to run.
constexpr int kFrameWords = 16;   // argument words carried after (self, sel)
enum class Reply { unknown, answered, guest_method };
inline Reply (*reply)(uint32_t receiver, const char* selector, uint64_t above, uint32_t buffer, const uint32_t* words,
                      uint32_t* result) = nullptr;
// The native class a 32-bit word names (guest class metadata or a class import), 0 for any other value.
inline uint64_t (*host_class)(uint32_t word) = nullptr;
// Memory the guest can read, never freed.
inline uint32_t (*allocate)(uint32_t size) = nullptr;
// A C function the guest imports: arguments and result are the words in r0-r3. False when it is not provided.
inline bool (*system_call)(const char* name, uint32_t* r) = nullptr;
// The address of a data symbol the guest imports, in its 32-bit layout, or 0.
inline uint32_t (*system_data)(const char* symbol) = nullptr;
// A guest message for a host object: args are the values the guest put in r2/r3.
inline uint64_t (*host_send)(uint64_t receiver, uint64_t selector, const uint64_t* args, int nargs) = nullptr;
// A guest `[super ...]` (objc_msgSendSuper2): `from` is the class the message is written in, so the search starts at
// its superclass; `selector` is a host C string valid for the duration of the call.
inline uint64_t (*host_send_super)(uint64_t from, uint64_t receiver, uint64_t selector, const uint64_t* args,
                                   int nargs) = nullptr;
// A guest `[super sel]` whose single argument is a CGRect: armv7 passes a homogeneous float aggregate in s0-s3, so the
// two integer argument registers cannot carry it.
inline uint64_t (*host_send_super_rect)(uint64_t from, uint64_t receiver, uint64_t selector, uint64_t w0, uint64_t w1,
                                        uint64_t w2, uint64_t w3) = nullptr;
// A struct-returning guest message for a host object: the result is written into the guest buffer at `buffer`.
inline void (*host_send_stret)(uint64_t receiver, uint64_t selector, uint64_t buffer) = nullptr;
// A guest message whose single argument is a 32-bit-floats CGRect spread over r2, r3 and two stack words.
inline uint64_t (*host_send_rect)(uint64_t receiver, uint64_t selector, uint64_t w0, uint64_t w1, uint64_t w2,
                                  uint64_t w3) = nullptr;
// Declares a host-allocated range the guest may read and write (host objects are kept below 4 GB for this reason).
inline void (*add_region)(uint64_t lo, uint64_t hi) = nullptr;
// Registers a guest class (and its method names/IMPs) with the host runtime. `guest_class` is the image address of
// the class_t, which guest code compares against its own metadata and reads back as `self.isa`.
inline void (*register_class)(const char* name, const char* super_name, uint32_t instance_size, uint32_t guest_class,
                              const char* const* selectors, const uint64_t* imps, int count) = nullptr;
// Registers class (metaclass) methods for a previously announced guest class.
inline void (*register_class_meta)(const char* name, const char* const* selectors, const uint64_t* imps,
                                   int count) = nullptr;
// Adds one guest-IMP method to an existing host class (categories on UIColor/UIFont/UIView/... resolve to import
// stubs, so they cannot be queued with the guest classes). `is_class_method` puts it on the metaclass.
inline void (*register_foreign_method)(const char* class_name, const char* selector, uint64_t imp,
                                       int is_class_method) = nullptr;
// Resolves the current superclass of a guest class from guest memory: the guest's own Swift runtime fills
// class_t.super when it initializes the class metadata, so it is correct after the app has run a little,
// even though the file value was 0 and the load-time scan saw no bind for it.
inline const char* (*guest_super)(uint32_t guest_class) = nullptr;

// Resolves a host class by name (for `_OBJC_CLASS_$_…` import stubs used as class objects).
inline uint64_t (*class_object)(const char* name) = nullptr;

}  // namespace armv7bridge
