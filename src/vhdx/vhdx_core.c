/* vhdx_core.c - read-only VHDX / legacy VHD reader (see vhdx_core.h).
 *
 * Supports fixed and dynamic VHDX, differencing VHDX through a parent
 * callback (sector-bitmap aware), and fixed / dynamic legacy VHD. Writes are
 * not implemented: boot media is opened read-only.
 */
#include "vhdx_core.h"

#define VHDX_MB                (1024ULL * 1024ULL)
#define VHDX_HEADER_REGION     4096U
#define VHDX_HEADER_SIZE       80U
#define VHDX_REGION_TABLE_LEN  0x10000U
#define VHDX_METADATA_MAX      (1024U * 1024U)
#define VHDX_MAX_META_ENTRIES  2047U
#define VHDX_HEADER_OFFSET_1   0x10000ULL
#define VHDX_HEADER_OFFSET_2   0x20000ULL
#define VHDX_REGION_OFFSET_1   0x30000ULL
#define VHDX_REGION_OFFSET_2   0x40000ULL
#define VHDX_MAX_BAT_ENTRIES   (8ULL * 1024ULL * 1024ULL)
#define VHDX_MAX_VIRTUAL_SIZE  (64ULL * 1024ULL * 1024ULL * 1024ULL * 1024ULL)

#define VHDX_FLAG_HAS_PARENT   0x2U

/* BAT block states (low 3 bits of an entry). */
#define BLK_NOT_PRESENT        0
#define BLK_ZERO               1
#define BLK_UNMAPPED           2
#define BLK_UNDEFINED          3
#define BLK_FULLY              4
#define BLK_PARTIALLY          5
#define BLK_FULLY_ALT          6
#define BLK_PARTIALLY_ALT      7

static int is_fully(UINT64 state) {
    return state == BLK_FULLY || state == BLK_FULLY_ALT;
}

static int is_partial(UINT64 state) {
    return state == BLK_PARTIALLY || state == BLK_PARTIALLY_ALT;
}

/* Well-known metadata GUIDs as their 16-byte on-disk representation. */
static const UINT8 GUID_BAT_REGION[16] = {
    0x66, 0x77, 0xc2, 0x2d, 0x23, 0xf6, 0x00, 0x42,
    0x9d, 0x64, 0x11, 0x5e, 0x9b, 0xfd, 0x4a, 0x08
};
static const UINT8 GUID_METADATA_REGION[16] = {
    0x06, 0xa2, 0x7c, 0x8b, 0x90, 0x47, 0x9a, 0x4b,
    0xb8, 0xfe, 0x57, 0x5f, 0x05, 0x0f, 0x88, 0x6e
};
static const UINT8 GUID_FILE_PARAMETERS[16] = {
    0x37, 0x67, 0xa1, 0xca, 0x36, 0xfa, 0x43, 0x4d,
    0xb3, 0xb6, 0x33, 0xf0, 0xaa, 0x44, 0xe7, 0x6b
};
static const UINT8 GUID_VIRTUAL_DISK_SIZE[16] = {
    0x24, 0x42, 0xa5, 0x2f, 0x1b, 0xcd, 0x76, 0x48,
    0xb2, 0x11, 0x5d, 0xbe, 0xd8, 0x3b, 0xf4, 0xb8
};
static const UINT8 GUID_LOGICAL_SECTOR_SIZE[16] = {
    0x1d, 0xbf, 0x41, 0x81, 0x6f, 0xa9, 0x09, 0x47,
    0xba, 0x47, 0xf2, 0x33, 0xa8, 0xfa, 0xab, 0x5f
};
static const UINT8 GUID_PARENT_LOCATOR[16] = {
    0x2d, 0x5f, 0xd3, 0xa8, 0x0b, 0xb3, 0x4d, 0x45,
    0xab, 0xf7, 0xd3, 0xd8, 0x48, 0x34, 0xab, 0x0c
};

/* ---------------------------------------------------------------- helpers */

static UINT16 rd16(const UINT8 *b) {
    return (UINT16)((UINT16)b[0] | ((UINT16)b[1] << 8));
}

static UINT32 rd32(const UINT8 *b) {
    return (UINT32)b[0] | ((UINT32)b[1] << 8) |
           ((UINT32)b[2] << 16) | ((UINT32)b[3] << 24);
}

