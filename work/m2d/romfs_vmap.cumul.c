#include "romfs_vmap.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef __ANDROID__
#include <android/log.h>
#define VMAP_LOGI(...) __android_log_print(ANDROID_LOG_INFO,  "dm_vmap", __VA_ARGS__)
#define VMAP_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "dm_vmap", __VA_ARGS__)
#else
#define VMAP_LOGI(...) fprintf(stderr, "[vmap] " __VA_ARGS__), fputc('\n', stderr)
#define VMAP_LOGE(...) fprintf(stderr, "[vmap ERR] " __VA_ARGS__), fputc('\n', stderr)
#endif

#if defined(__aarch64__)
#include <arm_neon.h>
#include <sys/auxv.h>
#ifndef HWCAP_AES
#define HWCAP_AES (1UL << 3)
#endif
#endif

/* ============================================================================
 * AES-128 key schedule + portable software AES + ARMv8 Crypto (runtime HWCAP)
 * ============================================================================ */

static const uint8_t k_sbox[256] = {
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
    0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
    0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
    0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
    0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
    0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
    0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
    0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
    0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16
};

static const uint8_t k_rcon[11] = {
    0x00, 0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1b, 0x36
};

typedef struct {
    uint8_t rk[11][16];
} aes128_ctx_t;

static void aes128_expand_key(aes128_ctx_t *ctx, const uint8_t key[16]) {
    uint8_t *w = &ctx->rk[0][0];
    memcpy(w, key, 16);
    for (int i = 4; i < 44; i++) {
        uint8_t t0 = w[(i - 1) * 4 + 0];
        uint8_t t1 = w[(i - 1) * 4 + 1];
        uint8_t t2 = w[(i - 1) * 4 + 2];
        uint8_t t3 = w[(i - 1) * 4 + 3];
        if ((i & 3) == 0) {
            uint8_t tmp = t0;
            t0 = k_sbox[t1] ^ k_rcon[i >> 2];
            t1 = k_sbox[t2];
            t2 = k_sbox[t3];
            t3 = k_sbox[tmp];
        }
        w[i * 4 + 0] = w[(i - 4) * 4 + 0] ^ t0;
        w[i * 4 + 1] = w[(i - 4) * 4 + 1] ^ t1;
        w[i * 4 + 2] = w[(i - 4) * 4 + 2] ^ t2;
        w[i * 4 + 3] = w[(i - 4) * 4 + 3] ^ t3;
    }
}

static inline uint8_t xtime(uint8_t x) {
    return (uint8_t)((x << 1) ^ ((x & 0x80u) ? 0x1bu : 0x00u));
}

static void aes128_enc_block_sw(const aes128_ctx_t *ctx, const uint8_t in[16], uint8_t out[16]) {
    uint8_t s[16];
    for (int i = 0; i < 16; i++) s[i] = in[i] ^ ctx->rk[0][i];

    for (int round = 1; round <= 10; round++) {
        uint8_t t[16];
        /* SubBytes + ShiftRows */
        t[0]  = k_sbox[s[0]];  t[1]  = k_sbox[s[5]];  t[2]  = k_sbox[s[10]]; t[3]  = k_sbox[s[15]];
        t[4]  = k_sbox[s[4]];  t[5]  = k_sbox[s[9]];  t[6]  = k_sbox[s[14]]; t[7]  = k_sbox[s[3]];
        t[8]  = k_sbox[s[8]];  t[9]  = k_sbox[s[13]]; t[10] = k_sbox[s[2]];  t[11] = k_sbox[s[7]];
        t[12] = k_sbox[s[12]]; t[13] = k_sbox[s[1]];  t[14] = k_sbox[s[6]];  t[15] = k_sbox[s[11]];

        if (round < 10) {
            /* MixColumns + AddRoundKey */
            for (int c = 0; c < 4; c++) {
                uint8_t a0 = t[c * 4 + 0], a1 = t[c * 4 + 1], a2 = t[c * 4 + 2], a3 = t[c * 4 + 3];
                uint8_t xr = a0 ^ a1 ^ a2 ^ a3;
                s[c * 4 + 0] = a0 ^ xr ^ xtime(a0 ^ a1) ^ ctx->rk[round][c * 4 + 0];
                s[c * 4 + 1] = a1 ^ xr ^ xtime(a1 ^ a2) ^ ctx->rk[round][c * 4 + 1];
                s[c * 4 + 2] = a2 ^ xr ^ xtime(a2 ^ a3) ^ ctx->rk[round][c * 4 + 2];
                s[c * 4 + 3] = a3 ^ xr ^ xtime(a3 ^ a0) ^ ctx->rk[round][c * 4 + 3];
            }
        } else {
            for (int i = 0; i < 16; i++) out[i] = t[i] ^ ctx->rk[10][i];
        }
    }
}

