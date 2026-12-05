// ubo_fold.h: vk_ubo_fold(w, nw, &dynamic) -> components folded, in place. The C twin of game-prof/ubo-component-fold.py (the same result word for word,
// checked by ksync-test/t_ubofold against it, with ksync-test/ubofold/case.frag's three reads: two folded, one left). Ryujinx's translator reads a constant buffer
// at a computed offset as cb[w >> 2][w & 3]; ir3 makes a uniform load whose component is not known (nir_lower_ubo_vec4) a vec4 load and a compare-and-select
// ladder, 3 compares and 3 selects for each 32-bit read. Monster Hunter Rise's offsets are shifted bases plus constants, so the component is fixed: the low two bits
// of the index are proven and the constant takes the index's place in the access chain. Same value on every invocation, same result; the module keeps its length.
// Known low bits (8) go through constants, bitcasts, copies, shifts by constants, and, or, add, multiply, phis, and the translator's register variables (a Function
// variable only loaded and stored directly holds the meet of what is stored in it and its initializer), optimistically to the fixed point of variables and phis
// (sparse conditional constant propagation): a value starts as not seen (top) and keeps only the bits all its sources agree on; one still top at the end is not used.
// 2026-11-16: 98% of the dynamic-component reads of the shaders used in the heavy village and a hunt (89-93% without the variables and phis)
// With rw (the vec4 index rebase, the C twin of game-prof/ubo-rebase.py, after the fold and with the same known bits): each read's index ((B + kb) >> 2 [+ kw]) >> 2,
// B's low T bits (the shifts' sum) known zero, becomes (B >>s T) + c, c the same arithmetic on 0 with floor shifts: one shift per base (shared by NIR's CSE) and one
// add per read where ir3 kept an add and a shift each. Exact for every index in the buffer (ubo-rebase.py's note; ubo-rebase-check.py on the words written). The
// module grows (new instructions before each access chain, new constants before the first function): *rw is a new malloc'd module of *rnw words, or NULL with none
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
static int vk_ubo_fold(uint32_t *w, uint32_t nw, int *ndyn, uint32_t **rw, uint32_t *rnw, int *nreb, int *nrdyn) {
    enum { OP_NAME = 5, OP_MEMBER_NAME = 6, OP_TYPE_INT = 21, OP_TYPE_FLOAT = 22, OP_CONSTANT = 43, OP_FUNCTION = 54, OP_VARIABLE = 59, OP_LOAD = 61, OP_STORE = 62,
           OP_ACCESS_CHAIN = 65, OP_DECORATE = 71, OP_MEMBER_DECORATE = 72, OP_COPY = 83, OP_BITCAST = 124, OP_IADD = 128, OP_ISUB = 130, OP_IMUL = 132, OP_SRL = 194,
           OP_SRA = 195, OP_SLL = 196, OP_OR = 197, OP_AND = 199, OP_PHI = 245, SC_UNIFORM = 2, SC_FUNCTION = 7, M = 0xff,
           F_INT = 1, F_CONST = 2, F_MINE = 4, F_FVAR = 8, F_BAD = 16, F_TOP = 32, F_VTOP = 64, F_W32 = 128 };   // per id; F_TOP: known[] not seen yet, F_VTOP: a variable's
    *ndyn = 0; if (rw) { *rw = NULL; *rnw = 0; *nreb = 0; *nrdyn = 0; }
    if (nw < 5 || w[0] != 0x07230203 || w[3] > (1u << 22)) return 0;
    uint32_t bound = w[3], nst = 0, nch = 0;
    uint8_t *fl = calloc(bound, 1), *km = calloc(bound, 1), *kv = calloc(bound, 1), *vm = calloc(bound, 1), *vv = calloc(bound, 1), *sc = calloc(bound, 1);
    uint32_t *cval = calloc(bound, 4), *ctype = calloc(bound, 4), *cid = calloc((size_t)bound * 4, 4), *init = calloc(bound, 4);
    uint32_t *st = calloc(nw / 3 + 1, 8), *chains = calloc(nw / 7 + 1, 4);   // st: (variable, value) of each store
    uint8_t *lm = calloc(bound, 1), *lv = calloc(bound, 1), *lf = calloc(bound, 1);   // known at the end of the last round, for the fixed point
    uint8_t *tm = calloc(bound, 1), *tv = calloc(bound, 1), *tt = calloc(bound, 1);   // each round's new variable state
    int folded = 0;
    if (!fl || !km || !kv || !vm || !vv || !sc || !cval || !ctype || !cid || !init || !st || !chains || !lm || !lv || !lf || !tm || !tv || !tt) goto out;
#define ID(x) ((x) < bound)
#define IS_BIN(op) ((op) == OP_SLL || (op) == OP_SRL || (op) == OP_SRA || (op) == OP_AND || (op) == OP_OR || (op) == OP_IADD || (op) == OP_IMUL)
    for (uint32_t i = 5; i < nw;) {   // types, constants, variables, stores, access chains
        uint32_t n = w[i] >> 16, op = w[i] & 0xffff; if (!n || i + n > nw) goto out;
        const uint32_t *a = w + i + 1;
        if (op == OP_TYPE_INT && n >= 3 && ID(a[0]) && a[1] == 32) fl[a[0]] |= F_INT | F_W32;
        else if (op == OP_TYPE_FLOAT && n >= 3 && ID(a[0]) && a[1] == 32) fl[a[0]] |= F_W32;
        else if (op == OP_CONSTANT && n == 4 && ID(a[0]) && ID(a[1]) && (fl[a[0]] & F_INT)) {
            fl[a[1]] |= F_CONST | F_MINE; cval[a[1]] = a[2]; ctype[a[1]] = a[0]; km[a[1]] = M; kv[a[1]] = (uint8_t)(a[2] & M);
            if (a[2] < 4 && !cid[a[0] * 4 + a[2]]) cid[a[0] * 4 + a[2]] = a[1]; }
        else if (op == OP_VARIABLE && n >= 4 && ID(a[1])) { sc[a[1]] = (uint8_t)(a[2] < 255 ? a[2] : 255); if (a[2] == SC_FUNCTION) { fl[a[1]] |= F_FVAR; if (n == 5) init[a[1]] = a[3]; } }
        else if (op == OP_STORE && n >= 3) { st[2 * nst] = a[0]; st[2 * nst + 1] = a[1]; nst++; }
        else if (op == OP_ACCESS_CHAIN && n == 7) chains[nch++] = i;
        i += n;
    }
    for (uint32_t i = 5; i < nw;) {   // the values computed here, and the variables used other than as a load's or store's pointer
        uint32_t n = w[i] >> 16, op = w[i] & 0xffff; const uint32_t *a = w + i + 1;
        if ((op == OP_COPY || op == OP_BITCAST || op == OP_LOAD || op == OP_PHI || IS_BIN(op)) && n >= 3 && ID(a[0]) && ID(a[1]) && (fl[a[0]] & F_INT)) fl[a[1]] |= F_MINE | F_TOP;
        if (op == OP_STORE) { if (n >= 3 && ID(a[1]) && (fl[a[1]] & F_FVAR)) fl[a[1]] |= F_BAD; }
        else if (op != OP_LOAD && op != OP_VARIABLE && op != OP_DECORATE && op != OP_MEMBER_DECORATE && op != OP_NAME && op != OP_MEMBER_NAME)
            for (uint32_t j = 0; j + 1 < n; j++) if (ID(a[j]) && (fl[a[j]] & F_FVAR)) fl[a[j]] |= F_BAD;
        i += n;
    }
    for (uint32_t v = 0; v < bound; v++) if ((fl[v] & (F_FVAR | F_BAD)) == F_FVAR) fl[v] |= F_VTOP;
    // val(x): known bits of x as (mask, value, top)
#define VAL(x, m, v, t) do { uint32_t x_ = (x); if (ID(x_) && (fl[x_] & F_MINE)) { t = (fl[x_] & F_TOP) != 0; m = km[x_]; v = kv[x_]; } else { t = 0; m = 0; v = 0; } } while (0)
#define MEET(m, v, t, m2, v2, t2) do { if (t) { m = m2; v = v2; t = t2; } else if (!(t2)) { m = (uint8_t)(m & m2 & ~(v ^ v2)); v = (uint8_t)(v & m); } } while (0)
    int round = 0;
    for (; round < 64; round++) {
        for (uint32_t i = 5; i < nw;) {
            uint32_t n = w[i] >> 16, op = w[i] & 0xffff; const uint32_t *a = w + i + 1;
            if (n >= 3 && ID(a[0]) && ID(a[1]) && (fl[a[0]] & F_INT) && (fl[a[1]] & F_MINE) && !(fl[a[1]] & F_CONST)) {
                uint8_t rm = 0, rv = 0; int rt = 0, ok = 1;
                if ((op == OP_COPY || op == OP_BITCAST) && n == 4) { uint8_t m, v; int t; VAL(a[2], m, v, t); rm = m; rv = v; rt = t; }
                else if (op == OP_LOAD && n >= 4) { uint32_t p = a[2]; if (ID(p) && (fl[p] & (F_FVAR | F_BAD)) == F_FVAR) { rm = vm[p]; rv = vv[p]; rt = (fl[p] & F_VTOP) != 0; } }
                else if (op == OP_PHI) { rt = 1; for (uint32_t j = 2; j + 1 < n; j += 2) { uint8_t m, v; int t; VAL(a[j], m, v, t); MEET(rm, rv, rt, m, v, t); } }
                else if (IS_BIN(op) && n == 5) {
                    uint8_t xm, xv, ym, yv; int xt, yt; VAL(a[2], xm, xv, xt); VAL(a[3], ym, yv, yt);
                    int shc = ID(a[3]) && (fl[a[3]] & F_CONST); uint32_t k = shc ? cval[a[3]] & 31 : 0;
                    if (op == OP_SLL || op == OP_SRL || op == OP_SRA) {
                        if (!shc) { rm = rv = 0; }
                        else if (xt) rt = 1;
                        else if (op == OP_SLL) { rm = (uint8_t)((((uint32_t)xm << k) | ((1u << k) - 1)) & M); rv = (uint8_t)(((uint32_t)xv << k) & M); }
                        else if (k >= 8) { rm = rv = 0; }
                        else { rm = (uint8_t)((xm >> k) & (M >> k)); rv = (uint8_t)((xv >> k) & M); }
                    } else if (xt || yt) rt = 1;
                    else if (op == OP_AND) { uint32_t z = (xm & ~xv) | (ym & ~yv), o = xm & xv & ym & yv; rm = (uint8_t)((z | o) & M); rv = (uint8_t)(o & M); }
                    else if (op == OP_OR) { uint32_t o = (xm & xv) | (ym & yv), z = xm & ~xv & ym & ~yv; rm = (uint8_t)((z | o) & M); rv = (uint8_t)(o & M); }
                    else if (op == OP_IADD) { uint32_t b = 0; while (b < 8 && (xm >> b) & 1 && (ym >> b) & 1) b++; rm = (uint8_t)((1u << b) - 1); rv = (uint8_t)((xv + yv) & rm); }
                    else { uint32_t tx = 0, ty = 0; while (tx < 8 && (xm >> tx) & 1 && !((xv >> tx) & 1)) tx++; while (ty < 8 && (ym >> ty) & 1 && !((yv >> ty) & 1)) ty++;
                           uint32_t t = tx + ty > 8 ? 8 : tx + ty; rm = (uint8_t)((1u << t) - 1); rv = 0; }   // OP_IMUL
                } else ok = 0;
                if (ok) { km[a[1]] = rm; kv[a[1]] = rv; if (rt) fl[a[1]] |= F_TOP; else fl[a[1]] &= (uint8_t)~F_TOP; }
            }
            i += n;
        }
        // the variables: the meet of their initializer and stores
        int vchanged = 0;
        memset(tm, 0, bound); memset(tv, 0, bound); memset(tt, 0, bound);
        for (uint32_t v = 0; v < bound; v++) if ((fl[v] & (F_FVAR | F_BAD)) == F_FVAR) { tt[v] = 1; if (init[v]) { uint8_t m, x; int t; VAL(init[v], m, x, t); tm[v] = m; tv[v] = x; tt[v] = (uint8_t)t; } }
        for (uint32_t s = 0; s < nst; s++) { uint32_t v = st[2 * s]; if (!ID(v) || (fl[v] & (F_FVAR | F_BAD)) != F_FVAR) continue;
            uint8_t m, x; int t; VAL(st[2 * s + 1], m, x, t); int ot = tt[v]; MEET(tm[v], tv[v], ot, m, x, t); tt[v] = (uint8_t)ot; }
        for (uint32_t v = 0; v < bound; v++) if ((fl[v] & (F_FVAR | F_BAD)) == F_FVAR) {
            int was = (fl[v] & F_VTOP) != 0;
            if (was != tt[v] || (!tt[v] && (vm[v] != tm[v] || vv[v] != tv[v]))) vchanged = 1;
            vm[v] = tm[v]; vv[v] = tv[v]; if (tt[v]) fl[v] |= F_VTOP; else fl[v] &= (uint8_t)~F_VTOP; }
        // the phis' and the other values' known bits against the last round's (a loop of phis alone converges only over rounds)
        int kchanged = round == 0;
        for (uint32_t x = 0; x < bound && !kchanged; x++) if ((fl[x] & F_MINE) && (km[x] != lm[x] || kv[x] != lv[x] || ((fl[x] & F_TOP) != 0) != lf[x])) kchanged = 1;
        for (uint32_t x = 0; x < bound; x++) if (fl[x] & F_MINE) { lm[x] = km[x]; lv[x] = kv[x]; lf[x] = (fl[x] & F_TOP) != 0; }
        if (!vchanged && !kchanged) break;
    }
    if (round >= 64) goto out;   // (no fixed point: left alone)
    for (uint32_t c = 0; c < nch; c++) {
        uint32_t i = chains[c], base = w[i + 3], i0 = w[i + 4], i2 = w[i + 6];
        if (!ID(base) || !ID(i0) || !ID(i2) || sc[base] != SC_UNIFORM || !(fl[i0] & F_CONST) || (fl[i2] & F_CONST)) continue;
        (*ndyn)++;
        uint8_t m, v; int t; VAL(i2, m, v, t);
        if (t || (m & 3) != 3) continue;
        uint32_t ty = ctype[i0]; if (cval[i0] >= 4 || cid[ty * 4 + cval[i0]] != i0) continue;   // (as the Python: the index type found through its first constant of that value)
        uint32_t k = cid[ty * 4 + (v & 3)]; if (!k) continue;
        w[i + 6] = k; folded++;
    }
    if (rw) {   // the rebase, on the folded words (the fold changes no int value, so the known bits hold)
        uint32_t *dpos = calloc(bound, 4), *plan = calloc((size_t)nch * 4 + 1, 4), *cl = calloc(nw / 4 + 8, 12), np = 0, ncl = 0, ffun = 0;   // cl: (type, value, id) of each int constant
        if (!dpos || !plan || !cl) goto rb_out;
        for (uint32_t i = 5; i < nw;) {
            uint32_t n = w[i] >> 16, op = w[i] & 0xffff; const uint32_t *a = w + i + 1;
            if (((op == OP_COPY || op == OP_BITCAST) && n >= 4) || ((op == OP_IADD || op == OP_ISUB || op == OP_SRL) && n >= 5)) { if (ID(a[1])) dpos[a[1]] = i; }
            else if (op == OP_CONSTANT && n == 4 && ID(a[0]) && (fl[a[0]] & F_INT)) { cl[3 * ncl] = a[0]; cl[3 * ncl + 1] = a[2]; cl[3 * ncl + 2] = a[1]; ncl++; }
            else if (op == OP_FUNCTION && !ffun) ffun = i;
            i += n;
        }
        if (!ffun) goto rb_out;
        for (uint32_t c = 0; c < nch; c++) {
            uint32_t i = chains[c], base = w[i + 3], i0 = w[i + 4], i1 = w[i + 5], i2 = w[i + 6];
            if (!ID(base) || !ID(i0) || !ID(i1) || !ID(i2) || sc[base] != SC_UNIFORM || !(fl[i0] & F_CONST) || (fl[i1] & F_CONST) || !(fl[i2] & F_CONST)) continue;
            (*nrdyn)++;
            int8_t ok[64]; int32_t kk[64]; int no = 0;   // the ops from i1 in to B (1: add kk, 2: shift kk), outermost first
            uint32_t x = i1;
            while (ID(x) && dpos[x] && no < 64) {
                const uint32_t *a = w + dpos[x] + 1; uint32_t op = w[dpos[x]] & 0xffff;
                if (op == OP_COPY || op == OP_BITCAST) { if (!ID(a[0]) || !(fl[a[0]] & F_W32)) break; x = a[2]; continue; }
                if (!ID(a[0]) || !(fl[a[0]] & F_INT)) break;
                int c2 = ID(a[2]) && (fl[a[2]] & F_CONST), c3 = ID(a[3]) && (fl[a[3]] & F_CONST);
                if (op == OP_SRL) { if (!c3 || cval[a[3]] < 1 || cval[a[3]] > 8) break; ok[no] = 2; kk[no++] = (int32_t)cval[a[3]]; x = a[2]; continue; }
                int32_t k; uint32_t y;
                if (c3 && !(op == OP_IADD && c2)) { k = (int32_t)cval[a[3]]; y = a[2]; }
                else if (op == OP_IADD && c2) { k = (int32_t)cval[a[2]]; y = a[3]; }
                else break;
                if (op == OP_ISUB) k = -k;   // (|k| < 2^16 below, so -INT32_MIN never comes up)
                if (k <= -(1 << 16) || k >= (1 << 16)) break;
                ok[no] = 1; kk[no++] = k; x = y;
            }
            if (no == 64) continue;
            int t = 0, fa = -1, shr_after = 0;   // fa: the innermost add (ops run from B out: index no-1 down to 0)
            for (int j = no - 1; j >= 0; j--) { if (ok[j] == 2) { t += kk[j]; if (fa >= 0) shr_after = 1; } else if (fa < 0) fa = j; }
            if (!t || t > 8 || fa < 0 || !shr_after) continue;
            uint8_t bm, bv; int bt; VAL(x, bm, bv, bt);
            uint32_t low = (1u << t) - 1;
            if (bt || (bm & low) != low || (bv & low)) continue;
            int64_t cc = 0;
            for (int j = no - 1; j >= 0; j--) cc = ok[j] == 1 ? cc + kk[j] : (cc >= 0 ? cc >> kk[j] : -((-cc + (1 << kk[j]) - 1) >> kk[j]));   // floor shifts
            uint32_t ty = w[dpos[i1] + 1];   // (i1 is an op's result here: no is not 0)
            if (!ID(ty) || !(fl[ty] & F_INT)) continue;
            plan[4 * np] = i; plan[4 * np + 1] = x; plan[4 * np + 2] = (uint32_t)t; plan[4 * np + 3] = (uint32_t)cc; np++;
        }
        if (!np) goto rb_out;
        {   // new ids in ubo-rebase.py's order: per read the shift's result, its shift constant if new, the add's result, its constant if new
            uint32_t nb = bound, *nc = calloc((size_t)np * 2 + 1, 12), nnc = 0, *code = calloc((size_t)np * 10 + 1, 4), *cpos = calloc((size_t)np + 1, 4), *nv = calloc((size_t)np + 1, 4), ncode = 0;
            if (!nc || !code || !cpos || !nv) { free(nc); free(code); free(cpos); free(nv); goto rb_out; }
#define CONST_OF(ty_, v_, out_) do { uint32_t t_ = (ty_), v2_ = (v_), f_ = 0; for (uint32_t q = 0; q < ncl && !f_; q++) if (cl[3 * q] == t_ && cl[3 * q + 1] == v2_) f_ = cl[3 * q + 2]; \
                for (uint32_t q = 0; q < nnc && !f_; q++) if (nc[3 * q] == t_ && nc[3 * q + 1] == v2_) f_ = nc[3 * q + 2]; \
                if (!f_) { f_ = nb++; nc[3 * nnc] = t_; nc[3 * nnc + 1] = v2_; nc[3 * nnc + 2] = f_; nnc++; } (out_) = f_; } while (0)
            for (uint32_t p = 0; p < np; p++) {
                uint32_t i = plan[4 * p], ty = w[dpos[w[i + 5]] + 1], sb = nb++, ct, v = sb; CONST_OF(ty, plan[4 * p + 2], ct);
                cpos[p] = ncode; code[ncode++] = 5u << 16 | OP_SRA; code[ncode++] = ty; code[ncode++] = sb; code[ncode++] = plan[4 * p + 1]; code[ncode++] = ct;
                if (plan[4 * p + 3]) { uint32_t cc; v = nb++; CONST_OF(ty, plan[4 * p + 3], cc); code[ncode++] = 5u << 16 | OP_IADD; code[ncode++] = ty; code[ncode++] = v; code[ncode++] = sb; code[ncode++] = cc; }
                nv[p] = v;
            }
#undef CONST_OF
            uint32_t onw = nw + 4 * nnc + ncode, *o = malloc((size_t)onw * 4), no2 = 0;
            if (o) {
                memcpy(o, w, (size_t)ffun * 4); no2 = ffun; o[3] = nb;
                for (uint32_t q = 0; q < nnc; q++) { o[no2++] = 4u << 16 | OP_CONSTANT; o[no2++] = nc[3 * q]; o[no2++] = nc[3 * q + 2]; o[no2++] = nc[3 * q + 1]; }
                uint32_t p = 0;
                for (uint32_t i = ffun; i < nw;) {
                    uint32_t n = w[i] >> 16;
                    if (p < np && plan[4 * p] == i) {   // (plans are in chain order, chains in module order)
                        uint32_t e = p + 1 < np ? cpos[p + 1] : ncode; memcpy(&o[no2], &code[cpos[p]], (e - cpos[p]) * 4); no2 += e - cpos[p];
                        memcpy(&o[no2], &w[i], (size_t)n * 4); o[no2 + 5] = nv[p]; no2 += n; p++;
                    } else { memcpy(&o[no2], &w[i], (size_t)n * 4); no2 += n; }
                    i += n;
                }
                *rw = o; *rnw = no2; *nreb = (int)np;
            }
            free(nc); free(code); free(cpos); free(nv);
        }
    rb_out:
        free(dpos); free(plan); free(cl);
    }
#undef VAL
#undef MEET
#undef IS_BIN
#undef ID
out:
    free(fl); free(km); free(kv); free(vm); free(vv); free(sc); free(cval); free(ctype); free(cid); free(init); free(st); free(chains); free(lm); free(lv); free(lf); free(tm); free(tv); free(tt);
    return folded;
}
