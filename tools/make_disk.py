#!/usr/bin/env python3
"""Builds the disk image the device S3 serves over mass storage: an MBR with one FAT32
partition holding a single file, KERNEL.IMG. Written with no system tools (no mkfs/mtools).

  python3 tools/make_disk.py KERNEL.IMG out.bin       build out.bin (the prefix the device stores)
  python3 tools/make_disk.py --check out.bin KERNEL.IMG   read out.bin back and compare

Layout (LBA, from the start of the disk):
  0        MBR, one partition entry: type 0x0C (FAT32 LBA), start PART_START
  PART_START  FAT32 boot sector (BPB), FSInfo at +1, reserved sectors to +31
  +32      FAT copy 1, then FAT copy 2
  DATA     cluster 2 = root directory, clusters 3.. = KERNEL.IMG (4 KB clusters)

The file is stored from cluster 3 on, so the stored prefix ends just after the kernel. Blocks past
it read as zeros on the device. Only the prefix is uploaded (bridge 'load').
"""

import struct
import sys

SECTOR = 512
PART_START = 63              # partition start LBA (classic CHS alignment; fits the 1 MB device buffer)
RESERVED = 32
SPC = 8                      # sectors per cluster: 4 KB
CLUSTERS = 65527             # FAT32 needs at least 65525 clusters
NUM_FATS = 2
MAX_FILE_BYTES = 512 * 1024  # room for the kernel in the stored prefix (the device buffer is 1 MB)


