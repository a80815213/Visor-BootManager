#!/usr/bin/env python3
"""Generate VHDX / legacy VHD fixtures and the raw disk contents they expose.

Used by the host unit tests (tests/vhdx/vhdx_test.c). The generator follows
the MS-VHDX specification and the legacy VHD (Microsoft Virtual Hard Disk
Image Format) layout so the C reader is exercised against real on-disk
structures, including differencing disks with sector bitmaps.
"""
import os
import struct
import sys

MB = 1024 * 1024


def crc32c(data):
    crc = 0xFFFFFFFF
    for b in data:
        crc ^= b
        for _ in range(8):
            crc = (crc >> 1) ^ (0x82F63B78 & -(crc & 1))
    return (~crc) & 0xFFFFFFFF


def guid_le(text):
    """'2dc27766-f623-4200-9d64-115e9bfd4a08' -> 16 on-disk bytes."""
    h = text.replace("-", "")
    raw = bytes.fromhex(h)
    return raw[3::-1] + raw[5:3:-1] + raw[7:5:-1] + raw[8:]


GUID_BAT_REGION = guid_le("2dc27766-f623-4200-9d64-115e9bfd4a08")
GUID_METADATA_REGION = guid_le("8b7ca206-4790-4b9a-b8fe-575f050f886e")
GUID_FILE_PARAMETERS = guid_le("caa16737-fa36-4d43-b3b6-33f0aa44e76b")
GUID_VIRTUAL_DISK_SIZE = guid_le("2fa54224-cd1b-4876-b211-5dbed83bf4b8")
GUID_LOGICAL_SECTOR_SIZE = guid_le("8141bf1d-a96f-4709-ba47-f233a8faab5f")
GUID_PARENT_LOCATOR = guid_le("a8d35f2d-b30b-454d-abf7-d3d84834ab0c")

GUID_ESP = guid_le("c12a7328-f81f-11d2-ba4b-00a0c93ec93b")
GUID_LINUX_ROOT_X64 = guid_le("4f68bce3-e8cd-4db1-96e7-fbcaf984b709")


def pattern_block(seed, block_size, zero=False):
    """Deterministic non-trivial block content (or all zeros)."""
    if zero:
        return bytes(block_size)
    out = bytearray(block_size)
    for sec in range(0, block_size, 512):
        base = (seed * 131 + sec) & 0xFF
        chunk = bytes(((base + i * 7 + (i >> 3) * 13) & 0xFF) for i in range(512))
        out[sec:sec + 512] = chunk
    return bytes(out)


