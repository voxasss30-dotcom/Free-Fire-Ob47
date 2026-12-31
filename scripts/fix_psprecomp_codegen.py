#!/usr/bin/env python3
"""
fix_psprecomp_codegen.py (v2)

Fixes two verified upstream jessicanataliagta/PSPRecomp codegen issues in generated C++ units:
  1. Functions referencing `local_pc` and/or `entry_id` without declaring them locally.
     Solved via anonymous-namespace `thread_local` fallback using the exact types read from
     PSPRecomp's own emitted code (zero collision across units, cleanly shadowed by locals).
  2. Cross-unit `rt.invoke_chained_direct<&recomp_unit_XXXX, ...>` calls missing forward
     declarations for `recomp_unit_XXXX`.
     Solved by extracting the exact real definition signatures of every `recomp_unit_*`
     (including enclosing namespace / extern "C" linkage, if any) across all generated files
     and emitting matching forward declarations in every unit that references them.

Also writes `fix_codegen_summary.txt` into <analysis_dir> and fails fast with exact diagnostics
if any `invoke_chained_direct<&recomp_unit_XXXX, ...>` target has neither a definition nor an
existing declaration anywhere in <generated_dir> (saving ~8 minutes of doomed CI compilation).

Does NOT fabricate any game offsets, addresses, NIDs, or fake functions.
"""

from __future__ import annotations

import pathlib
import re
import sys

SCRIPT_VERSION = "v2-fdecl"
TYPE_PATTERN = r"(?:const\s+)?(?:std::)?(?:u?int(?:8|16|32|64)_t|size_t|unsigned\s+int|unsigned|int)"
MARKER = "// [psprecomp-android-compat: local_pc/entry_id + forward decls]"

_MASK_RE = re.compile(
    r"//[^\n]*|/\*[\s\S]*?\*/|\"(?:\\.|[^\"\\])*\"|'(?:\\.|[^'\\])*'"
)

_RE_DEF = re.compile(
    r"^[ \t]*"
    r"(?:(?:\[\[[^\]]*\]\]|__attribute__\s*\(\([^)]*\)\))\s+)*"
    r"("
    r"(?:static\s+|inline\s+|extern\s+\"C\"\s+)*"
    r"[\w:<>*&\s]+?\brecomp_unit_\d+\s*\([^;{}]*?\)"
    r"(?:\s*->\s*[\w:<>*&\s]+?)?"
    r"(?:\s*noexcept(?:\s*\([^)]*\))?)?"
    r")"
    r"\s*\{",
    re.MULTILINE,
)

_RE_DECL = re.compile(
    r"^[ \t]*"
    r"(?:(?:\[\[[^\]]*\]\]|__attribute__\s*\(\([^)]*\)\))\s+)*"
    r"("
    r"(?:extern\s+(?:\"C\"\s+)?|static\s+|inline\s+)*"
    r"[\w:<>*&\s]+?\brecomp_unit_\d+\s*\([^;{}]*?\)"
    r"(?:\s*->\s*[\w:<>*&\s]+?)?"
    r"(?:\s*noexcept(?:\s*\([^)]*\))?)?"
    r")"
    r"\s*;",
    re.MULTILINE,
)

_RE_CHAINED_REF = re.compile(r"invoke_chained_direct\s*<\s*&\s*(recomp_unit_\d+)\b")

_RE_SCOPE_TOKEN = re.compile(
    r"\bextern\s+\"C\"\s*\{|\bnamespace\s+([A-Za-z_][\w:]*)\s*\{|\bnamespace\s*\{|\{|\}"
)


def mask_comments_and_strings(text: str, keep_extern_c: bool = False) -> str:
    """Replace comments and string/char literals with spaces, preserving newlines and offsets."""
    def _repl(match: re.Match[str]) -> str:
        s = match.group(0)
        if keep_extern_c and s == '"C"':
            return s
        return re.sub(r"[^\n]", " ", s)

    return _MASK_RE.sub(_repl, text)