static inline void make_iv_be(uint8_t iv[16], uint64_t upper_iv, uint64_t blk_idx) {
    uint64_t u_be = __builtin_bswap64(upper_iv);
    uint64_t b_be = __builtin_bswap64(blk_idx);
    memcpy(iv,     &u_be, 8);
    memcpy(iv + 8, &b_be, 8);
}

static void aes128_ctr_xor_sw(const aes128_ctx_t *ctx, uint64_t upper_iv,
                              uint64_t ctr_off, uint8_t *buf, size_t len) {
    uint64_t blk = ctr_off >> 4;
    size_t rem_in_blk = (size_t)(ctr_off & 15ULL);
    uint8_t iv[16], ks[16];

    if (rem_in_blk != 0) {
        make_iv_be(iv, upper_iv, blk++);
        aes128_enc_block_sw(ctx, iv, ks);
        size_t take = 16 - rem_in_blk;
        if (take > len) take = len;
        for (size_t i = 0; i < take; i++) buf[i] ^= ks[rem_in_blk + i];
        buf += take;
        len -= take;
    }

    while (len >= 16) {
        make_iv_be(iv, upper_iv, blk++);
        aes128_enc_block_sw(ctx, iv, ks);
        for (size_t i = 0; i < 16; i++) buf[i] ^= ks[i];
        buf += 16;
        len -= 16;
    }

    if (len > 0) {
        make_iv_be(iv, upper_iv, blk);
        aes128_enc_block_sw(ctx, iv, ks);
        for (size_t i = 0; i < len; i++) buf[i] ^= ks[i];
    }
}