def make_vhdx(data, block_size=MB, sector_size=512, fixed=False):
    """Build a fixed or dynamic VHDX byte image holding `data`."""
    vsize = len(data)
    assert vsize % sector_size == 0
    payload_blocks = (vsize + block_size - 1) // block_size
    spb = block_size // sector_size
    chunk_ratio = max((8 * MB) // spb, 1)
    if fixed:
        bat_entries = payload_blocks
    else:
        bat_entries = payload_blocks + (payload_blocks - 1) // chunk_ratio

    bat_off = 1 * MB
    bat_len = 1 * MB
    meta_off = 2 * MB
    meta_len = 1 * MB
    assert bat_entries * 8 <= bat_len

    # Headers (sequence 1 and 2, CRC over the full 4 KiB region).
    def header(seq):
        h = bytearray(4096)
        h[0:4] = b"head"
        struct.pack_into("<Q", h, 8, seq)
        struct.pack_into("<I", h, 40, 0)  # log version
        struct.pack_into("<H", h, 66, 1)  # version
        h[4:8] = b"\0\0\0\0"
        struct.pack_into("<I", h, 4, crc32c(bytes(h)))
        return bytes(h)

    # Region table (CRC over 64 KiB).
    rt = bytearray(0x10000)
    rt[0:4] = b"regi"
    struct.pack_into("<I", rt, 8, 2)
    rt[16:32] = GUID_BAT_REGION
    struct.pack_into("<Q", rt, 32, bat_off)
    struct.pack_into("<I", rt, 40, bat_len)
    rt[48:64] = GUID_METADATA_REGION
    struct.pack_into("<Q", rt, 64, meta_off)
    struct.pack_into("<I", rt, 72, meta_len)
    struct.pack_into("<I", rt, 4, crc32c(bytes(rt)))

    # Metadata region.
    meta = bytearray(meta_len)
    meta[0:8] = b"metadata"
    struct.pack_into("<H", meta, 10, 3)
    items = [
        (GUID_FILE_PARAMETERS, struct.pack("<II", block_size, 0)),
        (GUID_VIRTUAL_DISK_SIZE, struct.pack("<Q", vsize)),
        (GUID_LOGICAL_SECTOR_SIZE, struct.pack("<I", sector_size)),
    ]
    data_off = 32 + 32 * len(items)
    pos = data_off
    for i, (g, payload) in enumerate(items):
        e = 32 + i * 32
        meta[e:e + 16] = g
        struct.pack_into("<I", meta, e + 16, pos)
        struct.pack_into("<I", meta, e + 20, len(payload))
        meta[pos:pos + len(payload)] = payload
        pos += len(payload)

    # BAT + blocks.
    bat = bytearray(bat_entries * 8)
    blocks = bytearray()
    next_mb = 3
    for i in range(payload_blocks):
        blk = data[i * block_size:(i + 1) * block_size]
        blk = blk + bytes(block_size - len(blk))
        zero = not any(blk)
        if fixed or not zero:
            struct.pack_into("<Q", bat, i * 8, (next_mb << 20) | 6)
            blocks += blk
            next_mb += 1
        else:
            struct.pack_into("<Q", bat, i * 8, 0)

    img = bytearray(3 * MB)
    img[0:8] = b"vhdxfile"
    img[0x10000:0x11000] = header(1)
    img[0x20000:0x21000] = header(2)
    img[0x30000:0x40000] = rt
    img[0x40000:0x50000] = rt
    img[bat_off:bat_off + len(bat)] = bat
    img[meta_off:meta_off + meta_len] = meta
    img += blocks
    return bytes(img)


def make_vhdx_diff(parent_data, child_data, parent_name, block_size=MB, sector_size=512,
                   full_blocks=(), partial_blocks=()):
    """Build a differencing VHDX.

    `full_blocks`: payload block indices stored fully in the child.
    `partial_blocks`: indices stored with a sector bitmap; sectors where the
    child differs from the parent are marked present.
    Other blocks are not present and must be read from the parent.
    """
    vsize = len(parent_data)
    payload_blocks = (vsize + block_size - 1) // block_size
    spb = block_size // sector_size
    chunk_ratio = max((8 * MB) // spb, 1)
    sb_blocks = (payload_blocks + chunk_ratio - 1) // chunk_ratio
    bat_entries = sb_blocks * (chunk_ratio + 1)

    bat_off = 1 * MB
    bat_len = 1 * MB
    meta_off = 2 * MB
    meta_len = 1 * MB
    assert bat_entries * 8 <= bat_len

    def header(seq):
        h = bytearray(4096)
        h[0:4] = b"head"
        struct.pack_into("<Q", h, 8, seq)
        struct.pack_into("<H", h, 66, 1)
        struct.pack_into("<I", h, 4, crc32c(bytes(h)))
        return bytes(h)

    rt = bytearray(0x10000)
    rt[0:4] = b"regi"
    struct.pack_into("<I", rt, 8, 2)
    rt[16:32] = GUID_BAT_REGION
    struct.pack_into("<Q", rt, 32, bat_off)
    struct.pack_into("<I", rt, 40, bat_len)
    rt[48:64] = GUID_METADATA_REGION
    struct.pack_into("<Q", rt, 64, meta_off)
    struct.pack_into("<I", rt, 72, meta_len)
    struct.pack_into("<I", rt, 4, crc32c(bytes(rt)))

    # Parent locator metadata item.
    loc = bytearray(20)
    struct.pack_into("<H", loc, 18, 1)  # one entry
    key = "parent_filename".encode("utf-16le")
    val = (parent_name + "\0").encode("utf-16le")
    loc += struct.pack("<HH", len(key), len(val)) + key + val

    meta = bytearray(meta_len)
    meta[0:8] = b"metadata"
    struct.pack_into("<H", meta, 10, 4)
    items = [
        (GUID_FILE_PARAMETERS, struct.pack("<II", block_size, 2)),  # HAS_PARENT
        (GUID_VIRTUAL_DISK_SIZE, struct.pack("<Q", vsize)),
        (GUID_LOGICAL_SECTOR_SIZE, struct.pack("<I", sector_size)),
        (GUID_PARENT_LOCATOR, bytes(loc)),
    ]
    pos = 32 + 32 * len(items)
    for i, (g, payload) in enumerate(items):
        e = 32 + i * 32
        meta[e:e + 16] = g
        struct.pack_into("<I", meta, e + 16, pos)
        struct.pack_into("<I", meta, e + 20, len(payload))
        meta[pos:pos + len(payload)] = payload
        pos += len(payload)

    bat = bytearray(bat_entries * 8)
    alloc = {}  # MB index -> 1 MiB block payload
    next_mb = 3
    for chunk in range(sb_blocks):
        sb_mb = next_mb
        next_mb += 1
        sb = bytearray(MB)
        sb_index = chunk * (chunk_ratio + 1) + chunk_ratio
        struct.pack_into("<Q", bat, sb_index * 8, (sb_mb << 20) | 6)
        for j in range(chunk_ratio):
            blk_i = chunk * chunk_ratio + j
            if blk_i >= payload_blocks:
                break
            off = blk_i * block_size
            pblk = parent_data[off:off + block_size]
            cblk = child_data[off:off + block_size]
            idx = chunk * (chunk_ratio + 1) + j
            if blk_i in full_blocks:
                struct.pack_into("<Q", bat, idx * 8, (next_mb << 20) | 6)
                alloc[next_mb] = cblk
                next_mb += 1
            elif blk_i in partial_blocks:
                stored = bytearray(block_size)
                for s in range(spb):
                    so = s * 512
                    if pblk[so:so + 512] != cblk[so:so + 512]:
                        stored[so:so + 512] = cblk[so:so + 512]
                        bit = j * spb + s
                        sb[bit >> 3] |= 1 << (bit & 7)
                struct.pack_into("<Q", bat, idx * 8, (next_mb << 20) | 7)
                alloc[next_mb] = bytes(stored)
                next_mb += 1
            else:
                struct.pack_into("<Q", bat, idx * 8, 0)
        alloc[sb_mb] = bytes(sb)

    img = bytearray(3 * MB)
    img[0:8] = b"vhdxfile"
    img[0x10000:0x11000] = header(1)
    img[0x20000:0x21000] = header(2)
    img[0x30000:0x40000] = rt
    img[0x40000:0x50000] = rt
    img[bat_off:bat_off + len(bat)] = bat
    img[meta_off:meta_off + meta_len] = meta
    for mb in sorted(alloc):
        assert len(img) <= mb * MB
        img += bytes(mb * MB - len(img)) + alloc[mb]
    return bytes(img)


def vhd_checksum(buf):
    return (~sum(buf)) & 0xFFFFFFFF


def make_vhd_dynamic(data, block_size=2 * MB):
    """Build a legacy dynamic VHD holding `data`."""
    vsize = len(data)
    entries = (vsize + block_size - 1) // block_size
    spb = block_size // 512
    bitmap_size = ((spb + 7) // 8 + 511) & ~511

    footer = bytearray(512)
    footer[0:8] = b"conectix"
    struct.pack_into(">I", footer, 8, 2)          # features
    struct.pack_into(">I", footer, 12, 0x00010000)  # format version
    struct.pack_into(">Q", footer, 16, 512)       # data offset -> dynamic header
    footer[28:32] = b"vhdx"
    struct.pack_into(">I", footer, 32, 0x00010000)
    footer[36:40] = b"Wi2k"
    struct.pack_into(">Q", footer, 40, vsize)
    struct.pack_into(">Q", footer, 48, vsize)
    struct.pack_into(">I", footer, 60, 2)         # dynamic
    footer[68:84] = bytes(range(16))
    struct.pack_into(">I", footer, 64, vhd_checksum(bytes(footer)))

    table_off = 1536  # 512 (footer copy) + 1024 (dynamic header)
    bat = bytearray(entries * 4)
    blocks = bytearray()
    first_block_sector = (table_off + entries * 4 + 511) // 512
    cur_sector = first_block_sector
    for i in range(entries):
        blk = data[i * block_size:(i + 1) * block_size]
        blk = blk + bytes(block_size - len(blk))
        if any(blk):
            struct.pack_into(">I", bat, i * 4, cur_sector)
            bm = bytearray(bitmap_size)
            for s in range(spb):
                bm[s >> 3] |= 1 << (s & 7)
            blocks += bm + blk
            cur_sector += (bitmap_size + block_size) // 512
        else:
            struct.pack_into(">I", bat, i * 4, 0xFFFFFFFF)

    dyn = bytearray(1024)
    dyn[0:8] = b"cxsparse"
    struct.pack_into(">Q", dyn, 8, 0xFFFFFFFFFFFFFFFF)
    struct.pack_into(">Q", dyn, 16, table_off)
    struct.pack_into(">I", dyn, 24, 0x00010000)
    struct.pack_into(">I", dyn, 28, entries)
    struct.pack_into(">I", dyn, 32, block_size)
    struct.pack_into(">I", dyn, 36, vhd_checksum(bytes(dyn)))

    img = bytearray(512) + bytes(dyn)
    if len(img) < table_off:
        img += bytearray(table_off - len(img))
    img += bat
    pad = first_block_sector * 512 - len(img)
    img += bytearray(pad) + blocks + footer
    return bytes(img)


def make_gpt_disk(sector=512):
    """Raw disk image (1 MiB) with a GPT holding an ESP and a Linux root."""
    disk = bytearray(1 * MB)
    # Protective MBR.
    disk[446 + 4] = 0xEE
    struct.pack_into("<I", disk, 446 + 8, 1)
    struct.pack_into("<I", disk, 446 + 12, 2047)
    disk[510] = 0x55
    disk[511] = 0xAA

    # GPT header at LBA 1.
    hdr = bytearray(sector)
    hdr[0:8] = b"EFI PART"
    struct.pack_into("<I", hdr, 8, 0x00010000)
    struct.pack_into("<I", hdr, 12, 92)
    struct.pack_into("<Q", hdr, 24, 1)
    struct.pack_into("<Q", hdr, 32, 2047)
    struct.pack_into("<Q", hdr, 40, 34)
    struct.pack_into("<Q", hdr, 48, 2013)
    hdr[56:72] = bytes(range(0x10, 0x20))
    struct.pack_into("<Q", hdr, 72, 2)
    struct.pack_into("<I", hdr, 80, 128)
    struct.pack_into("<I", hdr, 84, 128)
    disk[sector:sector * 2] = hdr

    def entry(i, type_guid, unique, first, last, name):
        e = bytearray(128)
        e[0:16] = type_guid
        e[16:32] = unique
        struct.pack_into("<Q", e, 32, first)
        struct.pack_into("<Q", e, 40, last)
        nm = name.encode("utf-16le")
        e[56:56 + len(nm)] = nm
        off = 2 * sector + i * 128
        disk[off:off + 128] = e

    entry(0, GUID_ESP, bytes([0xA1] * 16), 2048, 4095, "EFI system")
    entry(1, GUID_LINUX_ROOT_X64, bytes([0xB2] * 16), 4096, 8191, "root")
    return bytes(disk)


def main(outdir):
    os.makedirs(outdir, exist_ok=True)

    # 4 MiB payload: blocks 1 and 3 are all zero to exercise sparse reads.
    block = pattern_block
    data = block(1, MB) + bytes(MB) + block(2, MB) + bytes(MB)
    fixtures = []

    def write(name, img, raw, kind):
        with open(os.path.join(outdir, name), "wb") as f:
            f.write(img)
        if raw is not None:
            with open(os.path.join(outdir, name + ".raw"), "wb") as f:
                f.write(raw)
        fixtures.append((name, kind))

    write("dynamic.vhdx", make_vhdx(data, fixed=False), data, "vhdx")
    write("fixed.vhdx", make_vhdx(data, fixed=True), data, "vhdx")
    write("dynamic-4k.vhdx", make_vhdx(data, sector_size=4096), data, "vhdx")

    parent = data
    child = bytearray(parent)
    # block 1: fully present, brand new content
    child[1 * MB:2 * MB] = pattern_block(7, MB)
    # block 2: partial - overwrite a few sectors only
    for s in (0, 1, 2, 77, 2047):
        so = 2 * MB + s * 512
        child[so:so + 512] = pattern_block(9 + s, 512)[:512]
    write("parent.vhdx", make_vhdx(parent), parent, "vhdx")
    write("child.vhdx", make_vhdx_diff(parent, bytes(child), "parent.vhdx",
                                       full_blocks=(1,), partial_blocks=(2,)),
          bytes(child), "diff")

    # Legacy VHD dynamic (2 MiB blocks, second block all zero -> unallocated).
    vhd_data = block(3, 2 * MB) + bytes(2 * MB)
    write("legacy-dynamic.vhd", make_vhd_dynamic(vhd_data), vhd_data, "vhdx")

    # GPT disk wrapped in a fixed VHDX, for the partition parser test.
    gpt = make_gpt_disk()
    write("gpt.vhdx", make_vhdx(gpt, fixed=True), gpt, "gpt")

    with open(os.path.join(outdir, "fixtures.txt"), "w") as f:
        for name, kind in fixtures:
            f.write("%s %s\n" % (name, kind))
    print("wrote %d fixtures to %s" % (len(fixtures), outdir))


if __name__ == "__main__":
    main(sys.argv[1] if len(sys.argv) > 1 else "fixtures")