def find_exact_types(files: list[pathlib.Path]) -> tuple[str, str, dict[str, int], dict[str, int]]:
    re_var = lambda name: re.compile(rf"\b({TYPE_PATTERN})\s+{name}\b(?:\s*[=;,)])")
    re_local = re_var("local_pc")
    re_entry = re_var("entry_id")

    local_counts: dict[str, int] = {}
    entry_counts: dict[str, int] = {}

    for path in files:
        text = mask_comments_and_strings(path.read_text(encoding="utf-8", errors="replace"))
        for m in re_local.finditer(text):
            t = m.group(1).replace("const ", "").strip()
            local_counts[t] = local_counts.get(t, 0) + 1
        for m in re_entry.finditer(text):
            t = m.group(1).replace("const ", "").strip()
            entry_counts[t] = entry_counts.get(t, 0) + 1

    local_type = max(local_counts, key=local_counts.get) if local_counts else "std::uint32_t"
    entry_type = max(entry_counts, key=entry_counts.get) if entry_counts else "std::uint32_t"
    return local_type, entry_type, local_counts, entry_counts


def active_scope_at(masked_prefix: str) -> tuple[str, bool]:
    """Return (namespace_path, in_extern_c) for the given comment/string-masked prefix."""
    stack: list[str] = []
    for tok in _RE_SCOPE_TOKEN.finditer(masked_prefix):
        raw = tok.group(0)
        if tok.group(1):
            stack.append(f"ns:{tok.group(1)}")
        elif raw.startswith("extern"):
            stack.append("extern_c")
        elif raw == "}":
            if stack:
                stack.pop()
        else:
            stack.append("{")
    ns_parts = [item[3:] for item in stack if item.startswith("ns:")]
    in_extern_c = "extern_c" in stack
    return "::".join(ns_parts), in_extern_c


def collect_recomp_unit_declarations(
    files: list[pathlib.Path],
) -> tuple[dict[str, tuple[str, bool, str]], set[str], set[str]]:
    """
    Find every real `recomp_unit_<num>(...) {` definition (and fallback `;` declaration)
    across all generated files.
    Returns:
      - dict[func_name] -> (enclosing_ns, in_extern_c, forward_decl_stmt)
      - set of static/internal unit names found
      - set of names seen in existing declarations (`;`)
    """
    found: dict[str, tuple[str, bool, str]] = {}
    static_names: set[str] = set()
    existing_decl_names: set[str] = set()

    def _record_match(masked: str, m: re.Match[str], is_def: bool) -> None:
        sig = " ".join(m.group(1).split())
        name_m = re.search(r"\b(recomp_unit_\d+)\b", sig)
        if not name_m:
            return
        fname = name_m.group(1)
        prefix_before_name = sig[: name_m.start()].strip()
        if not prefix_before_name or prefix_before_name in ("if", "while", "for", "switch", "return", "else"):
            return
        if re.search(r"\bstatic\b", prefix_before_name):
            static_names.add(fname)
            return
        if not is_def:
            existing_decl_names.add(fname)
            if fname in found:
                return
        elif fname in found:
            return

        ns_name, in_extern_c = active_scope_at(masked[: m.start()])
        decl_sig = re.sub(r"^(?:extern\s+\"C\"\s+)+", "", sig)
        decl_sig = re.sub(r"^extern\s+", "", decl_sig)
        if sig.startswith('extern "C"'):
            in_extern_c = True
        found[fname] = (ns_name, in_extern_c, f"{decl_sig};")

    # Pass 1: real definitions first (highest accuracy)
    for path in files:
        text = path.read_text(encoding="utf-8", errors="replace")
        masked = mask_comments_and_strings(text, keep_extern_c=True)
        for m in _RE_DEF.finditer(masked):
            _record_match(masked, m, is_def=True)

    # Pass 2: existing declarations (covers header-only / external declarations)
    for path in files:
        text = path.read_text(encoding="utf-8", errors="replace")
        masked = mask_comments_and_strings(text, keep_extern_c=True)
        for m in _RE_DECL.finditer(masked):
            _record_match(masked, m, is_def=False)

    return found, static_names, existing_decl_names


def find_include_insertion_index(lines: list[str]) -> int:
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
        idx = i
        break
    if last_include >= 0:
        return last_include + 1
    return idx


def find_first_recomp_def_info(text: str) -> tuple[int, str, bool] | None:
    masked = mask_comments_and_strings(text, keep_extern_c=True)
    for m in _RE_DEF.finditer(masked):
        sig = " ".join(m.group(1).split())
        name_m = re.search(r"\b(recomp_unit_\d+)\b", sig)
        if not name_m:
            continue
        line_idx = text.count("\n", 0, m.start())
        ns_name, in_extern_c = active_scope_at(masked[: m.start()])
        return line_idx, ns_name, in_extern_c
    return None