#if defined(__aarch64__)
__attribute__((target("aes")))
static void aes128_ctr_xor_hw(const aes128_ctx_t *ctx, uint64_t upper_iv,
                              uint64_t ctr_off, uint8_t *buf, size_t len) {
    const uint8x16_t rk0  = vld1q_u8(ctx->rk[0]);
    const uint8x16_t rk1  = vld1q_u8(ctx->rk[1]);
    const uint8x16_t rk2  = vld1q_u8(ctx->rk[2]);
    const uint8x16_t rk3  = vld1q_u8(ctx->rk[3]);
    const uint8x16_t rk4  = vld1q_u8(ctx->rk[4]);
    const uint8x16_t rk5  = vld1q_u8(ctx->rk[5]);
    const uint8x16_t rk6  = vld1q_u8(ctx->rk[6]);
    const uint8x16_t rk7  = vld1q_u8(ctx->rk[7]);
    const uint8x16_t rk8  = vld1q_u8(ctx->rk[8]);
    const uint8x16_t rk9  = vld1q_u8(ctx->rk[9]);
    const uint8x16_t rk10 = vld1q_u8(ctx->rk[10]);

    const uint64x1_t u_lane = vcreate_u64(__builtin_bswap64(upper_iv));
    uint64_t blk = ctr_off >> 4;
    size_t rem_in_blk = (size_t)(ctr_off & 15ULL);

#define AES_ENC1(s) do { \
    s = vaesmcq_u8(vaeseq_u8(s, rk0)); \
    s = vaesmcq_u8(vaeseq_u8(s, rk1)); \
    s = vaesmcq_u8(vaeseq_u8(s, rk2)); \
    s = vaesmcq_u8(vaeseq_u8(s, rk3)); \
    s = vaesmcq_u8(vaeseq_u8(s, rk4)); \
    s = vaesmcq_u8(vaeseq_u8(s, rk5)); \
    s = vaesmcq_u8(vaeseq_u8(s, rk6)); \
    s = vaesmcq_u8(vaeseq_u8(s, rk7)); \
    s = vaesmcq_u8(vaeseq_u8(s, rk8)); \
    s = veorq_u8(vaeseq_u8(s, rk9), rk10); \
} while (0)

    if (rem_in_blk != 0) {
        uint8x16_t s = vreinterpretq_u8_u64(vcombine_u64(u_lane, vcreate_u64(__builtin_bswap64(blk++))));
        AES_ENC1(s);
        uint8_t ks[16];
        vst1q_u8(ks, s);
        size_t take = 16 - rem_in_blk;
        if (take > len) take = len;
        for (size_t i = 0; i < take; i++) buf[i] ^= ks[rem_in_blk + i];
        buf += take;
        len -= take;
    }

    while (len >= 64) {
        uint8x16_t s0 = vreinterpretq_u8_u64(vcombine_u64(u_lane, vcreate_u64(__builtin_bswap64(blk + 0))));
        uint8x16_t s1 = vreinterpretq_u8_u64(vcombine_u64(u_lane, vcreate_u64(__builtin_bswap64(blk + 1))));
        uint8x16_t s2 = vreinterpretq_u8_u64(vcombine_u64(u_lane, vcreate_u64(__builtin_bswap64(blk + 2))));
        uint8x16_t s3 = vreinterpretq_u8_u64(vcombine_u64(u_lane, vcreate_u64(__builtin_bswap64(blk + 3))));
        blk += 4;

#define AES_ROUND4(rk) do { \
    s0 = vaesmcq_u8(vaeseq_u8(s0, rk)); \
    s1 = vaesmcq_u8(vaeseq_u8(s1, rk)); \
    s2 = vaesmcq_u8(vaeseq_u8(s2, rk)); \
    s3 = vaesmcq_u8(vaeseq_u8(s3, rk)); \
} while (0)
        AES_ROUND4(rk0);
        AES_ROUND4(rk1);
        AES_ROUND4(rk2);
        AES_ROUND4(rk3);
        AES_ROUND4(rk4);
        AES_ROUND4(rk5);
        AES_ROUND4(rk6);
        AES_ROUND4(rk7);
        AES_ROUND4(rk8);
#undef AES_ROUND4
        s0 = veorq_u8(vaeseq_u8(s0, rk9), rk10);
        s1 = veorq_u8(vaeseq_u8(s1, rk9), rk10);
        s2 = veorq_u8(vaeseq_u8(s2, rk9), rk10);
        s3 = veorq_u8(vaeseq_u8(s3, rk9), rk10);

        vst1q_u8(buf +  0, veorq_u8(vld1q_u8(buf +  0), s0));
        vst1q_u8(buf + 16, veorq_u8(vld1q_u8(buf + 16), s1));
        vst1q_u8(buf + 32, veorq_u8(vld1q_u8(buf + 32), s2));
        vst1q_u8(buf + 48, veorq_u8(vld1q_u8(buf + 48), s3));
        buf += 64;
        len -= 64;
    }

    while (len >= 16) {
        uint8x16_t s = vreinterpretq_u8_u64(vcombine_u64(u_lane, vcreate_u64(__builtin_bswap64(blk++))));
        AES_ENC1(s);
        vst1q_u8(buf, veorq_u8(vld1q_u8(buf), s));
        buf += 16;
        len -= 16;
    }

    if (len > 0) {
        uint8x16_t s = vreinterpretq_u8_u64(vcombine_u64(u_lane, vcreate_u64(__builtin_bswap64(blk))));
        AES_ENC1(s);
        uint8_t ks[16];
        vst1q_u8(ks, s);
        for (size_t i = 0; i < len; i++) buf[i] ^= ks[i];
    }

#undef AES_ENC1
}
#endif

/* ============================================================================
 * Virtual RomFS state
 * ============================================================================ */

