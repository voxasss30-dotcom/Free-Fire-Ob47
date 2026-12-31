#!/usr/bin/env python3
"""
fix_psprecomp_codegen.py (v3-unchain-missing)

Fixes three verified upstream jessicanataliagta/PSPRecomp codegen issues on The 3rd Birthday:
  1. Functions referencing `local_pc` and/or `entry_id` without declaring them locally.
     Solved via anonymous-namespace `[[maybe_unused]] thread_local` fallback using types
     observed from PSPRecomp's own emitted code (defaulting to std::uint32_t).
  2. Cross-unit `rt.invoke_chained_direct<&recomp_unit_XXXX, ...>` calls missing forward
     declarations when `recomp_unit_XXXX` DOES exist in another generated file but isn't
     declared in an included header.
  3. Upstream PSPRecomp out-of-range direct-chain calls (verified in CI:
     `generated_unit_0033.cpp:22484` references `recomp_unit_0042` when psp_recomp only
     emitted 35 units `generated_unit_0000.cpp`..`generated_unit_0034.cpp`).
     Solved by replacing ONLY that broken direct-chain fast-path call with PSPRecomp's
     own unchained fall-through (`false` when followed by `return`/`continue`/`break`/`else`,
     otherwise `return;` to yield back to Runtime's real dynamic dispatcher using current `ctx.pc`).

Writes `fix_codegen_summary.txt` into <analysis_dir> with full context diagnostics.
Does NOT fabricate any game offsets, addresses, NIDs, or fake functions.
"""

from __future__ import annotations

import pathlib
import re
import sys

SCRIPT_VERSION = "v3-unchain-missing"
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

_RE_CHAINED_CALL_EXPR = re.compile(
    r"\b(?:[A-Za-z_]\w*\s*(?:\.|->)\s*)?invoke_chained_direct\s*<\s*&\s*(recomp_unit_\d+)\b[^>]*>\s*\([^;()]*\)"
)

_RE_STANDALONE_CHAINED_IF = re.compile(
    r"^([ \t]*)if\s*\([^;\n]*invoke_chained_direct\s*<\s*&\s*(recomp_unit_\d+)\b[^;\n]*\)\s*goto\s+[A-Za-z_]\w*\s*;\s*(?://.*)?$"
)

_RE_INCLUDE = re.compile(r'^[ \t]*#include\s+"([^"]+)"', re.MULTILINE)

_RE_SCOPE_TOKEN = re.compile(
    r"\bextern\s+\"C\"\s*\{|\bnamespace\s+([A-Za-z_][\w:]*)\s*\{|\bnamespace\s*\{|\{|\}"
)


def mask_comments_and_strings(text: str, keep_extern_c: bool = False) -> str:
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
    cpp_files: list[pathlib.Path],
    header_files: list[pathlib.Path],
) -> tuple[dict[str, tuple[str, bool, str]], set[str], dict[str, set[str]]]:
    """
    Returns:
      - dict[func_name] -> (enclosing_ns, in_extern_c, forward_decl_stmt)
      - set of static/internal unit names found
      - dict[header_basename] -> set of unit names already declared in that header
    """
    found: dict[str, tuple[str, bool, str]] = {}
    static_names: set[str] = set()
    header_decls: dict[str, set[str]] = {}

    def _record_match(masked: str, m: re.Match[str], is_def: bool, hdr_name: str | None) -> None:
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
        if not is_def and hdr_name:
            header_decls.setdefault(hdr_name, set()).add(fname)
        if fname in found:
            return

        ns_name, in_extern_c = active_scope_at(masked[: m.start()])
        decl_sig = re.sub(r"^(?:extern\s+\"C\"\s+)+", "", sig)
        decl_sig = re.sub(r"^extern\s+", "", decl_sig)
        if sig.startswith('extern "C"'):
            in_extern_c = True
        found[fname] = (ns_name, in_extern_c, f"{decl_sig};")

    # Pass 1: real definitions in cpp files (highest accuracy)
    for path in cpp_files + header_files:
        text = path.read_text(encoding="utf-8", errors="replace")
        masked = mask_comments_and_strings(text, keep_extern_c=True)
        for m in _RE_DEF.finditer(masked):
            _record_match(masked, m, is_def=True, hdr_name=None)

    # Pass 2: existing declarations in headers & sources
    for path in header_files:
        text = path.read_text(encoding="utf-8", errors="replace")
        masked = mask_comments_and_strings(text, keep_extern_c=True)
        for m in _RE_DECL.finditer(masked):
            _record_match(masked, m, is_def=False, hdr_name=path.name)

    for path in cpp_files:
        text = path.read_text(encoding="utf-8", errors="replace")
        masked = mask_comments_and_strings(text, keep_extern_c=True)
        for m in _RE_DECL.finditer(masked):
            _record_match(masked, m, is_def=False, hdr_name=None)

    return found, static_names, header_decls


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


