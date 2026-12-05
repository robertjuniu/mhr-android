// light_loop.h: vk_light_loop(w, nw, flags, &out, &onw, counts) -> a rewritten fragment shader module (malloc'd) or NULL when nothing changed. Passes for
// Monster Hunter Rise's clustered-lighting loops, measured on the phone with game-prof/vk-shaderbench.c (the light loop: 382 -> 347 issue slots per light) and
// with the hazard test's timing (at full occupancy, GPU time follows the issue slots: delay slots are not hidden by other waves). The C twin of
// game-prof/relax-strip.py, light-mask-uniform.py, half-zero.py and loop-mask-uniform.py, applied in that order (checked word for word by ksync-test/t_lightloop).
//   LL_RELAX 1: RelaxedPrecision decorations dropped: fp32 throughout. ir3 has no faster half ALU; mixing half and full costs conversions and a 3-cycle penalty.
//   LL_QUAD  2: the light mask's quad OR (two lane-xor shuffles, translated SHFL.BFLY) becomes the subgroup OR of the pixel's own mask: the loop over its bits,
//               the light indices and the light data loads become uniform, and ir3 runs them on the scalar ALU (shared registers, no delay slots). The game
//               already lights each pixel with its quad neighbours' lights, so a light outside a pixel's cluster adds nothing to it.
//   LL_HALF0 4: FOrdEqual(UnpackHalf2x16(x)[c], 0.0) -> (x & (c ? 0x7fff0000 : 0x7fff)) == 0, FUnordNotEqual -> !=: exact for both zeros and NaN.
//   LL_LOOPS 8: every bit-scan loop's mask (an OpPhi read by OpBitReverse in a loop header) OR-reduced over the subgroup before the loop, also where the game
//               reads it per pixel without the quad OR. Not proven by the game's own code: measured separately.
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define LL_RELAX 1
#define LL_QUAD 2
#define LL_HALF0 4
#define LL_LOOPS 8

typedef struct { uint32_t *w; uint32_t n, cap; } ll_buf;
static void ll_put(ll_buf *b, const uint32_t *src, uint32_t n) {
    if (b->n + n > b->cap) { b->cap = (b->n + n) * 2 + 64; b->w = (uint32_t *)realloc(b->w, (size_t)b->cap * 4); }
    memcpy(b->w + b->n, src, (size_t)n * 4); b->n += n;
}
static void ll_put1(ll_buf *b, uint32_t x) { ll_put(b, &x, 1); }

// RelaxedPrecision (decoration 0) on ids and members, dropped
static uint32_t *ll_relax(const uint32_t *w, uint32_t nw, uint32_t *onw, int *count) {
    ll_buf o = {0}; ll_put(&o, w, 5); int k = 0;
    for (uint32_t i = 5; i < nw;) { uint32_t n = w[i] >> 16, op = w[i] & 0xffff; if (!n || i + n > nw) { free(o.w); return NULL; }
        if ((op == 71 && n == 3 && w[i + 2] == 0) || (op == 72 && n == 4 && w[i + 3] == 0)) k++; else ll_put(&o, w + i, n);
        i += n; }
    *count = k; if (!k) { free(o.w); return NULL; }
    *onw = o.n; return o.w;
}

