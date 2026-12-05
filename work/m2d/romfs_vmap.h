#ifndef DM_ROMFS_VMAP_H
#define DM_ROMFS_VMAP_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VMAP_MAGIC     0x50414D56u /* "VMAP" */
#define VMAP_VERSION   1u
#define VMKY_MAGIC     0x594B4D56u /* "VMKY" */

#define VMAP_KEY_PLAIN 0xFFFFu
#define VMAP_KEY_ZERO  0xFFFEu

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t num_sources;
    uint32_t num_keys;
    uint32_t num_dirs;
    uint32_t num_files;
    uint32_t num_extents;
    uint32_t strtab_len;
} vmap_header_t;

typedef struct {
    uint32_t path_off;
    uint32_t name_off;
    int32_t  parent_idx;
    uint32_t pad;
} vmap_dir_t;

typedef struct {
    uint32_t path_off;
    uint32_t name_off;
    int32_t  parent_idx;
    uint32_t first_extent;
    uint32_t num_extents;
    uint32_t pad;
    uint64_t size;
} vmap_file_t;

typedef struct {
    uint64_t virtual_off;
    uint64_t length;
    uint64_t src_file_off;
    uint64_t ctr_base;
    uint64_t upper_iv;
    uint32_t src_idx;
    uint32_t key_idx;
} vmap_extent_t;

typedef struct {
    const char *name;
    uint64_t    size;
    int         is_dir; /* 1 = directory, 0 = file */
} vmap_dirent_t;

/* Mount a virtual RomFS from romfs.vmap, vmap.keys, and dup'd source fds.
 * Returns 0 on success, negative errno/error code on failure. */
int dm_vmap_load(const char *vmap_path, const char *keys_path, const int *fds, int nfds);

/* Unmount and release all memory and duplicated fds. */
void dm_vmap_close(void);

/* Non-zero if a virtual RomFS is currently mounted. */
int dm_vmap_active(void);

/* Non-zero if ARMv8 hardware AES is active (for diagnostics/tests). */
int dm_vmap_hw_aes(void);

/* Lookup file by relative path (with or without leading '/'). Returns file index >= 0 or -1. */
int dm_vmap_lookup_file(const char *rel_path);

/* Lookup directory by relative path ("" or "/" for root). Returns dir index >= 0 or -1. */
int dm_vmap_lookup_dir(const char *rel_path);

/* File size in bytes, or -1 if invalid. */
int64_t dm_vmap_file_size(int file_idx);

/* Thread-safe pread + AES-128-CTR decryption.
 * Returns bytes read (>= 0), 0 at/past EOF, or -1 on I/O error. */
int64_t dm_vmap_read(int file_idx, uint64_t offset, void *buf, size_t len);

/* List direct children (dirs + files) of dir_idx.
 * Writes up to max_out entries into out (if non-NULL).
 * Returns total number of direct children in dir_idx, or -1 if invalid. */
int dm_vmap_list_dir(int dir_idx, vmap_dirent_t *out, int max_out);

/* Count total files in mounted vmap and total logical bytes. */
uint32_t dm_vmap_file_count(void);
const char *dm_vmap_file_path(int file_idx);
uint64_t dm_vmap_total_bytes(void);

#ifdef __cplusplus
}
#endif

#endif /* DM_ROMFS_VMAP_H */
