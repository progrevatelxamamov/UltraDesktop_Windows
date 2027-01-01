#!/usr/bin/env python3
"""Read (and if necessary repair) the ESP GUIDs of a GPT disk image.

The partition whose GUID limine.conf / the kernel root resolution
need is the root ext4 partition (GPT entry number, default 3); other
entries are left alone apart from the entries CRC recomputation.

Prints DISK_GUID=... and PART_GUID=... lines for shell `eval`.
A GUID can still be all-zero inside a syntactically valid GPT (broken
sgdisk builds, or a table written by other means); limine.conf would
then get the unset placeholders and the kernel could not find the root
by GUID. A missing GPT header is an error, not something to paper over.
If a GUID is zero,
a fresh one is generated and written back with corrected GPT CRCs
(header CRC32 and partition-array CRC32), so the image stays valid.

Usage: gpt_guids.py IMAGE [PARTNUM]
"""

import os
import struct
import sys
import uuid
import zlib

ZERO = uuid.UUID(int=0)


def main():
    if len(sys.argv) not in (2, 3):
        print("usage: gpt_guids.py IMAGE [PARTNUM]", file=sys.stderr)
        return 2
    path = sys.argv[1]
    partnum = int(sys.argv[2]) if len(sys.argv) == 3 else 3
    if partnum < 1:
        print("PARTNUM must be >= 1", file=sys.stderr)
        return 2
    with open(path, "r+b") as f:
        f.seek(512)
        hdr = bytearray(f.read(512))
        if len(hdr) < 92 or hdr[0:8] != b"EFI PART":
            print("not a GPT image (missing EFI PART header)", file=sys.stderr)
            return 1
        hsize = struct.unpack_from("<I", hdr, 12)[0] or 92
        entries_lba = struct.unpack_from("<Q", hdr, 72)[0] or 2
        n_entries = struct.unpack_from("<I", hdr, 80)[0] or 128
        entry_size = struct.unpack_from("<I", hdr, 84)[0] or 128

        disk_guid = uuid.UUID(bytes_le=bytes(hdr[56:72]))
        f.seek(entries_lba * 512)
        ent = bytearray(f.read(n_entries * entry_size))
        if len(ent) < 32:
            print("GPT entry array truncated", file=sys.stderr)
            return 1
        pofs = (partnum - 1) * entry_size
        if pofs + 32 > len(ent):
            print("partition entry out of range", file=sys.stderr)
            return 1
        part_guid = uuid.UUID(bytes_le=bytes(ent[pofs + 16:pofs + 32]))

        changed = False
        if disk_guid == ZERO:
            disk_guid = uuid.uuid4()
            hdr[56:72] = disk_guid.bytes_le
            changed = True
        if part_guid == ZERO:
            part_guid = uuid.uuid4()
            ent[pofs + 16:pofs + 32] = part_guid.bytes_le
            changed = True

        if changed:
            ecrc = zlib.crc32(bytes(ent)) & 0xFFFFFFFF
            struct.pack_into("<I", hdr, 88, ecrc)
            struct.pack_into("<I", hdr, 16, 0)
            hcrc = zlib.crc32(bytes(hdr[:hsize])) & 0xFFFFFFFF
            struct.pack_into("<I", hdr, 16, hcrc)
            f.seek(512)
            f.write(bytes(hdr))
            f.seek(entries_lba * 512)
            f.write(bytes(ent))
            f.flush()
            os.fsync(f.fileno())

    print(f"DISK_GUID={disk_guid}")
    print(f"PART_GUID={part_guid}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