typedef struct {
    int            active;
    int            use_hw_aes;
    uint32_t       num_sources;
    uint32_t       num_keys;
    uint32_t       num_dirs;
    uint32_t       num_files;
    uint32_t       num_extents;
    uint32_t       strtab_len;
    int           *fds;
    aes128_ctx_t  *keys;
    vmap_dir_t    *dirs;
    vmap_file_t   *files;
    vmap_extent_t *extents;
    char          *strtab;
    uint64_t       total_bytes;
} vmap_state_t;

static pthread_rwlock_t g_vmap_lock = PTHREAD_RWLOCK_INITIALIZER;
static vmap_state_t     g_vmap;

static void vmap_free_locked(vmap_state_t *st) {
    if (st->fds) {
        for (uint32_t i = 0; i < st->num_sources; i++) {
            if (st->fds[i] >= 0) close(st->fds[i]);
        }
        free(st->fds);
    }
    free(st->keys);
    free(st->dirs);
    free(st->files);
    free(st->extents);
    free(st->strtab);
    memset(st, 0, sizeof(*st));
}

static int read_full_file(const char *path, uint8_t **out_buf, size_t *out_len) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -errno;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 0 || st.st_size > (off_t)(128 * 1024 * 1024)) {
        int err = errno ? -errno : -EINVAL;
        close(fd);
        return err;
    }
    size_t sz = (size_t)st.st_size;
    uint8_t *buf = (uint8_t *)malloc(sz > 0 ? sz : 1);
    if (!buf) {
        close(fd);
        return -ENOMEM;
    }
    size_t got = 0;
    while (got < sz) {
        ssize_t r = read(fd, buf + got, sz - got);
        if (r < 0) {
            if (errno == EINTR) continue;
            int err = -errno;
            free(buf);
            close(fd);
            return err;
        }
        if (r == 0) break;
        got += (size_t)r;
    }
    close(fd);
    if (got != sz) {
        free(buf);
        return -EIO;
    }
    *out_buf = buf;
    *out_len = sz;
    return 0;
}

static int detect_hw_aes(void) {
    const char *force_sw = getenv("DM_VMAP_FORCE_SW");
    if (force_sw && force_sw[0] == '1') return 0;
#if defined(__aarch64__)
    unsigned long hwcap = getauxval(AT_HWCAP);
    return (hwcap & HWCAP_AES) != 0;
#else
    return 0;
#endif
}

