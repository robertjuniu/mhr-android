/* libnxconv_native.so: small C helpers (LZ4 block decompress + Zstd decompress + CRC32)
 * shared by the on-device converter (.NET 10 P/Invoke and embedded Python ctypes). */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <zlib.h>
#include "zstd.h"

#if defined(__aarch64__)
#include <arm_neon.h>
#include <sys/auxv.h>
#ifndef HWCAP_AES
#define HWCAP_AES (1UL << 3)
#endif
#endif

#define EXPORT __attribute__((visibility("default")))

/* Safe LZ4 raw block decompressor (matches lz4.block.decompress(src, uncompressed_size=dst_cap)).
 * Returns bytes written on success, or negative error code on corrupt/truncated input. */
EXPORT int nx_lz4_decompress_block(const uint8_t *src, int src_len, uint8_t *dst, int dst_cap) {
    if (!src || !dst || src_len < 0 || dst_cap < 0) return -1;
    const uint8_t *ip = src;
    const uint8_t *const iend = src + src_len;
    uint8_t *op = dst;
    uint8_t *const oend = dst + dst_cap;

    while (ip < iend) {
        unsigned token = *ip++;
        size_t lit_len = token >> 4;
        if (lit_len == 15) {
            unsigned s;
            do {
                if (ip >= iend) return -2;
                s = *ip++;
                lit_len += s;
            } while (s == 255);
        }
        if ((size_t)(iend - ip) < lit_len || (size_t)(oend - op) < lit_len) return -3;
        if (lit_len) {
            memcpy(op, ip, lit_len);
            ip += lit_len;
            op += lit_len;
        }
        if (ip >= iend) break;

        if ((size_t)(iend - ip) < 2) return -4;
        unsigned offset = (unsigned)ip[0] | ((unsigned)ip[1] << 8);
        ip += 2;
        if (offset == 0 || offset > (size_t)(op - dst)) return -5;

        size_t match_len = (token & 0x0F) + 4;
        if ((token & 0x0F) == 15) {
            unsigned s;
            do {
                if (ip >= iend) return -6;
                s = *ip++;
                match_len += s;
            } while (s == 255);
        }
        if ((size_t)(oend - op) < match_len) return -7;
        const uint8_t *match = op - offset;
        if (offset >= match_len) {
            memcpy(op, match, match_len);
            op += match_len;
        } else {
            for (size_t i = 0; i < match_len; i++) op[i] = match[i];
            op += match_len;
        }
    }
    return (int)(op - dst);
}

EXPORT int64_t nx_zstd_decompress(const uint8_t *src, size_t src_len, uint8_t *dst, size_t dst_cap) {
    size_t r = ZSTD_decompress(dst, dst_cap, src, src_len);
    if (ZSTD_isError(r)) return -1;
    return (int64_t)r;
}

/* Decompress only the first `head_len` bytes of a zstd frame (used to check "SDF\0" magic in KPKA). */
EXPORT int nx_zstd_decompress_head(const uint8_t *src, size_t src_len, uint8_t *dst, size_t head_len) {
    ZSTD_DCtx *dctx = ZSTD_createDCtx();
    if (!dctx) return -1;
    ZSTD_inBuffer in = { src, src_len, 0 };
    ZSTD_outBuffer out = { dst, head_len, 0 };
    while (out.pos < head_len && in.pos < in.size) {
        size_t r = ZSTD_decompressStream(dctx, &out, &in);
        if (ZSTD_isError(r)) { ZSTD_freeDCtx(dctx); return -2; }
        if (r == 0) break;
    }
    ZSTD_freeDCtx(dctx);
    return (int)out.pos;
}

EXPORT uint32_t nx_crc32(const uint8_t *data, size_t len) {
    return (uint32_t)crc32(0u, data, (uInt)len);
}

/* FIPS 180-4 SHA-256 (avoids OpenSSL/BoringSSL mismatch in linux-bionic-arm64 .NET crypto). */
static const uint32_t K256[64] = {
    0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
    0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
    0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
    0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
    0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
    0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
    0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
    0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u
};

