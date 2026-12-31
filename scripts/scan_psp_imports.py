#!/usr/bin/env python3
"""
scan_psp_imports.py

Extracts REAL PSP module metadata (SceModuleInfo) and import library tables
(SceLibraryStubTable: library names, NIDs, stub addresses) directly from a decrypted
PSP ELF/PRX binary even when ELF section names have been stripped.

Follows the standard PSP ELF/PRX specification (p_paddr points to SceModuleInfo).
Contains ZERO hardcoded game addresses, offsets, or fabricated NIDs.

Outputs:
  - <analysis_dir>/psp_real_imports.csv   (library,nid,name,stub_address)
  - <analysis_dir>/psp_real_imports.json  (module info + full library/NID list)
  - <analysis_dir>/psprecomp_runtime_api.txt (public header excerpt from PSPRecomp for exact wiring)
"""

from __future__ import annotations

import csv
import json
import pathlib
import struct
import sys

EM_MIPS = 8
PT_LOAD = 1
ET_PRX = 0xFFA0


def read_cstr(buf: bytes, offset: int, max_len: int = 128) -> str:
    if offset < 0 or offset >= len(buf):
        return ""
    end = buf.find(b"\x00", offset, min(len(buf), offset + max_len))
    if end == -1:
        end = min(len(buf), offset + max_len)
    raw = buf[offset:end]
    try:
        s = raw.decode("ascii")
    except UnicodeDecodeError:
        return ""
    if not s or not all(32 <= ord(c) < 127 for c in s):
        return ""
    return s


def parse_elf_phdrs(buf: bytes) -> tuple[int, int, list[dict]]:
    if len(buf) < 52 or buf[:4] != b"\x7fELF":
        raise ValueError("Input is not a valid ELF file")
    ei_class, ei_data = buf[4], buf[5]
    if ei_class != 1 or ei_data != 1:
        raise ValueError(f"Expected 32-bit little-endian ELF (got class={ei_class}, data={ei_data})")
    e_type, e_machine, _e_ver, e_entry, e_phoff, _e_shoff, _e_flags, _e_ehsize, e_phentsize, e_phnum = (
        struct.unpack_from("<HHIIIIIHHH", buf, 16)
    )
    if e_machine != EM_MIPS:
        raise ValueError(f"Expected EM_MIPS (8), got {e_machine}")

    phdrs: list[dict] = []
    for i in range(e_phnum):
        off = e_phoff + i * e_phentsize
        p_type, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_flags, p_align = struct.unpack_from(
            "<IIIIIIII", buf, off
        )
        phdrs.append(
            {
                "index": i,
                "type": p_type,
                "offset": p_offset,
                "vaddr": p_vaddr,
                "paddr": p_paddr,
                "filesz": p_filesz,
                "memsz": p_memsz,
                "flags": p_flags,
                "align": p_align,
            }
        )
    return e_type, e_entry, phdrs


def vaddr_to_file_offset(addr: int, phdrs: list[dict], load_base: int) -> int | None:
    """Map either relative vaddr or relocated runtime address (load_base + vaddr) to file offset."""
    candidates = [addr]
    if addr >= load_base:
        candidates.append(addr - load_base)
    for cand in candidates:
        for ph in phdrs:
            if ph["type"] != PT_LOAD:
                continue
            start = ph["vaddr"]
            end = start + ph["filesz"]
            if start <= cand < end:
                return ph["offset"] + (cand - start)
    return None


