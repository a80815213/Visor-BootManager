/* vhdx_internal.h - shared internals of the VHDX boot integration. */
#ifndef VHDX_INTERNAL_H
#define VHDX_INTERNAL_H

#include <efi.h>
#include <efilib.h>
#include "vhdx_core.h"
#include "efi_helpers.h"
#include "config.h"

#define VHDX_PATH_MAX 256
#define VHDX_MAX_DEPTH 8

/* An open VHDX/VHD file on a UEFI volume, plus the parent-chain context. */
typedef struct {
    efi_file_t *file;                 /* open handle (+ volume root) */
    int owns_root;                    /* root is shared with the child's parent */
    UINT64 size;
    CHAR16 path[VHDX_PATH_MAX];       /* normalized path on the volume */
    CHAR16 dir[VHDX_PATH_MAX];        /* directory part, ends with '\\' or empty */
    CHAR16 uuid[64];                  /* partition uuid pin, empty if none */
    int depth;
} vhdx_efi_file_t;

/* Open the VHDX/VHD file: on volume_hint first, then by path (pinned to
 * `uuid` when given, then any volume). Returns NULL when not found. */
vhdx_efi_file_t *vhdx_efi_open(CHAR16 *path, EFI_HANDLE volume_hint, CHAR16 *uuid,
                               int depth);

/* Open a VHDX/VHD core disk over an opened file (resolves parent chains on
 * the same volume). */
vhdx_disk_t *vhdx_efi_open_disk(vhdx_efi_file_t *vf, int *err);

void vhdx_efi_close(vhdx_efi_file_t *vf);

/* A virtual read-only disk installed into the firmware. */
typedef struct {
    EFI_HANDLE handle;
    EFI_BLOCK_IO_PROTOCOL *bio;
    EFI_HANDLE volumes[16];           /* SimpleFileSystem handles mounted after connect */
    UINTN volume_count;
} vhdx_vdisk_t;

vhdx_vdisk_t *vhdx_vdisk_attach(vhdx_disk_t *disk);
void vhdx_vdisk_connect(vhdx_vdisk_t *vd);

#endif
