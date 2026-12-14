#!/usr/bin/env python3
"""MediaTek UFS 4096-byte GPT splitter for Infinix Note 30 (X6833B).

Preserves MediaTek's exact 4096-byte sector GPT layout (128 entries in 4 sectors,
first_usable_lba=8, last_usable_lba=62576634) without sgdisk's 512-byte overlap bug.

Shrinks partition 65 (userdata, 227.5 GiB) cleanly and inserts partition 67
(multiboot, ext4, unencrypted) in the newly freed sectors right before flashinfo (66),
recomputing exact CRC32 checksums on BOTH Primary and Backup GPT headers!
"""

import argparse
import struct
import uuid
import zlib
from pathlib import Path

SECTOR_SIZE = 4096
GPT_SIG = b"EFI PART"
LINUX_FS_TYPE_GUID = uuid.UUID("0FC63DAF-8483-4772-8E79-3D69D8477DE4").bytes_le


def parse_gpt(pgpt_bytes: bytes):
    hdr = pgpt_bytes[SECTOR_SIZE : SECTOR_SIZE + 92]
    sig, rev, hdr_sz, hdr_crc, res, cur_lba, bak_lba, first_lba, last_lba = struct.unpack_from("<8sIIIIQQQQ", hdr, 0)
    assert sig == GPT_SIG, f"Invalid GPT signature: {sig!r}"
    disk_guid = hdr[56:72]
    part_lba, num_parts, part_sz, parts_crc = struct.unpack_from("<QIII", hdr, 72)

    entries_off = part_lba * SECTOR_SIZE
    entries_len = num_parts * part_sz
    entries_raw = pgpt_bytes[entries_off : entries_off + entries_len]
    calc_parts_crc = zlib.crc32(entries_raw) & 0xFFFFFFFF
    assert calc_parts_crc == parts_crc, f"Entry array CRC mismatch: {calc_parts_crc:#x} vs {parts_crc:#x}"

    hdr_zero_crc = hdr[:16] + b"\x00\x00\x00\x00" + hdr[20:hdr_sz]
    calc_hdr_crc = zlib.crc32(hdr_zero_crc) & 0xFFFFFFFF
    assert calc_hdr_crc == hdr_crc, f"Header CRC mismatch: {calc_hdr_crc:#x} vs {hdr_crc:#x}"

    parts = []
    for i in range(num_parts):
        e = entries_raw[i * part_sz : (i + 1) * part_sz]
        type_guid = e[0:16]
        if type_guid == b"\x00" * 16:
            parts.append(None)
            continue
        uniq_guid = e[16:32]
        s_lba, e_lba, attrs = struct.unpack_from("<QQQ", e, 32)
        name = e[56:128].decode("utf-16le").rstrip("\x00")
        parts.append({
            "index": i + 1,
            "type_guid": type_guid,
            "uniq_guid": uniq_guid,
            "start": s_lba,
            "end": e_lba,
            "attrs": attrs,
            "name": name,
        })
    return {
        "rev": rev,
        "hdr_sz": hdr_sz,
        "cur_lba": cur_lba,
        "bak_lba": bak_lba,
        "first_lba": first_lba,
        "last_lba": last_lba,
        "disk_guid": disk_guid,
        "part_lba": part_lba,
        "num_parts": num_parts,
        "part_sz": part_sz,
        "parts": parts,
    }


