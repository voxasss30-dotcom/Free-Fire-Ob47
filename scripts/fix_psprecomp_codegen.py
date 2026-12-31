#!/usr/bin/env python3
"""
Diagnostics & targeted compatibility fixer for upstream jessicanataliagta/PSPRecomp
generated C++ translation units.

Specifically detects and fixes functions emitted by psp_recomp --auto that reference
`local_pc` or `entry_id` without declaring them in the function prologue.
Does NOT fabricate game offsets, NIDs, or fake logic — extracts the exact declaration
syntax directly from PSPRecomp's own emitted valid functions.
"""

from __future__ import annotations

import pathlib
import re
import sys


def strip_comments_and_strings(line: str) -> str:
    # Fast line-level scrubber adequate for PSPRecomp generated C++ units
    line = re.sub(r"//.*", "", line)
    line = re.sub(r'"(?:\\.|[^"\\])*"', '""', line)
    line = re.sub(r"'(?:\\.|[^'\\])*'", "''", line)
    return line


def find_sample_declarations(files: list[pathlib.Path]) -> tuple[str, str]:
    decl_local_pc = ""
    decl_entry_id = ""
    re_local = re.compile(r"^\s*((?:std::)?uint(?:32|64)_t|unsigned\s+int|int|auto)\s+local_pc\s*=")
    re_entry = re.compile(r"^\s*((?:std::)?uint(?:32|64)_t|unsigned\s+int|int|auto|const\s+char\*)\s+entry_id\s*=")
    for path in files:
        text = path.read_text(encoding="utf-8", errors="replace")
        for line in text.splitlines():
            if not decl_local_pc:
                m = re_local.match(line)
                if m:
                    decl_local_pc = m.group(1)
            if not decl_entry_id:
                m = re_entry.match(line)
                if m:
                    decl_entry_id = m.group(1)
            if decl_local_pc and decl_entry_id:
                return decl_local_pc, decl_entry_id
    return decl_local_pc or "std::uint32_t", decl_entry_id or "std::uint32_t"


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
    for ln in lines[:40]:
        print(ln)