static inline uint32_t ror32(uint32_t v, unsigned n) { return (v >> n) | (v << (32u - n)); }

static void sha256_block(uint32_t st[8], const uint8_t blk[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)blk[i*4] << 24) | ((uint32_t)blk[i*4+1] << 16) | ((uint32_t)blk[i*4+2] << 8) | blk[i*4+3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ror32(w[i-15], 7) ^ ror32(w[i-15], 18) ^ (w[i-15] >> 3);
        uint32_t s1 = ror32(w[i-2], 17) ^ ror32(w[i-2], 19) ^ (w[i-2] >> 10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    uint32_t a=st[0], b=st[1], c=st[2], d=st[3], e=st[4], f=st[5], g=st[6], h=st[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = ror32(e, 6) ^ ror32(e, 11) ^ ror32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + K256[i] + w[i];
        uint32_t S0 = ror32(a, 2) ^ ror32(a, 13) ^ ror32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    st[0]+=a; st[1]+=b; st[2]+=c; st[3]+=d; st[4]+=e; st[5]+=f; st[6]+=g; st[7]+=h;
}

EXPORT void nx_sha256(const uint8_t *data, size_t len, uint8_t out[32]) {
    uint32_t st[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
    };
    size_t pos = 0;
    while (pos + 64 <= len) { sha256_block(st, data + pos); pos += 64; }
    uint8_t tail[128];
    memset(tail, 0, sizeof(tail));
    size_t rem = len - pos;
    if (rem) memcpy(tail, data + pos, rem);
    tail[rem] = 0x80;
    size_t pad_len = (rem < 56) ? 64 : 128;
    uint64_t bits = (uint64_t)len * 8u;
    for (int i = 0; i < 8; i++) tail[pad_len - 1 - i] = (uint8_t)(bits >> (i * 8));
    sha256_block(st, tail);
    if (pad_len == 128) sha256_block(st, tail + 64);
    for (int i = 0; i < 8; i++) {
        out[i*4+0] = (uint8_t)(st[i] >> 24);
        out[i*4+1] = (uint8_t)(st[i] >> 16);
        out[i*4+2] = (uint8_t)(st[i] >> 8);
        out[i*4+3] = (uint8_t)(st[i]);
    }
}

/* AES-128-CTR (ARMv8 Crypto via runtime HWCAP_AES + portable C fallback).
 * Avoids .NET OpenSSL/BoringSSL mismatch and runs at > 1 GB/s on ARM64 devices. */
static const uint8_t k_aes_sbox[256] = {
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
static const uint8_t k_aes_rcon[11] = {0,1,2,4,8,16,32,64,128,0x1b,0x36};

static void nx_aes_expand(uint8_t rk[11][16], const uint8_t key[16]) {
    uint8_t *w = &rk[0][0];
    memcpy(w, key, 16);
    for (int i = 4; i < 44; i++) {
        uint8_t t0 = w[(i-1)*4+0], t1 = w[(i-1)*4+1], t2 = w[(i-1)*4+2], t3 = w[(i-1)*4+3];
        if ((i & 3) == 0) {
            uint8_t tmp = t0;
            t0 = k_aes_sbox[t1] ^ k_aes_rcon[i >> 2];
            t1 = k_aes_sbox[t2]; t2 = k_aes_sbox[t3]; t3 = k_aes_sbox[tmp];
        }
        w[i*4+0] = w[(i-4)*4+0] ^ t0; w[i*4+1] = w[(i-4)*4+1] ^ t1;
        w[i*4+2] = w[(i-4)*4+2] ^ t2; w[i*4+3] = w[(i-4)*4+3] ^ t3;
    }
}

static inline uint8_t nx_xtime(uint8_t x) { return (uint8_t)((x << 1) ^ ((x & 0x80u) ? 0x1bu : 0u)); }

static void nx_aes_enc_sw(const uint8_t rk[11][16], const uint8_t in[16], uint8_t out[16]) {
    uint8_t s[16];
    for (int i = 0; i < 16; i++) s[i] = in[i] ^ rk[0][i];
    for (int r = 1; r <= 10; r++) {
        uint8_t t[16];
        t[0]=k_aes_sbox[s[0]]; t[1]=k_aes_sbox[s[5]]; t[2]=k_aes_sbox[s[10]]; t[3]=k_aes_sbox[s[15]];
        t[4]=k_aes_sbox[s[4]]; t[5]=k_aes_sbox[s[9]]; t[6]=k_aes_sbox[s[14]]; t[7]=k_aes_sbox[s[3]];
        t[8]=k_aes_sbox[s[8]]; t[9]=k_aes_sbox[s[13]]; t[10]=k_aes_sbox[s[2]]; t[11]=k_aes_sbox[s[7]];
        t[12]=k_aes_sbox[s[12]]; t[13]=k_aes_sbox[s[1]]; t[14]=k_aes_sbox[s[6]]; t[15]=k_aes_sbox[s[11]];
        if (r < 10) {
            for (int c = 0; c < 4; c++) {
                uint8_t a0=t[c*4], a1=t[c*4+1], a2=t[c*4+2], a3=t[c*4+3], xr=a0^a1^a2^a3;
                s[c*4+0]=a0^xr^nx_xtime(a0^a1)^rk[r][c*4+0]; s[c*4+1]=a1^xr^nx_xtime(a1^a2)^rk[r][c*4+1];
                s[c*4+2]=a2^xr^nx_xtime(a2^a3)^rk[r][c*4+2]; s[c*4+3]=a3^xr^nx_xtime(a3^a0)^rk[r][c*4+3];
            }
        } else {
            for (int i = 0; i < 16; i++) out[i] = t[i] ^ rk[10][i];
        }
    }
}

#if defined(__aarch64__)
__attribute__((target("aes")))
static void nx_aes_ctr_hw(const uint8_t rk[11][16], uint64_t upper_iv, uint64_t ctr_off, uint8_t *buf, size_t len) {
    const uint8x16_t k0=vld1q_u8(rk[0]), k1=vld1q_u8(rk[1]), k2=vld1q_u8(rk[2]), k3=vld1q_u8(rk[3]);
    const uint8x16_t k4=vld1q_u8(rk[4]), k5=vld1q_u8(rk[5]), k6=vld1q_u8(rk[6]), k7=vld1q_u8(rk[7]);
    const uint8x16_t k8=vld1q_u8(rk[8]), k9=vld1q_u8(rk[9]), k10=vld1q_u8(rk[10]);
    const uint64x1_t ul = vcreate_u64(__builtin_bswap64(upper_iv));
    uint64_t blk = ctr_off >> 4;
    size_t rem = (size_t)(ctr_off & 15ULL);
#define NX_ENC1(s) do { \
    s=vaesmcq_u8(vaeseq_u8(s,k0)); s=vaesmcq_u8(vaeseq_u8(s,k1)); s=vaesmcq_u8(vaeseq_u8(s,k2)); \
    s=vaesmcq_u8(vaeseq_u8(s,k3)); s=vaesmcq_u8(vaeseq_u8(s,k4)); s=vaesmcq_u8(vaeseq_u8(s,k5)); \
    s=vaesmcq_u8(vaeseq_u8(s,k6)); s=vaesmcq_u8(vaeseq_u8(s,k7)); s=vaesmcq_u8(vaeseq_u8(s,k8)); \
    s=veorq_u8(vaeseq_u8(s,k9),k10); } while(0)
    if (rem) {
        uint8x16_t s = vreinterpretq_u8_u64(vcombine_u64(ul, vcreate_u64(__builtin_bswap64(blk++))));
        NX_ENC1(s);
        uint8_t ks[16]; vst1q_u8(ks, s);
        size_t take = 16 - rem; if (take > len) take = len;
        for (size_t i = 0; i < take; i++) buf[i] ^= ks[rem + i];
        buf += take; len -= take;
    }
    while (len >= 64) {
        uint8x16_t s0 = vreinterpretq_u8_u64(vcombine_u64(ul, vcreate_u64(__builtin_bswap64(blk+0))));
        uint8x16_t s1 = vreinterpretq_u8_u64(vcombine_u64(ul, vcreate_u64(__builtin_bswap64(blk+1))));
        uint8x16_t s2 = vreinterpretq_u8_u64(vcombine_u64(ul, vcreate_u64(__builtin_bswap64(blk+2))));
        uint8x16_t s3 = vreinterpretq_u8_u64(vcombine_u64(ul, vcreate_u64(__builtin_bswap64(blk+3))));
        blk += 4;
#define NX_R4(k) do { s0=vaesmcq_u8(vaeseq_u8(s0,k)); s1=vaesmcq_u8(vaeseq_u8(s1,k)); s2=vaesmcq_u8(vaeseq_u8(s2,k)); s3=vaesmcq_u8(vaeseq_u8(s3,k)); } while(0)
        NX_R4(k0); NX_R4(k1); NX_R4(k2); NX_R4(k3); NX_R4(k4); NX_R4(k5); NX_R4(k6); NX_R4(k7); NX_R4(k8);
#undef NX_R4
        s0=veorq_u8(vaeseq_u8(s0,k9),k10); s1=veorq_u8(vaeseq_u8(s1,k9),k10);
        s2=veorq_u8(vaeseq_u8(s2,k9),k10); s3=veorq_u8(vaeseq_u8(s3,k9),k10);
        vst1q_u8(buf+0,  veorq_u8(vld1q_u8(buf+0),  s0));
        vst1q_u8(buf+16, veorq_u8(vld1q_u8(buf+16), s1));
        vst1q_u8(buf+32, veorq_u8(vld1q_u8(buf+32), s2));
        vst1q_u8(buf+48, veorq_u8(vld1q_u8(buf+48), s3));
        buf += 64; len -= 64;
    }
    while (len >= 16) {
        uint8x16_t s = vreinterpretq_u8_u64(vcombine_u64(ul, vcreate_u64(__builtin_bswap64(blk++))));
        NX_ENC1(s);
        vst1q_u8(buf, veorq_u8(vld1q_u8(buf), s));
        buf += 16; len -= 16;
    }
    if (len > 0) {
        uint8x16_t s = vreinterpretq_u8_u64(vcombine_u64(ul, vcreate_u64(__builtin_bswap64(blk))));
        NX_ENC1(s);
        uint8_t ks[16]; vst1q_u8(ks, s);
        for (size_t i = 0; i < len; i++) buf[i] ^= ks[i];
    }
#undef NX_ENC1
}
#endif

EXPORT void nx_aes128_ctr_xor(const uint8_t key16[16], uint64_t upper_iv, uint64_t ctr_off, uint8_t *buf, size_t len) {
    if (!key16 || !buf || len == 0) return;
    uint8_t rk[11][16];
    nx_aes_expand(rk, key16);
#if defined(__aarch64__)
    static int hw = -1;
    if (hw < 0) hw = (getauxval(AT_HWCAP) & HWCAP_AES) != 0;
    if (hw) { nx_aes_ctr_hw(rk, upper_iv, ctr_off, buf, len); return; }
#endif
    uint64_t blk = ctr_off >> 4;
    size_t rem = (size_t)(ctr_off & 15ULL);
    uint64_t ube = __builtin_bswap64(upper_iv);
    uint8_t iv[16], ks[16];
    while (len > 0) {
        uint64_t bbe = __builtin_bswap64(blk++);
        memcpy(iv, &ube, 8); memcpy(iv + 8, &bbe, 8);
        nx_aes_enc_sw(rk, iv, ks);
        size_t take = 16 - rem; if (take > len) take = len;
        for (size_t i = 0; i < take; i++) buf[i] ^= ks[rem + i];
        buf += take; len -= take; rem = 0;
    }
}
