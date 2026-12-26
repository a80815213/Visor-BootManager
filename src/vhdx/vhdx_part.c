/* vhdx_part.c - GPT / MBR partition table parser for virtual disks. */
#include "vhdx_core.h"

static const UINT8 GUID_ESP[16] = {
    0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11,
    0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B
};
static const UINT8 GUID_MS_BASIC[16] = {
    0xA2, 0xA0, 0xD0, 0xEB, 0xE5, 0xB9, 0x33, 0x44,
    0x87, 0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99, 0xC7
};
static const UINT8 GUID_LINUX_FS[16] = {
    0xAF, 0x3D, 0xC6, 0x0F, 0x83, 0x84, 0x72, 0x47,
    0x8E, 0x79, 0x3D, 0x69, 0xD8, 0x47, 0x7D, 0xE4
};
static const UINT8 GUID_LINUX_ROOT_X64[16] = {
    0xE3, 0xBC, 0x68, 0x4F, 0xCD, 0xE8, 0xB1, 0x4D,
    0x96, 0xE7, 0xFB, 0xCA, 0xF9, 0x84, 0xB7, 0x09
};
static const UINT8 GUID_LINUX_ROOT_X86[16] = {
    0x40, 0x95, 0x47, 0x44, 0x97, 0xF2, 0xB2, 0x41,
    0x9A, 0xF7, 0xD1, 0x31, 0xD5, 0xF0, 0x45, 0x8A
};
static const UINT8 GUID_LINUX_ROOT_ARM64[16] = {
    0x45, 0xB0, 0x21, 0xB9, 0xF0, 0x1D, 0xC3, 0x41,
    0xAF, 0x44, 0x4C, 0x6F, 0x28, 0x0D, 0x3F, 0xAE
};

static UINT32 p_rd32(const UINT8 *b) {
    return (UINT32)b[0] | ((UINT32)b[1] << 8) |
           ((UINT32)b[2] << 16) | ((UINT32)b[3] << 24);
}

static UINT64 p_rd64(const UINT8 *b) {
    return (UINT64)p_rd32(b) | ((UINT64)p_rd32(b + 4) << 32);
}

static int p_eq(const void *va, const void *vb, UINTN n) {
    const UINT8 *a = (const UINT8 *)va, *b = (const UINT8 *)vb;
    for (UINTN i = 0; i < n; i++)
        if (a[i] != b[i]) return 0;
    return 1;
}

static void classify_part(vhdx_part_t *p) {
    p->is_esp = p_eq(p->type_guid, GUID_ESP, 16);
    p->is_ms_basic = p_eq(p->type_guid, GUID_MS_BASIC, 16);
    p->is_linux_fs = p_eq(p->type_guid, GUID_LINUX_FS, 16);
    p->is_linux_root = p->is_linux_fs ||
                       p_eq(p->type_guid, GUID_LINUX_ROOT_X64, 16) ||
                       p_eq(p->type_guid, GUID_LINUX_ROOT_X86, 16) ||
                       p_eq(p->type_guid, GUID_LINUX_ROOT_ARM64, 16);
}

static void classify_mbr(vhdx_part_t *p) {
    p->is_esp = p->mbr_type == 0xEF;
    p->is_ms_basic = p->mbr_type == 0x07 || p->mbr_type == 0x17;
    p->is_linux_fs = p->mbr_type == 0x83;
    p->is_linux_root = p->mbr_type == 0x83;
}