def rewrite_missing_chained_calls(
    path: pathlib.Path,
    lines: list[str],
    missing_targets: set[str],
    void_unit_file: bool,
) -> tuple[list[str], int, list[str]]:
    """
    Replaces ONLY invoke_chained_direct<&recomp_unit_XXXX, ...>(...) sites whose target unit
    does not exist anywhere in generated output, falling back cleanly to PSPRecomp's unchained
    runtime dispatch path without fabricating any function or offset.
    """
    if not missing_targets:
        return lines, 0, []

    replaced = 0
    diag: list[str] = []
    out = list(lines)

    for i, raw in enumerate(lines):
        m_expr = _RE_CHAINED_CALL_EXPR.search(raw)
        if not m_expr or m_expr.group(1) not in missing_targets:
            continue
        target_name = m_expr.group(1)

        # Capture surrounding context for diagnostics before modifying
        ctx_start = max(0, i - 2)
        ctx_end = min(len(lines), i + 3)
        if len(diag) < 25:
            diag.append(f"  [context] {path.name}:{i + 1} missing target {target_name}:")
            for k in range(ctx_start, ctx_end):
                mark = ">>" if k == i else "  "
                diag.append(f"    {mark} {k + 1}: {lines[k].rstrip()[:160]}")

        # Inspect next non-empty, non-comment line
        next_stmt = ""
        for j in range(i + 1, min(len(lines), i + 8)):
            s = lines[j].strip()
            if not s or s.startswith("//"):
                continue
            next_stmt = s
            break

        ends_with_yield = next_stmt.startswith(("return", "continue", "break", "else", "}"))
        m_if = _RE_STANDALONE_CHAINED_IF.match(raw.rstrip("\r\n"))

        newline = "\r\n" if raw.endswith("\r\n") else ("\n" if raw.endswith("\n") else "")
        if m_if and void_unit_file and not ends_with_yield:
            indent = m_if.group(1)
            out[i] = (
                f"{indent}return; // [psprecomp-android-compat: unchained missing {target_name} -> runtime dispatch]"
                f"{newline}"
            )
            diag.append(f"    -> rewritten to: return; (next='{next_stmt[:60]}')")
        else:
            out[i] = _RE_CHAINED_CALL_EXPR.sub(
                lambda m: "false" if m.group(1) in missing_targets else m.group(0),
                raw,
            )
            diag.append(f"    -> rewritten expr to: false (next='{next_stmt[:60]}')")
        replaced += 1

    return out, replaced, diag