int dm_vmap_load(const char *vmap_path, const char *keys_path, const int *fds, int nfds) {
    if (!vmap_path || !keys_path || !fds || nfds <= 0) return -EINVAL;

    uint8_t *vbuf = NULL, *kbuf = NULL;
    size_t vlen = 0, klen = 0;
    int rc = read_full_file(vmap_path, &vbuf, &vlen);
    if (rc != 0) {
        VMAP_LOGE("open vmap %s failed: %d", vmap_path, rc);
        return rc;
    }
    rc = read_full_file(keys_path, &kbuf, &klen);
    if (rc != 0) {
        VMAP_LOGE("open keys %s failed: %d", keys_path, rc);
        free(vbuf);
        return rc;
    }

    if (vlen < sizeof(vmap_header_t) || klen < 16) {
        VMAP_LOGE("truncated vmap/keys (vlen=%zu klen=%zu)", vlen, klen);
        free(vbuf); free(kbuf);
        return -EINVAL;
    }

    vmap_header_t hdr;
    memcpy(&hdr, vbuf, sizeof(hdr));
    if (hdr.magic != VMAP_MAGIC || hdr.version != VMAP_VERSION ||
        hdr.num_sources == 0 || hdr.num_sources > 64 || (int)hdr.num_sources > nfds ||
        hdr.num_dirs == 0 || hdr.num_keys > 4096 || hdr.strtab_len == 0) {
        VMAP_LOGE("invalid vmap header: magic=%#x ver=%u src=%u nfds=%d dirs=%u keys=%u",
                  hdr.magic, hdr.version, hdr.num_sources, nfds, hdr.num_dirs, hdr.num_keys);
        free(vbuf); free(kbuf);
        return -EINVAL;
    }

    uint32_t kmagic = 0, kver = 0, kcnt = 0;
    memcpy(&kmagic, kbuf + 0, 4);
    memcpy(&kver,   kbuf + 4, 4);
    memcpy(&kcnt,   kbuf + 8, 4);
    if (kmagic != VMKY_MAGIC || kver != VMAP_VERSION || kcnt != hdr.num_keys ||
        klen < 16 + (size_t)kcnt * 16) {
        VMAP_LOGE("invalid vmap.keys: magic=%#x ver=%u kcnt=%u expected=%u klen=%zu",
                  kmagic, kver, kcnt, hdr.num_keys, klen);
        free(vbuf); free(kbuf);
        return -EINVAL;
    }

    /* Check exact section bounds without integer overflow */
    size_t dirs_bytes    = (size_t)hdr.num_dirs    * sizeof(vmap_dir_t);
    size_t files_bytes   = (size_t)hdr.num_files   * sizeof(vmap_file_t);
    size_t extents_bytes = (size_t)hdr.num_extents * sizeof(vmap_extent_t);
    size_t strtab_bytes  = (size_t)hdr.strtab_len;
    size_t total_need    = sizeof(vmap_header_t) + dirs_bytes + files_bytes + extents_bytes + strtab_bytes;
    if (vlen < total_need) {
        VMAP_LOGE("vmap size mismatch: got=%zu need=%zu", vlen, total_need);
        free(vbuf); free(kbuf);
        return -EINVAL;
    }

    vmap_state_t ns;
    memset(&ns, 0, sizeof(ns));
    ns.num_sources = hdr.num_sources;
    ns.num_keys    = hdr.num_keys;
    ns.num_dirs    = hdr.num_dirs;
    ns.num_files   = hdr.num_files;
    ns.num_extents = hdr.num_extents;
    ns.strtab_len  = hdr.strtab_len;
    ns.use_hw_aes  = detect_hw_aes();

    ns.fds     = (int *)malloc(ns.num_sources * sizeof(int));
    ns.keys    = ns.num_keys    ? (aes128_ctx_t  *)malloc(ns.num_keys * sizeof(aes128_ctx_t)) : NULL;
    ns.dirs    = (vmap_dir_t    *)malloc(dirs_bytes);
    ns.files   = ns.num_files   ? (vmap_file_t   *)malloc(files_bytes)   : NULL;
    ns.extents = ns.num_extents ? (vmap_extent_t *)malloc(extents_bytes) : NULL;
    ns.strtab  = (char          *)malloc(strtab_bytes);
    if (!ns.fds || (ns.num_keys && !ns.keys) || !ns.dirs ||
        (ns.num_files && !ns.files) || (ns.num_extents && !ns.extents) || !ns.strtab) {
        for (uint32_t i = 0; ns.fds && i < ns.num_sources; i++) ns.fds[i] = -1;
        vmap_free_locked(&ns);
        free(vbuf); free(kbuf);
        return -ENOMEM;
    }
    for (uint32_t i = 0; i < ns.num_sources; i++) ns.fds[i] = -1;

    size_t pos = sizeof(vmap_header_t);
    memcpy(ns.dirs, vbuf + pos, dirs_bytes);          pos += dirs_bytes;
    if (files_bytes)   { memcpy(ns.files,   vbuf + pos, files_bytes);   pos += files_bytes; }
    if (extents_bytes) { memcpy(ns.extents, vbuf + pos, extents_bytes); pos += extents_bytes; }
    memcpy(ns.strtab, vbuf + pos, strtab_bytes);

    /* Ensure strtab is NUL-terminated */
    if (ns.strtab[strtab_bytes - 1] != '\0') {
        VMAP_LOGE("strtab missing NUL terminator");
        vmap_free_locked(&ns);
        free(vbuf); free(kbuf);
        return -EINVAL;
    }

    /* Validate all offsets and indices */
    for (uint32_t i = 0; i < ns.num_dirs; i++) {
        if (ns.dirs[i].path_off >= ns.strtab_len || ns.dirs[i].name_off >= ns.strtab_len) {
            VMAP_LOGE("dir %u bad str offset", i);
            vmap_free_locked(&ns); free(vbuf); free(kbuf);
            return -EINVAL;
        }
    }
    uint64_t total_b = 0;
    for (uint32_t i = 0; i < ns.num_files; i++) {
        if (ns.files[i].path_off >= ns.strtab_len || ns.files[i].name_off >= ns.strtab_len ||
            (uint64_t)ns.files[i].first_extent + ns.files[i].num_extents > ns.num_extents) {
            VMAP_LOGE("file %u bad offsets/extents", i);
            vmap_free_locked(&ns); free(vbuf); free(kbuf);
            return -EINVAL;
        }
        // dm_vmap_read's binary search and walk need each file's extents sorted, apart and inside the file: an overlap made ext_avail wrap (2026-12-05 audit)
        uint64_t end = 0;
        for (uint32_t x = 0; x < ns.files[i].num_extents; x++) {
            const vmap_extent_t *e = &ns.extents[ns.files[i].first_extent + x];
            if (e->virtual_off < end || e->length > ns.files[i].size || e->virtual_off > ns.files[i].size - e->length) {
                VMAP_LOGE("file %u extent %u out of order or outside the file", i, x);
                vmap_free_locked(&ns); free(vbuf); free(kbuf);
                return -EINVAL;
            }
            end = e->virtual_off + e->length;
        }
        total_b += ns.files[i].size;
    }
    for (uint32_t i = 0; i < ns.num_extents; i++) {
        uint32_t ki = ns.extents[i].key_idx;
        if (ns.extents[i].src_idx >= ns.num_sources ||
            (ki >= ns.num_keys && ki != VMAP_KEY_PLAIN && ki != VMAP_KEY_ZERO)) {
            VMAP_LOGE("extent %u bad src=%u key=%u", i, ns.extents[i].src_idx, ki);
            vmap_free_locked(&ns); free(vbuf); free(kbuf);
            return -EINVAL;
        }
    }
    ns.total_bytes = total_b;

    /* Pre-expand AES-128 round keys */
    for (uint32_t i = 0; i < ns.num_keys; i++) {
        aes128_expand_key(&ns.keys[i], kbuf + 16 + (size_t)i * 16);
    }

    /* Duplicate source file descriptors so C owns them independently */
    for (uint32_t i = 0; i < ns.num_sources; i++) {
        if (fds[i] < 0) {
            VMAP_LOGE("source fd %u is negative", i);
            vmap_free_locked(&ns); free(vbuf); free(kbuf);
            return -EBADF;
        }
        int dfd = fcntl(fds[i], F_DUPFD_CLOEXEC, 3);
        if (dfd < 0) dfd = dup(fds[i]);
        if (dfd < 0) {
            int err = -errno;
            VMAP_LOGE("dup fd[%u]=%d failed: %d", i, fds[i], err);
            vmap_free_locked(&ns); free(vbuf); free(kbuf);
            return err;
        }
        ns.fds[i] = dfd;
    }

    free(vbuf);
    free(kbuf);
    ns.active = 1;

    pthread_rwlock_wrlock(&g_vmap_lock);
    vmap_free_locked(&g_vmap);
    g_vmap = ns;
    pthread_rwlock_unlock(&g_vmap_lock);

    VMAP_LOGI("mounted vmap: %u files, %u dirs, %u extents, %u keys, %u sources, %.2f GB (hw_aes=%d)",
              ns.num_files, ns.num_dirs, ns.num_extents, ns.num_keys, ns.num_sources,
              (double)ns.total_bytes / (1024.0 * 1024.0 * 1024.0), ns.use_hw_aes);
    return 0;
}