def geometry():
    """(fat sectors, partition sectors, data start in partition sectors)."""
    fat_sectors = -(-(CLUSTERS + 2) // (SECTOR // 4))
    data_start = RESERVED + NUM_FATS * fat_sectors
    part_sectors = data_start + CLUSTERS * SPC
    return fat_sectors, part_sectors, data_start


def fat32_bpb(fat_sectors, part_sectors):
    bpb = bytearray(SECTOR)
    bpb[0:3] = b"\xEB\x58\x90"
    bpb[3:11] = b"MSDOS5.0"
    struct.pack_into("<HBHBHHBHHHI", bpb, 11,
                     SECTOR, SPC, RESERVED, NUM_FATS, 0, 0, 0xF8, 0, 63, 255, PART_START)
    struct.pack_into("<I", bpb, 32, part_sectors)     # total sectors 32
    struct.pack_into("<I", bpb, 36, fat_sectors)      # FAT size 32
    struct.pack_into("<HHI", bpb, 40, 0, 0, 2)        # ext flags, fs version, root cluster 2
    struct.pack_into("<HH", bpb, 48, 1, 0)            # FSInfo sector 1, no backup boot sector
    bpb[64] = 0x80                                    # drive number
    bpb[66] = 0x29                                    # extended boot signature
    struct.pack_into("<I", bpb, 67, 0x4B524E4C)       # volume id
    bpb[71:82] = b"KERNELDISK "
    bpb[82:90] = b"FAT32   "
    bpb[510:512] = b"\x55\xAA"
    return bpb


def fsinfo():
    s = bytearray(SECTOR)
    struct.pack_into("<I", s, 0, 0x41615252)
    struct.pack_into("<I", s, 484, 0x61417272)
    struct.pack_into("<I", s, 488, 0xFFFFFFFF)        # free clusters: unknown
    struct.pack_into("<I", s, 492, 0xFFFFFFFF)        # next free: unknown
    struct.pack_into("<I", s, 508, 0xAA550000)
    return s


def dir_entry(name11, attr, first_cluster, size):
    e = bytearray(32)
    e[0:11] = name11
    e[11] = attr
    struct.pack_into("<HHHH", e, 16, 0x0021, 0, 0x0021, 0x0021)  # cdate, ctime, adate, wdate: 1980-01-01 0:00
    struct.pack_into("<H", e, 20, first_cluster >> 16)
    struct.pack_into("<H", e, 26, first_cluster & 0xFFFF)
    struct.pack_into("<I", e, 28, size)
    return e


def build(kernel):
    """The stored prefix of the disk as bytes, with KERNEL.IMG in it."""
    if len(kernel) == 0 or len(kernel) > MAX_FILE_BYTES:
        raise SystemExit(f"KERNEL.IMG must be 1..{MAX_FILE_BYTES} bytes, got {len(kernel)}")
    fat_sectors, part_sectors, data_start = geometry()
    ncl = -(-len(kernel) // (SPC * SECTOR))           # clusters for the file
    first = 3
    last = first + ncl - 1

    # FAT: the entries of the used chain (file clusters, the root directory, the media entries)
    fat = bytearray(fat_sectors * SECTOR)
    struct.pack_into("<I", fat, 0, 0x0FFFFFF8)
    struct.pack_into("<I", fat, 4, 0x0FFFFFFF)
    struct.pack_into("<I", fat, 8, 0x0FFFFFFF)        # root directory: one cluster
    for c in range(first, last + 1):
        nxt = c + 1 if c < last else 0x0FFFFFFF
        struct.pack_into("<I", fat, c * 4, nxt)

    root = bytearray(SPC * SECTOR)
    root[0:32] = dir_entry(b"KERNELDISK ", 0x08, 0, 0)            # volume label
    root[32:64] = dir_entry(b"KERNEL  IMG", 0x20, first, len(kernel))

    disk = bytearray((PART_START + data_start + (last - 1) * SPC) * SECTOR)
    # MBR
    mbr = bytearray(SECTOR)
    entry = bytearray(16)
    entry[0] = 0x00
    entry[4] = 0x0C
    struct.pack_into("<II", entry, 8, PART_START, part_sectors)
    mbr[446:462] = entry
    mbr[510:512] = b"\x55\xAA"
    disk[0:SECTOR] = mbr
    # partition: boot sector, FSInfo, FATs, root directory, kernel clusters
    p = PART_START * SECTOR
    disk[p:p + SECTOR] = fat32_bpb(fat_sectors, part_sectors)
    disk[p + SECTOR:p + 2 * SECTOR] = fsinfo()
    for copy in range(NUM_FATS):
        s = p + (RESERVED + copy * fat_sectors) * SECTOR
        disk[s:s + len(fat)] = fat
    d = p + data_start * SECTOR                       # cluster 2 = root directory
    disk[d:d + len(root)] = root
    k = p + (data_start + (first - 2) * SPC) * SECTOR  # first kernel cluster
    disk[k:k + len(kernel)] = kernel
    end = k + ncl * SPC * SECTOR
    return bytes(disk[:end])


def check(image, kernel):
    """Reads the image back: MBR, BPB, FAT chain, root entry, and the file bytes."""
    mbr = image[0:SECTOR]
    assert mbr[510:512] == b"\x55\xAA", "MBR signature"
    ptype = mbr[446 + 4]
    pstart, psize = struct.unpack_from("<II", mbr, 446 + 8)
    assert ptype == 0x0C and pstart == PART_START, f"partition: type {ptype:#x} start {pstart}"
    fat_sectors, part_sectors, data_start = geometry()
    assert psize == part_sectors, "partition size"
    bpb = image[pstart * SECTOR:(pstart + 1) * SECTOR]
    bps, spc, res, nfat = struct.unpack_from("<HBHB", bpb, 11)
    fatsz, = struct.unpack_from("<I", bpb, 36)
    rootc, = struct.unpack_from("<I", bpb, 44)
    assert (bps, spc, res, nfat, fatsz, rootc) == (512, SPC, RESERVED, NUM_FATS, fat_sectors, 2), "BPB"
    assert bpb[82:90] == b"FAT32   ", "fs type"
    fat0 = image[(pstart + RESERVED) * SECTOR:(pstart + RESERVED + fat_sectors) * SECTOR]
    root = image[(pstart + data_start) * SECTOR:(pstart + data_start) * SECTOR + SPC * SECTOR]
    ent = root[32:64]
    assert ent[0:11] == b"KERNEL  IMG" and ent[11] == 0x20, "root entry name/attr"
    first = struct.unpack_from("<H", ent, 26)[0] | (struct.unpack_from("<H", ent, 20)[0] << 16)
    size, = struct.unpack_from("<I", ent, 28)
    assert size == len(kernel), f"file size {size} != {len(kernel)}"
    chain, c = [], first
    while True:
        chain.append(c)
        nxt, = struct.unpack_from("<I", fat0, c * 4)
        if nxt >= 0x0FFFFFF8:
            break
        assert nxt == c + 1, "chain is not contiguous (fine for this layout, but unexpected)"
        c = nxt
    off = (pstart + data_start + (first - 2) * SPC) * SECTOR
    data = image[off:off + size]
    assert data == kernel, "file bytes differ"
    return f"ok: partition at LBA {pstart}, size {part_sectors} sectors, KERNEL.IMG {size} bytes in {len(chain)} clusters"


def main(argv):
    if len(argv) == 4 and argv[1] == "--check":
        image = open(argv[2], "rb").read()
        kernel = open(argv[3], "rb").read()
        print(check(image, kernel))
        return 0
    if len(argv) != 3:
        print(__doc__)
        return 2
    kernel = open(argv[1], "rb").read()
    image = build(kernel)
    check(image, kernel)
    open(argv[2], "wb").write(image)
    _, part_sectors, _ = geometry()
    print(f"wrote {argv[2]}: {len(image)} bytes stored; disk {(PART_START + part_sectors) * SECTOR} bytes total")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
