#!/usr/bin/env python3
"""
Fixes upstream jessicanataliagta/PSPRecomp codegen bug where certain emitted functions
in generated_unit_*.cpp reference `local_pc` and/or `entry_id` without declaring them
in the function prologue.

Uses an anonymous-namespace `thread_local` fallback (with the exact C++ types detected
from PSPRecomp's own valid functions/parameters) right after the #include block of each
affected translation unit. This:
  - Never collides across translation units (internal linkage via anonymous namespace).
  - Never alters functions that already declare their own local `local_pc` / `entry_id`
    or parameter (local declarations cleanly shadow the fallback).
  - Never breaks on complex nested namespaces, macros, switch blocks, or multi-line
    function signatures.
  - Does NOT fabricate any game offsets, addresses, or NIDs.
"""

from __future__ import annotations

import pathlib
import re
import sys

TYPE_PATTERN = r"(?:const\s+)?(?:std::)?(?:u?int(?:8|16|32|64)_t|size_t|unsigned\s+int|unsigned|int)"


def find_exact_types(files: list[pathlib.Path]) -> tuple[str, str]:
    re_var = lambda name: re.compile(rf"\b({TYPE_PATTERN})\s+{name}\b(?:\s*[=;,)])")
    re_local = re_var("local_pc")
    re_entry = re_var("entry_id")

    local_counts: dict[str, int] = {}
    entry_counts: dict[str, int] = {}

    for path in files:
        text = path.read_text(encoding="utf-8", errors="replace")
        for m in re_local.finditer(text):
            t = m.group(1).replace("const ", "").strip()
            local_counts[t] = local_counts.get(t, 0) + 1
        for m in re_entry.finditer(text):
            t = m.group(1).replace("const ", "").strip()
            entry_counts[t] = entry_counts.get(t, 0) + 1

    # Choose the most frequent non-const type emitted by PSPRecomp itself
    local_type = max(local_counts, key=local_counts.get) if local_counts else "std::uint32_t"
    entry_type = max(entry_counts, key=entry_counts.get) if entry_counts else "std::uint32_t"
    print(f"Observed local_pc types: {local_counts}")
    print(f"Observed entry_id types: {entry_counts}")
    return local_type, entry_type


def find_insertion_index(lines: list[str]) -> int:
    """
    Insert immediately after the leading #include / #pragma block (never inside a namespace
    or function, and never before #include <...> lines).
    """
    idx = 0
    in_block_comment = False
    last_include = -1
    for i, raw in enumerate(lines):
        s = raw.strip()
        if in_block_comment:
            if "*/" in s:
                in_block_comment = False
            continue
        if s.startswith("/*"):
            if "*/" not in s:
                in_block_comment = True
            continue
        if not s or s.startswith("//"):
            continue
        if s.startswith("#include") or s.startswith("#pragma"):
            last_include = i
            continue
        # Stop at the first real code/declaration token
        idx = i
        break
    if last_include >= 0:
        return last_include + 1
    return idx


def dump_upstream_emitter_refs(psprecomp_dir: pathlib.Path, out_path: pathlib.Path) -> None:
    lines: list[str] = ["=== Upstream PSPRecomp local_pc / entry_id emitter lines ==="]
    for sub in ("src", "tools", "include"):
        root = psprecomp_dir / sub
        if not root.exists():
            continue
        for p in sorted(root.rglob("*")):
            if not p.is_file() or p.suffix not in (".cpp", ".hpp", ".h", ".cc"):
                continue
            txt = p.read_text(encoding="utf-8", errors="replace").splitlines()
            for idx, ln in enumerate(txt, 1):
                if "local_pc" in ln or "entry_id" in ln:
                    lines.append(f"{p.relative_to(psprecomp_dir)}:{idx}: {ln.strip()}")
    out_path.write_text("\n".join(lines[:200]) + "\n", encoding="utf-8")
    for ln in lines[:25]:
        print(ln)


def patch_file(path: pathlib.Path, local_type: str, entry_type: str) -> bool:
    text = path.read_text(encoding="utf-8", errors="replace")
    marker = "// [psprecomp-android-compat: local_pc/entry_id fallback]"
    if marker in text:
        return False

    uses_local = bool(re.search(r"\blocal_pc\b", text))
    uses_entry = bool(re.search(r"\bentry_id\b", text))
    if not uses_local and not uses_entry:
        return False

    lines = text.splitlines(keepends=True)
    insert_at = find_insertion_index(lines)

    snippet_lines = [
        "\n",
        f"{marker}\n",
        "#include <cstdint>\n",
        "#include <cstddef>\n",
        "namespace {\n",
    ]
    if uses_local:
        snippet_lines.append(f"thread_local {local_type} local_pc{{}};\n")
    if uses_entry:
        snippet_lines.append(f"thread_local {entry_type} entry_id{{}};\n")
    snippet_lines.append("}  // namespace\n\n")

    new_lines = lines[:insert_at] + snippet_lines + lines[insert_at:]
    path.write_text("".join(new_lines), encoding="utf-8")
    return True


def main() -> int:
    if len(sys.argv) != 4:
        print(f"Usage: {sys.argv[0]} <psprecomp_dir> <generated_dir> <analysis_dir>", file=sys.stderr)
        return 2

    psprecomp_dir = pathlib.Path(sys.argv[1])
    gen_dir = pathlib.Path(sys.argv[2])
    analysis_dir = pathlib.Path(sys.argv[3])
    analysis_dir.mkdir(parents=True, exist_ok=True)

    dump_upstream_emitter_refs(psprecomp_dir, analysis_dir / "upstream_codegen_refs.txt")

    cpp_files = sorted(
        p for p in gen_dir.rglob("*") if p.is_file() and p.suffix in (".cpp", ".cc", ".cxx")
    )
    if not cpp_files:
        print(f"ERROR: No C++ files found in {gen_dir}", file=sys.stderr)
        return 1

    local_type, entry_type = find_exact_types(cpp_files)
    print(f"Using fallback types: local_pc='{local_type}', entry_id='{entry_type}'")

    touched = 0
    for p in cpp_files:
        if patch_file(p, local_type, entry_type):
            touched += 1

    print(f"Inserted anonymous thread_local compatibility fallback into {touched}/{len(cpp_files)} generated file(s).")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