def looks_like_module_info(buf: bytes, foff: int, phdrs: list[dict], load_base: int) -> dict | None:
    if foff < 0 or foff + 0x34 > len(buf):
        return None
    modattr, ver_minor, ver_major = struct.unpack_from("<HBB", buf, foff)
    modname_raw = buf[foff + 4 : foff + 32]
    nul = modname_raw.find(b"\x00")
    if nul <= 0:
        return None
    try:
        modname = modname_raw[:nul].decode("ascii")
    except UnicodeDecodeError:
        return None
    if not (2 <= len(modname) <= 27 and all(32 <= ord(c) < 127 for c in modname)):
        return None

    gp, ent_top, ent_end, stub_top, stub_end = struct.unpack_from("<IIIII", buf, foff + 0x20)
    if stub_top == 0 or stub_end <= stub_top:
        return None
    span = stub_end - stub_top
    if span > 0x4000 or span % 4 != 0:
        return None

    stub_top_foff = vaddr_to_file_offset(stub_top, phdrs, load_base)
    if stub_top_foff is None or stub_top_foff + 20 > len(buf):
        return None

    # Validate first stub entry looks plausible
    libname_ptr, _ver, _attr, entry_len, _vcount, stub_count, nid_ptr, fn_ptr = struct.unpack_from(
        "<IHHBBHII", buf, stub_top_foff
    )
    if entry_len not in (5, 6) or stub_count == 0 or stub_count > 512:
        return None
    libname_foff = vaddr_to_file_offset(libname_ptr, phdrs, load_base)
    if libname_foff is None:
        return None
    libname = read_cstr(buf, libname_foff, 64)
    if not libname:
        return None

    return {
        "file_offset": foff,
        "modattribute": modattr,
        "version": f"{ver_major}.{ver_minor}",
        "modname": modname,
        "gp_value": gp,
        "ent_top": ent_top,
        "ent_end": ent_end,
        "stub_top": stub_top,
        "stub_end": stub_end,
    }


def parse_imports(buf: bytes, modinfo: dict, phdrs: list[dict], load_base: int) -> list[dict]:
    stub_top = modinfo["stub_top"]
    stub_end = modinfo["stub_end"]
    cur_addr = stub_top
    libs: list[dict] = []

    while cur_addr < stub_end:
        foff = vaddr_to_file_offset(cur_addr, phdrs, load_base)
        if foff is None or foff + 20 > len(buf):
            break
        libname_ptr, version, attr, entry_len, vstub_count, stub_count, nid_ptr, stub_ptr = (
            struct.unpack_from("<IHHBBHII", buf, foff)
        )
        if entry_len < 5:
            # Handle rare zero/padding gaps safely
            cur_addr += 20
            continue
        struct_bytes = entry_len * 4
        libname_foff = vaddr_to_file_offset(libname_ptr, phdrs, load_base)
        libname = read_cstr(buf, libname_foff, 64) if libname_foff is not None else ""
        nid_foff = vaddr_to_file_offset(nid_ptr, phdrs, load_base)

        entries: list[dict] = []
        if nid_foff is not None:
            for idx in range(stub_count):
                if nid_foff + (idx + 1) * 4 > len(buf):
                    break
                (nid,) = struct.unpack_from("<I", buf, nid_foff + idx * 4)
                raw_stub_addr = stub_ptr + idx * 8
                runtime_stub_addr = raw_stub_addr if raw_stub_addr >= load_base else (load_base + raw_stub_addr)
                entries.append(
                    {
                        "nid": f"0x{nid:08X}",
                        "stub_address": f"0x{runtime_stub_addr:08X}",
                    }
                )

        if libname:
            libs.append(
                {
                    "library": libname,
                    "version": f"0x{version:04X}",
                    "attribute": f"0x{attr:04X}",
                    "entry_bytes": struct_bytes,
                    "stub_count": stub_count,
                    "vstub_count": vstub_count,
                    "imports": entries,
                }
            )
        cur_addr += struct_bytes

    return libs


def dump_psprecomp_runtime_api(psprecomp_dir: pathlib.Path, out_path: pathlib.Path) -> None:
    lines: list[str] = ["=== PSPRecomp runtime / generated headers API excerpt ==="]
    inc_dir = psprecomp_dir / "include"
    if inc_dir.exists():
        for h in sorted(inc_dir.rglob("*.hpp")) + sorted(inc_dir.rglob("*.h")):
            lines.append(f"\n--- {h.relative_to(psprecomp_dir)} ---")
            content = h.read_text(encoding="utf-8", errors="replace").splitlines()
            lines.extend(content[:220])
            if len(content) > 220:
                lines.append(f"... ({len(content) - 220} more lines)")
    out_path.write_text("\n".join(lines[:1800]) + "\n", encoding="utf-8")