static UINT32 rd32be(const UINT8 *b) {
    return ((UINT32)b[0] << 24) | ((UINT32)b[1] << 16) |
           ((UINT32)b[2] << 8) | (UINT32)b[3];
}

static UINT64 rd64(const UINT8 *b) {
    return (UINT64)rd32(b) | ((UINT64)rd32(b + 4) << 32);
}

static UINT64 rd64be(const UINT8 *b) {
    return ((UINT64)rd32be(b) << 32) | (UINT64)rd32be(b + 4);
}

static void zero_mem(void *dst, UINTN len) {
    UINT8 *p = (UINT8 *)dst;
    while (len--) *p++ = 0;
}

static void copy_mem(void *dst, const void *src, UINTN len) {
    UINT8 *d = (UINT8 *)dst;
    const UINT8 *s = (const UINT8 *)src;
    while (len--) *d++ = *s++;
}

static int mem_eq(const void *a, const void *b, UINTN len) {
    const UINT8 *x = (const UINT8 *)a, *y = (const UINT8 *)b;
    while (len--) {
        if (*x++ != *y++) return 0;
    }
    return 1;
}

static int is_pow2(UINT32 v) {
    return v != 0 && (v & (v - 1)) == 0;
}

/* CRC-32C (Castagnoli, reflected polynomial 0x82F63B78). The header and
 * region table are small, so a compact bitwise loop is enough. */
static UINT32 crc32c(const UINT8 *data, UINTN len) {
    UINT32 crc = 0xFFFFFFFFU;
    for (UINTN i = 0; i < len; i++) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ ((crc & 1) ? 0x82F63B78U : 0U);
    }
    return ~crc;
}

/* ------------------------------------------------------------------ disk */

struct vhdx_disk {
    vhdx_backend_t be;
    struct vhdx_disk *parent;
    int has_parent;
    int is_vhd;

    UINT64 virtual_size;
    UINT32 block_size;
    UINT32 sector_size;

    UINT64 payload_blocks;
    UINT64 chunk_ratio;
    UINT64 bat_entries;
    UINT8 *bat;                 /* bat_entries * 8 bytes */

    UINT8 *sb_buf;              /* 1 MiB sector-bitmap cache (differencing) */
    UINT64 sb_chunk;
    int sb_loaded;
    int sb_allocated;

    /* legacy VHD */
    UINT32 vhd_type;
    UINT64 vhd_data_start;
    UINT64 vhd_bat_entries;
    UINT8 *vhd_bat;             /* big-endian u32 sector offsets */
    UINT32 vhd_block_size;
};

UINT64 vhdx_virtual_size(const vhdx_disk_t *disk) {
    return disk ? disk->virtual_size : 0;
}

UINT32 vhdx_sector_size(const vhdx_disk_t *disk) {
    return disk ? disk->sector_size : 0;
}

UINT32 vhdx_block_size(const vhdx_disk_t *disk) {
    return disk ? disk->block_size : 0;
}

int vhdx_is_differencing(const vhdx_disk_t *disk) {
    return disk && disk->has_parent;
}

int vhdx_is_vhdx(const vhdx_backend_t *be) {
    UINT8 magic[8];
    if (!be || !be->read_at) return 0;
    if (be->read_at(be->ctx, 0, magic, sizeof(magic)) != VHDX_OK) return 0;
    return mem_eq(magic, "vhdxfile", 8);
}

void vhdx_close(vhdx_disk_t *disk) {
    if (!disk) return;
    if (disk->parent) vhdx_close(disk->parent);
    if (disk->bat) VHDX_FREE(disk->bat);
    if (disk->sb_buf) VHDX_FREE(disk->sb_buf);
    if (disk->vhd_bat) VHDX_FREE(disk->vhd_bat);
    VHDX_FREE(disk);
}

static int be_read(vhdx_disk_t *d, UINT64 off, void *buf, UINTN len) {
    int rc = d->be.read_at(d->be.ctx, off, buf, len);
    return rc == VHDX_OK ? VHDX_OK : VHDX_ERR_IO;
}

/* ---- BAT access ---------------------------------------------------- */

static UINT64 bat_index(const vhdx_disk_t *d, UINT64 payload_idx) {
    UINT64 chunk = payload_idx / d->chunk_ratio;
    return chunk * (d->chunk_ratio + 1) + (payload_idx % d->chunk_ratio);
}