void dm_vmap_close(void) {
    pthread_rwlock_wrlock(&g_vmap_lock);
    vmap_free_locked(&g_vmap);
    pthread_rwlock_unlock(&g_vmap_lock);
}

int dm_vmap_active(void) {
    pthread_rwlock_rdlock(&g_vmap_lock);
    int a = g_vmap.active;
    pthread_rwlock_unlock(&g_vmap_lock);
    return a;
}

int dm_vmap_hw_aes(void) {
    pthread_rwlock_rdlock(&g_vmap_lock);
    int h = g_vmap.active ? g_vmap.use_hw_aes : 0;
    pthread_rwlock_unlock(&g_vmap_lock);
    return h;
}

static size_t normalize_rel_path(const char *in, char *out, size_t out_sz) {
    if (!in || out_sz == 0) return 0;
    size_t w = 0;
    const char *p = in;
    while (*p == '/' || *p == '\\') p++;
    while (*p && w + 1 < out_sz) {
        char c = (*p == '\\') ? '/' : *p;
        if (c == '/' && w > 0 && out[w - 1] == '/') {
            p++;
            continue;
        }
        out[w++] = c;
        p++;
    }
    while (w > 0 && out[w - 1] == '/') w--;
    out[w] = '\0';
    return w;
}

int dm_vmap_lookup_file(const char *rel_path) {
    if (!rel_path) return -1;
    char norm[512];
    normalize_rel_path(rel_path, norm, sizeof(norm));

    pthread_rwlock_rdlock(&g_vmap_lock);
    if (!g_vmap.active || g_vmap.num_files == 0) {
        pthread_rwlock_unlock(&g_vmap_lock);
        return -1;
    }
    uint32_t lo = 0, hi = g_vmap.num_files;
    int found = -1;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        const char *mp = g_vmap.strtab + g_vmap.files[mid].path_off;
        int cmp = strcmp(norm, mp);
        if (cmp == 0) {
            found = (int)mid;
            break;
        }
        if (cmp < 0) hi = mid;
        else lo = mid + 1;
    }
    pthread_rwlock_unlock(&g_vmap_lock);
    return found;
}