def main() -> int:
    if len(sys.argv) < 3 or len(sys.argv) > 4:
        print(f"Usage: {sys.argv[0]} <decrypted_elf> <analysis_dir> [psprecomp_dir]", file=sys.stderr)
        return 2

    elf_path = pathlib.Path(sys.argv[1])
    analysis_dir = pathlib.Path(sys.argv[2])
    psprecomp_dir = pathlib.Path(sys.argv[3]) if len(sys.argv) == 4 else None
    analysis_dir.mkdir(parents=True, exist_ok=True)

    if psprecomp_dir and psprecomp_dir.exists():
        dump_psprecomp_runtime_api(psprecomp_dir, analysis_dir / "psprecomp_runtime_api.txt")

    buf = elf_path.read_bytes()
    e_type, e_entry, phdrs = parse_elf_phdrs(buf)

    # Read load_base from psp_report.json if present; fallback to standard PSP user base 0x08804000 for PRX
    load_base = 0x08804000 if e_type == ET_PRX else 0
    report_path = analysis_dir / "psp_report.json"
    if report_path.exists():
        try:
            rep = json.loads(report_path.read_text(encoding="utf-8"))
            if "load_base" in rep:
                load_base = int(rep["load_base"], 16)
        except Exception:
            pass

    modinfo: dict | None = None
    # Method 1 (exact PSP ELF spec): p_paddr of first PT_LOAD holds file offset (or masked vaddr) of .rodata.sceModuleInfo
    for ph in phdrs:
        if ph["type"] != PT_LOAD:
            continue
        paddr = ph["paddr"]
        if paddr == 0:
            continue
        for candidate_foff in (paddr & 0x7FFFFFFF, ph["offset"] + (paddr & 0x7FFFFFFF)):
            cand = looks_like_module_info(buf, candidate_foff, phdrs, load_base)
            if cand is not None:
                modinfo = cand
                break
        if modinfo is not None:
            break

    # Method 2 (fallback): scan 4-byte aligned offsets in first PT_LOAD segment
    if modinfo is None:
        for ph in phdrs:
            if ph["type"] != PT_LOAD:
                continue
            start = ph["offset"]
            end = min(len(buf) - 0x34, ph["offset"] + ph["filesz"])
            for foff in range(start, end, 4):
                cand = looks_like_module_info(buf, foff, phdrs, load_base)
                if cand is not None:
                    modinfo = cand
                    break
            if modinfo is not None:
                break

    csv_path = analysis_dir / "psp_real_imports.csv"
    json_path = analysis_dir / "psp_real_imports.json"

    if modinfo is None:
        print("WARNING: Could not locate SceModuleInfo in ELF.", file=sys.stderr)
        csv_path.write_text("library,nid,name,stub_address\n", encoding="utf-8")
        json_path.write_text(
            json.dumps({"found": False, "load_base": f"0x{load_base:08X}", "libraries": []}, indent=2) + "\n",
            encoding="utf-8",
        )
        return 0

    libs = parse_imports(buf, modinfo, phdrs, load_base)
    total_nids = sum(len(lib["imports"]) for lib in libs)

    with csv_path.open("w", newline="", encoding="utf-8") as cf:
        writer = csv.writer(cf)
        writer.writerow(["library", "nid", "name", "stub_address"])
        for lib in libs:
            for item in lib["imports"]:
                writer.writerow([lib["library"], item["nid"], "", item["stub_address"]])

    report = {
        "found": True,
        "load_base": f"0x{load_base:08X}",
        "entry_runtime": f"0x{(e_entry if e_entry >= load_base else load_base + e_entry):08X}",
        "module": {
            "name": modinfo["modname"],
            "version": modinfo["version"],
            "modattribute": f"0x{modinfo['modattribute']:04X}",
            "file_offset": f"0x{modinfo['file_offset']:08X}",
            "gp_value": f"0x{modinfo['gp_value']:08X}",
            "ent_top": f"0x{modinfo['ent_top']:08X}",
            "ent_end": f"0x{modinfo['ent_end']:08X}",
            "stub_top": f"0x{modinfo['stub_top']:08X}",
            "stub_end": f"0x{modinfo['stub_end']:08X}",
        },
        "library_count": len(libs),
        "total_imports": total_nids,
        "libraries": libs,
    }
    json_path.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")

    print(
        f"=== scan_psp_imports.py ===\n"
        f"Module: '{modinfo['modname']}' v{modinfo['version']} "
        f"(attr=0x{modinfo['modattribute']:04X}, file_off=0x{modinfo['file_offset']:08X})\n"
        f"Stub table: 0x{modinfo['stub_top']:08X} .. 0x{modinfo['stub_end']:08X}\n"
        f"Found {len(libs)} import library(ies), {total_nids} real NID stub(s):"
    )
    for lib in libs:
        print(f"  - {lib['library']} ({len(lib['imports'])} stubs)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