static UINT64 sb_bat_index(const vhdx_disk_t *d, UINT64 chunk) {
    return chunk * (d->chunk_ratio + 1) + d->chunk_ratio;
}

static UINT64 bat_get(const vhdx_disk_t *d, UINT64 idx) {
    if (idx >= d->bat_entries) return 0;
    return rd64(d->bat + idx * 8);
}

/* ---- sector bitmap cache (differencing) ---------------------------- */

static UINT64 sb_bits_per_block(const vhdx_disk_t *d) {
    return (UINT64)(d->block_size / d->sector_size);
}

static int sb_ensure(vhdx_disk_t *d, UINT64 chunk) {
    if (d->sb_loaded && d->sb_chunk == chunk) return VHDX_OK;
    if (!d->sb_buf) return VHDX_ERR_NOMEM;
    zero_mem(d->sb_buf, VHDX_MB);
    d->sb_loaded = 1;
    d->sb_chunk = chunk;
    d->sb_allocated = 0;

    UINT64 entry = bat_get(d, sb_bat_index(d, chunk));
    if (is_fully(entry & 7)) {
        int rc = be_read(d, (entry >> 20) * VHDX_MB, d->sb_buf, VHDX_MB);
        if (rc != VHDX_OK) return rc;
        d->sb_allocated = 1;
    }
    return VHDX_OK;
}

static int sb_test_bit(vhdx_disk_t *d, UINT64 blk, UINT32 sector, int *present) {
    UINT64 chunk = blk / d->chunk_ratio;
    int rc = sb_ensure(d, chunk);
    if (rc != VHDX_OK) return rc;
    UINT64 bit = (blk % d->chunk_ratio) * sb_bits_per_block(d) + (UINT64)sector;
    if ((bit >> 3) >= VHDX_MB) return VHDX_ERR_FORMAT;
    *present = (d->sb_buf[bit >> 3] >> (bit & 7)) & 1;
    return VHDX_OK;
}

/* ---- read path ----------------------------------------------------- */

static int read_block(vhdx_disk_t *d, UINT64 blk, UINT32 boff, UINT8 *out, UINTN len) {
    if (blk >= d->payload_blocks) return VHDX_ERR_RANGE;

    UINT64 entry = bat_get(d, bat_index(d, blk));
    UINT64 state = entry & 7;
    UINT64 mb = entry >> 20;

    if (is_fully(state))
        return be_read(d, mb * VHDX_MB + (UINT64)boff, out, len);

    if (is_partial(state) && d->has_parent) {
        UINT32 sec = d->sector_size;
        UINT32 end = boff + (UINT32)len;
        UINT32 s = boff / sec;
        UINTN pos = 0;
        while (boff < end) {
            UINT32 so = boff % sec;
            UINT32 n = sec - so;
            if (n > end - boff) n = end - boff;
            int present = 0;
            int rc = sb_test_bit(d, blk, s, &present);
            if (rc != VHDX_OK) return rc;
            if (present) {
                rc = be_read(d, mb * VHDX_MB + (UINT64)s * sec + so, out + pos, n);
            } else {
                if (!d->parent) return VHDX_ERR_PARENT;
                rc = vhdx_read(d->parent,
                               blk * (UINT64)d->block_size + (UINT64)s * sec + so,
                               out + pos, n);
            }
            if (rc != VHDX_OK) return rc;
            pos += n;
            boff += n;
            s++;
        }
        return VHDX_OK;
    }

    if (d->has_parent) {
        if (!d->parent) return VHDX_ERR_PARENT;
        return vhdx_read(d->parent, blk * (UINT64)d->block_size + boff, out, len);
    }

    zero_mem(out, len);
    return VHDX_OK;
}

/* ---- legacy VHD ---------------------------------------------------- */

