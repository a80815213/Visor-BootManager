/* vhdx_blockio.c - expose an opened VHDX as a read-only UEFI BlockIo disk.
 *
 * The firmware's partition driver (PartitionDxe) and FAT driver (FatDxe) then
 * mount the ESP inside the VHDX like any physical disk, so boot loaders can
 * read their own BCD / grub.cfg / kernel through SimpleFileSystem.
 */
#include "vhdx_internal.h"

#define VHDX_MEDIA_ID 0x56484458U /* "VHDX" */

typedef struct {
    EFI_BLOCK_IO_PROTOCOL bio;   /* must stay first: callbacks cast back */
    EFI_BLOCK_IO_MEDIA media;
    vhdx_disk_t *disk;
    UINT32 block_size;
    UINT64 last_block;
} vhdx_block_dev_t;

typedef struct {
    EFI_DEVICE_PATH_PROTOCOL header;
    EFI_GUID guid;
    UINT32 data;
} __attribute__((packed)) vhdx_vendor_node_t;

typedef struct {
    vhdx_vendor_node_t node;
    EFI_DEVICE_PATH_PROTOCOL end;
} __attribute__((packed)) vhdx_vendor_dp_t;

static const vhdx_vendor_dp_t g_vhdx_dp = {
    {
        { HARDWARE_DEVICE_PATH, HW_VENDOR_DP, { 24, 0 } },
        { 0x7b9c1a52, 0x3d64, 0x4d8e,
          { 0x9a, 0x5f, 0x6c, 0x2b, 0x8e, 0x1f, 0x4a, 0x10 } },
        0
    },
    { END_DEVICE_PATH_TYPE, END_ENTIRE_DEVICE_PATH_SUBTYPE, { 4, 0 } }
};