// the quad OR of a light mask -> GroupNonUniformBitwiseOr(Subgroup, Reduce, mask)
static uint32_t *ll_quad(const uint32_t *w, uint32_t nw, uint32_t *onw, int *count) {
    uint32_t bound = w[3]; int *pos = (int *)calloc(bound, sizeof(int)); uint16_t *dop = (uint16_t *)calloc(bound, 2);
    for (uint32_t i = 5; i < nw;) { uint32_t n = w[i] >> 16, op = w[i] & 0xffff; if (!n || i + n > nw) { free(pos); free(dop); return NULL; }
        if ((op == 197 || op == 169 || op == 124 || op == 345) && n >= 4 && w[i + 2] < bound) { pos[w[i + 2]] = (int)i; dop[w[i + 2]] = (uint16_t)op; }
        i += n; }
#define LLGET(x, o) ((x) < bound && dop[x] == (o) ? w + pos[x] + 1 : NULL)   // the operands (type, id, ...) of x's definition when it is opcode o
    // F = OR(M1, Select(c, Bitcast(Shuffle(scope, Bitcast(M1), lane)), M1)) ... : the scope of a lane-xor shuffle of src, or ~0
    uint32_t *fpos = NULL, *fscope = NULL, *fx = NULL; int nf = 0, cap = 0;
    for (uint32_t f = 0; f < bound; f++) {
        if (dop[f] != 197) continue;
        const uint32_t *a = w + pos[f] + 1;
        for (int ord = 0; ord < 2; ord++) {
            uint32_t m1 = ord ? a[3] : a[2], s2 = ord ? a[2] : a[3];
            const uint32_t *o1 = LLGET(m1, 197); if (!o1) continue;
            uint32_t sc2 = ~0u;
            { const uint32_t *s = LLGET(s2, 169); if (s && s[4] == m1) { const uint32_t *b = LLGET(s[3], 124), *sh = b ? LLGET(b[2], 345) : NULL;
                if (sh) { const uint32_t *b2 = LLGET(sh[3], 124); if (b2 && b2[2] == m1) sc2 = sh[2]; } } }
            if (sc2 == ~0u) continue;
            int hit = 0;
            for (int o2 = 0; o2 < 2 && !hit; o2++) {
                uint32_t x = o2 ? o1[3] : o1[2], s1 = o2 ? o1[2] : o1[3], sc1 = ~0u;
                const uint32_t *s = LLGET(s1, 169); if (s && s[4] == x) { const uint32_t *b = LLGET(s[3], 124), *sh = b ? LLGET(b[2], 345) : NULL;
                    if (sh) { const uint32_t *b2 = LLGET(sh[3], 124); if (b2 && b2[2] == x) sc1 = sh[2]; } }
                if (sc1 != ~0u && sc1 == sc2) {
                    if (nf == cap) { cap = cap * 2 + 8; fpos = (uint32_t *)realloc(fpos, cap * 4); fscope = (uint32_t *)realloc(fscope, cap * 4); fx = (uint32_t *)realloc(fx, cap * 4); }
                    fpos[nf] = (uint32_t)pos[f]; fscope[nf] = sc1; fx[nf] = x; nf++; hit = 1;
                }
            }
            if (hit) break;
        }
    }
#undef LLGET
    free(pos); free(dop);
    *count = nf; if (!nf) { free(fpos); free(fscope); free(fx); return NULL; }
    ll_buf o = {0}; ll_put(&o, w, 5); int has = 0, added = 0;
    for (uint32_t i = 5; i < nw;) { uint32_t n = w[i] >> 16, op = w[i] & 0xffff;
        if (op == 17 && w[i + 1] == 63) has = 1;
        if (op != 17 && !added && (op == 10 || op == 11 || op == 14)) { if (!has) { ll_put1(&o, 2u << 16 | 17); ll_put1(&o, 63); } added = 1; }
        int j = -1; for (int q = 0; q < nf; q++) if (fpos[q] == i) j = q;
        if (j >= 0) { uint32_t ins[6] = {6u << 16 | 360, w[i + 1], w[i + 2], fscope[j], 0, fx[j]}; ll_put(&o, ins, 6); }
        else ll_put(&o, w + i, n);
        i += n; }
    free(fpos); free(fscope); free(fx);
    *onw = o.n; return o.w;
}

