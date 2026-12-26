/* vhdx.h - boot entries backed by a VHDX/VHD virtual disk. */
#ifndef VHDX_H
#define VHDX_H

#include <efi.h>
#include "config.h"

/* Boot `entry` by exposing entry->vdisk_path as a virtual disk. Returns only
 * when the boot failed. */
EFI_STATUS vhdx_boot_entry(boot_entry_t *entry, EFI_SYSTEM_TABLE *st);

/* Add entries for *.vhdx / *.vhd images found on firmware-readable volumes. */
void vhdx_scan_entries(config_t *config, int quick);

/* Non-zero when the entry boots from a virtual disk (vdisk= was given). */
int vhdx_entry_uses_vdisk(const boot_entry_t *entry);

#endif
