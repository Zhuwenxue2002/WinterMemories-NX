#!/usr/bin/env bash
set -euo pipefail

# Gate 6: Real-asset headless end-to-end verification against read-only `样本/clean_v104`
# overlaid with all 16 art-faithful Switch tutorial overrides (`样本/switch_overrides`).
# Runs Release `test_mv_vfs` (69,604-file SVFS1 mount, 67,990 images, 1,262 Vorbis OGGs)
# and `winter_proof` (15 walkthrough scenes + 10 Switch UX previews = 25 PNGs, Map010 60f bench,
# 16-slot save/load thumbnail roundtrip, common save), then strictly asserts every metric and PNG.

ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${ROOT}/build/release"
SAMPLE_DIR="${ROOT}/样本/clean_v104"
OVERRIDE_DIR="${ROOT}/样本/switch_overrides"
OUT_DIR="${ROOT}/build/gate6_proof"
UX_DIR="${ROOT}/build/gate6_ux_preview"
EXPECTED_OVERRIDES=16
EXPECTED_WALKTHROUGH_PNGS=15
EXPECTED_UX_PNGS=10
MAX_MAP010_AVG_MS="4.0"
LOG="[WinterMemories]"

if [[ ! -f "${SAMPLE_DIR}/data/System.json" ]]; then
    echo "${LOG} ERROR: Read-only clean sample missing: ${SAMPLE_DIR}/data/System.json" >&2
    exit 1
fi

if [[ ! -d "${OVERRIDE_DIR}/img/pictures" ]]; then
    echo "${LOG} ERROR: Switch overrides directory missing: ${OVERRIDE_DIR}/img/pictures" >&2
    echo "${LOG} Run: python3 scripts/build-switch-overrides.py" >&2
    exit 1
fi

OVERRIDE_COUNT="$(find "${OVERRIDE_DIR}/img/pictures" -maxdepth 1 -type f -name '*.rpgmvp' | wc -l)"
if [[ "${OVERRIDE_COUNT}" -ne "${EXPECTED_OVERRIDES}" ]]; then
    echo "${LOG} ERROR: Expected ${EXPECTED_OVERRIDES} .rpgmvp overrides in ${OVERRIDE_DIR}/img/pictures, found ${OVERRIDE_COUNT}" >&2
    exit 1
fi

if [[ ! -x "${BUILD_DIR}/test_mv_vfs" || ! -x "${BUILD_DIR}/winter_proof" ]]; then
    echo "${LOG} Gate 6: Release binaries missing; configuring and building release preset..."
    cmake --preset release
    cmake --build "${BUILD_DIR}" -j"$(nproc)"
fi

echo "${LOG} Gate 6 [1/3]: Running Release test_mv_vfs (69,604-file clean_v104 asset & SVFS1 decode)..."
"${BUILD_DIR}/test_mv_vfs"

echo "${LOG} Gate 6 [2/3]: Running Release winter_proof (${EXPECTED_WALKTHROUGH_PNGS} scenes + ${EXPECTED_UX_PNGS} UX previews)..."
rm -rf "${OUT_DIR}" "${UX_DIR}"
mkdir -p "${OUT_DIR}" "${UX_DIR}"

SUMMARY_LOG="$(mktemp)"
trap 'rm -f "${SUMMARY_LOG}"' EXIT

"${BUILD_DIR}/winter_proof" \
    --data "${SAMPLE_DIR}" \
    --overrides "${OVERRIDE_DIR}" \
    --out-dir "${OUT_DIR}" \
    --preview-ux "${UX_DIR}" | tee "${SUMMARY_LOG}"

echo "${LOG} Gate 6 [3/3]: Auditing [PROOF] SUMMARY, Map010 perf (< ${MAX_MAP010_AVG_MS} ms/f), and 25/25 745x400 PNGs..."
python3 - "${SUMMARY_LOG}" "${OUT_DIR}" "${UX_DIR}" "${EXPECTED_WALKTHROUGH_PNGS}" "${EXPECTED_UX_PNGS}" "${EXPECTED_OVERRIDES}" "${MAX_MAP010_AVG_MS}" <<'PY'
import pathlib, re, struct, sys

summary_log = pathlib.Path(sys.argv[1]).read_text(encoding="utf-8", errors="replace")
out_dir = pathlib.Path(sys.argv[2])
ux_dir = pathlib.Path(sys.argv[3])
expected_walk = int(sys.argv[4])
expected_ux = int(sys.argv[5])
expected_overrides = int(sys.argv[6])
max_avg_ms = float(sys.argv[7])

