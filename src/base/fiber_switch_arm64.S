// Fiber switch for Android arm64. The frame layout matches the slots in fiber_android.cpp.

    .text

// void rex_fiber_switch(void** save_stack_pointer, void* load_stack_pointer)
// Saves the AAPCS64 callee saved registers and FPCR on the current stack, stores the stack
// pointer to *save_stack_pointer, then restores the same set from load_stack_pointer.
    .globl rex_fiber_switch
    .hidden rex_fiber_switch
    .type rex_fiber_switch, %function
    .p2align 2
rex_fiber_switch:
    sub sp, sp, #176
    stp x19, x20, [sp, #0]
    stp x21, x22, [sp, #16]
    stp x23, x24, [sp, #32]
    stp x25, x26, [sp, #48]
    stp x27, x28, [sp, #64]
    stp x29, x30, [sp, #80]
    stp d8, d9, [sp, #96]
    stp d10, d11, [sp, #112]
    stp d12, d13, [sp, #128]
    stp d14, d15, [sp, #144]
    mrs x9, fpcr
    str x9, [sp, #160]
    mov x9, sp
    str x9, [x0]

    mov sp, x1
    ldr x9, [sp, #160]
    msr fpcr, x9
    ldp x19, x20, [sp, #0]
    ldp x21, x22, [sp, #16]
    ldp x23, x24, [sp, #32]
    ldp x25, x26, [sp, #48]
    ldp x27, x28, [sp, #64]
    ldp x29, x30, [sp, #80]
    ldp d8, d9, [sp, #96]
    ldp d10, d11, [sp, #112]
    ldp d12, d13, [sp, #128]
    ldp d14, d15, [sp, #144]
    add sp, sp, #176
    ret
    .size rex_fiber_switch, . - rex_fiber_switch

// First return target of a new fiber. Fiber::Create puts the entry in x19 and its argument in
// x20. rex_fiber_entry_returned stops the process when an entry returns.
    .globl rex_fiber_start
    .hidden rex_fiber_start
    .type rex_fiber_start, %function
    .p2align 2
rex_fiber_start:
    mov x0, x20
    blr x19
    bl rex_fiber_entry_returned
    .size rex_fiber_start, . - rex_fiber_start

    .section .note.GNU-stack, "", %progbits