static int vhd_read(vhdx_disk_t *d, UINT64 offset, UINT8 *buf, UINTN len) {
    if (offset > d->virtual_size || (UINT64)len > d->virtual_size - offset)
        return VHDX_ERR_RANGE;

    if (d->vhd_type == 4) /* fixed: linear data after the 512-byte footer copy */
        return be_read(d, d->vhd_data_start + offset, buf, len);

    if (d->vhd_type != 2) /* differencing (3) needs a parent: unsupported */
        return VHDX_ERR_UNSUPPORTED;

    UINT32 bs = d->vhd_block_size;
    UINT64 sectors_per_block = bs / 512;
    UINT64 bitmap_bytes = ((sectors_per_block + 7) / 8 + 511) & ~511ULL;

    UINT64 off = offset;
    UINTN pos = 0;
    while (pos < len) {
        UINT64 blk = off / bs;
        UINT32 boff = (UINT32)(off % bs);
        UINTN chunk = bs - boff;
        if (chunk > len - pos) chunk = len - pos;

        UINT32 entry = 0xFFFFFFFFU;
        if (blk < d->vhd_bat_entries && d->vhd_bat)
            entry = rd32be(d->vhd_bat + blk * 4);
        if (entry == 0xFFFFFFFFU) {
            zero_mem(buf + pos, chunk);
        } else {
            UINT64 p = (UINT64)entry * 512 + bitmap_bytes + boff;
            int rc = be_read(d, p, buf + pos, chunk);
            if (rc != VHDX_OK) return rc;
        }
        off += chunk;
        pos += chunk;
    }
    return VHDX_OK;
}

/* ---- public read --------------------------------------------------- */

int vhdx_read(vhdx_disk_t *d, UINT64 offset, void *buf, UINTN len) {
    if (!d || (!buf && len)) return VHDX_ERR_FORMAT;
    if (d->is_vhd) return vhd_read(d, offset, (UINT8 *)buf, len);
    if (offset > d->virtual_size || (UINT64)len > d->virtual_size - offset)
        return VHDX_ERR_RANGE;

    UINT8 *out = (UINT8 *)buf;
    UINT64 off = offset;
    UINTN pos = 0;
    while (pos < len) {
        UINT64 blk = off / d->block_size;
        UINT32 boff = (UINT32)(off % d->block_size);
        UINTN chunk = d->block_size - boff;
        if (chunk > len - pos) chunk = len - pos;
        int rc = read_block(d, blk, boff, out + pos, chunk);
        if (rc != VHDX_OK) return rc;
        off += chunk;
        pos += chunk;
    }
    return VHDX_OK;
}

/* ---- VHDX header / region table / metadata ------------------------- */

typedef struct {
    UINT64 sequence;
    UINT8  log_guid[16];
    int    valid;
} vhdx_header_t;

static void read_header(vhdx_disk_t *d, UINT64 off, vhdx_header_t *h) {
    UINT8 *region = (UINT8 *)VHDX_ALLOC(VHDX_HEADER_REGION);
    h->valid = 0;
    if (!region) return;
    if (be_read(d, off, region, VHDX_HEADER_REGION) != VHDX_OK) {
        VHDX_FREE(region);
        return;
    }
    if (!mem_eq(region, "head", 4)) {
        VHDX_FREE(region);
        return;
    }
    UINT32 stored = rd32(region + 4);
    zero_mem(region + 4, 4);
    int ok = crc32c(region, VHDX_HEADER_REGION) == stored;
    if (!ok) /* legacy writers checksummed only the 80-byte header */
        ok = crc32c(region, VHDX_HEADER_SIZE) == stored;
    if (ok) {
        h->sequence = rd64(region + 8);
        copy_mem(h->log_guid, region + 56, 16);
        h->valid = 1;
    }
    VHDX_FREE(region);
}

static int read_region_table(vhdx_disk_t *d, UINT64 off, UINT8 *buf) {
    if (be_read(d, off, buf, VHDX_REGION_TABLE_LEN) != VHDX_OK) return 0;
    if (!mem_eq(buf, "regi", 4)) return 0;
    UINT32 stored = rd32(buf + 4);
    UINT8 save[4];
    copy_mem(save, buf + 4, 4);
    zero_mem(buf + 4, 4);
    UINT32 crc = crc32c(buf, VHDX_REGION_TABLE_LEN);
    copy_mem(buf + 4, save, 4);
    return crc == stored;
}

/* Extract the first UTF-16 value from a parent-locator metadata item,
 * preferring the "parent_filename" key. Returns an allocated string or NULL. */
