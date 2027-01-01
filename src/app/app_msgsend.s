// Objective-C message dispatch for app mode (src/app/app_runtime.cpp).
//   app_objc_msgSend:        x0 = receiver, x1 = selector; all argument registers (x0-x8, q0-q7) reach the IMP intact.
//   app_objc_msgSendSuper2:  x0 = &objc_super{receiver, current_class}; the search starts above current_class.
//   app_objc_msgSendSuper:   x0 = &objc_super{receiver, class_to_search}.
//   app_nil_imp:             what a message to nil (or an unimplemented selector) returns: zero in x0/x1 and d0-d3.
//   app_forward_thunk:       re-sends the message to the object app_take_forward_target() hands back.
    .text

.macro SAVE_ARGS
    stp x29, x30, [sp, #-224]!
    mov x29, sp
    stp x0, x1, [sp, #16]
    stp x2, x3, [sp, #32]
    stp x4, x5, [sp, #48]
    stp x6, x7, [sp, #64]
    str x8, [sp, #80]
    stp q0, q1, [sp, #96]
    stp q2, q3, [sp, #128]
    stp q4, q5, [sp, #160]
    stp q6, q7, [sp, #192]
.endm

.macro RESTORE_ARGS
    ldp q6, q7, [sp, #192]
    ldp q4, q5, [sp, #160]
    ldp q2, q3, [sp, #128]
    ldp q0, q1, [sp, #96]
    ldr x8, [sp, #80]
    ldp x6, x7, [sp, #64]
    ldp x4, x5, [sp, #48]
    ldp x2, x3, [sp, #32]
    ldp x0, x1, [sp, #16]
    ldp x29, x30, [sp], #224
.endm

    .globl app_objc_msgSend
    .type app_objc_msgSend, %function
    .p2align 4
app_objc_msgSend:
    cbz x0, 1f
    SAVE_ARGS
    bl app_lookup_c
    mov x16, x0
    RESTORE_ARGS
    br x16
1:  mov x1, #0
    movi d0, #0
    movi d1, #0
    movi d2, #0
    movi d3, #0
    ret
    .size app_objc_msgSend, .-app_objc_msgSend

    .globl app_objc_msgSendSuper2
    .type app_objc_msgSendSuper2, %function
    .p2align 4
app_objc_msgSendSuper2:
    SAVE_ARGS
    bl app_lookup_super2_c
    mov x16, x0
    RESTORE_ARGS
    ldr x0, [x0]
    br x16
    .size app_objc_msgSendSuper2, .-app_objc_msgSendSuper2

    .globl app_objc_msgSendSuper
    .type app_objc_msgSendSuper, %function
    .p2align 4
app_objc_msgSendSuper:
    SAVE_ARGS
    bl app_lookup_super_c
    mov x16, x0
    RESTORE_ARGS
    ldr x0, [x0]
    br x16
    .size app_objc_msgSendSuper, .-app_objc_msgSendSuper

    .globl app_nil_imp
    .type app_nil_imp, %function
    .p2align 4
app_nil_imp:
    mov x0, #0
    mov x1, #0
    movi d0, #0
    movi d1, #0
    movi d2, #0
    movi d3, #0
    ret
    .size app_nil_imp, .-app_nil_imp

    .globl app_forward_thunk
    .type app_forward_thunk, %function
    .p2align 4
app_forward_thunk:
    SAVE_ARGS
    bl app_take_forward_target
    str x0, [sp, #16]
    RESTORE_ARGS
    b app_objc_msgSend
    .size app_forward_thunk, .-app_forward_thunk

// Darwin thread-local variable thunk (bound to _tlv_bootstrap): compiled code calls it through the variable's
// TLVDescriptor with x0 = &descriptor and expects the address for this thread back in x0, every other register
// intact. app_tlv_resolve (app_darwin.cpp) does the work; everything it may clobber is saved around it.
    .globl app_tlv_get_addr
    .type app_tlv_get_addr, %function
    .p2align 4
app_tlv_get_addr:
    stp x29, x30, [sp, #-16]!
    mov x29, sp
    sub sp, sp, #528
    stp x1, x2, [sp, #0]
    stp x3, x4, [sp, #16]
    stp x5, x6, [sp, #32]
    stp x7, x8, [sp, #48]
    stp x9, x10, [sp, #64]
    stp x11, x12, [sp, #80]
    stp x13, x14, [sp, #96]
    stp x15, x16, [sp, #112]
    stp x17, x18, [sp, #128]
    stp q0, q1, [sp, #144]
    stp q2, q3, [sp, #176]
    stp q4, q5, [sp, #208]
    stp q6, q7, [sp, #240]
    stp q16, q17, [sp, #272]
    stp q18, q19, [sp, #304]
    stp q20, q21, [sp, #336]
    stp q22, q23, [sp, #368]
    stp q24, q25, [sp, #400]
    stp q26, q27, [sp, #432]
    stp q28, q29, [sp, #464]
    stp q30, q31, [sp, #496]
    bl app_tlv_resolve
    ldp q30, q31, [sp, #496]
    ldp q28, q29, [sp, #464]
    ldp q26, q27, [sp, #432]
    ldp q24, q25, [sp, #400]
    ldp q22, q23, [sp, #368]
    ldp q20, q21, [sp, #336]
    ldp q18, q19, [sp, #304]
    ldp q16, q17, [sp, #272]
    ldp q6, q7, [sp, #240]
    ldp q4, q5, [sp, #208]
    ldp q2, q3, [sp, #176]
    ldp q0, q1, [sp, #144]
    ldp x17, x18, [sp, #128]
    ldp x15, x16, [sp, #112]
    ldp x13, x14, [sp, #96]
    ldp x11, x12, [sp, #80]
    ldp x9, x10, [sp, #64]
    ldp x7, x8, [sp, #48]
    ldp x5, x6, [sp, #32]
    ldp x3, x4, [sp, #16]
    ldp x1, x2, [sp, #0]
    add sp, sp, #528
    ldp x29, x30, [sp], #16
    ret
    .size app_tlv_get_addr, .-app_tlv_get_addr

// Shared tail of every synthesized Swift stub: x16 = {name, x0, x1, indirect}. Reports the first call, then returns the
// result; an indirect one is an empty reference written through x8. Swift's self (x20) and error (x21) are untouched.
    .globl app_synth_enter
    .type app_synth_enter, %function
    .p2align 4
app_synth_enter:
    stp x29, x30, [sp, #-32]!
    mov x29, sp
    stp x8, x16, [sp, #16]
    ldr x0, [x16]
    bl app_synth_note
    ldp x8, x16, [sp, #16]
    ldp x0, x1, [x16, #8]
    ldr x9, [x16, #24]
    cbz x9, 1f
    str xzr, [x8]
1:  mov x2, xzr
    mov x3, xzr
    movi d0, #0
    movi d1, #0
    movi d2, #0
    movi d3, #0
    ldp x29, x30, [sp], #32
    ret
    .size app_synth_enter, .-app_synth_enter

// ___chkstk_darwin: the stack probe called (x15 = size / 16) before frames over a page. Android stacks are mapped up
// front, so there is nothing to touch; it only has to leave every register alone.
    .globl app_chkstk_darwin
    .type app_chkstk_darwin, %function
    .p2align 2
app_chkstk_darwin:
    ret
    .size app_chkstk_darwin, .-app_chkstk_darwin

// Compiler-emitted retain/release aliases: _objc_retain_xN / _objc_release_xN take the object in register xN (not
// x0) and return it in x0. Forward the named register to the real entry point.
    .macro RETAIN_ALIAS n
    .p2align 4
    .globl app_objc_retain_x\n
app_objc_retain_x\n:
    mov x0, x\n
    b app_retain_entry
    .endm

    .macro RELEASE_ALIAS n
    .p2align 4
    .globl app_objc_release_x\n
app_objc_release_x\n:
    mov x0, x\n
    b app_release_entry
    .endm

    .macro SWIFT_RETAIN_ALIAS n
    .p2align 4
    .globl app_swift_retain_x\n
app_swift_retain_x\n:
    mov x0, x\n
    b app_swift_retain_entry
    .endm

    .macro SWIFT_RELEASE_ALIAS n
    .p2align 4
    .globl app_swift_release_x\n
app_swift_release_x\n:
    mov x0, x\n
    b app_swift_release_entry
    .endm

    RETAIN_ALIAS 1
    RETAIN_ALIAS 2
    RETAIN_ALIAS 3
    RETAIN_ALIAS 4
    RETAIN_ALIAS 5
    RETAIN_ALIAS 6
    RETAIN_ALIAS 7
    RETAIN_ALIAS 8
    RETAIN_ALIAS 9
    RETAIN_ALIAS 10
    RETAIN_ALIAS 11
    RETAIN_ALIAS 12
    RETAIN_ALIAS 13
    RETAIN_ALIAS 14
    RETAIN_ALIAS 15
    RETAIN_ALIAS 16
    RETAIN_ALIAS 17
    RETAIN_ALIAS 18
    RETAIN_ALIAS 19
    RETAIN_ALIAS 20
    RETAIN_ALIAS 21
    RETAIN_ALIAS 22
    RETAIN_ALIAS 23
    RETAIN_ALIAS 24
    RETAIN_ALIAS 25
    RETAIN_ALIAS 26
    RETAIN_ALIAS 27
    RETAIN_ALIAS 28

    RELEASE_ALIAS 1
    RELEASE_ALIAS 2
    RELEASE_ALIAS 3
    RELEASE_ALIAS 4
    RELEASE_ALIAS 5
    RELEASE_ALIAS 6
    RELEASE_ALIAS 7
    RELEASE_ALIAS 8
    RELEASE_ALIAS 9
    RELEASE_ALIAS 10
    RELEASE_ALIAS 11
    RELEASE_ALIAS 12
    RELEASE_ALIAS 13
    RELEASE_ALIAS 14
    RELEASE_ALIAS 15
    RELEASE_ALIAS 16
    RELEASE_ALIAS 17
    RELEASE_ALIAS 18
    RELEASE_ALIAS 19
    RELEASE_ALIAS 20
    RELEASE_ALIAS 21
    RELEASE_ALIAS 22
    RELEASE_ALIAS 23
    RELEASE_ALIAS 24
    RELEASE_ALIAS 25
    RELEASE_ALIAS 26
    RELEASE_ALIAS 27
    RELEASE_ALIAS 28

    SWIFT_RETAIN_ALIAS 1
    SWIFT_RETAIN_ALIAS 2
    SWIFT_RETAIN_ALIAS 3
    SWIFT_RETAIN_ALIAS 4
    SWIFT_RETAIN_ALIAS 5
    SWIFT_RETAIN_ALIAS 6
    SWIFT_RETAIN_ALIAS 7
    SWIFT_RETAIN_ALIAS 8
    SWIFT_RETAIN_ALIAS 9
    SWIFT_RETAIN_ALIAS 10
    SWIFT_RETAIN_ALIAS 11
    SWIFT_RETAIN_ALIAS 12
    SWIFT_RETAIN_ALIAS 13
    SWIFT_RETAIN_ALIAS 14
    SWIFT_RETAIN_ALIAS 15
    SWIFT_RETAIN_ALIAS 16
    SWIFT_RETAIN_ALIAS 17
    SWIFT_RETAIN_ALIAS 18
    SWIFT_RETAIN_ALIAS 19
    SWIFT_RETAIN_ALIAS 20
    SWIFT_RETAIN_ALIAS 21
    SWIFT_RETAIN_ALIAS 22
    SWIFT_RETAIN_ALIAS 23
    SWIFT_RETAIN_ALIAS 24
    SWIFT_RETAIN_ALIAS 25
    SWIFT_RETAIN_ALIAS 26
    SWIFT_RETAIN_ALIAS 27
    SWIFT_RETAIN_ALIAS 28

    SWIFT_RELEASE_ALIAS 1
    SWIFT_RELEASE_ALIAS 2
    SWIFT_RELEASE_ALIAS 3
    SWIFT_RELEASE_ALIAS 4
    SWIFT_RELEASE_ALIAS 5
    SWIFT_RELEASE_ALIAS 6
    SWIFT_RELEASE_ALIAS 7
    SWIFT_RELEASE_ALIAS 8
    SWIFT_RELEASE_ALIAS 9
    SWIFT_RELEASE_ALIAS 10
    SWIFT_RELEASE_ALIAS 11
    SWIFT_RELEASE_ALIAS 12
    SWIFT_RELEASE_ALIAS 13
    SWIFT_RELEASE_ALIAS 14
    SWIFT_RELEASE_ALIAS 15
    SWIFT_RELEASE_ALIAS 16
    SWIFT_RELEASE_ALIAS 17
    SWIFT_RELEASE_ALIAS 18
    SWIFT_RELEASE_ALIAS 19
    SWIFT_RELEASE_ALIAS 20
    SWIFT_RELEASE_ALIAS 21
    SWIFT_RELEASE_ALIAS 22
    SWIFT_RELEASE_ALIAS 23
    SWIFT_RELEASE_ALIAS 24
    SWIFT_RELEASE_ALIAS 25
    SWIFT_RELEASE_ALIAS 26
    SWIFT_RELEASE_ALIAS 27
    SWIFT_RELEASE_ALIAS 28
