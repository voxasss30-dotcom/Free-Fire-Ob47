#!/usr/bin/env python3
"""
Fixes two verified upstream jessicanataliagta/PSPRecomp codegen issues in generated C++ units:
  1. Functions referencing `local_pc` and/or `entry_id` without declaring them locally.
     Solved via anonymous-namespace `thread_local` fallback using the exact types read from
     PSPRecomp's own emitted code (zero collision across units, cleanly shadowed by locals).
  2. Cross-unit `rt.invoke_chained_direct<&recomp_unit_XXXX, ...>` calls missing forward
     declarations for `recomp_unit_XXXX`.
     Solved by extracting the exact real definition signatures of every `recomp_unit_*`
     (including enclosing namespace / extern "C" linkage, if any) across all generated files
     and emitting matching forward declarations in every unit that references them.

Does NOT fabricate any game offsets, addresses, NIDs, or fake functions.
"""

from __future__ import annotations

import pathlib
import re
import sys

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


def find_exact_types(files: list[pathlib.Path]) -> tuple[str, str]:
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
    print(f"Observed local_pc types: {local_counts}")
    print(f"Observed entry_id types: {entry_counts}")
    return local_type, entry_type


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
) -> tuple[dict[str, tuple[str, bool, str]], set[str]]:
    """
    Find every real `recomp_unit_<num>(...) {` definition across all generated files.
    Returns:
      - dict[func_name] -> (enclosing_ns, in_extern_c, forward_decl_stmt)
      - set of static/internal unit names found
    """
    found: dict[str, tuple[str, bool, str]] = {}
    static_names: set[str] = set()

    for path in files:
        text = path.read_text(encoding="utf-8", errors="replace")
        masked = mask_comments_and_strings(text, keep_extern_c=True)
        for m in _RE_DEF.finditer(masked):
            sig = " ".join(m.group(1).split())
            name_m = re.search(r"\b(recomp_unit_\d+)\b", sig)
            if not name_m:
                continue
            fname = name_m.group(1)
            prefix_before_name = sig[: name_m.start()].strip()
            if not prefix_before_name or prefix_before_name in ("if", "while", "for", "switch", "return", "else"):
                continue
            if re.search(r"\bstatic\b", prefix_before_name):
                static_names.add(fname)
                continue
            if fname in found:
                continue

            ns_name, in_extern_c = active_scope_at(masked[: m.start()])
            # Strip redundant inline keyword only if extern linkage wasn't intended? Keep clean signature.
            decl_sig = re.sub(r"^(?:extern\s+\"C\"\s+)+", "", sig)
            if sig.startswith('extern "C"'):
                in_extern_c = True
            found[fname] = (ns_name, in_extern_c, f"{decl_sig};")

    print(f"Collected {len(found)} external recomp_unit_* forward declaration(s).")
    if static_names:
        print(f"Note: skipped {len(static_names)} static recomp_unit_* definition(s): {sorted(static_names)[:5]}")
    for fname in sorted(found)[:5]:
        ns_name, in_c, decl = found[fname]
        print(f"  sample decl (ns='{ns_name}', extern_c={in_c}): {decl}")
    return found, static_names


def find_include_insertion_index(lines: list[str]) -> int:
    """
    Insert immediately after the leading #include / #pragma block (proven clean on CI for
    local_pc/entry_id anonymous-namespace declarations).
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
        idx = i
        break
    if last_include >= 0:
        return last_include + 1
    return idx


def find_first_recomp_def_info(text: str) -> tuple[int, str, bool] | None:
    """Return (line_index_0based, enclosing_ns, in_extern_c) for the first recomp_unit_* definition."""
    masked = mask_comments_and_strings(text, keep_extern_c=True)
    for m in _RE_DEF.finditer(masked):
        sig = " ".join(m.group(1).split())
        name_m = re.search(r"\b(recomp_unit_\d+)\b", sig)
        if not name_m:
            continue
        # Walk backwards to the start of the line so we never split attributes above the signature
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
) -> tuple[bool, int, set[str]]:
    text = path.read_text(encoding="utf-8", errors="replace")
    if MARKER in text:
        return False, 0, set()

    masked = mask_comments_and_strings(text)
    uses_local = bool(re.search(r"\blocal_pc\b", masked))
    uses_entry = bool(re.search(r"\bentry_id\b", masked))
    referenced_units = set(re.findall(r"\b(recomp_unit_\d+)\b", masked))

    missing_units = {u for u in referenced_units if u not in all_decls}
    needed_decls = [all_decls[u] for u in sorted(referenced_units) if u in all_decls]

    if not uses_local and not uses_entry and not needed_decls:
        return False, 0, missing_units

    lines = text.splitlines(keepends=True)
    inc_idx = find_include_insertion_index(lines)

    top_snippet: list[str] = [
        "\n",
        f"{MARKER}\n",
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
        def_line, def_ns, def_extern_c = def_info
        for d in needed_decls:
            if d[0] == def_ns and d[1] == def_extern_c:
                same_scope_decls.append(d)
            else:
                other_scope_decls.append(d)
    else:
        other_scope_decls = needed_decls

    if other_scope_decls:
        # Place cross-namespace forward declarations after the include block (with explicit namespace wrappers)
        top_snippet.extend(format_decl_block(other_scope_decls, current_ns="", current_extern_c=False))
    top_snippet.append("\n")

    if def_info is not None and same_scope_decls and def_info[0] >= inc_idx:
        # Insert same-namespace forward decls right before the first recomp_unit_* definition so any
        # file-local `using` directives / type aliases between #include and the definition are in scope.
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
    return True, len(needed_decls), missing_units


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

    print(f"Scanning {len(cpp_files)} C++ source(s) and {len(header_files)} header(s) in {gen_dir}.")
    local_type, entry_type = find_exact_types(cpp_files)
    all_decls, static_names = collect_recomp_unit_declarations(cpp_files + header_files)

    touched = 0
    total_fdecl = 0
    all_missing: set[str] = set()
    for p in cpp_files:
        did, n_fd, missing = patch_file(p, local_type, entry_type, all_decls)
        if did:
            touched += 1
            total_fdecl += n_fd
        all_missing.update(missing)

    if all_missing:
        missing_non_static = sorted(all_missing - static_names)
        if missing_non_static:
            print(
                f"WARNING: Referenced recomp_unit_* without matched definition: {missing_non_static[:20]}",
                file=sys.stderr,
            )

    print(
        f"Patched {touched}/{len(cpp_files)} generated file(s) "
        f"(local_pc='{local_type}', entry_id='{entry_type}', forward_decls_added={total_fdecl})."
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