int dm_vmap_lookup_dir(const char *rel_path) {
    char norm[512];
    normalize_rel_path(rel_path ? rel_path : "", norm, sizeof(norm));

    pthread_rwlock_rdlock(&g_vmap_lock);
    if (!g_vmap.active || g_vmap.num_dirs == 0) {
        pthread_rwlock_unlock(&g_vmap_lock);
        return -1;
    }
    uint32_t lo = 0, hi = g_vmap.num_dirs;
    int found = -1;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        const char *mp = g_vmap.strtab + g_vmap.dirs[mid].path_off;
        int cmp = strcmp(norm, mp);
        if (cmp == 0) {
            found = (int)mid;
            break;
        }
        if (cmp < 0) hi = mid;
        else lo = mid + 1;
    }
    pthread_rwlock_unlock(&g_vmap_lock);
    return found;
}

int64_t dm_vmap_file_size(int file_idx) {
    pthread_rwlock_rdlock(&g_vmap_lock);
    int64_t sz = (g_vmap.active && file_idx >= 0 && (uint32_t)file_idx < g_vmap.num_files)
                 ? (int64_t)g_vmap.files[file_idx].size : -1;
    pthread_rwlock_unlock(&g_vmap_lock);
    return sz;
}

static int pread_exact(int fd, uint8_t *dst, size_t len, uint64_t off) {
    size_t got = 0;
    while (got < len) {
        ssize_t r = pread(fd, dst + got, len - got, (off_t)(off + got));
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) return -1;
        got += (size_t)r;
    }
    return 0;
}