def patch_generated_file(
    path: pathlib.Path,
    local_pc_type: str,
    entry_id_type: str,
    printed_sample: list[bool],
) -> tuple[int, int]:
    orig_lines = path.read_text(encoding="utf-8", errors="replace").splitlines(keepends=True)
    # Identify top-level brace blocks (function definitions inside namespace or global scope)
    # PSPRecomp units typically wrap functions in `namespace ... { void fn(...) { ... } }`.
    # Track brace depth relative to function scope cleanly.
    in_func_start: int | None = None
    in_func_depth = -1
    depth = 0
    ns_depth = 0
    in_namespace_header = False

    func_ranges: list[tuple[int, int]] = []  # (opening_brace_line_idx, closing_brace_line_idx)
    pending_ns = False
    pending_fn = False

    re_use_local = re.compile(r"\blocal_pc\b")
    re_use_entry = re.compile(r"\bentry_id\b")
    re_decl_local = re.compile(
        r"\b(?:(?:const\s+)?(?:std::)?(?:u?int(?:32|64)_t|size_t|unsigned\s+int|int|auto))\s+local_pc\b"
    )
    re_decl_entry = re.compile(
        r"\b(?:(?:const\s+)?(?:std::)?(?:u?int(?:32|64)_t|size_t|unsigned\s+int|int|auto))\s+entry_id\b"
    )

    for i, raw in enumerate(orig_lines):
        code = strip_comments_and_strings(raw)
        stripped = code.strip()
        if stripped.startswith("namespace ") or stripped == "namespace {":
            pending_ns = True
        elif "(" in code and ")" in code and not stripped.startswith(("if", "for", "while", "switch", "return")):
            if in_func_start is None and depth == ns_depth:
                pending_fn = True

        for ch in code:
            if ch == "{":
                depth += 1
                if pending_ns:
                    ns_depth = depth
                    pending_ns = False
                elif in_func_start is None and (depth == ns_depth + 1) and pending_fn:
                    in_func_start = i
                    in_func_depth = depth
                    pending_fn = False
                elif in_func_start is None and depth == ns_depth + 1:
                    # Handle multi-line function signatures where '(' was on a previous line
                    in_func_start = i
                    in_func_depth = depth
            elif ch == "}":
                if in_func_start is not None and depth == in_func_depth:
                    func_ranges.append((in_func_start, i))
                    in_func_start = None
                    in_func_depth = -1
                if depth == ns_depth and ns_depth > 0:
                    ns_depth -= 1
                depth = max(0, depth - 1)
                if depth == ns_depth:
                    pending_fn = False

    insertions: dict[int, list[str]] = {}
    patched_local = 0
    patched_entry = 0

    for start_idx, end_idx in func_ranges:
        body_lines = orig_lines[start_idx : end_idx + 1]
        # Build signature window strictly for THIS function (never leak into previous function body)
        sig_start = start_idx
        while sig_start > 0 and sig_start > start_idx - 8:
            prev_clean = strip_comments_and_strings(orig_lines[sig_start - 1])
            if "}" in prev_clean or ";" in prev_clean:
                break
            sig_start -= 1
        sig_window = "".join(orig_lines[sig_start : start_idx + 1])
        if re.search(r"\b(struct|class|enum|namespace)\b", sig_window):
            continue

        body_text = "".join(strip_comments_and_strings(l) for l in body_lines)
        uses_local = bool(re_use_local.search(body_text))
        uses_entry = bool(re_use_entry.search(body_text))
        if not uses_local and not uses_entry:
            continue

        has_local_decl = bool(re_decl_local.search(body_text)) or bool(re_decl_local.search(sig_window))
        has_entry_decl = bool(re_decl_entry.search(body_text)) or bool(re_decl_entry.search(sig_window))

        need_local = uses_local and not has_local_decl
        need_entry = uses_entry and not has_entry_decl
        if not need_local and not need_entry:
            continue

        if not printed_sample[0]:
            printed_sample[0] = True
            print(f"=== Sample undeclared local_pc/entry_id in {path.name} (func @{start_idx+1}..{end_idx+1}) ===")
            for k in range(max(0, start_idx - 1), min(len(orig_lines), start_idx + 18)):
                print(f"{k+1}: {orig_lines[k].rstrip()}")
            print("--- first usage ---")
            for k in range(start_idx, end_idx + 1):
                if "local_pc" in orig_lines[k] or "entry_id" in orig_lines[k]:
                    for m in range(max(start_idx, k - 2), min(end_idx + 1, k + 4)):
                        print(f"{m+1}: {orig_lines[m].rstrip()}")
                    break

        adds: list[str] = []
        if need_local:
            adds.append(f"    {local_pc_type} local_pc = 0;\n")
            patched_local += 1
        if need_entry:
            adds.append(f"    {entry_id_type} entry_id = 0;\n")
            patched_entry += 1
        insertions.setdefault(start_idx + 1, []).extend(adds)

    if not insertions:
        return 0, 0

    new_lines: list[str] = []
    for i, ln in enumerate(orig_lines):
        if i in insertions:
            new_lines.extend(insertions[i])
        new_lines.append(ln)
    path.write_text("".join(new_lines), encoding="utf-8")
    return patched_local, patched_entry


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

    local_pc_type, entry_id_type = find_sample_declarations(cpp_files)
    print(f"Detected PSPRecomp types: local_pc -> '{local_pc_type}', entry_id -> '{entry_id_type}'")

    total_local = 0
    total_entry = 0
    touched_files = 0
    printed_sample = [False]
    for p in cpp_files:
        pl, pe = patch_generated_file(p, local_pc_type, entry_id_type, printed_sample)
        if pl or pe:
            touched_files += 1
            total_local += pl
            total_entry += pe

    print(
        f"Patched {touched_files}/{len(cpp_files)} generated file(s): "
        f"declared local_pc={total_local}, entry_id={total_entry}"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
