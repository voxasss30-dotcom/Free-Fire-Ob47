#!/usr/bin/env python3
"""
Inspect real PSPRecomp generated_registry.cpp (and generated headers) at CI time
and emit t3b_generated_bridge.h/.cpp so native_bridge/hle_runtime_bind can call
the exact generated registration function without guessing its symbol name.
"""
from __future__ import annotations

import pathlib
import re
import sys


FUNC_DEF_RE = re.compile(
    r"\bvoid\s+([A-Za-z_][A-Za-z0-9_]*)\s*\(\s*(?:psprecomp::)?Runtime\s*&\s*[A-Za-z0-9_]*\s*\)",
    re.MULTILINE,
)
NAMESPACE_RE = re.compile(r"\bnamespace\s+([A-Za-z_][A-Za-z0-9_:]*)\s*\{")


def find_enclosing_namespace(text: str, pos: int) -> str:
    """Return active C++ namespace chain at character index `pos` using brace tracking."""
    ns_stack: list[str] = []
    pending_ns: str | None = None
    brace_depth = 0
    ns_depths: list[int] = []
    i = 0
    n = min(pos, len(text))
    while i < n:
        ch = text[i]
        if ch == "/" and i + 1 < n and text[i + 1] == "/":
            nl = text.find("\n", i + 2)
            i = n if nl == -1 else nl + 1
            continue
        if ch == "/" and i + 1 < n and text[i + 1] == "*":
            end = text.find("*/", i + 2)
            i = n if end == -1 else end + 2
            continue
        if ch == '"':
            i += 1
            while i < n:
                if text[i] == "\\":
                    i += 2
                    continue
                if text[i] == '"':
                    i += 1
                    break
                i += 1
            continue
        m = NAMESPACE_RE.match(text, i)
        if m and (i == 0 or not (text[i - 1].isalnum() or text[i - 1] == "_")):
            ns_name = m.group(1)
            if ns_name != "detail":
                ns_stack.append(ns_name)
                ns_depths.append(brace_depth + 1)
            brace_depth += 1
            i = m.end()
            continue
        if ch == "{":
            brace_depth += 1
        elif ch == "}":
            if ns_depths and brace_depth == ns_depths[-1]:
                ns_depths.pop()
                ns_stack.pop()
            brace_depth = max(0, brace_depth - 1)
        i += 1
    _ = pending_ns
    return "::".join(ns_stack)


def find_registry_functions(gen_dir: pathlib.Path) -> tuple[list[tuple[str, str, str]], list[pathlib.Path]]:
    headers = sorted(
        p for p in gen_dir.iterdir()
        if p.is_file() and p.suffix.lower() in {".h", ".hpp", ".hxx"} and not p.name.startswith("t3b_generated_bridge")
    )
    registry_cpp = gen_dir / "generated_registry.cpp"
    candidates: list[pathlib.Path] = []
    if registry_cpp.is_file():
        candidates.append(registry_cpp)
    for p in headers:
        candidates.append(p)
    if not candidates:
        candidates = sorted(
            p for p in gen_dir.iterdir()
            if p.is_file() and p.suffix.lower() in {".cpp", ".cc", ".cxx"} and "registry" in p.name.lower()
        )

    found: list[tuple[str, str, str]] = []
    seen: set[tuple[str, str]] = set()
    for path in candidates:
        text = path.read_text(encoding="utf-8", errors="replace")
        for m in FUNC_DEF_RE.finditer(text):
            name = m.group(1)
            # Skip individual unit entry functions if any happen to take (Runtime&)
            if name.startswith("recomp_unit_"):
                continue
            ns = find_enclosing_namespace(text, m.start())
            # Prefer declarations or definitions matching register*
            if (ns, name) not in seen:
                seen.add((ns, name))
                found.append((ns, name, path.name))
    return found, headers


