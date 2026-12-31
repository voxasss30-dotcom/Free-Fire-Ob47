#!/usr/bin/env python3
"""
Extract and inspect the real PSP executable (BOOT.BIN / EBOOT.BIN) from a
supplied directory containing either a .iso image or a raw ELF/BIN file.

Does NOT fabricate offsets, NIDs, or decrypt keys.
Fails explicitly if the executable is still encrypted (~PSP / PBP encrypted).
"""

from __future__ import annotations

import os
import shutil
import struct
import sys
from pathlib import Path

SECTOR_SIZE = 2048
ELF_MAGIC = b"\x7fELF"
PSP_ENC_MAGIC = b"~PSP"
PBP_MAGIC = b"\x00PBP"


def read_iso_entry(iso_fh, lba: int, size: int) -> bytes:
    iso_fh.seek(lba * SECTOR_SIZE)
    return iso_fh.read(size)


def parse_directory_records(iso_fh, lba: int, size: int) -> list[tuple[str, int, int, bool]]:
    data = read_iso_entry(iso_fh, lba, size)
    entries: list[tuple[str, int, int, bool]] = []
    pos = 0
    while pos < len(data):
        rec_len = data[pos]
        if rec_len == 0:
            # Advance to next 2048-byte sector boundary
            next_sector = ((pos // SECTOR_SIZE) + 1) * SECTOR_SIZE
            if next_sector >= len(data):
                break
            pos = next_sector
            continue
        if pos + rec_len > len(data):
            break
        extent_lba = struct.unpack_from("<I", data, pos + 2)[0]
        data_len = struct.unpack_from("<I", data, pos + 10)[0]
        flags = data[pos + 25]
        is_dir = bool(flags & 0x02)
        name_len = data[pos + 32]
        raw_name = data[pos + 33 : pos + 33 + name_len]
        if raw_name in (b"\x00", b"\x01"):
            pos += rec_len
            continue
        name = raw_name.decode("ascii", errors="ignore")
        if ";" in name:
            name = name.split(";", 1)[0]
        entries.append((name, extent_lba, data_len, is_dir))
        pos += rec_len
    return entries


def find_iso_file(iso_path: Path, target_parts: list[str]) -> tuple[int, int] | None:
    with iso_path.open("rb") as fh:
        # Check Primary Volume Descriptor starting at sector 16
        fh.seek(16 * SECTOR_SIZE)
        pvd = fh.read(SECTOR_SIZE)
        if len(pvd) < SECTOR_SIZE or pvd[0] != 1 or pvd[1:6] != b"CD001":
            raise ValueError(f"Not a valid ISO9660 image: {iso_path}")
        root_rec = pvd[156 : 156 + 34]
        cur_lba = struct.unpack_from("<I", root_rec, 2)[0]
        cur_size = struct.unpack_from("<I", root_rec, 10)[0]

        for idx, part in enumerate(target_parts):
            want_upper = part.upper()
            entries = parse_directory_records(fh, cur_lba, cur_size)
            match = next((e for e in entries if e[0].upper() == want_upper), None)
            if match is None:
                return None
            _, cur_lba, cur_size, is_dir = match
            is_last = idx == len(target_parts) - 1
            if not is_last and not is_dir:
                return None
            if is_last and is_dir:
                return None
        return cur_lba, cur_size


def copy_iso_range(iso_path: Path, lba: int, size: int, out_path: Path) -> None:
    with iso_path.open("rb") as src, out_path.open("wb") as dst:
        src.seek(lba * SECTOR_SIZE)
        remaining = size
        chunk_size = 1024 * 1024
        while remaining > 0:
            chunk = src.read(min(chunk_size, remaining))
            if not chunk:
                raise IOError(f"Unexpected EOF extracting {out_path}")
            dst.write(chunk)
            remaining -= len(chunk)


def extract_elf_from_pbp(pbp_path: Path, out_path: Path) -> bool:
    data = pbp_path.read_bytes()
    if len(data) < 0x28 or data[:4] != PBP_MAGIC:
        return False
    # PBP header table: 8 uint32 offsets (PARAM.SFO, ICON0, ICON1, PIC0, PIC1, SND0, DATA.PSP, DATA.PSAR)
    data_psp_offset = struct.unpack_from("<I", data, 0x20)[0]
    data_psar_offset = struct.unpack_from("<I", data, 0x24)[0]
    if data_psp_offset >= len(data):
        return False
    end = data_psar_offset if data_psar_offset > data_psp_offset else len(data)
    payload = data[data_psp_offset:end]
    if payload[:4] == ELF_MAGIC:
        out_path.write_bytes(payload)
        return True
    if payload[:4] == PSP_ENC_MAGIC:
        raise RuntimeError(
            "DATA.PSP inside EBOOT.BIN is encrypted (~PSP). "
            "Provide a decrypted BOOT.BIN or decrypted ELF."
        )
    return False


def describe_elf(elf_path: Path) -> None:
    header = elf_path.read_bytes()[:64]
    if len(header) < 52 or header[:4] != ELF_MAGIC:
        raise RuntimeError(f"File is not a valid ELF binary: {elf_path}")
    e_type, e_machine, e_version, e_entry, e_phoff, e_shoff = struct.unpack_from(
        "<HHIIII", header, 16
    )
    e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx = struct.unpack_from(
        "<HHHHHH", header, 40
    )
    print("=== Verified Decrypted PSP ELF ===")
    print(f"Path       : {elf_path}")
    print(f"Size       : {elf_path.stat().st_size} bytes")
    print(f"e_type     : 0x{e_type:04X}")
    print(f"e_machine  : 0x{e_machine:04X} (expected 0x0008 for MIPS/Allegrex)")
    print(f"e_entry    : 0x{e_entry:08X}")
    print(f"phnum/shnum: {e_phnum} / {e_shnum}")
    if e_machine != 0x0008:
        print(
            f"WARNING: e_machine is 0x{e_machine:04X}, expected 0x0008 (EM_MIPS).",
            file=sys.stderr,
        )


def main() -> int:
    if len(sys.argv) < 3:
        print(
            f"Usage: {sys.argv[0]} <input_dir> <output_dir> [--allow-encrypted]\n"
            f"       {sys.argv[0]} --verify-elf <elf_path>",
            file=sys.stderr,
        )
        return 2

    if sys.argv[1] == "--verify-elf":
        describe_elf(Path(sys.argv[2]))
        return 0

    allow_encrypted = "--allow-encrypted" in sys.argv[3:]
    input_dir = Path(sys.argv[1])
    output_dir = Path(sys.argv[2])
    output_dir.mkdir(parents=True, exist_ok=True)
    final_elf = output_dir / "GAME_DECRYPTED.ELF"

    files = sorted(p for p in input_dir.rglob("*") if p.is_file())
    if not files:
        print(f"ERROR: No files found in {input_dir}", file=sys.stderr)
        return 1

    # 1. Direct decrypted ELF / BOOT.BIN / EBOOT.BIN check
    for candidate in files:
        head = candidate.open("rb").read(4)
        if head == ELF_MAGIC:
            shutil.copy2(candidate, final_elf)
            describe_elf(final_elf)
            return 0
        if head == PBP_MAGIC:
            if extract_elf_from_pbp(candidate, final_elf):
                describe_elf(final_elf)
                return 0

    # 2. ISO9660 extraction
    iso_candidates = [p for p in files if p.suffix.lower() == ".iso"]
    if not iso_candidates:
        for p in files:
            with p.open("rb") as fh:
                fh.seek(16 * SECTOR_SIZE)
                pvd = fh.read(6)
                if len(pvd) == 6 and pvd[0] == 1 and pvd[1:6] == b"CD001":
                    iso_candidates.append(p)

    encrypted_eboot: Path | None = None
    for iso_path in iso_candidates:
        print(f"Inspecting ISO9660 image: {iso_path}")
        for rel in (
            ["PSP_GAME", "SYSDIR", "BOOT.BIN"],
            ["PSP_GAME", "SYSDIR", "EBOOT.BIN"],
            ["PSP_GAME", "SYSDIR", "OPNSSMP.BIN"],
        ):
            loc = find_iso_file(iso_path, rel)
            if loc is None:
                continue
            lba, size = loc
            out_raw = output_dir / rel[-1]
            print(f"Extracting {'/'.join(rel)} (LBA={lba}, size={size} bytes)")
            copy_iso_range(iso_path, lba, size, out_raw)
            magic = out_raw.open("rb").read(4)
            print(f"  -> magic={magic!r} (hex={magic.hex()})")
            if magic == ELF_MAGIC:
                shutil.copy2(out_raw, final_elf)
                describe_elf(final_elf)
                return 0
            if magic == PBP_MAGIC:
                if extract_elf_from_pbp(out_raw, final_elf):
                    describe_elf(final_elf)
                    return 0
            if magic == PSP_ENC_MAGIC:
                print(
                    f"NOTE: {rel[-1]} is encrypted (~PSP).",
                    file=sys.stderr,
                )
                if rel[-1].upper() == "EBOOT.BIN":
                    encrypted_eboot = out_raw

    if allow_encrypted and encrypted_eboot is not None:
        print(f"ENCRYPTED_EBOOT={encrypted_eboot}")
        return 0

    print(
        "ERROR: Could not locate a decrypted ELF executable (\\x7fELF). "
        "Retail PSP UMDs often keep BOOT.BIN zeroed and EBOOT.BIN encrypted (~PSP). "
        "Please supply a decrypted BOOT.BIN or decrypted ELF in your GitHub Release.",
        file=sys.stderr,
    )
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