def format_decl_block(
    decls: list[tuple[str, bool, str]],
    current_ns: str = "",
    current_extern_c: bool = False,
) -> list[str]:
    grouped: dict[tuple[str, bool], list[str]] = {}
    for ns_name, in_extern_c, decl_stmt in decls:
        grouped.setdefault((ns_name, in_extern_c), []).append(decl_stmt)

    out: list[str] = []
    for (ns_name, in_extern_c), stmts in grouped.items():
        wrap_ns = ns_name if ns_name != current_ns else ""
        wrap_c = in_extern_c and not current_extern_c
        if wrap_ns:
            out.append(f"namespace {wrap_ns} {{\n")
        if wrap_c:
            out.append('extern "C" {\n')
        for stmt in stmts:
            out.append(f"{stmt}\n")
        if wrap_c:
            out.append('}  // extern "C"\n')
        if wrap_ns:
            out.append(f"}}  // namespace {wrap_ns}\n")
    return out


def dump_upstream_emitter_refs(psprecomp_dir: pathlib.Path, out_path: pathlib.Path) -> None:
    lines: list[str] = ["=== Upstream PSPRecomp local_pc / entry_id / invoke_chained_direct emitter lines ==="]
    for sub in ("src", "tools", "include"):
        root = psprecomp_dir / sub
        if not root.exists():
            continue
        for p in sorted(root.rglob("*")):
            if not p.is_file() or p.suffix not in (".cpp", ".hpp", ".h", ".cc"):
                continue
            txt = p.read_text(encoding="utf-8", errors="replace").splitlines()
            for idx, ln in enumerate(txt, 1):
                if "local_pc" in ln or "entry_id" in ln or "invoke_chained_direct" in ln or "recomp_unit_" in ln:
                    lines.append(f"{p.relative_to(psprecomp_dir)}:{idx}: {ln.strip()}")
    out_path.write_text("\n".join(lines[:250]) + "\n", encoding="utf-8")


def patch_file(
    path: pathlib.Path,
    local_type: str,
    entry_type: str,
    all_decls: dict[str, tuple[str, bool, str]],
) -> tuple[bool, int, set[str], set[str]]:
    text = path.read_text(encoding="utf-8", errors="replace")
    if MARKER in text:
        return False, 0, set(), set()

    masked = mask_comments_and_strings(text)
    uses_local = bool(re.search(r"\blocal_pc\b", masked))
    uses_entry = bool(re.search(r"\bentry_id\b", masked))
    referenced_units = set(re.findall(r"\b(recomp_unit_\d+)\b", masked))
    chained_refs = set(_RE_CHAINED_REF.findall(masked))

    missing_units = {u for u in referenced_units if u not in all_decls}
    missing_chained = {u for u in chained_refs if u not in all_decls}
    needed_decls = [all_decls[u] for u in sorted(referenced_units) if u in all_decls]

    if not uses_local and not uses_entry and not needed_decls:
        return False, 0, missing_units, missing_chained

    lines = text.splitlines(keepends=True)
    inc_idx = find_include_insertion_index(lines)

    top_snippet: list[str] = [
        "\n",
        f"{MARKER} ({SCRIPT_VERSION})\n",
        "#include <cstdint>\n",
        "#include <cstddef>\n",
    ]
    if uses_local or uses_entry:
        top_snippet.append("namespace {\n")
        if uses_local:
            top_snippet.append(f"[[maybe_unused]] thread_local {local_type} local_pc{{}};\n")
        if uses_entry:
            top_snippet.append(f"[[maybe_unused]] thread_local {entry_type} entry_id{{}};\n")
        top_snippet.append("}  // namespace\n")

    def_info = find_first_recomp_def_info(text) if needed_decls else None
    same_scope_decls: list[tuple[str, bool, str]] = []
    other_scope_decls: list[tuple[str, bool, str]] = []

    if def_info is not None:
        _, def_ns, def_extern_c = def_info
        for d in needed_decls:
            if d[0] == def_ns and d[1] == def_extern_c:
                same_scope_decls.append(d)
            else:
                other_scope_decls.append(d)
    else:
        other_scope_decls = needed_decls

    if other_scope_decls:
        top_snippet.extend(format_decl_block(other_scope_decls, current_ns="", current_extern_c=False))
    top_snippet.append("\n")

    if def_info is not None and same_scope_decls and def_info[0] >= inc_idx:
        def_line = def_info[0]
        local_decl_snippet = [
            f"{MARKER} (same-scope forward decls)\n",
            *format_decl_block(same_scope_decls, current_ns=def_info[1], current_extern_c=def_info[2]),
        ]
        new_lines = (
            lines[:inc_idx]
            + top_snippet
            + lines[inc_idx:def_line]
            + local_decl_snippet
            + lines[def_line:]
        )
    else:
        if same_scope_decls:
            top_snippet.extend(format_decl_block(same_scope_decls, current_ns="", current_extern_c=False))
        new_lines = lines[:inc_idx] + top_snippet + lines[inc_idx:]

    path.write_text("".join(new_lines), encoding="utf-8")
    return True, len(needed_decls), missing_units, missing_chained