static EFI_STATUS EFIAPI vhdx_bio_reset(EFI_BLOCK_IO_PROTOCOL *this,
                                        BOOLEAN extended) {
    (void)this; (void)extended;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI vhdx_bio_read(EFI_BLOCK_IO_PROTOCOL *this,
                                       UINT32 media_id, EFI_LBA lba,
                                       UINTN buffer_size, VOID *buffer) {
    vhdx_block_dev_t *dev = (vhdx_block_dev_t *)this;
    if (media_id != dev->media.MediaId) return EFI_MEDIA_CHANGED;
    if (buffer_size == 0) return EFI_SUCCESS;
    if (!buffer || (buffer_size % dev->block_size) != 0) return EFI_BAD_BUFFER_SIZE;

    UINT64 blocks = buffer_size / dev->block_size;
    if (lba > dev->last_block || blocks > dev->last_block - lba + 1)
        return EFI_INVALID_PARAMETER;

    int rc = vhdx_read(dev->disk, lba * (UINT64)dev->block_size, buffer, buffer_size);
    return rc == VHDX_OK ? EFI_SUCCESS : EFI_DEVICE_ERROR;
}

static EFI_STATUS EFIAPI vhdx_bio_write(EFI_BLOCK_IO_PROTOCOL *this,
                                        UINT32 media_id, EFI_LBA lba,
                                        UINTN buffer_size, VOID *buffer) {
    (void)this; (void)media_id; (void)lba; (void)buffer_size; (void)buffer;
    return EFI_WRITE_PROTECTED;
}

static EFI_STATUS EFIAPI vhdx_bio_flush(EFI_BLOCK_IO_PROTOCOL *this) {
    (void)this;
    return EFI_SUCCESS;
}

vhdx_vdisk_t *vhdx_vdisk_attach(vhdx_disk_t *disk) {
    if (!disk) return NULL;
    UINT32 block_size = vhdx_sector_size(disk);
    UINT64 size = vhdx_virtual_size(disk);
    if (block_size < 512 || size < block_size || (size % block_size) != 0)
        return NULL;
    UINT64 blocks = size / block_size;

    vhdx_block_dev_t *dev = (vhdx_block_dev_t *)efi_allocate_pool(sizeof(*dev));
    if (!dev) return NULL;
    ZeroMem(dev, sizeof(*dev));

    dev->disk = disk;
    dev->block_size = block_size;
    dev->last_block = blocks - 1;

    dev->media.MediaId = VHDX_MEDIA_ID;
    dev->media.RemovableMedia = FALSE;
    dev->media.MediaPresent = TRUE;
    dev->media.LogicalPartition = FALSE;
    dev->media.ReadOnly = TRUE;
    dev->media.WriteCaching = FALSE;
    dev->media.BlockSize = block_size;
    dev->media.IoAlign = 1;
    dev->media.LastBlock = (EFI_LBA)dev->last_block;
    dev->media.LowestAlignedLba = 0;
    dev->media.LogicalBlocksPerPhysicalBlock = 0;
    dev->media.OptimalTransferLengthGranularity = 0;

    dev->bio.Revision = EFI_BLOCK_IO_PROTOCOL_REVISION;
    dev->bio.Media = &dev->media;
    dev->bio.Reset = vhdx_bio_reset;
    dev->bio.ReadBlocks = vhdx_bio_read;
    dev->bio.WriteBlocks = vhdx_bio_write;
    dev->bio.FlushBlocks = vhdx_bio_flush;

    vhdx_vdisk_t *vd = (vhdx_vdisk_t *)efi_allocate_pool(sizeof(*vd));
    if (!vd) { efi_free_pool(dev); return NULL; }
    ZeroMem(vd, sizeof(*vd));

    EFI_HANDLE handle = NULL;
    EFI_STATUS s = BS->InstallMultipleProtocolInterfaces(&handle,
        &gEfiBlockIoProtocolGuid, &dev->bio,
        &gEfiDevicePathProtocolGuid, (void *)&g_vhdx_dp,
        NULL);
    if (EFI_ERROR(s) || !handle) {
        efi_log(L"vhdx: InstallMultipleProtocolInterfaces failed");
        efi_free_pool(vd);
        efi_free_pool(dev);
        return NULL;
    }
    vd->handle = handle;
    vd->bio = &dev->bio;
    return vd;
}

static int handle_in_list(EFI_HANDLE *list, UINTN count, EFI_HANDLE h) {
    if (!list) return 0;
    for (UINTN i = 0; i < count; i++)
        if (list[i] == h) return 1;
    return 0;
}

void vhdx_vdisk_connect(vhdx_vdisk_t *vd) {
    if (!vd) return;

    UINTN before_fs_n = 0, before_blk_n = 0;
    EFI_HANDLE *before_fs = efi_locate_handle_buffer(&gEfiSimpleFileSystemProtocolGuid, &before_fs_n);
    EFI_HANDLE *before_blk = efi_locate_handle_buffer(&gEfiBlockIoProtocolGuid, &before_blk_n);

    /* Connect the partition driver (and recursively the filesystem drivers)
     * to the virtual disk. */
    BS->ConnectController(vd->handle, NULL, NULL, TRUE);

    /* Some firmwares do not recurse into freshly created partition handles
     * from the first call: bind every new BlockIo handle explicitly. */
    UINTN blk_n = 0;
    EFI_HANDLE *blk = efi_locate_handle_buffer(&gEfiBlockIoProtocolGuid, &blk_n);
    for (UINTN i = 0; i < blk_n; i++) {
        if (blk[i] == vd->handle || handle_in_list(before_blk, before_blk_n, blk[i]))
            continue;
        BS->ConnectController(blk[i], NULL, NULL, TRUE);
    }
    efi_free_pool(blk);
    efi_free_pool(before_blk);

    UINTN after_n = 0;
    EFI_HANDLE *after = efi_locate_handle_buffer(&gEfiSimpleFileSystemProtocolGuid, &after_n);
    vd->volume_count = 0;
    for (UINTN i = 0; i < after_n && vd->volume_count < 16; i++) {
        if (!handle_in_list(before_fs, before_fs_n, after[i]))
            vd->volumes[vd->volume_count++] = after[i];
    }
    efi_free_pool(after);
    efi_free_pool(before_fs);

    { CHAR16 m[80]; SPrint(m, sizeof(m), L"vhdx: virtual disk mounted, %d new volume(s)",
                           (int)vd->volume_count); efi_log(m); }
}