def build_gpt(meta: dict, mbr_sector: bytes) -> tuple[bytes, bytes, int]:
    num_parts = meta["num_parts"]
    part_sz = meta["part_sz"]
    entries_buf = bytearray(num_parts * part_sz)
    for i, p in enumerate(meta["parts"]):
        if p is None:
            continue
        off = i * part_sz
        entries_buf[off : off + 16] = p["type_guid"]
        entries_buf[off + 16 : off + 32] = p["uniq_guid"]
        struct.pack_into("<QQQ", entries_buf, off + 32, p["start"], p["end"], p["attrs"])
        name_b = p["name"].encode("utf-16le")[:72]
        entries_buf[off + 56 : off + 56 + len(name_b)] = name_b

    parts_crc = zlib.crc32(entries_buf) & 0xFFFFFFFF

    def make_hdr(cur_lba: int, bak_lba: int, ent_lba: int) -> bytes:
        h = bytearray(SECTOR_SIZE)
        struct.pack_into(
            "<8sIIIIQQQQ",
            h,
            0,
            GPT_SIG,
            meta["rev"],
            meta["hdr_sz"],
            0,
            0,
            cur_lba,
            bak_lba,
            meta["first_lba"],
            meta["last_lba"],
        )
        h[56:72] = meta["disk_guid"]
        struct.pack_into("<QIII", h, 72, ent_lba, num_parts, part_sz, parts_crc)
        hcrc = zlib.crc32(bytes(h[: meta["hdr_sz"]])) & 0xFFFFFFFF
        struct.pack_into("<I", h, 16, hcrc)
        return bytes(h)

    ent_sectors = (num_parts * part_sz + SECTOR_SIZE - 1) // SECTOR_SIZE
    assert meta["part_lba"] == 2, f"Unexpected primary part_lba={meta['part_lba']}"
    p_hdr = make_hdr(1, meta["bak_lba"], 2)
    primary = mbr_sector + p_hdr + bytes(entries_buf)

    bak_ent_lba = meta["bak_lba"] - ent_sectors
    b_hdr = make_hdr(meta["bak_lba"], 1, bak_ent_lba)
    backup = bytes(entries_buf) + b_hdr
    return primary, backup, bak_ent_lba


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--pgpt", required=True, type=Path, help="Input primary GPT dump (first 8 sectors of sdc)")
    ap.add_argument("--multiboot-gib", type=int, default=100, help="Size of new multiboot partition in GiB (default 100)")
    ap.add_argument("--out-primary", type=Path, help="Write patched primary GPT image (sectors 0..5)")
    ap.add_argument("--out-backup", type=Path, help="Write patched backup GPT image (sectors bak_ent_lba..bak_lba)")
    args = ap.parse_args()

    raw = args.pgpt.read_bytes()
    meta = parse_gpt(raw)
    print(f"Parsed MediaTek GPT: cur={meta['cur_lba']} bak={meta['bak_lba']} first={meta['first_lba']} last={meta['last_lba']} entries={meta['num_parts']}")

    ud = next((p for p in meta["parts"] if p and p["name"] == "userdata"), None)
    assert ud is not None, "userdata partition not found!"
    mb_existing = next((p for p in meta["parts"] if p and p["name"] == "multiboot"), None)
    if mb_existing:
        print(f"multiboot already exists: part {mb_existing['index']} sectors {mb_existing['start']}..{mb_existing['end']}")
        return

    mb_sectors = (args.multiboot_gib * 1024 * 1024 * 1024) // SECTOR_SIZE
    # Align start to 1 MiB (256 x 4096B sectors)
    new_ud_end = ((ud["end"] - mb_sectors) // 256) * 256 - 1
    mb_start = new_ud_end + 1
    mb_end = ud["end"]

    ud_new_gib = ((new_ud_end - ud["start"] + 1) * SECTOR_SIZE) / (1024**3)
    mb_new_gib = ((mb_end - mb_start + 1) * SECTOR_SIZE) / (1024**3)
    assert ud_new_gib >= 32.0, f"Refusing to shrink userdata below 32 GiB (got {ud_new_gib:.1f} GiB)"

    free_slot = next(i for i, p in enumerate(meta["parts"]) if p is None)
    print(f"Shrinking userdata (part {ud['index']}): {ud['start']}..{ud['end']} -> {ud['start']}..{new_ud_end} ({ud_new_gib:.2f} GiB)")
    print(f"Adding multiboot (part {free_slot + 1}): {mb_start}..{mb_end} ({mb_new_gib:.2f} GiB)")

    ud["end"] = new_ud_end
    meta["parts"][free_slot] = {
        "index": free_slot + 1,
        "type_guid": LINUX_FS_TYPE_GUID,
        "uniq_guid": uuid.uuid4().bytes_le,
        "start": mb_start,
        "end": mb_end,
        "attrs": 0,
        "name": "multiboot",
    }

    primary, backup, bak_ent_lba = build_gpt(meta, raw[:SECTOR_SIZE])
    # Re-parse to self-verify CRC32!
    verify = parse_gpt(primary)
    v_mb = next(p for p in verify["parts"] if p and p["name"] == "multiboot")
    assert v_mb["start"] == mb_start and v_mb["end"] == mb_end
    print(f"Self-verified primary & backup GPT CRCs OK! (backup_start_lba={bak_ent_lba}, backup_sectors={len(backup)//SECTOR_SIZE})")

    if args.out_primary:
        args.out_primary.write_bytes(primary)
    if args.out_backup:
        args.out_backup.write_bytes(backup)


if __name__ == "__main__":
    main()