ov_match = re.search(r"\[PROOF\] Applied (\d+) Switch override files", summary_log)
if not ov_match or int(ov_match.group(1)) != expected_overrides:
    sys.exit(
        f"ERROR: Expected {expected_overrides} applied Switch overrides in winter_proof output, "
        f"matched={ov_match.group(1) if ov_match else None}"
    )

ux_match = re.search(r"\[PROOF\] UX PREVIEWS generated=(\d+)", summary_log)
if not ux_match or int(ux_match.group(1)) != expected_ux:
    sys.exit(
        f"ERROR: Expected UX PREVIEWS generated={expected_ux}, "
        f"matched={ux_match.group(1) if ux_match else None}"
    )

summary_line = None
for line in summary_log.splitlines():
    if "[PROOF] SUMMARY " in line:
        summary_line = line.strip()

if not summary_line:
    sys.exit("ERROR: [PROOF] SUMMARY line not found in winter_proof output")

kv = {}
for tok in summary_line.split():
    if "=" in tok:
        k, v = tok.split("=", 1)
        kv[k] = v

required = {
    "pngs": str(expected_walk),
    "errors": "0",
    "js_errors": "0",
    "missing_assets": "0",
    "known_missing": "0",
    "roundtrip_ok": "1",
    "actor_name": "弟弟",
}
for k, want in required.items():
    got = kv.get(k)
    if got != want:
        sys.exit(f"ERROR: [PROOF] SUMMARY mismatch for {k}: got {got!r}, expected {want!r} ({summary_line})")

if "map010_avg_ms" not in kv:
    sys.exit(f"ERROR: map010_avg_ms missing from summary ({summary_line})")
avg_ms = float(kv["map010_avg_ms"])
p95_ms = float(kv.get("map010_p95_ms", "0"))
max_ms = float(kv.get("map010_max_ms", "0"))
if not (0.0 < avg_ms < max_avg_ms):
    sys.exit(f"ERROR: Map010 avg frame time {avg_ms:.3f} ms/f violates < {max_avg_ms:.3f} ms/f")

try:
    from PIL import Image
except ImportError as exc:
    sys.exit(f"ERROR: Python PIL/Pillow is required to validate Gate 6 PNG pixel content: {exc}")

def audit_png_dir(directory: pathlib.Path, expected_count: int, label: str) -> list[pathlib.Path]:
    pngs = sorted(directory.glob("*.png"))
    if len(pngs) != expected_count:
        sys.exit(f"ERROR: Found {len(pngs)} {label} PNG(s) in {directory}, expected {expected_count}")
    for p in pngs:
        raw = p.read_bytes()
        if len(raw) < 64 or raw[:8] != b"\x89PNG\r\n\x1a\n":
            sys.exit(f"ERROR: Invalid or truncated PNG header: {p.name} ({len(raw)} B)")
        if raw[12:16] != b"IHDR":
            sys.exit(f"ERROR: PNG missing IHDR chunk: {p.name}")
        w, h = struct.unpack(">II", raw[16:24])
        if (w, h) != (745, 400):
            sys.exit(f"ERROR: {p.name} dimensions {w}x{h} != 745x400")
        with Image.open(p) as im:
            rgb = im.convert("RGB")
            if rgb.size != (745, 400):
                sys.exit(f"ERROR: Decoded {p.name} size {rgb.size} != (745, 400)")
            colors = rgb.getcolors(maxcolors=4096)
            if colors is not None and len(colors) < 8:
                sys.exit(f"ERROR: {p.name} appears solid/blank (only {len(colors)} unique RGB color(s))")
    return pngs

walk_pngs = audit_png_dir(out_dir, expected_walk, "walkthrough")
ux_pngs = audit_png_dir(ux_dir, expected_ux, "UX preview")
total_pngs = len(walk_pngs) + len(ux_pngs)

print(
    f"[WinterMemories] Gate 6 PASSED: test_mv_vfs OK; overrides={expected_overrides}/{expected_overrides}; "
    f"errors={kv['errors']} js_errors={kv['js_errors']} missing_assets={kv['missing_assets']} "
    f"known_missing={kv['known_missing']} roundtrip_ok={kv['roundtrip_ok']} "
    f"actor_name={kv['actor_name']} map010_avg_ms={avg_ms:.3f} (p95={p95_ms:.3f}, max={max_ms:.3f}) "
    f"pngs={len(walk_pngs)}+{len(ux_pngs)}={total_pngs}/25 (all 745x400 non-solid PNGs)"
)
PY
