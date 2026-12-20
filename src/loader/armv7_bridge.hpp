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

// A selector whose result is a composite type a 64-bit host call cannot express (CGRect, CGPoint, CGSize,
// CGAffineTransform are returned in the armv7 VFP registers; NSRange through the sret pointer; float in s0).
// Answers a shape id: 0 unclassified, 1 rect, 2 point, 3 size, 4 transform, 5 range, 6 float.
inline int (*value_shape)(const char* selector) = nullptr;

// Delivers the TextKit notifications the host deferred while a guest construction path was on the stack.
inline void (*flush_text_notifications)() = nullptr;

// Answers an integer-valued selector straight from the host model, before the generic host dispatch: a bitmask/count/
// delta must never come back as a boxed host object (that made `-editedMask` answer an _XNHostObjectProxy).
inline int (*scalar_reply)(uint64_t receiver, const char* selector, uint64_t* out) = nullptr;
// Answers one classified selector: writes the words the guest register file needs into `out`, returns their count.
// `args` always carries six guest words in this fixed order: s0, s1, s2, s3 (the VFP argument registers, which is
// where armv7 passes CGRect/CGPoint/CGSize), then r2, r3 (the first two integer argument registers).
inline int (*send_value)(uint64_t receiver, uint64_t selector, int shape, const uint64_t* args, uint64_t* out,
                         int max_words) = nullptr;

// Resolves a host class by name (for `_OBJC_CLASS_$_…` import stubs used as class objects).
inline uint64_t (*class_object)(const char* name) = nullptr;

}  // namespace armv7bridge