// FOrdEqual / FUnordNotEqual(CompositeExtract(UnpackHalf2x16(x), c), 0.0) -> IEqual / INotEqual(BitwiseAnd(x, mask), 0)
static uint32_t *ll_half0(const uint32_t *w, uint32_t nw, uint32_t *onw, int *count) {
    uint32_t bound = w[3], glsl = 0, u32 = 0, f32 = 0;
    int *pos = (int *)calloc(bound, sizeof(int)); uint16_t *dop = (uint16_t *)calloc(bound, 2);
    uint32_t *cty = (uint32_t *)calloc(bound, 4), *cval = (uint32_t *)calloc(bound, 4); uint8_t *isc = (uint8_t *)calloc(bound, 1);
    uint32_t *corder = NULL; int nco = 0, cco = 0;   // constants in module order (uconst's search order)
    for (uint32_t i = 5; i < nw;) { uint32_t n = w[i] >> 16, op = w[i] & 0xffff; if (!n || i + n > nw) goto fail;
        const uint32_t *a = w + i + 1;
        if (op == 11 && n >= 3 && !memcmp(a + 1, "GLSL.std.450", 12)) glsl = a[0];
        else if (op == 21 && n == 4 && a[1] == 32 && a[2] == 0) u32 = a[0];
        else if (op == 22 && n >= 3 && a[1] == 32) f32 = a[0];
        else if (op == 43 && n >= 4 && a[1] < bound) { if (!isc[a[1]]) { if (nco == cco) { cco = cco * 2 + 64; corder = (uint32_t *)realloc(corder, cco * 4); } corder[nco++] = a[1]; }
            isc[a[1]] = 1; cty[a[1]] = a[0]; cval[a[1]] = a[2]; }
        if ((op == 12 || op == 81) && n >= 4 && a[1] < bound) { pos[a[1]] = (int)i; dop[a[1]] = (uint16_t)op; }
        i += n; }
    if (!glsl || !u32 || !f32) goto fail;
    {
        uint32_t newv[4], newid[4]; int nn = 0, k = 0;
        ll_buf o = {0}; ll_put(&o, w, 5);
        for (uint32_t i = 5; i < nw;) { uint32_t n = w[i] >> 16, op = w[i] & 0xffff; const uint32_t *a = w + i + 1;
            if ((op == 180 || op == 183) && n == 5) {
                uint32_t src = 0, c = 9;
                for (int side = 0; side < 2 && c == 9; side++) {
                    uint32_t z = side ? a[2] : a[3], x = side ? a[3] : a[2];
                    if (!(z < bound && isc[z] && cty[z] == f32 && cval[z] == 0)) continue;
                    if (x < bound && dop[x] == 81 && (w[pos[x]] >> 16) == 5) {
                        const uint32_t *d = w + pos[x] + 1; uint32_t e = d[2];
                        if (e < bound && dop[e] == 12 && (w[pos[e]] >> 16) == 6 && w[pos[e] + 3] == glsl && w[pos[e] + 4] == 62) { src = w[pos[e] + 5]; c = d[3]; }
                    }
                    break;   // (as the Python: the first side with the zero decides)
                }
                if (c <= 1) {
                    uint32_t m = bound++, mask = 0, zero = 0;
                    for (int pass = 0; pass < 2; pass++) {
                        uint32_t v = pass ? 0 : (c ? 0x7FFF0000u : 0x7FFFu), id = 0;
                        for (int q = 0; q < nco && !id; q++) if (cty[corder[q]] == u32 && cval[corder[q]] == v) id = corder[q];
                        if (!id) { for (int q = 0; q < nn && !id; q++) if (newv[q] == v) id = newid[q];
                                   if (!id && nn < 4) { newv[nn] = v; newid[nn] = bound++; id = newid[nn]; nn++; } }
                        if (pass) zero = id; else mask = id;
                    }
                    uint32_t ins[10] = {5u << 16 | 199, u32, m, src, mask, 5u << 16 | (op == 180 ? 170u : 171u), a[0], a[1], m, zero};
                    ll_put(&o, ins, 10); k++; i += n; continue;
                }
            }
            ll_put(&o, w + i, n); i += n; }
        if (!k) { free(o.w); goto fail; }
        ll_buf r = {0}; uint32_t j = 5; ll_put(&r, o.w, 5);
        while (j < o.n && (o.w[j] & 0xffff) != 54) { ll_put(&r, o.w + j, o.w[j] >> 16); j += o.w[j] >> 16; }
        for (int q = 0; q < nn; q++) { uint32_t ins[4] = {4u << 16 | 43, u32, newid[q], newv[q]}; ll_put(&r, ins, 4); }   // (ids allocated in this order)
        ll_put(&r, o.w + j, o.n - j); free(o.w);
        r.w[3] = bound; *count = k; *onw = r.n;
        free(pos); free(dop); free(cty); free(cval); free(isc); free(corder);
        return r.w;
    }
fail:
    free(pos); free(dop); free(cty); free(cval); free(isc); free(corder); *count = 0; return NULL;
}