static int parse_gpt(vhdx_disk_t *disk, vhdx_part_table_t *pt) {
    UINT32 sector = pt->sector_size;
    UINT8 *hdr = (UINT8 *)VHDX_ALLOC(sector);
    if (!hdr) return VHDX_ERR_NOMEM;
    if (vhdx_read(disk, sector, hdr, sector) != VHDX_OK || !p_eq(hdr, "EFI PART", 8)) {
        VHDX_FREE(hdr);
        return VHDX_ERR_NOT_FOUND;
    }
    UINT64 entry_lba = p_rd64(hdr + 72);
    UINT32 num_entries = p_rd32(hdr + 80);
    UINT32 entry_size = p_rd32(hdr + 84);
    for (UINTN i = 0; i < 16; i++) pt->disk_guid[i] = hdr[56 + i];
    VHDX_FREE(hdr);

    if (entry_size < 128 || entry_size > 1024 || num_entries == 0 || num_entries > 1024)
        return VHDX_ERR_FORMAT;

    UINTN read_len = (UINTN)num_entries * entry_size;
    UINT8 *ents = (UINT8 *)VHDX_ALLOC(read_len);
    if (!ents) return VHDX_ERR_NOMEM;
    if (vhdx_read(disk, entry_lba * sector, ents, read_len) != VHDX_OK) {
        VHDX_FREE(ents);
        return VHDX_ERR_IO;
    }

    pt->is_gpt = 1;
    for (UINTN i = 0; i < num_entries && pt->count < VHDX_MAX_PARTS; i++) {
        const UINT8 *e = ents + i * entry_size;
        int all_zero = 1;
        for (UINTN k = 0; k < 16; k++)
            if (e[k]) { all_zero = 0; break; }
        if (all_zero) continue;

        vhdx_part_t *p = &pt->parts[pt->count];
        for (UINTN k = 0; k < 16; k++) {
            p->type_guid[k] = e[k];
            p->unique_guid[k] = e[16 + k];
        }
        p->first_lba = p_rd64(e + 32);
        p->last_lba = p_rd64(e + 40);
        p->attributes = p_rd64(e + 48);
        for (UINTN c = 0; c < 36; c++) {
            UINT16 ch = (UINT16)e[56 + c * 2] | ((UINT16)e[57 + c * 2] << 8);
            if (!ch) break;
            p->name[c] = (CHAR16)(ch < 0x80 ? ch : 0x3F);
            p->name[c + 1] = 0;
        }
        p->index = (int)i + 1;
        classify_part(p);
        pt->count++;
    }
    VHDX_FREE(ents);
    return VHDX_OK;
}

static int parse_mbr(vhdx_disk_t *disk, vhdx_part_table_t *pt) {
    UINT8 mbr[512];
    if (vhdx_read(disk, 0, mbr, sizeof(mbr)) != VHDX_OK) return VHDX_ERR_IO;
    if (mbr[510] != 0x55 || mbr[511] != 0xAA) return VHDX_ERR_NOT_FOUND;
    pt->is_gpt = 0;
    pt->disk_signature = p_rd32(mbr + 440);
    for (int i = 0; i < 4; i++) {
        const UINT8 *e = mbr + 446 + i * 16;
        UINT8 type = e[4];
        UINT32 lba = p_rd32(e + 8);
        UINT32 cnt = p_rd32(e + 12);
        if (type == 0 || cnt == 0) continue;
        vhdx_part_t *p = &pt->parts[pt->count];
        p->mbr_type = type;
        p->first_lba = lba;
        p->last_lba = (UINT64)lba + cnt - 1;
        p->index = i + 1;
        classify_mbr(p);
        pt->count++;
    }
    return pt->count ? VHDX_OK : VHDX_ERR_NOT_FOUND;
}

int vhdx_part_parse(vhdx_disk_t *disk, vhdx_part_table_t *pt) {
    if (!disk || !pt) return VHDX_ERR_FORMAT;
    for (UINTN i = 0; i < sizeof(*pt); i++) ((UINT8 *)pt)[i] = 0;
    pt->sector_size = vhdx_sector_size(disk);
    if (parse_gpt(disk, pt) == VHDX_OK) return VHDX_OK;
    pt->count = 0;
    pt->is_gpt = 0;
    return parse_mbr(disk, pt);
}

vhdx_part_t *vhdx_part_find_esp(vhdx_part_table_t *pt) {
    if (!pt) return NULL;
    for (UINTN i = 0; i < pt->count; i++)
        if (pt->parts[i].is_esp) return &pt->parts[i];
    return NULL;
}

vhdx_part_t *vhdx_part_find_linux_root(vhdx_part_table_t *pt) {
    if (!pt) return NULL;
    for (UINTN i = 0; i < pt->count; i++)
        if (pt->parts[i].is_linux_root) return &pt->parts[i];
    return NULL;
}