def collect_missing_diagnostics(files: list[pathlib.Path], missing_names: list[str]) -> list[str]:
    out: list[str] = []
    target_set = set(missing_names[:10])
    re_any = re.compile(r"\b(" + "|".join(re.escape(n) for n in sorted(target_set)) + r")\b")
    for p in files:
        lines = p.read_text(encoding="utf-8", errors="replace").splitlines()
        hits = 0
        for idx, ln in enumerate(lines, 1):
            if re_any.search(ln):
                out.append(f"  {p.name}:{idx}: {ln.strip()[:160]}")
                hits += 1
                if hits >= 5:
                    break
        if len(out) >= 30:
            break
    return out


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
    header_files = sorted(
        p for p in gen_dir.rglob("*") if p.is_file() and p.suffix in (".h", ".hpp", ".hxx")
    )
    if not cpp_files:
        print(f"ERROR: No C++ files found in {gen_dir}", file=sys.stderr)
        return 1

    all_files = cpp_files + header_files
    local_type, entry_type, local_counts, entry_counts = find_exact_types(cpp_files)
    all_decls, static_names, existing_decl_names = collect_recomp_unit_declarations(all_files)

    touched = 0
    total_fdecl = 0
    all_missing: set[str] = set()
    all_missing_chained: set[str] = set()
    for p in cpp_files:
        did, n_fd, missing, missing_chained = patch_file(p, local_type, entry_type, all_decls)
        if did:
            touched += 1
            total_fdecl += n_fd
        all_missing.update(missing)
        all_missing_chained.update(missing_chained)

    missing_non_static = sorted(all_missing - static_names)
    missing_chained_fatal = sorted(all_missing_chained - static_names)

    summary_lines = [
        f"=== fix_psprecomp_codegen.py ({SCRIPT_VERSION}) ===",
        f"Generated C++ sources: {len(cpp_files)}, headers: {len(header_files)}",
        f"Last 5 source files: {[p.name for p in cpp_files[-5:]]}",
        f"Observed local_pc types: {local_counts}",
        f"Observed entry_id types: {entry_counts}",
        f"Collected recomp_unit_* decls: {len(all_decls)} (static skipped: {len(static_names)}, header/existing decls: {len(existing_decl_names)})",
    ]
    for fname in sorted(all_decls)[:5]:
        ns_name, in_c, decl = all_decls[fname]
        summary_lines.append(f"  sample decl (ns='{ns_name}', extern_c={in_c}): {decl}")
    summary_lines.append(
        f"Patched {touched}/{len(cpp_files)} file(s) (local_pc='{local_type}', entry_id='{entry_type}', forward_decls_added={total_fdecl})."
    )
    if missing_non_static:
        summary_lines.append(f"MISSING non-static recomp_unit_* refs: {missing_non_static[:20]}")
        summary_lines.extend(collect_missing_diagnostics(all_files, missing_non_static))

    summary_text = "\n".join(summary_lines) + "\n"
    (analysis_dir / "fix_codegen_summary.txt").write_text(summary_text, encoding="utf-8")
    print(summary_text, end="")

    if missing_chained_fatal:
        print(
            f"ERROR: Missing definition/declaration for invoke_chained_direct target(s): {missing_chained_fatal[:20]}",
            file=sys.stderr,
        )
        print("Aborting before Gradle build to save CI time. Inspect fix_codegen_summary.txt lines above.", file=sys.stderr)
        return 1

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