static CHAR16 *parse_parent_locator(const UINT8 *p, UINTN len) {
    if (len < 20) return NULL;
    UINTN count = rd16(p + 18);
    UINTN off = 20;
    CHAR16 *first = NULL;

    for (UINTN i = 0; i < count; i++) {
        if (off + 4 > len) break;
        UINTN klen = rd16(p + off);
        UINTN vlen = rd16(p + off + 2);
        off += 4;
        if (klen > len - off || vlen > len - off - klen) break;
        const UINT8 *key = p + off;
        const UINT8 *val = p + off + klen;
        off += klen + vlen;

        /* key is UTF-16LE "parent_filename" (no terminator) */
        int is_name = (klen == 30);
        static const UINT16 want[15] = {
            'p', 'a', 'r', 'e', 'n', 't', '_', 'f', 'i', 'l', 'e', 'n', 'a', 'm', 'e'
        };
        for (UINTN k = 0; is_name && k < 15; k++) {
            if (rd16(key + k * 2) != want[k]) is_name = 0;
        }
        if (!is_name && first) continue;

        UINTN chars = vlen / 2;
        CHAR16 *s = (CHAR16 *)VHDX_ALLOC((chars + 1) * sizeof(CHAR16));
        if (!s) continue;
        UINTN n = 0;
        for (UINTN c = 0; c < chars; c++) {
            UINT16 ch = rd16(val + c * 2);
            if (!ch) break;
            s[n++] = (CHAR16)ch;
        }
        s[n] = 0;
        if (is_name) {
            if (first) VHDX_FREE(first);
            return s;
        }
        if (!first) first = s;
        else VHDX_FREE(s);
    }
    return first;
}

/* ---- VHDX open ----------------------------------------------------- */

