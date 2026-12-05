// nan_fold.h: vk_nan_fold(w, nw, guards, &unordered) -> coordinate guards removed, in place. The C twin of game-prof/nan-fold.py (the same result word for word,
// checked by ksync-test/t_ubofold, with ksync-test/ubofold/nan-case.spvasm's seven cases). Two NaN shapes of Ryujinx's translator:
// 1. (FOrd<cmp>(a, b) || IsNan(a)) || IsNan(b), Maxwell's unordered FSETP: exactly FUnord<cmp>(a, b) (IEEE 754), one compare where ir3 got 3-5 instructions. The
//    compare becomes the unordered one and each or's IsNan operand its other operand (x || x = x). With b a constant that is not NaN, the inner or alone suffices.
//    Only when the compare (and the inner or) have no other use. Always on.
// 2. Select(IsNan(c), 0, c) feeding only image sample coordinates, Maxwell's NaN coordinate (it samples at 0): Vulkan leaves a NaN coordinate's result undefined,
//    so removing it (Select(IsNan(c), c, c) = c) changes what a NaN coordinate samples on Adreno. guards = 1 only (DM_VK_NAN_GUARD=0), judged by the picture.
// Uses are counted over every word of the function code and of non-declaration instructions (a literal that equals an id counts: conservative)
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
static int vk_nan_fold(uint32_t *w, uint32_t nw, int guards, int *nunord) {
    enum { OP_TYPE_FLOAT = 22, OP_CONSTANT = 43, OP_CONSTANT_COMPOSITE = 44, OP_ISNAN = 156, OP_LOGICAL_OR = 166, OP_SELECT = 169 };
    *nunord = 0;
    if (nw < 5 || w[0] != 0x07230203 || w[3] > (1u << 22)) return 0;
    uint32_t bound = w[3];
    uint16_t *dop = calloc(bound, 2); uint32_t *dpos = calloc(bound, 4), *nuse = calloc(bound, 4), *fval = calloc(bound, 4);
    uint8_t *fl = calloc(bound, 1), *nonsample = calloc(bound, 1), *done = calloc(bound, 1);   // fl: 1 float type, 2 float constant, 4 zero constant
    uint32_t *o = malloc((size_t)nw * 4);   // the module as it came: every match is made on it, every rewrite goes to w (one rewrite must not hide another's shape)
    int ng = 0;
    if (!dop || !dpos || !nuse || !fval || !fl || !nonsample || !done || !o) goto out;
    memcpy(o, w, (size_t)nw * 4);
#define ID(x) ((x) < bound)
#define FORD(op) ((op) >= 180 && (op) <= 190 && !((op) & 1))
#define DECL(op) ((op) == 3 || (op) == 4 || (op) == 5 || (op) == 6 || (op) == 7 || (op) == 8 || (op) == 10 || (op) == 11 || (op) == 14 || (op) == 15 || (op) == 16 || (op) == 17 || \
                  ((op) >= 71 && (op) <= 75) || ((op) >= 19 && (op) <= 39) || ((op) >= 41 && (op) <= 52))
#define SAMPLE(op) ((op) >= 87 && (op) <= 97)
    for (uint32_t i = 5; i < nw;) {
        uint32_t n = w[i] >> 16, op = w[i] & 0xffff; if (!n || i + n > nw) goto out;
        const uint32_t *a = w + i + 1;
        if (op == OP_TYPE_FLOAT && n >= 3 && ID(a[0]) && a[1] == 32) fl[a[0]] |= 1;
        else if (op == OP_CONSTANT && n == 4 && ID(a[0]) && ID(a[1]) && (fl[a[0]] & 1)) { fl[a[1]] |= 2; fval[a[1]] = a[2]; if (!a[2]) fl[a[1]] |= 4; }
        else if (op == OP_CONSTANT_COMPOSITE && n >= 3 && ID(a[1])) { int z = 1; for (uint32_t j = 2; j + 1 < n; j++) z &= ID(a[j]) && (fl[a[j]] & 4); if (z) fl[a[1]] |= 4; }
        int mine = FORD(op) || op == OP_SELECT || op == OP_LOGICAL_OR || op == OP_ISNAN;
        if (mine && n >= 3 && ID(a[1])) { dop[a[1]] = (uint16_t)op; dpos[a[1]] = i; }
        if (!DECL(op)) for (uint32_t j = mine ? 2 : 0; j + 1 < n; j++) if (ID(a[j])) { nuse[a[j]]++; if (!(SAMPLE(op) && j == 3)) nonsample[a[j]] = 1; }
        i += n;
    }
