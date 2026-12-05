// Big-stack entry (hle.h HLE_FORCE_BIG): a take-over function runs directly on the stack of the guest thread that calls it, and the stack a game gives a thread can be small --
// the save thread of Super Mario 3D World + Bowser's Fury has only 8 KB (CreateThread stack top 0x…9fe0, crash 0x21a0 below it); when it calls fs::MountSaveData,
// the host's mount path (two 1 KB-class path buffers in h_fs_MountSave + two 1100-byte ones in mount_ex + snprintf) ran past the stack bottom, SIGBUS in __vfprintf.
// On hardware this call is one IPC that needs a few hundred bytes of stack; the host's file system take-overs size their buffers by PATH_MAX, and one file open takes 6-7 KB (-fstack-usage: OpenFile 1.3 KB -> host_path_ex 1.9 KB -> path_component 3.2 KB).
// How: what gets registered is a static stub (one per take-over function, which loads the implementation's address into x16 and jumps to dm_bigstack_enter). The entry looks at the current sp: inside the guest address block (a guest thread stack)
// it switches to this thread's host stack (512 KB, mapped on first use, with a guard page), calls the implementation with x0-x8 / d0-d7 untouched, and switches back after it returns; outside the guest block (a host thread, or already on the host stack) it jumps straight through.
// Only register arguments are carried over: functions with more than 8 integer / 8 floating-point arguments, or variadic ones reading from the stack, cannot use it.
// iOS does not allow generating executable code at run time, so the stubs are generated at compile time by the macro, not written at run time as DM_HLECOUNT does
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "dm.h"

int dm_guest_as_contains(uintptr_t a);   // hle_svc.c

#define BS_SIZE (512u << 10)
#define BS_GUARD 16384u
static pthread_key_t g_bs_key;
static pthread_once_t g_bs_once = PTHREAD_ONCE_INIT;
// The host stack top of the threads that switched before, for dm_bigstack_enter's fast path: direct-mapped by the thread pointer (tpidr_el0, the TLS block
// of that host thread), {thread pointer, top}. Only the owning thread writes an entry (claimed from 0 by CAS) or reads one that matches it, so no other thread can
// see it half written; it is cleared in the thread's key destructor, before the stack is unmapped and before the thread's TLS block can be reused by a new thread.
// Every NVN call goes through here (nvn_big_entry): Rise's command-recording thread spent ~30% of its time in dm_bigstack_enter / dm_bigstack_top /
// pthread_getspecific / dm_guest_as_contains (2026-11-14 village capture, ~31,000 NVN calls a frame). DM_BIGSTACK_FAST=0 (start-up): no entries, the old path
enum { BS_CACHE = 256 };
struct bs_ent { uint64_t tp, top; };
struct bs_ent g_bs_cache[BS_CACHE] __attribute__((aligned(16), visibility("hidden")));
static int g_bs_fast = -1;
static inline uint64_t bs_tp(void) { uint64_t t; __asm__ volatile("mrs %0, tpidr_el0" : "=r"(t)); return t; }
static inline unsigned bs_slot(uint64_t tp) { return (unsigned)((tp >> 12) ^ (tp >> 20)) % BS_CACHE; }
static void bs_free(void *top) {
    if (!top) return;
    uint64_t tp = bs_tp(); unsigned k = bs_slot(tp);
    if (__atomic_load_n(&g_bs_cache[k].tp, __ATOMIC_RELAXED) == tp) __atomic_store_n(&g_bs_cache[k].tp, 0, __ATOMIC_RELEASE);
    munmap((uint8_t *)top - BS_SIZE - BS_GUARD, BS_SIZE + BS_GUARD);
}
static void bs_init(void) { if (pthread_key_create(&g_bs_key, bs_free)) die("big stack pthread_key_create"); }