// every bit-scan loop's mask (an OpPhi of an int type read by OpBitReverse, in a block with OpLoopMerge): its values from outside the loop OR-reduced over the subgroup
static uint32_t *ll_loops(const uint32_t *w, uint32_t nw, uint32_t *onw, int *count) {
    uint32_t bound = w[3], cur = 0, scope = 0;
    uint32_t *cont = (uint32_t *)calloc(bound, 4), *bend = (uint32_t *)calloc(bound, 4); uint8_t *isint = (uint8_t *)calloc(bound, 1), *brev = (uint8_t *)calloc(bound, 1);
    for (uint32_t i = 5; i < nw;) { uint32_t n = w[i] >> 16, op = w[i] & 0xffff; if (!n || i + n > nw) { *count = 0; free(cont); free(bend); free(isint); free(brev); return NULL; }
        const uint32_t *a = w + i + 1;
        if (op == 248) cur = a[0];
        if (op == 246 && cur < bound) cont[cur] = a[1] + 1;   // (+1: 0 is none)
        if ((op == 252 || op == 250 || op == 249) && cur < bound) bend[cur] = i;
        if (op == 204 && n >= 4 && a[2] < bound) brev[a[2]] = 1;
        if (op == 21 && n == 4 && a[1] == 32 && a[0] < bound) isint[a[0]] = 1;
        if (op == 43 && n >= 4 && a[0] < bound && isint[a[0]] && a[2] == 3) scope = a[1];   // the last such constant, as the Python
        i += n; }
    if (!scope) { *count = 0; free(cont); free(bend); free(isint); free(brev); return NULL; }
    // edits: before terminator position t, OpGroupNonUniformBitwiseOr ty nid scope Reduce val; phi operand word p -> nid
    uint32_t *et = NULL, *eid = NULL, *eval = NULL, *ety = NULL, *pw = NULL, *pid = NULL; int ne = 0, ce = 0, np = 0;
    cur = 0;
    for (uint32_t i = 5; i < nw;) { uint32_t n = w[i] >> 16, op = w[i] & 0xffff; const uint32_t *a = w + i + 1;
        if (op == 248) cur = a[0];
        if (op == 245 && n >= 5 && a[1] < bound && brev[a[1]] && cur < bound && cont[cur] && a[0] < bound && isint[a[0]]) {
            for (uint32_t k = 2; k + 1 < n - 1; k += 2) {
                uint32_t val = a[k], pred = a[k + 1];
                if (pred == cont[cur] - 1 || pred >= bound || !bend[pred]) continue;
                if (ne == ce) { ce = ce * 2 + 8; et = (uint32_t *)realloc(et, ce * 4); eid = (uint32_t *)realloc(eid, ce * 4); eval = (uint32_t *)realloc(eval, ce * 4);
                                ety = (uint32_t *)realloc(ety, ce * 4); pw = (uint32_t *)realloc(pw, ce * 4); pid = (uint32_t *)realloc(pid, ce * 4); }
                et[ne] = bend[pred]; eid[ne] = bound++; eval[ne] = val; ety[ne] = a[0]; pw[ne] = i + 1 + k; pid[ne] = eid[ne]; ne++; np++;
            }
        }
        i += n; }
    free(cont); free(bend); free(isint); free(brev);
    *count = np;
    if (!ne) { free(et); free(eid); free(eval); free(ety); free(pw); free(pid); return NULL; }
    ll_buf o = {0}; ll_put(&o, w, 5); int capdone = 0;
    for (uint32_t i = 5; i < nw;) { uint32_t n = w[i] >> 16, op = w[i] & 0xffff;
        if (!capdone && (op == 10 || op == 11 || op == 14)) { ll_put1(&o, 2u << 16 | 17); ll_put1(&o, 63); capdone = 1; }
        for (int q = 0; q < ne; q++) if (et[q] == i) { uint32_t ins[6] = {6u << 16 | 360, ety[q], eid[q], scope, 0, eval[q]}; ll_put(&o, ins, 6); }
        uint32_t base = o.n; ll_put(&o, w + i, n);
        for (int q = 0; q < ne; q++) if (pw[q] >= i && pw[q] < i + n) o.w[base + (pw[q] - i)] = pid[q];
        i += n; }
    o.w[3] = bound;
    free(et); free(eid); free(eval); free(ety); free(pw); free(pid);
    *onw = o.n; return o.w;
}

// the passes in order; counts[4]: decorations dropped, quad ORs, half compares, loop masks. NULL when nothing changed
static uint32_t *vk_light_loop(const uint32_t *w, uint32_t nw, int flags, uint32_t *onw, int counts[4]) {
    uint32_t *cur = NULL, n = nw; const uint32_t *in = w;
    uint32_t *(*pass[4])(const uint32_t *, uint32_t, uint32_t *, int *) = {ll_relax, ll_quad, ll_half0, ll_loops};
    for (int p = 0; p < 4; p++) {
        counts[p] = 0;
        if (!(flags & (1 << p))) continue;
        uint32_t n2 = 0; uint32_t *o = pass[p](in, n, &n2, &counts[p]);
        if (o) { free(cur); cur = o; in = o; n = n2; }
    }
    *onw = n; return cur;
}