def patch_file(
    path: pathlib.Path,
    local_type: str,
    entry_type: str,
    all_decls: dict[str, tuple[str, bool, str]],
    header_decls: dict[str, set[str]],
    static_names: set[str],
) -> tuple[bool, int, int, list[str], set[str]]:
    text = path.read_text(encoding="utf-8", errors="replace")
    if MARKER in text:
        return False, 0, 0, [], set()

    # Check if this file defines void recomp_unit_*(...) so `return;` is guaranteed type-safe
    void_unit_file = bool(
        re.search(r"^[ \t]*void\s+recomp_unit_\d+\s*\(", mask_comments_and_strings(text), re.MULTILINE)
    )

    masked = mask_comments_and_strings(text)
    referenced_units = set(re.findall(r"\b(recomp_unit_\d+)\b", masked))
    missing_targets = {u for u in referenced_units if u not in all_decls and u not in static_names}

    lines = text.splitlines(keepends=True)
    lines, replaced_chained, chained_diag = rewrite_missing_chained_calls(
        path, lines, missing_targets, void_unit_file
    )

    updated_text = "".join(lines)
    updated_masked = mask_comments_and_strings(updated_text)
    uses_local = bool(re.search(r"\blocal_pc\b", updated_masked))
    uses_entry = bool(re.search(r"\bentry_id\b", updated_masked))

    # Determine which real units are already declared via locally #included headers
    included_hdr_names = {pathlib.Path(inc).name for inc in _RE_INCLUDE.findall(updated_text)}
    already_declared: set[str] = set()
    for hname in included_hdr_names:
        already_declared.update(header_decls.get(hname, set()))

    still_referenced = set(re.findall(r"\b(recomp_unit_\d+)\b", updated_masked))
    needed_decls = [
        all_decls[u]
        for u in sorted(still_referenced)
        if u in all_decls and u not in already_declared
    ]
    remaining_missing = {u for u in still_referenced if u not in all_decls and u not in static_names}

    if not uses_local and not uses_entry and not needed_decls and replaced_chained == 0:
        return False, 0, 0, chained_diag, remaining_missing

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

    def_info = find_first_recomp_def_info(updated_text) if needed_decls else None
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
    return True, len(needed_decls), replaced_chained, chained_diag, remaining_missing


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

    local_type, entry_type, local_counts, entry_counts = find_exact_types(cpp_files)
    all_decls, static_names, header_decls = collect_recomp_unit_declarations(cpp_files, header_files)

    touched = 0
    total_fdecl = 0
    total_rewritten = 0
    all_diag: list[str] = []
    all_remaining_missing: set[str] = set()

    for p in cpp_files:
        did, n_fd, n_rw, diag, rem = patch_file(
            p, local_type, entry_type, all_decls, header_decls, static_names
        )
        if did:
            touched += 1
            total_fdecl += n_fd
            total_rewritten += n_rw
        all_diag.extend(diag)
        all_remaining_missing.update(rem)

    hdr_total = sum(len(v) for v in header_decls.values())
    summary_lines = [
        f"=== fix_psprecomp_codegen.py ({SCRIPT_VERSION}) ===",
        f"Generated C++ sources: {len(cpp_files)}, headers: {len(header_files)}",
        f"Last 5 source files: {[p.name for p in cpp_files[-5:]]}",
        f"Observed local_pc types: {local_counts}",
        f"Observed entry_id types: {entry_counts}",
        f"Collected recomp_unit_* decls: {len(all_decls)} (static skipped: {len(static_names)}, header decls: {hdr_total})",
        f"Patched {touched}/{len(cpp_files)} file(s) (local_pc='{local_type}', entry_id='{entry_type}', forward_decls_added={total_fdecl}, missing_chained_rewritten={total_rewritten}).",
    ]
    if all_diag:
        summary_lines.append("=== Rewritten missing invoke_chained_direct sites ===")
        summary_lines.extend(all_diag)
    if all_remaining_missing:
        summary_lines.append(f"WARNING: Remaining unresolved refs: {sorted(all_remaining_missing)[:20]}")

    summary_text = "\n".join(summary_lines) + "\n"
    (analysis_dir / "fix_codegen_summary.txt").write_text(summary_text, encoding="utf-8")
    print(summary_text, end="")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
