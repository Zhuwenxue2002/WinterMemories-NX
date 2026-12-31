#!/usr/bin/env bash
set -euo pipefail

# Gate 4: Compile all shaders/*.glsl with devkitPro uam into romfs/shaders/*.dksh
# and audit every compiled DKSH binary for zero Maxwell SM52/SM53 scratch spill (scr=0)
# and zero driver constant buffer 1 usage (cb1=0).
# Expected sources: ui_sprite_{vsh,fsh}, mv_quad_{vsh,fsh}, mv_tone_fsh.

ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
OUT_DIR="${ROOT}/romfs/shaders"
DEVKITPRO="${DEVKITPRO:-/opt/devkitpro}"
UAM_BIN="${UAM_BIN:-${DEVKITPRO}/tools/bin/uam}"

shopt -s nullglob
SHADER_GLSLS=("${ROOT}"/shaders/*.glsl)
shopt -u nullglob

if [[ ${#SHADER_GLSLS[@]} -eq 0 ]]; then
    echo "[WinterMemories] Gate 4 PASSED: 0 shader sources in shaders/*.glsl (nothing to compile yet)."
    exit 0
fi

if [[ ! -x "${UAM_BIN}" ]]; then
    echo "ERROR: devkitPro uam compiler not found at ${UAM_BIN}" >&2
    exit 1
fi

mkdir -p "${OUT_DIR}"
rm -f "${OUT_DIR}"/*.dksh

count=0
for src in "${SHADER_GLSLS[@]}"; do
    base="$(basename "${src}" .glsl)"
    stage=""
    if [[ "${base}" == *_vsh ]]; then
        stage="vert"
    elif [[ "${base}" == *_fsh ]]; then
        stage="frag"
    elif [[ "${base}" == *_csh ]]; then
        stage="comp"
    else
        echo "ERROR: Unknown shader stage suffix (expected *_vsh.glsl, *_fsh.glsl, or *_csh.glsl): ${src}" >&2
        exit 1
    fi
    "${UAM_BIN}" -s "${stage}" "${src}" -o "${OUT_DIR}/${base}.dksh"
    count=$((count + 1))
done
echo "[WinterMemories] uam compiled ${count} shader(s) into ${OUT_DIR}"

echo "[WinterMemories] Auditing compiled .dksh binaries (per_warp_scratch_sz == 0 && cb1 == 0 gate)..."
python3 - "${ROOT}/scripts/audit-dksh.py" "${OUT_DIR}" "${ROOT}/shaders" <<'PY'
import glob
import os
import re
import subprocess
import sys

audit, dksh_dir, shaders_dir = sys.argv[1], sys.argv[2], sys.argv[3]
expected_glsls = sorted(glob.glob(os.path.join(shaders_dir, "*.glsl")))
expected_names = [os.path.splitext(os.path.basename(p))[0] + ".dksh" for p in expected_glsls]
files = sorted(glob.glob(os.path.join(dksh_dir, "*.dksh")))
actual_names = [os.path.basename(p) for p in files]
if len(files) != len(expected_glsls) or actual_names != expected_names:
    print(
        f"ERROR: Expected {len(expected_glsls)} .dksh files {expected_names}, "
        f"got {len(files)} {actual_names}",
        file=sys.stderr,
    )
    sys.exit(1)

res = subprocess.run([sys.executable, audit] + files, capture_output=True, text=True)
if res.stdout:
    print(res.stdout.strip())
if res.stderr:
    print(res.stderr.strip(), file=sys.stderr)
if res.returncode != 0:
    sys.exit(res.returncode)

stat_re = re.compile(r"\bscr=(\d+)\s+cb1=\s*(\d+)")
checked = 0
bad = []
for line in res.stdout.splitlines():
    m = stat_re.search(line)
    if not m:
        continue
    checked += 1
    if int(m.group(1)) != 0 or int(m.group(2)) != 0:
        bad.append(line)
if checked != len(files):
    print(f"ERROR: audit-dksh.py reported {checked} shader stat lines, expected {len(files)}", file=sys.stderr)
    sys.exit(1)
if bad:
    print("ERROR: SM52/SM53 per-warp scratch spill or cb1 usage detected!", file=sys.stderr)
    for b in bad:
        print("  ", b, file=sys.stderr)
    sys.exit(1)

print(f"[WinterMemories] Gate 4 PASSED: All {len(files)} .dksh shaders passed scr=0 && cb1=0 gate.")
PY