static vhdx_disk_t *open_vhdx(vhdx_disk_t *d, vhdx_parent_open_fn parent_open,
                              void *parent_ctx, int *err) {
    int e = VHDX_ERR_FORMAT;

    vhdx_header_t h1, h2;
    read_header(d, VHDX_HEADER_OFFSET_1, &h1);
    read_header(d, VHDX_HEADER_OFFSET_2, &h2);
    if (!h1.valid && !h2.valid) { e = VHDX_ERR_CHECKSUM; goto fail; }
    /* The newer sequence number wins; a stale copy is simply ignored. */

    UINT8 *rt = (UINT8 *)VHDX_ALLOC(VHDX_REGION_TABLE_LEN);
    if (!rt) { e = VHDX_ERR_NOMEM; goto fail; }
    if (!read_region_table(d, VHDX_REGION_OFFSET_1, rt) &&
        !read_region_table(d, VHDX_REGION_OFFSET_2, rt)) {
        VHDX_FREE(rt);
        e = VHDX_ERR_CHECKSUM;
        goto fail;
    }

    UINTN entry_count = rd32(rt + 8);
    if (entry_count > VHDX_MAX_META_ENTRIES) entry_count = VHDX_MAX_META_ENTRIES;
    UINT64 bat_off = 0, meta_off = 0;
    UINT32 bat_len = 0, meta_len = 0;
    for (UINTN i = 0; i < entry_count; i++) {
        const UINT8 *en = rt + 16 + i * 32;
        UINT64 off = rd64(en + 16);
        UINT32 len = rd32(en + 24);
        if (mem_eq(en, GUID_BAT_REGION, 16)) { bat_off = off; bat_len = len; }
        else if (mem_eq(en, GUID_METADATA_REGION, 16)) { meta_off = off; meta_len = len; }
    }
    VHDX_FREE(rt);
    if (bat_off == 0 || meta_off == 0 || meta_len < 64 || bat_len < 8) goto fail;

    UINTN meta_read = meta_len < VHDX_METADATA_MAX ? (UINTN)meta_len : VHDX_METADATA_MAX;
    UINT8 *meta = (UINT8 *)VHDX_ALLOC(meta_read);
    if (!meta) { e = VHDX_ERR_NOMEM; goto fail; }
    if (be_read(d, meta_off, meta, meta_read) != VHDX_OK || !mem_eq(meta, "metadata", 8)) {
        VHDX_FREE(meta);
        goto fail;
    }

    UINT32 block_size = 0, sector_size = 0, flags = 0;
    UINT64 virtual_size = 0;
    int have_params = 0, have_size = 0, have_sector = 0;
    CHAR16 *parent_locator = NULL;

    UINTN entries = rd16(meta + 10);
    if (entries > VHDX_MAX_META_ENTRIES) entries = VHDX_MAX_META_ENTRIES;
    for (UINTN i = 0; i < entries; i++) {
        const UINT8 *en = meta + 32 + i * 32;
        UINT32 off = rd32(en + 16);
        UINT32 len = rd32(en + 20);
        if (off > meta_read || len > meta_read - off) continue;
        const UINT8 *p = meta + off;
        if (mem_eq(en, GUID_FILE_PARAMETERS, 16) && len >= 8) {
            block_size = rd32(p);
            flags = rd32(p + 4);
            have_params = 1;
        } else if (mem_eq(en, GUID_VIRTUAL_DISK_SIZE, 16) && len >= 8) {
            virtual_size = rd64(p);
            have_size = 1;
        } else if (mem_eq(en, GUID_LOGICAL_SECTOR_SIZE, 16) && len >= 4) {
            sector_size = rd32(p);
            have_sector = 1;
        } else if (mem_eq(en, GUID_PARENT_LOCATOR, 16) && len >= 20) {
            if (parent_locator) VHDX_FREE(parent_locator);
            parent_locator = parse_parent_locator(p, len);
        }
    }
    VHDX_FREE(meta);

    if (!have_params || !have_size || !have_sector) {
        if (parent_locator) VHDX_FREE(parent_locator);
        goto fail;
    }
    if (!is_pow2(block_size) || block_size < VHDX_MB || block_size > 256 * VHDX_MB ||
        (sector_size != 512 && sector_size != 4096) ||
        block_size % sector_size != 0 || virtual_size == 0 ||
        virtual_size % sector_size != 0 || virtual_size > VHDX_MAX_VIRTUAL_SIZE) {
        if (parent_locator) VHDX_FREE(parent_locator);
        goto fail;
    }

    int has_parent = (flags & VHDX_FLAG_HAS_PARENT) != 0;
    UINT64 sectors_per_block = block_size / sector_size;
    UINT64 chunk_ratio = (8 * VHDX_MB) / sectors_per_block;
    if (chunk_ratio == 0) chunk_ratio = 1;
    UINT64 payload_blocks = (virtual_size + block_size - 1) / block_size;
    UINT64 bat_entries;
    if (has_parent) {
        UINT64 sb_blocks = (payload_blocks + chunk_ratio - 1) / chunk_ratio;
        bat_entries = sb_blocks * (chunk_ratio + 1);
    } else {
        bat_entries = payload_blocks + (payload_blocks - 1) / chunk_ratio;
    }
    if (bat_entries == 0 || bat_entries > VHDX_MAX_BAT_ENTRIES ||
        bat_entries > (UINT64)bat_len / 8) {
        if (parent_locator) VHDX_FREE(parent_locator);
        goto fail;
    }

    d->virtual_size = virtual_size;
    d->block_size = block_size;
    d->sector_size = sector_size;
    d->payload_blocks = payload_blocks;
    d->chunk_ratio = chunk_ratio;
    d->bat_entries = bat_entries;
    d->has_parent = has_parent;

    d->bat = (UINT8 *)VHDX_ALLOC((UINTN)(bat_entries * 8));
    if (!d->bat) { e = VHDX_ERR_NOMEM; if (parent_locator) VHDX_FREE(parent_locator); goto fail; }
    if (be_read(d, bat_off, d->bat, (UINTN)(bat_entries * 8)) != VHDX_OK) {
        if (parent_locator) VHDX_FREE(parent_locator);
        goto fail;
    }

    if (has_parent) {
        if (!parent_open || !parent_locator) {
            if (parent_locator) VHDX_FREE(parent_locator);
            e = VHDX_ERR_PARENT;
            goto fail;
        }
        d->sb_buf = (UINT8 *)VHDX_ALLOC(VHDX_MB);
        if (!d->sb_buf) { VHDX_FREE(parent_locator); e = VHDX_ERR_NOMEM; goto fail; }
        d->sb_chunk = (UINT64)-1;
        vhdx_disk_t *p = parent_open(parent_ctx, parent_locator);
        VHDX_FREE(parent_locator);
        if (!p) { e = VHDX_ERR_PARENT; goto fail; }
        if (p->virtual_size != virtual_size || p->block_size != block_size ||
            p->sector_size != sector_size) {
            vhdx_close(p);
            e = VHDX_ERR_PARENT;
            goto fail;
        }
        d->parent = p;
    } else if (parent_locator) {
        VHDX_FREE(parent_locator);
    }

    return d;

fail:
    if (err) *err = e;
    vhdx_close(d);
    return NULL;
}

