// Two common entries + a static stub table.
// 0) unimpl_stubs: named stubs for unimplemented imports, the k-th = movz x9,#k; b unimpl_entry (static code; iOS does not allow runtime generation)
// 1) unimpl_entry: stub entry for unimplemented imports, x9 = stub number; save x0-x8+lr and call unimpl_c(idx, regs).
// 2) dm_gate: the rewriter replaces svc / cntpct reads with "bl to this entry". On entry lr = the gate block return point (gate_dispatch uses it to look up which gate this is),
//    save x0-x30 to a contiguous area on the stack, call gate_dispatch(ret, regs), write back x0 (gate return value), return.
    .text
    .globl unimpl_stubs
    .p2align 3
unimpl_stubs:
    .set k, 0
    .rept 4096                // = hle.c MAX_STUB
    movz x9, #k
    b unimpl_entry
    .set k, k + 1
    .endr

    .globl unimpl_entry
    .p2align 2
unimpl_entry:
    stp x29, x30, [sp, #-96]!
    mov x29, sp
    stp x0, x1, [sp, #16]
    stp x2, x3, [sp, #32]
    stp x4, x5, [sp, #48]
    stp x6, x7, [sp, #64]
    str x8, [sp, #80]
    mov x0, x9
    add x1, sp, #16
    bl unimpl_c
    ldp x29, x30, [sp], #96
    ret

    .globl dm_gate
    .p2align 2
dm_gate:
    // Fast path for a guest clock read (mrs xN, cntpct_el0) that gate_dispatch has seen at this return point (g_clk_tab, hle.cumul.c), while the guest clock
    // runs as now_ns() - g_glag (g_fastclk_on, hle_os.cumul.c): the same arithmetic as gate_dispatch's guest_ns() * 12 / 625 with now_ns() =
    // (cntvct_el0 * g_ns_q) >> 32, written into xN. It touches x9-x12 (saved and restored) and nothing else: no flags (no flag-setting instruction), no
    // FP/SIMD register, no FPCR. The full path below saves x0-x30, q0-q31 and the flags (~800 bytes) for every gate, and Rise reads the clock ~1 million
    // times a second (96-98% of its gate calls, 2026-11-14). Anything else (an SVC, a gate not seen yet, a collision, a frozen or deterministic clock) goes on to it
    stp x9, x10, [sp, #-32]!
    stp x11, x12, [sp, #16]
    adrp x9, g_fastclk_on
    ldr w10, [x9, :lo12:g_fastclk_on]
    cbz w10, 1f
    adrp x9, g_clk_tab
    add x9, x9, :lo12:g_clk_tab
    ubfx x10, x30, #2, #13
    ldr x11, [x9, x10, lsl #3]
    and x12, x11, #0xffffffffffff
    eor x12, x12, x30
    cbnz x12, 1f
    // A clock read whose caller is g_clk_spin_lr (Rise's frame limiter wait, hle_fpslock.cumul.c re_wait_set) takes the full path, which may sleep out the
    // wait: the gate block pushed the guest's x29 and x30 before its blr, so that caller's return point is at [sp + 8] under the 32 bytes above. No flags set
    adrp x9, g_clk_spin_lr
    ldr x10, [x9, :lo12:g_clk_spin_lr]
    cbz x10, 4f
    ldr x9, [sp, #40]
    eor x9, x9, x10
    cbz x9, 1f
4:  ubfx x11, x11, #48, #5   // the target register
    isb
    mrs x12, cntvct_el0
    adrp x9, g_ns_q
    ldr x10, [x9, :lo12:g_ns_q]
    umulh x9, x12, x10
    mul x12, x12, x10
    extr x12, x9, x12, #32   // now_ns() = (cntvct * q) >> 32
    adrp x9, g_glag
    ldr x10, [x9, :lo12:g_glag]
    sub x12, x12, x10        // guest_ns()
    mov x10, #12
    mul x12, x12, x10
    mov x10, #625
    udiv x12, x12, x10       // * 12 / 625: the 19.2 MHz system counter
    adr x9, 2f
    add x9, x9, x11, lsl #3  // 8 bytes a register below
    br x9
1:  ldp x11, x12, [sp, #16]
    ldp x9, x10, [sp], #32
    b dm_gate_full
    .p2align 3
2:
    mov x0, x12
    b 3f
    mov x1, x12
    b 3f
    mov x2, x12
    b 3f
    mov x3, x12
    b 3f
    mov x4, x12
    b 3f
    mov x5, x12
    b 3f
    mov x6, x12
    b 3f
    mov x7, x12
    b 3f
    mov x8, x12
    b 3f
    str x12, [sp, #0]
    b 3f
    str x12, [sp, #8]
    b 3f
    str x12, [sp, #16]
    b 3f
    str x12, [sp, #24]
    b 3f
    mov x13, x12
    b 3f
    mov x14, x12
    b 3f
    mov x15, x12
    b 3f
    mov x16, x12
    b 3f
    mov x17, x12
    b 3f
    b 1b                     // (never in the table: x18 is the thread slot, x30 the return point, 31 xzr)
    nop
    mov x19, x12
    b 3f
    mov x20, x12
    b 3f
    mov x21, x12
    b 3f
    mov x22, x12
    b 3f
    mov x23, x12
    b 3f
    mov x24, x12
    b 3f
    mov x25, x12
    b 3f
    mov x26, x12
    b 3f
    mov x27, x12
    b 3f
    mov x28, x12
    b 3f
    mov x29, x12
    b 3f
    b 1b                     // (never in the table: x18 is the thread slot, x30 the return point, 31 xzr)
    nop
    b 1b                     // (never in the table: x18 is the thread slot, x30 the return point, 31 xzr)
    nop
3:  ldp x11, x12, [sp, #16]
    ldp x9, x10, [sp], #32
    ret
dm_gate_full:
    // Open a 256-byte frame and save x0..x30 (x0..x29 in pairs, x30 alone); the gate may read and modify x0..x30
    sub sp, sp, #800
    stp x0, x1, [sp, #0]
    stp x2, x3, [sp, #16]
    stp x4, x5, [sp, #32]
    stp x6, x7, [sp, #48]
    stp x8, x9, [sp, #64]
    stp x10, x11, [sp, #80]
    stp x12, x13, [sp, #96]
    stp x14, x15, [sp, #112]
    stp x16, x17, [sp, #128]
    stp x18, x19, [sp, #144]
    stp x20, x21, [sp, #160]
    stp x22, x23, [sp, #176]
    stp x24, x25, [sp, #192]
    stp x26, x27, [sp, #208]
    stp x28, x29, [sp, #224]
    str x30, [sp, #240]
    stp q0, q1, [sp, #256]
    stp q2, q3, [sp, #288]
    stp q4, q5, [sp, #320]
    stp q6, q7, [sp, #352]
    stp q8, q9, [sp, #384]
    stp q10, q11, [sp, #416]
    stp q12, q13, [sp, #448]
    stp q14, q15, [sp, #480]
    stp q16, q17, [sp, #512]
    stp q18, q19, [sp, #544]
    stp q20, q21, [sp, #576]
    stp q22, q23, [sp, #608]
    stp q24, q25, [sp, #640]
    stp q26, q27, [sp, #672]
    stp q28, q29, [sp, #704]
    stp q30, q31, [sp, #736]
    mrs x9, nzcv
    str x9, [sp, #768]
    mrs x9, fpsr
    str x9, [sp, #776]
    mrs x9, fpcr
    str x9, [sp, #784]
    mov x0, x30              // Return point = gate identifier
    mov x1, sp               // regs
    bl gate_dispatch
    ldr x9, [sp, #784]
    msr fpcr, x9
    ldr x9, [sp, #776]
    msr fpsr, x9
    ldr x9, [sp, #768]
    msr nzcv, x9
    ldp q0, q1, [sp, #256]
    ldp q2, q3, [sp, #288]
    ldp q4, q5, [sp, #320]
    ldp q6, q7, [sp, #352]
    ldp q8, q9, [sp, #384]
    ldp q10, q11, [sp, #416]
    ldp q12, q13, [sp, #448]
    ldp q14, q15, [sp, #480]
    ldp q16, q17, [sp, #512]
    ldp q18, q19, [sp, #544]
    ldp q20, q21, [sp, #576]
    ldp q22, q23, [sp, #608]
    ldp q24, q25, [sp, #640]
    ldp q26, q27, [sp, #672]
    ldp q28, q29, [sp, #704]
    ldp q30, q31, [sp, #736]
    // A gate may modify any general-purpose register: svc out-parameters are in x0..x8, and the target of mrs cntpct can be any xN (14 of the 33 sites in sdk are x19..x23)
    // ⇒ read back all of x0..x29 (x18 is the Apple platform register; the guest's x18 has been rewritten to the thread slot, so skip it and leave it alone)
    ldp x0, x1, [sp, #0]
    ldp x2, x3, [sp, #16]
    ldp x4, x5, [sp, #32]
    ldp x6, x7, [sp, #48]
    ldp x8, x9, [sp, #64]
    ldp x10, x11, [sp, #80]
    ldp x12, x13, [sp, #96]
    ldp x14, x15, [sp, #112]
    ldp x16, x17, [sp, #128]
    ldr x19, [sp, #152]
    ldp x20, x21, [sp, #160]
    ldp x22, x23, [sp, #176]
    ldp x24, x25, [sp, #192]
    ldp x26, x27, [sp, #208]
    ldp x28, x29, [sp, #224]
    ldr x30, [sp, #240]
    add sp, sp, #800
    ret

// 3) dm_thread_enter(entry, arg, sp): guest thread start. Switch to the guest stack given by the SDK and call entry with x0 = argument;
//    Horizon threads must exit via ExitThread; returning from entry is reported as an error.
    .globl dm_thread_enter
    .p2align 2
dm_thread_enter:
    mov sp, x2
    mov x29, #0
    mov x16, x0
    mov x0, x1
    adr x30, 1f
    br x16
1:  bl dm_thread_returned
    brk #0
