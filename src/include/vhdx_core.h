/* vhdx_core.h - storage-agnostic, read-only VHDX / VHD reader.
 *
 * The parser only needs random-access reads from a backend; it has no
 * dependency on UEFI, so the same code runs inside the EFI binary (pool
 * allocations) and in the host unit tests (malloc).
 */
#ifndef VHDX_CORE_H
#define VHDX_CORE_H

#ifdef VHDX_HOST_TEST

#include <stdint.h>
#include <stddef.h>

typedef uint8_t  UINT8;
typedef uint16_t UINT16;
typedef uint32_t UINT32;
typedef uint64_t UINT64;
typedef size_t   UINTN;
typedef uint16_t CHAR16;

void *vhdx_host_alloc(UINTN size);
void  vhdx_host_free(void *ptr);
#define VHDX_ALLOC(n) vhdx_host_alloc(n)
#define VHDX_FREE(p)  vhdx_host_free(p)

#else

#include <efi.h>
#include "efi_helpers.h"
#define VHDX_ALLOC(n) efi_allocate_pool(n)
#define VHDX_FREE(p)  efi_free_pool(p)

#endif

/* Result codes (0 = success, negative = failure). */
#define VHDX_OK               0
#define VHDX_ERR_FORMAT      (-1)
#define VHDX_ERR_CHECKSUM    (-2)
#define VHDX_ERR_IO          (-3)
#define VHDX_ERR_RANGE       (-4)
#define VHDX_ERR_NOMEM       (-5)
#define VHDX_ERR_PARENT      (-6)
#define VHDX_ERR_UNSUPPORTED (-7)
#define VHDX_ERR_READONLY    (-8)
#define VHDX_ERR_NOT_FOUND   (-9)

/* Byte storage behind a VHDX/VHD file. */
typedef struct {
    void *ctx;
    /* Read exactly len bytes at offset; returns VHDX_OK or an error. */
    int (*read_at)(void *ctx, UINT64 offset, void *buf, UINTN len);
    /* File size in bytes, 0 when unknown. */
    UINT64 size;
} vhdx_backend_t;

typedef struct vhdx_disk vhdx_disk_t;

/* Open the parent of a differencing disk. `locator` is the UTF-16 path from
 * the child's parent-locator metadata. Returns NULL when unavailable. */
typedef vhdx_disk_t *(*vhdx_parent_open_fn)(void *ctx, const CHAR16 *locator);

/* Probe whether the backend starts with the VHDX signature. */
int vhdx_is_vhdx(const vhdx_backend_t *be);

/* Open a VHDX (fixed / dynamic / differencing) or legacy VHD (fixed /
 * dynamic). Returns NULL on failure and stores a VHDX_ERR_* code in *err
 * when err is non-NULL. The disk is always read-only. */
vhdx_disk_t *vhdx_open(vhdx_backend_t *be, vhdx_parent_open_fn parent_open,
                       void *parent_ctx, int *err);

void vhdx_close(vhdx_disk_t *disk);

UINT64 vhdx_virtual_size(const vhdx_disk_t *disk);
UINT32 vhdx_sector_size(const vhdx_disk_t *disk);
UINT32 vhdx_block_size(const vhdx_disk_t *disk);
int    vhdx_is_differencing(const vhdx_disk_t *disk);

/* Read len bytes at offset from the virtual disk. */
int vhdx_read(vhdx_disk_t *disk, UINT64 offset, void *buf, UINTN len);

/* ------------------------------------------------------------------ */
/* Partition table (GPT first, then MBR)                              */
/* ------------------------------------------------------------------ */

#define VHDX_MAX_PARTS 16

typedef struct {
    UINT8  type_guid[16];      /* on-disk (mixed-endian) GUID bytes */
    UINT8  unique_guid[16];    /* on-disk (mixed-endian) GUID bytes */
    UINT64 first_lba;
    UINT64 last_lba;
    UINT64 attributes;
    CHAR16 name[37];           /* ASCII-folded partition name, NUL-terminated */
    int    is_esp;
    int    is_ms_basic;
    int    is_linux_fs;
    int    is_linux_root;
    int    is_gpt;
    UINT8  mbr_type;
    int    index;              /* 1-based partition number */
} vhdx_part_t;

typedef struct {
    int        is_gpt;
    UINT32     sector_size;
    UINT8      disk_guid[16];
    UINT32     disk_signature;
    UINTN      count;
    vhdx_part_t parts[VHDX_MAX_PARTS];
} vhdx_part_table_t;

/* Parse the partition table of an opened virtual disk. */
int vhdx_part_parse(vhdx_disk_t *disk, vhdx_part_table_t *pt);

/* First ESP (or MBR 0xEF partition), NULL when none. */
vhdx_part_t *vhdx_part_find_esp(vhdx_part_table_t *pt);

/* First Linux root partition (Linux filesystem / root x86-64 GUID or 0x83),
 * NULL when none. */
vhdx_part_t *vhdx_part_find_linux_root(vhdx_part_table_t *pt);

#endif