/* ---- legacy VHD open ----------------------------------------------- */

static vhdx_disk_t *open_vhd(vhdx_disk_t *d, int *err) {
    int e = VHDX_ERR_FORMAT;
    UINT64 size = d->be.size;
    if (size < 512) goto fail;

    UINT8 *footer = (UINT8 *)VHDX_ALLOC(512);
    if (!footer) { e = VHDX_ERR_NOMEM; goto fail; }
    if (be_read(d, size - 512, footer, 512) != VHDX_OK || !mem_eq(footer, "conectix", 8)) {
        VHDX_FREE(footer);
        goto fail;
    }
    UINT64 current_size = rd64be(footer + 48);
    UINT32 disk_type = rd32be(footer + 60);
    UINT64 data_offset = rd64be(footer + 16);
    VHDX_FREE(footer);

    if (current_size == 0 || current_size > VHDX_MAX_VIRTUAL_SIZE) goto fail;
    d->virtual_size = current_size;
    d->sector_size = 512;
    d->vhd_type = disk_type;
    d->is_vhd = 1;

    if (disk_type == 4) { /* fixed */
        d->vhd_data_start = 512;
        d->vhd_block_size = 2 * (UINT32)VHDX_MB;
        return d;
    }
    if (disk_type != 2) { e = VHDX_ERR_UNSUPPORTED; goto fail; } /* 3: differencing */

    UINT8 *dyn = (UINT8 *)VHDX_ALLOC(1024);
    if (!dyn) { e = VHDX_ERR_NOMEM; goto fail; }
    UINT64 hdr_off = (data_offset >= 512 && data_offset != (UINT64)-1) ? data_offset : 512;
    if (be_read(d, hdr_off, dyn, 1024) != VHDX_OK || !mem_eq(dyn, "cxsparse", 8)) {
        VHDX_FREE(dyn);
        goto fail;
    }
    UINT64 table_off = rd64be(dyn + 16);
    UINT32 max_entries = rd32be(dyn + 28);
    UINT32 block_size = rd32be(dyn + 32);
    VHDX_FREE(dyn);

    if (block_size == 0) block_size = 2 * (UINT32)VHDX_MB;
    if (!is_pow2(block_size) || block_size < 512 * 1024 ||
        block_size > 256 * VHDX_MB || block_size % 512 != 0 ||
        max_entries == 0 || max_entries > VHDX_MAX_BAT_ENTRIES ||
        table_off == 0 || table_off >= size) {
        goto fail;
    }
    d->vhd_block_size = block_size;
    d->vhd_bat_entries = max_entries;
    d->vhd_bat = (UINT8 *)VHDX_ALLOC((UINTN)max_entries * 4);
    if (!d->vhd_bat) { e = VHDX_ERR_NOMEM; goto fail; }
    if (be_read(d, table_off, d->vhd_bat, (UINTN)max_entries * 4) != VHDX_OK) goto fail;
    return d;

fail:
    if (err) *err = e;
    vhdx_close(d);
    return NULL;
}

/* ---- public open --------------------------------------------------- */

vhdx_disk_t *vhdx_open(vhdx_backend_t *be, vhdx_parent_open_fn parent_open,
                       void *parent_ctx, int *err) {
    if (err) *err = VHDX_OK;
    if (!be || !be->read_at) {
        if (err) *err = VHDX_ERR_FORMAT;
        return NULL;
    }

    vhdx_disk_t *d = (vhdx_disk_t *)VHDX_ALLOC(sizeof(vhdx_disk_t));
    if (!d) {
        if (err) *err = VHDX_ERR_NOMEM;
        return NULL;
    }
    zero_mem(d, sizeof(*d));
    d->be = *be;
    d->sb_chunk = (UINT64)-1;

    UINT8 magic[8];
    if (be->read_at(be->ctx, 0, magic, 8) != VHDX_OK) {
        VHDX_FREE(d);
        if (err) *err = VHDX_ERR_IO;
        return NULL;
    }
    if (mem_eq(magic, "vhdxfile", 8))
        return open_vhdx(d, parent_open, parent_ctx, err);
    return open_vhd(d, err);
}