int64_t dm_vmap_read(int file_idx, uint64_t offset, void *buf, size_t len) {
    if (!buf && len > 0) return -1;
    if (len == 0) return 0;

    pthread_rwlock_rdlock(&g_vmap_lock);
    if (!g_vmap.active || file_idx < 0 || (uint32_t)file_idx >= g_vmap.num_files) {
        pthread_rwlock_unlock(&g_vmap_lock);
        return -1;
    }

    const vmap_file_t *f = &g_vmap.files[file_idx];
    if (offset >= f->size) {
        pthread_rwlock_unlock(&g_vmap_lock);
        return 0;
    }

    uint64_t avail_file = f->size - offset;
    size_t want = ((uint64_t)len > avail_file) ? (size_t)avail_file : len;
    uint8_t *out = (uint8_t *)buf;

    const vmap_extent_t *exts = g_vmap.extents + f->first_extent;
    uint32_t nexts = f->num_extents;

    /* Binary search first extent whose end > offset */
    uint32_t lo = 0, hi = nexts;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        if (exts[mid].virtual_off + exts[mid].length <= offset) lo = mid + 1;
        else hi = mid;
    }
    uint32_t ei = lo;
    uint64_t cur = offset;
    size_t done = 0;

    while (done < want) {
        size_t rem = want - done;
        if (ei >= nexts) {
            /* Beyond last extent -> zero-fill remaining logical bytes */
            memset(out + done, 0, rem);
            done += rem;
            break;
        }

        const vmap_extent_t *e = &exts[ei];
        if (cur < e->virtual_off) {
            /* Gap before next extent -> zero-fill */
            uint64_t gap = e->virtual_off - cur;
            size_t take = ((uint64_t)rem < gap) ? rem : (size_t)gap;
            memset(out + done, 0, take);
            cur += take;
            done += take;
            continue;
        }

        uint64_t delta = cur - e->virtual_off;
        uint64_t ext_avail = e->length - delta;
        size_t take = ((uint64_t)rem < ext_avail) ? rem : (size_t)ext_avail;

        if (e->key_idx == VMAP_KEY_ZERO) {
            memset(out + done, 0, take);
        } else {
            int fd = g_vmap.fds[e->src_idx];
            if (pread_exact(fd, out + done, take, e->src_file_off + delta) != 0) {
                pthread_rwlock_unlock(&g_vmap_lock);
                return -1;
            }
            if (e->key_idx != VMAP_KEY_PLAIN) {
                const aes128_ctx_t *kctx = &g_vmap.keys[e->key_idx];
                uint64_t ctr_off = e->ctr_base + delta;
#if defined(__aarch64__)
                if (g_vmap.use_hw_aes) {
                    aes128_ctr_xor_hw(kctx, e->upper_iv, ctr_off, out + done, take);
                } else {
                    aes128_ctr_xor_sw(kctx, e->upper_iv, ctr_off, out + done, take);
                }
#else
                aes128_ctr_xor_sw(kctx, e->upper_iv, ctr_off, out + done, take);
#endif
            }
        }

        cur += take;
        done += take;
        if (cur >= e->virtual_off + e->length) ei++;
    }

    pthread_rwlock_unlock(&g_vmap_lock);
    return (int64_t)done;
}

int dm_vmap_list_dir(int dir_idx, vmap_dirent_t *out, int max_out) {
    pthread_rwlock_rdlock(&g_vmap_lock);
    if (!g_vmap.active || dir_idx < 0 || (uint32_t)dir_idx >= g_vmap.num_dirs) {
        pthread_rwlock_unlock(&g_vmap_lock);
        return -1;
    }

    int count = 0;
    for (uint32_t i = 0; i < g_vmap.num_dirs; i++) {
        if (g_vmap.dirs[i].parent_idx == dir_idx) {
            if (out && count < max_out) {
                out[count].name   = g_vmap.strtab + g_vmap.dirs[i].name_off;
                out[count].size   = 0;
                out[count].is_dir = 1;
            }
            count++;
        }
    }
    for (uint32_t i = 0; i < g_vmap.num_files; i++) {
        if (g_vmap.files[i].parent_idx == dir_idx) {
            if (out && count < max_out) {
                out[count].name   = g_vmap.strtab + g_vmap.files[i].name_off;
                out[count].size   = g_vmap.files[i].size;
                out[count].is_dir = 0;
            }
            count++;
        }
    }

    pthread_rwlock_unlock(&g_vmap_lock);
    return count;
}

uint32_t dm_vmap_file_count(void) {
    pthread_rwlock_rdlock(&g_vmap_lock);
    uint32_t n = g_vmap.active ? g_vmap.num_files : 0;
    pthread_rwlock_unlock(&g_vmap_lock);
    return n;
}

const char *dm_vmap_file_path(int file_idx) {
    pthread_rwlock_rdlock(&g_vmap_lock);
    const char *p = (g_vmap.active && file_idx >= 0 && (uint32_t)file_idx < g_vmap.num_files)
                    ? (g_vmap.strtab + g_vmap.files[file_idx].path_off) : NULL;
    pthread_rwlock_unlock(&g_vmap_lock);
    return p;
}

uint64_t dm_vmap_total_bytes(void) {
    pthread_rwlock_rdlock(&g_vmap_lock);
    uint64_t b = g_vmap.active ? g_vmap.total_bytes : 0;
    pthread_rwlock_unlock(&g_vmap_lock);
    return b;
}
