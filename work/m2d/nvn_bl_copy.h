// nvn_bl_copy.h: a level's rows between block-linear storage (bl, the level and layer's start) and linear memory (lin, pitch bytes a row), the copy of
// nvn_deswizzle.cumul.c's move(). The same addresses as nvn_bl_offset: the part of the offset that depends on z and y is taken once a row, and inside a
// row each whole GOB width (64 bytes) is 4 fixed 16-byte copies at 0, 32, 256 and 288 in its GOB. nvn_bl_offset per 16 bytes did 4-5 divisions by
// block height, depth and counts: ~0.9 ms of the replay thread per MB of packaged texture uploaded (Rise, 2026-11-14; ~40 MB in a frame where it loads).
// Test: ksync-test/t_deswizzle.c (against the per-16-byte nvn_bl_offset loop)
#pragma once
#include <stdint.h>
#include <string.h>

static inline void bl_copy16(uint8_t *d, const uint8_t *s) { memcpy(d, s, 16); }
static inline void bl_move(uint8_t *bl, uint8_t *lin, size_t pitch, uint32_t row_bytes, uint32_t rows, uint32_t slices, uint32_t lb, unsigned th, unsigned td, int to_linear) {
    const uint64_t bh = 1ull << th, bd = 1ull << td, gobs_x = ((uint64_t)lb + 63) / 64, blocks_y = (rows + 8 * bh - 1) / (8 * bh), block = 512ull * bh * bd;
    const uint32_t gfull = row_bytes / 64;
    for (uint32_t z = 0; z < slices; z++) {
        const uint64_t zoff = (z >> td) * gobs_x * blocks_y * block + (uint64_t)(z & (bd - 1)) * bh * 512;
        for (uint32_t y = 0; y < rows; y++) {
            const uint64_t yoff = zoff + (uint64_t)(y >> (3 + th)) * gobs_x * block + (uint64_t)((y & (8 * bh - 1)) >> 3) * 512 + (y % 8 / 2) * 64 + (y % 2) * 16;
            uint8_t *row = lin + ((size_t)z * rows + y) * pitch, *b = bl + yoff;
            for (uint32_t g = 0; g < gfull; g++) {   // whole GOB widths
                uint8_t *p = b + g * block, *r = row + (size_t)g * 64;
                if (to_linear) { bl_copy16(r, p); bl_copy16(r + 16, p + 32); bl_copy16(r + 32, p + 256); bl_copy16(r + 48, p + 288); }
                else { bl_copy16(p, r); bl_copy16(p + 32, r + 16); bl_copy16(p + 256, r + 32); bl_copy16(p + 288, r + 48); }
            }
            for (uint32_t x = gfull * 64; x < row_bytes; x += 16) {   // the rest of the row, 16 bytes at a time (the last maybe fewer)
                uint32_t n = row_bytes - x < 16 ? row_bytes - x : 16;
                uint8_t *p = b + (uint64_t)(x >> 6) * block + ((x >> 5) & 1) * 256 + ((x >> 4) & 1) * 32;
                if (to_linear) memcpy(row + x, p, n); else memcpy(p, row + x, n);
            }
        }
    }
}