def main() -> int:
    if len(sys.argv) != 4:
        print(f"Usage: {sys.argv[0]} <psprecomp_dir> <gen_dir> <analysis_dir>", file=sys.stderr)
        return 2

    psprecomp_dir = pathlib.Path(sys.argv[1])
    gen_dir = pathlib.Path(sys.argv[2])
    analysis_dir = pathlib.Path(sys.argv[3])
    analysis_dir.mkdir(parents=True, exist_ok=True)

    found, headers = find_registry_functions(gen_dir)
    # Prioritize functions containing "register"
    reg_funcs = [f for f in found if "register" in f[1].lower()]
    if reg_funcs:
        selected = reg_funcs
    else:
        selected = found

    report_lines = [
        "=== emit_generated_bridge.py ===",
        f"Headers in gen_dir: {[h.name for h in headers]}",
        f"All void fn(Runtime&) candidates: {found}",
        f"Selected registration call(s): {selected}",
    ]

    reg_cpp = gen_dir / "generated_registry.cpp"
    if reg_cpp.is_file():
        lines = reg_cpp.read_text(encoding="utf-8", errors="replace").splitlines()
        report_lines.append(f"\n--- First 60 lines of {reg_cpp.name} ({len(lines)} total) ---")
        report_lines.extend(lines[:60])
        report_lines.append(f"\n--- Last 30 lines of {reg_cpp.name} ---")
        report_lines.extend(lines[-30:])

    # Check whether real sceDisplay stubs appear inside any generated_unit_*.cpp
    stub_hits: list[str] = []
    for p in sorted(gen_dir.glob("generated_unit_*.cpp")):
        text = p.read_text(encoding="utf-8", errors="replace")
        for needle in ("08C195E4", "08C195EC", "08C19604", "08C1961C"):
            for idx, line in enumerate(text.splitlines(), 1):
                if needle in line:
                    stub_hits.append(f"{p.name}:{idx}: {line.strip()[:140]}")
                    if len(stub_hits) >= 40:
                        break
    report_lines.append(f"\n--- Sample generated references to real sceDisplay/sceCtrl stubs ({len(stub_hits)}) ---")
    report_lines.extend(stub_hits)

    # Also dump tail of guest_memory.hpp and runtime.hpp (previously truncated in analysis)
    tail_lines: list[str] = ["=== PSPRecomp header tails ==="]
    for rel in ("include/psprecomp/guest_memory.hpp", "include/psprecomp/runtime.hpp"):
        hp = psprecomp_dir / rel
        if hp.is_file():
            hlines = hp.read_text(encoding="utf-8", errors="replace").splitlines()
            tail_lines.append(f"\n--- {rel} (lines {max(1, len(hlines)-220)}..{len(hlines)}) ---")
            tail_lines.extend(hlines[max(0, len(hlines) - 220):])
    (analysis_dir / "psprecomp_runtime_api_tail.txt").write_text("\n".join(tail_lines) + "\n", encoding="utf-8")

    (analysis_dir / "generated_bridge_info.txt").write_text("\n".join(report_lines) + "\n", encoding="utf-8")
    print("\n".join(report_lines[:20]))

    if not selected:
        print("ERROR: Could not detect registration function void *(Runtime&) in generated_registry.cpp", file=sys.stderr)
        return 1

    # Pick the primary registration function (prefer non-helper exact register_* in generated_registry.cpp)
    primary = next((f for f in selected if f[2] == "generated_registry.cpp"), selected[0])
    ns, fn_name, src_name = primary
    qual_name = f"{ns}::{fn_name}" if ns else fn_name

    # Emit clean forward-declaring bridge header & cpp
    bridge_h = gen_dir / "t3b_generated_bridge.h"
    bridge_cpp = gen_dir / "t3b_generated_bridge.cpp"

    bridge_h.write_text(
        "#pragma once\n"
        "// Auto-generated by scripts/emit_generated_bridge.py from real generated_registry.cpp\n"
        "namespace psprecomp {\n"
        "class Runtime;\n"
        "}  // namespace psprecomp\n"
        "\n"
        "namespace t3b {\n"
        "void RegisterGeneratedCode(psprecomp::Runtime& rt);\n"
        "const char* GeneratedRegistrySymbol();\n"
        "}  // namespace t3b\n",
        encoding="utf-8",
    )

    if ns:
        ns_open = "\n".join(f"namespace {part} {{" for part in ns.split("::"))
        ns_close = "\n".join(f"}}  // namespace {part}" for part in reversed(ns.split("::")))
        decl_block = f"{ns_open}\nvoid {fn_name}(psprecomp::Runtime& rt);\n{ns_close}\n"
    else:
        decl_block = f"void {fn_name}(psprecomp::Runtime& rt);\n"

    bridge_cpp.write_text(
        "// Auto-generated by scripts/emit_generated_bridge.py from " + src_name + "\n"
        '#include "t3b_generated_bridge.h"\n'
        '#include "psprecomp/runtime.hpp"\n'
        "\n"
        + decl_block +
        "\n"
        "namespace t3b {\n"
        "void RegisterGeneratedCode(psprecomp::Runtime& rt) {\n"
        f"    {qual_name}(rt);\n"
        "}\n"
        "const char* GeneratedRegistrySymbol() {\n"
        f'    return "{qual_name}";\n'
        "}\n"
        "}  // namespace t3b\n",
        encoding="utf-8",
    )

    print(f"Wrote {bridge_h} and {bridge_cpp} -> calling {qual_name}(rt) from {src_name}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
