#!/usr/bin/env bash
set -euo pipefail

if [[ $# -ne 4 ]]; then
  echo "Usage: $0 <psprecomp_dir> <elf_path> <profile_dir> <generated_out_dir>" >&2
  exit 2
fi

PSPRECOMP_DIR="$1"
ELF_PATH="$2"
PROFILE_DIR="$3"
GEN_DIR="$4"

ANALYSIS_DIR="${PROFILE_DIR}/analysis"
mkdir -p "${ANALYSIS_DIR}" "${GEN_DIR}"

if [[ ! -f "${ELF_PATH}" ]]; then
  echo "ERROR: Decrypted ELF not found at ${ELF_PATH}" >&2
  exit 1
fi

PSP_ANALYZE="$(find "${PSPRECOMP_DIR}/out/framework" -type f -name 'psp_analyze' -executable | head -n 1 || true)"
PSP_RECOMP="$(find "${PSPRECOMP_DIR}/out/framework" -type f -name 'psp_recomp' -executable | head -n 1 || true)"

if [[ -z "${PSP_ANALYZE}" || -z "${PSP_RECOMP}" ]]; then
  echo "ERROR: psp_analyze or psp_recomp binary not found under ${PSPRECOMP_DIR}/out/framework" >&2
  exit 1
fi

echo "=== PSPRecomp tool paths ==="
echo "psp_analyze: ${PSP_ANALYZE}"
echo "psp_recomp : ${PSP_RECOMP}"

# Step 1: Run binary analysis on the real decrypted ELF inside ANALYSIS_DIR
# so psp_report.json is written straight into profiles/3rd_birthday/analysis/
ANALYZE_LOG="${ANALYSIS_DIR}/analyze_output.txt"
echo "=== Running psp_analyze on ${ELF_PATH} ==="
pushd "${ANALYSIS_DIR}" >/dev/null
"${PSP_ANALYZE}" "${ELF_PATH}" | tee "${ANALYZE_LOG}"
popd >/dev/null

# Capture ELF headers & sections for traceability
if command -v readelf >/dev/null 2>&1; then
  readelf -h -S -l "${ELF_PATH}" > "${ANALYSIS_DIR}/elf_headers.txt" 2>&1 || true
fi

# Extract real PSP SceModuleInfo & .lib.stub import NIDs (even when ELF section names are stripped)
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
echo "=== Running scan_psp_imports.py ==="
python3 "${SCRIPT_DIR}/scan_psp_imports.py" "${ELF_PATH}" "${ANALYSIS_DIR}" "${PSPRECOMP_DIR}"

# Step 2: Run static recompilation using PSPRecomp's exact CLI:
#   psp_recomp <ELF> --auto <generated_dir> [load_base_hex] [unit_span_bytes]
RECOMP_LOG="${ANALYSIS_DIR}/recomp_output.txt"
echo "=== Running psp_recomp --auto on ${ELF_PATH} -> ${GEN_DIR} ==="
rm -rf "${GEN_DIR}"
mkdir -p "${GEN_DIR}"

# Larger unit span (0x80000 = 512KB) keeps translation unit count manageable and fast to compile on CI runners
"${PSP_RECOMP}" "${ELF_PATH}" --auto "${GEN_DIR}" 2>&1 | tee "${RECOMP_LOG}"

echo "=== First 30 generated files ==="
find "${GEN_DIR}" -maxdepth 3 -type f | sort | head -n 30

# Verify real C++ files were emitted (never allow empty/dummy build)
mapfile -t EMITTED_CPP < <(find "${GEN_DIR}" -type f \( -name "*.cpp" -o -name "*.cc" -o -name "*.cxx" \) | sort)
if [[ ${#EMITTED_CPP[@]} -eq 0 ]]; then
  echo "ERROR: psp_recomp emitted 0 C++ files into ${GEN_DIR}. Aborting build (no dummy builds allowed)." >&2
  ls -la "${GEN_DIR}" >&2
  exit 1
fi

echo "Emitted ${#EMITTED_CPP[@]} C++ translation unit(s) into ${GEN_DIR}"

# Fix upstream PSPRecomp codegen quirk (undeclared local_pc / entry_id in generated functions)
echo "=== Running fix_psprecomp_codegen.py ==="
python3 "${SCRIPT_DIR}/fix_psprecomp_codegen.py" "${PSPRECOMP_DIR}" "${GEN_DIR}" "${ANALYSIS_DIR}"

# Inspect generated_registry.cpp and emit exact t3b_generated_bridge.h/.cpp wrapper
echo "=== Running emit_generated_bridge.py ==="
python3 "${SCRIPT_DIR}/emit_generated_bridge.py" "${PSPRECOMP_DIR}" "${GEN_DIR}" "${ANALYSIS_DIR}"

# Extract generated C++ excerpt for module_start (0x08AF9774..0x08AF9888) for runtime debugging
echo "=== Extracting module_start generated C++ excerpt ==="
python3 - "${GEN_DIR}" "${ANALYSIS_DIR}/entry_unit_excerpt.txt" <<'PYEOF'
import pathlib, re, sys
gen_dir = pathlib.Path(sys.argv[1])
out_file = pathlib.Path(sys.argv[2])
lines_out = []
for p in sorted(gen_dir.glob("generated_unit_*.cpp")):
    txt = p.read_text(encoding="utf-8", errors="replace")
    if "08AF9774" in txt or "08AF985C" in txt:
        lines_out.append(f"=== {p.name} (0x08AF9774..0x08AF9888) ===")
        src_lines = txt.splitlines()
        start_idx = None
        end_idx = None
        for i, ln in enumerate(src_lines):
            if start_idx is None and ("08AF9774" in ln or "L_08AF9774" in ln):
                start_idx = max(0, i - 15)
            if start_idx is not None and ("L_08AF9888:" in ln or "0x08AF9888" in ln) and i > start_idx + 10:
                end_idx = min(len(src_lines), i + 25)
                break
        if start_idx is not None:
            if end_idx is None:
                end_idx = min(len(src_lines), start_idx + 350)
            for idx in range(start_idx, end_idx):
                lines_out.append(f"{idx + 1}: {src_lines[idx]}")
        break
report = "\n".join(lines_out) if lines_out else "No generated_unit containing 08AF9774 found."
out_file.write_text(report + "\n", encoding="utf-8")
print(report[:6000])
PYEOF

# Re-scan C++ sources so t3b_generated_bridge.cpp is compiled in t3b_generated_code
mapfile -t EMITTED_CPP < <(find "${GEN_DIR}" -type f \( -name "*.cpp" -o -name "*.cc" -o -name "*.cxx" \) | sort)

# Inspect first generated file header/includes for CI logs
echo "=== Sample includes from ${EMITTED_CPP[0]} ==="
head -n 25 "${EMITTED_CPP[0]}" || true

# Generate CMake manifest consumed by app/src/main/cpp/CMakeLists.txt
MANIFEST="${GEN_DIR}/generated_sources.cmake"
{
  echo "# Auto-generated by scripts/run_psprecomp.sh from real PSPRecomp output."
  echo "# Do not edit manually; contains zero fabricated offsets or NIDs."
  echo "set(PSPRECOMP_HAS_GENERATED_GAME_CODE ON)"
  echo "set(PSPRECOMP_GENERATED_SOURCES"
  for src in "${EMITTED_CPP[@]}"; do
    rel="${src#${GEN_DIR}/}"
    echo "    \"\${CMAKE_CURRENT_LIST_DIR}/${rel}\""
  done
  echo ")"
} > "${MANIFEST}"

echo "Wrote CMake source manifest: ${MANIFEST}"