#define ISNAN(x) (ID(x) && dop[x] == OP_ISNAN)
#define NOTNAN(x) (ID(x) && (fl[x] & 2) && !((fval[x] & 0x7f800000) == 0x7f800000 && (fval[x] & 0x7fffff)))
#define NANARG(x) (o[dpos[x] + 3])   // IsNan's operand
    for (uint32_t r = 0; r < bound; r++) {
        if (dop[r] != OP_LOGICAL_OR || (o[dpos[r]] >> 16) != 5) continue;
        const uint32_t *a = o + dpos[r] + 1; int hit = 0;
        for (int s = 0; s < 2 && !hit; s++) {   // FOrd(a, b) || IsNan(a), b a constant that is not NaN
            uint32_t c = a[2 + s], nn = a[3 - s];
            if (!ID(c) || !FORD(dop[c]) || (o[dpos[c]] >> 16) != 5 || !ISNAN(nn)) continue;
            const uint32_t *ca = o + dpos[c] + 1; uint32_t x = NANARG(nn), other = ca[2] == x ? ca[3] : ca[3] == x ? ca[2] : 0xffffffffu;
            if (other == 0xffffffffu || !NOTNAN(other) || nuse[c] != 1) continue;
            w[dpos[c]] = (w[dpos[c]] & 0xffff0000u) | (dop[c] + 1u); w[dpos[r] + 3 + (uint32_t)(1 - s)] = c;
            if (!done[c]) { done[c] = 1; (*nunord)++; } hit = 1;
        }
        for (int s = 0; s < 2 && !hit; s++) {   // (FOrd(a, b) || IsNan(a)) || IsNan(b)
            uint32_t in = a[2 + s], nn = a[3 - s];
            if (!ID(in) || dop[in] != OP_LOGICAL_OR || (o[dpos[in]] >> 16) != 5 || !ISNAN(nn) || nuse[in] != 1) continue;
            const uint32_t *ia = o + dpos[in] + 1;
            for (int t = 0; t < 2 && !hit; t++) {
                uint32_t c = ia[2 + t], m = ia[3 - t];
                if (!ID(c) || !FORD(dop[c]) || (o[dpos[c]] >> 16) != 5 || !ISNAN(m) || nuse[c] != 1) continue;
                const uint32_t *ca = o + dpos[c] + 1; uint32_t xa = NANARG(m), xb = NANARG(nn);
                if (xa == xb || !((xa == ca[2] && xb == ca[3]) || (xa == ca[3] && xb == ca[2]))) continue;
                w[dpos[c]] = (w[dpos[c]] & 0xffff0000u) | (dop[c] + 1u);
                w[dpos[in] + 3 + (uint32_t)(1 - t)] = c; w[dpos[r] + 3 + (uint32_t)(1 - s)] = in;
                if (!done[c]) { done[c] = 1; (*nunord)++; } hit = 1;
            }
        }
    }
    if (guards) for (uint32_t r = 0; r < bound; r++) {
        if (dop[r] != OP_SELECT || (o[dpos[r]] >> 16) != 6) continue;
        const uint32_t *a = o + dpos[r] + 1;   // type, result, condition, true, false
        if (!ISNAN(a[2]) || !ID(a[3]) || !(fl[a[3]] & 4) || a[4] != NANARG(a[2]) || !nuse[r] || nonsample[r]) continue;
        w[dpos[r] + 4] = a[4]; ng++;
    }
#undef ID
#undef FORD
#undef DECL
#undef SAMPLE
#undef ISNAN
#undef NOTNAN
#undef NANARG
out:
    free(dop); free(dpos); free(nuse); free(fval); free(fl); free(nonsample); free(done); free(o);
    return ng;
}