// sp inside the guest address block -> the top of this thread's host stack (16-byte aligned); otherwise 0 (no switch)
uintptr_t dm_bigstack_top(uintptr_t sp);
uintptr_t dm_bigstack_top(uintptr_t sp) {
    if (!dm_guest_as_contains(sp)) return 0;
    static int ready;   // pthread_once at every call into the host was ~2% of Rise's replay thread; after the first, one acquire load
    if (!__atomic_load_n(&ready, __ATOMIC_ACQUIRE)) { pthread_once(&g_bs_once, bs_init); __atomic_store_n(&ready, 1, __ATOMIC_RELEASE); }
    uint8_t *top = pthread_getspecific(g_bs_key);
    if (!top) {
        uint8_t *m = mmap(NULL, BS_SIZE + BS_GUARD, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (m == MAP_FAILED) { LOG("[RED] big stack mapping failed, staying on the guest stack this time"); return 0; }
        mprotect(m, BS_GUARD, PROT_NONE);   // guard page: running off the host stack itself crashes here instead of quietly corrupting another mapping
        top = m + BS_GUARD + BS_SIZE;
        pthread_setspecific(g_bs_key, top);
    }
    if (g_bs_fast < 0) { const char *e = getenv("DM_BIGSTACK_FAST"); g_bs_fast = !(e && !atoi(e)); LOG("big stack entry: fast path %s", g_bs_fast ? "on (DM_BIGSTACK_FAST=0: off)" : "off"); }
    if (g_bs_fast) { uint64_t tp = bs_tp(), z = 0; unsigned k = bs_slot(tp);   // this thread's entry (only it reads it back: dm_bigstack_enter compares the thread pointer)
        if (__atomic_load_n(&g_bs_cache[k].tp, __ATOMIC_RELAXED) != tp && __atomic_compare_exchange_n(&g_bs_cache[k].tp, &z, ~0ull, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            g_bs_cache[k].top = (uint64_t)top; __atomic_store_n(&g_bs_cache[k].tp, tp, __ATOMIC_RELEASE); } }
    return (uintptr_t)top;
}

// x16 = implementation. Frame (on the original stack, 0xa0 bytes): +0x00 x0-x8, x16, +0x50 d0-d7, +0x90 x29 / x30. After the switch the original sp is stored at the new stack top and restored when the implementation returns
__asm__(
    ".text\n"
    ".p2align 2\n"
    ".globl " DM_ASM_SYM("dm_bigstack_enter") "\n"
    DM_ASM_PRIVATE " " DM_ASM_SYM("dm_bigstack_enter") "\n"
    DM_ASM_SYM("dm_bigstack_enter") ":\n"
#if defined(__ELF__) && defined(__aarch64__)
    // fast path: this thread switched before (g_bs_cache). x9-x12, x17 and the flags are scratch at a call (AAPCS64); x0-x8, d0-d7 and x16 are not touched
    "    mrs x17, tpidr_el0\n"
    "    lsr x9, x17, #12\n"
    "    eor x9, x9, x17, lsr #20\n"
    "    and x9, x9, #255\n"
    "    adrp x10, g_bs_cache\n"
    "    add x10, x10, :lo12:g_bs_cache\n"
    "    add x10, x10, x9, lsl #4\n"
    "    ldr x11, [x10]\n"
    "    cmp x11, x17\n"
    "    b.ne 2f\n"
    "    ldr x10, [x10, #8]\n"
    "    mov x11, sp\n"
    "    sub x12, x10, x11\n"
    "    cmp x12, #0x84, lsl #12\n"   // BS_SIZE + BS_GUARD (0x84000): sp already on this thread's host stack, no switch
    "    b.lo 3f\n"
    "    stp x29, x30, [sp, #-16]!\n"
    "    mov x29, sp\n"
    "    mov x9, sp\n"
    "    mov sp, x10\n"
    "    stp x9, xzr, [sp, #-16]!\n"
    "    blr x16\n"
    "    ldr x9, [sp]\n"
    "    mov sp, x9\n"
    "    ldp x29, x30, [sp], #16\n"
    "    ret\n"
    "3:  br x16\n"
    "2:\n"
#endif
    "    sub sp, sp, #0xa0\n"
    "    stp x29, x30, [sp, #0x90]\n"
    "    add x29, sp, #0x90\n"
    "    stp x0, x1, [sp, #0x00]\n"
    "    stp x2, x3, [sp, #0x10]\n"
    "    stp x4, x5, [sp, #0x20]\n"
    "    stp x6, x7, [sp, #0x30]\n"
    "    stp x8, x16, [sp, #0x40]\n"
    "    stp d0, d1, [sp, #0x50]\n"
    "    stp d2, d3, [sp, #0x60]\n"
    "    stp d4, d5, [sp, #0x70]\n"
    "    stp d6, d7, [sp, #0x80]\n"
    "    mov x0, sp\n"
    "    bl " DM_ASM_SYM("dm_bigstack_top") "\n"
    "    mov x17, x0\n"
    "    ldp x0, x1, [sp, #0x00]\n"
    "    ldp x2, x3, [sp, #0x10]\n"
    "    ldp x4, x5, [sp, #0x20]\n"
    "    ldp x6, x7, [sp, #0x30]\n"
    "    ldp x8, x16, [sp, #0x40]\n"
    "    ldp d0, d1, [sp, #0x50]\n"
    "    ldp d2, d3, [sp, #0x60]\n"
    "    ldp d4, d5, [sp, #0x70]\n"
    "    ldp d6, d7, [sp, #0x80]\n"
    "    cbz x17, 1f\n"
    "    mov x9, sp\n"
    "    mov sp, x17\n"
    "    stp x9, xzr, [sp, #-16]!\n"
    "    blr x16\n"
    "    ldr x9, [sp]\n"
    "    mov sp, x9\n"
    "    ldp x29, x30, [sp, #0x90]\n"
    "    add sp, sp, #0xa0\n"
    "    ret\n"
    "1:\n"
    "    ldp x29, x30, [sp, #0x90]\n"
    "    add sp, sp, #0xa0\n"
    "    br x16\n");

// NVN state objects' setters and getters (nvnBlendState*, nvnTextureView*, ...) run on the guest thread's own stack, as nvnCommandBuffer* do: hle_nvn.c sends
// every other implemented function through nvn_big_entry (dm_bigstack_enter and back, each call). These 82 only read or write fields of the guest's own
// struct (memset, memcmp at most; no log, lock or allocation: their bodies in hle_nvn.c checked 2026-12-01), a few dozen bytes of stack. Called once, at the
// first present (gfx_vk_present.cumul.c), after hle_nvn.c has set the slots. DM_NVN_LEAF_DIRECT=0 (start-up): all of them on the big stack, as before
#include "nvn_count.h"
typedef struct { _Atomic uint64_t cnt; void *fn; } nvn_slot_leaf;   // hle_nvn.c nvn_slot_t
extern nvn_slot_leaf nvn_slot[NVN_NFUNC]; extern void *nvn_big_real[NVN_NFUNC]; extern const char *nvn_names[NVN_NFUNC]; extern void nvn_big_entry(void);
void dm_nvn_leaf_direct(void);
void dm_nvn_leaf_direct(void) {
    static const char *const leaf[] = {"TextureViewSetDefaults", "TextureViewSetLevels", "TextureViewSetLayers", "TextureViewSetFormat", "TextureViewSetTarget", "TextureViewGetLayers", "BlendStateSetDefaults", "BlendStateSetBlendTarget", "BlendStateSetBlendFunc", "BlendStateSetBlendEquation", "ColorStateSetBlendEnable", "ChannelMaskStateSetDefaults", "ChannelMaskStateSetChannelMask", "MultisampleStateSetDefaults", "MultisampleStateSetMultisampleEnable", "MultisampleStateSetSamples", "MultisampleStateSetAlphaToCoverageEnable", "MultisampleStateSetSampleLocationsEnable", "MultisampleStateSetSampleLocations", "MultisampleStateGetSamples", "MultisampleStateGetMultisampleEnable", "PolygonStateSetDefaults", "PolygonStateSetCullFace", "PolygonStateSetFrontFace", "PolygonStateSetPolygonMode", "PolygonStateSetPolygonOffsetEnables", "DepthStencilStateSetDefaults", "DepthStencilStateSetDepthTestEnable", "DepthStencilStateSetDepthWriteEnable", "DepthStencilStateSetDepthFunc", "DepthStencilStateSetStencilTestEnable", "DepthStencilStateSetStencilFunc", "DepthStencilStateSetStencilOp", "VertexAttribStateSetDefaults", "VertexAttribStateSetStreamIndex", "VertexStreamStateSetDefaults", "VertexStreamStateSetStride", "VertexStreamStateSetDivisor", "VertexStreamStateGetStride", "VertexStreamStateGetDivisor", "VertexAttribStateGetFormat", "VertexAttribStateGetStreamIndex", "TextureViewGetLevels", "TextureViewGetTarget", "TextureViewSetDepthStencilMode", "ColorStateSetAlphaTest", "ColorStateSetLogicOp", "ColorStateGetBlendEnable", "ColorStateGetAlphaTest", "ColorStateGetLogicOp", "ChannelMaskStateGetChannelMask", "BlendStateGetBlendTarget", "BlendStateGetBlendFunc", "BlendStateGetBlendEquation", "PolygonStateGetCullFace", "PolygonStateGetFrontFace", "PolygonStateGetPolygonMode", "PolygonStateGetPolygonOffsetEnables", "DepthStencilStateGetDepthTestEnable", "DepthStencilStateGetDepthWriteEnable", "DepthStencilStateGetDepthFunc", "DepthStencilStateGetStencilTestEnable", "DepthStencilStateGetStencilFunc", "DepthStencilStateGetStencilOp", "MultisampleStateSetAlphaToCoverageDither", "MultisampleStateSetRasterSamples", "MultisampleStateSetCoverageModulationMode", "MultisampleStateSetCoverageToColorEnable", "MultisampleStateSetCoverageToColorOutput", "MultisampleStateSetSampleLocationsGridEnable", "MultisampleStateGetAlphaToCoverageEnable", "MultisampleStateGetAlphaToCoverageDither", "MultisampleStateGetRasterSamples", "MultisampleStateGetCoverageModulationMode", "MultisampleStateGetCoverageToColorEnable", "MultisampleStateGetCoverageToColorOutput", "MultisampleStateGetSampleLocationsEnable", "MultisampleStateGetSampleLocationsGridEnable", "TextureViewGetFormat", "TextureViewGetDepthStencilMode", "TextureViewGetSwizzle", "TextureViewCompare"};
    const char *e = getenv("DM_NVN_LEAF_DIRECT"); if (e && !atoi(e)) { LOG("[nvn] state setters and getters on the big stack (DM_NVN_LEAF_DIRECT=0)"); return; }
    unsigned n = 0;
    for (unsigned i = 0; i < NVN_NFUNC; i++) {
        if (!nvn_names[i] || strncmp(nvn_names[i], "nvn", 3) || nvn_slot[i].fn != (void *)nvn_big_entry || !nvn_big_real[i]) continue;
        for (unsigned k = 0; k < sizeof leaf / sizeof *leaf; k++) if (!strcmp(nvn_names[i] + 3, leaf[k])) { __atomic_store_n(&nvn_slot[i].fn, nvn_big_real[i], __ATOMIC_RELEASE); n++; break; }
    }
    LOG("[nvn] %u state setters and getters on the guest's stack, no big-stack switch (DM_NVN_LEAF_DIRECT=0: off)", n);
}
