#!/usr/bin/env bash
set -euo pipefail

# Offline local Nintendo Switch NSP staging & packaging helper for WinterMemories (《冬日狂想曲》).
# Title ID: 01009D6A00000000 (Base Application ID; bit 12 = 0 avoids DBI DLC ID warning)
#
# Modes:
#   --mode external   (default) ExeFS + shader-only RomFS; game data is read at runtime from
#                     sdmc:/switch/WinterMemories/data/ on the SD card.
#   --mode standalone ExeFS + shader RomFS + bundled read-only game data copied from
#                     --data-dir (default: 样本/clean_v104/, the clean merged Steam + official v1.04 RPG Maker MV
#                     `www/` root) into romfs/data/ of the
#                     .gitignore'd build/nsp_stage/ (the source directory is NEVER modified).
#
# Options:
#   --keys <path>     Path to user's own local prod.keys (e.g. keys/prod.keys; passed to
#                     hacbrewpack only, NEVER bundled/copied/fetched)
#   --icon <path>     Override 256x256 RGB baseline SOF0 JPEG icon (default: assets/icon.jpg)
#   --data-dir <dir>  Override read-only game data source for standalone mode
#                     (default: 样本/clean_v104)
#   --override-dir <dir>
#                     Optional local Switch UI/tutorial asset override directory overlaid
#                     onto staged romfs/data/ before building winter_vfs.idx
#                     (default: 样本/switch_overrides; ignored if missing/empty)
#   --stage-only      Stage & validate build/nsp_stage/{exefs,control,romfs} without signing an NSP
#   --stage-dir <dir> Override staging directory (default: build/nsp_stage)
#   --out-dir <dir>   Override NSP output directory (default: build/nsp_out)

ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
TITLE_ID="01009D6A00000000"
MODE="external"
KEYS_PATH=""
STAGE_ONLY=0
ICON_SRC="${ROOT}/assets/icon.jpg"
DATA_DIR="${ROOT}/样本/clean_v104"
OVERRIDE_DIR="${ROOT}/样本/switch_overrides"
STAGE_DIR="${ROOT}/build/nsp_stage"
OUT_DIR="${ROOT}/build/nsp_out"
LOG="[WinterMemories]"

usage() {
    cat >&2 <<'EOF'
Usage: scripts/package-nsp.sh [--mode <external|standalone>] [--keys keys/prod.keys] [--icon <jpg>]
                              [--data-dir <dir>] [--override-dir <dir>] [--stage-only]
                              [--stage-dir <dir>] [--out-dir <dir>]
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --mode)
            [[ $# -ge 2 ]] || { usage; exit 2; }
            MODE="$2"
            shift 2
            ;;
        --keys)
            [[ $# -ge 2 ]] || { usage; exit 2; }
            KEYS_PATH="$2"
            shift 2
            ;;
        --icon)
            [[ $# -ge 2 ]] || { usage; exit 2; }
            ICON_SRC="$2"
            shift 2
            ;;
        --data-dir)
            [[ $# -ge 2 ]] || { usage; exit 2; }
            DATA_DIR="$2"
            shift 2
            ;;
        --override-dir)
            [[ $# -ge 2 ]] || { usage; exit 2; }
            OVERRIDE_DIR="$2"
            shift 2
            ;;
        --stage-only)
            STAGE_ONLY=1
            shift
            ;;
        --stage-dir)
            [[ $# -ge 2 ]] || { usage; exit 2; }
            STAGE_DIR="$2"
            shift 2
            ;;
        --out-dir)
            [[ $# -ge 2 ]] || { usage; exit 2; }
            OUT_DIR="$2"
            shift 2
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "ERROR: Unknown option: $1" >&2
            usage
            exit 2
            ;;
    esac
done

if [[ "${MODE}" != "external" && "${MODE}" != "standalone" ]]; then
    echo "ERROR: --mode must be 'external' or 'standalone' (got '${MODE}')" >&2
    exit 2
fi
if [[ ! -f "${ICON_SRC}" ]]; then
    echo "ERROR: icon not found: ${ICON_SRC}" >&2
    exit 1
fi

# 1. Ensure compiled SM53 shaders & Switch ExeFS/NACP artifacts exist
SWITCH_BUILD="${ROOT}/build/switch"
EXEFS_SRC="${SWITCH_BUILD}/exefs"
NACP_SRC="${SWITCH_BUILD}/control.nacp"
SHADERS_DIR="${ROOT}/romfs/shaders"

shopt -s nullglob
GLSL_SRCS=("${ROOT}"/shaders/*.glsl)
DKSH_SRCS=("${SHADERS_DIR}"/*.dksh)
shopt -u nullglob

if [[ ${#GLSL_SRCS[@]} -gt 0 && ${#DKSH_SRCS[@]} -ne ${#GLSL_SRCS[@]} ]]; then
    echo "${LOG} Building SM53 .dksh shaders..."
    bash "${ROOT}/scripts/build-shaders.sh"
    shopt -s nullglob
    DKSH_SRCS=("${SHADERS_DIR}"/*.dksh)
    shopt -u nullglob
fi

if [[ ! -f "${EXEFS_SRC}/main" || ! -f "${EXEFS_SRC}/main.npdm" || ! -f "${NACP_SRC}" ]]; then
    echo "${LOG} Switch ExeFS/NACP missing; running scripts/build-switch.sh..."
    bash "${ROOT}/scripts/build-switch.sh"
fi

# 2. Prepare clean .gitignore'd staging directory
rm -rf "${STAGE_DIR}"
mkdir -p "${STAGE_DIR}/exefs" "${STAGE_DIR}/control" "${STAGE_DIR}/romfs/shaders"

cp -f "${EXEFS_SRC}/main" "${STAGE_DIR}/exefs/main"
cp -f "${EXEFS_SRC}/main.npdm" "${STAGE_DIR}/exefs/main.npdm"
cp -f "${NACP_SRC}" "${STAGE_DIR}/control/control.nacp"

if [[ ${#DKSH_SRCS[@]} -eq 0 ]]; then
    echo "ERROR: No compiled .dksh shaders found in ${SHADERS_DIR}" >&2
    exit 1
fi
for dksh in "${DKSH_SRCS[@]}"; do
    cp -f "${dksh}" "${STAGE_DIR}/romfs/shaders/"
done

ICON_DST="${STAGE_DIR}/control/icon_AmericanEnglish.dat"
cp -f "${ICON_SRC}" "${ICON_DST}"

if [[ "${MODE}" == "external" ]]; then
    echo "${LOG} Staging EXTERNAL mode (ExeFS + ${#DKSH_SRCS[@]} SM53 shaders; data read from sdmc:/switch/WinterMemories/data/)..."
else
    echo "${LOG} Staging STANDALONE mode from local read-only ${DATA_DIR}..."
    if [[ ! -d "${DATA_DIR}" ]]; then
        echo "ERROR: game data directory not found: ${DATA_DIR}" >&2
        exit 1
    fi
    mkdir -p "${STAGE_DIR}/romfs/data"
    # Read-only copy (dereference symlinks; source tree is never written to).
    cp -rL --no-preserve=mode,ownership "${DATA_DIR}/." "${STAGE_DIR}/romfs/data/"
    chmod -R u+rwX "${STAGE_DIR}/romfs/data"
    if [[ -n "${OVERRIDE_DIR}" && -d "${OVERRIDE_DIR}" ]]; then
        python3 - "${STAGE_DIR}/romfs/data" "${OVERRIDE_DIR}" "${LOG}" <<'PY'
import os, pathlib, shutil, sys

stage_data = pathlib.Path(sys.argv[1])
ov_root = pathlib.Path(sys.argv[2])
log_prefix = sys.argv[3]
INDEX_FILENAME = "winter_vfs.idx"

def normalize_key(rel_path: str) -> str:
    raw = rel_path.replace("\\", "/")
    parts: list[str] = []
    for seg in raw.split("/"):
        if not seg or seg == ".":
            continue
        if seg == "..":
            if parts:
                parts.pop()
            continue
        parts.append("".join(chr(ord(c) + 32) if "A" <= c <= "Z" else c for c in seg))
    return "/".join(parts)

def same_stem_counterparts(key: str) -> list[str]:
    slash = key.rfind("/")
    dot = key.rfind(".")
    if dot == -1 or dot < slash:
        return []
    stem = key[:dot]
    ext = key[dot:]
    if ext == ".png":
        return [stem + ".rpgmvp"]
    if ext == ".rpgmvp":
        return [stem + ".png"]
    if ext == ".ogg":
        return [stem + ".rpgmvo", stem + ".m4a"]
    if ext == ".m4a":
        return [stem + ".rpgmvo", stem + ".ogg"]
    if ext == ".rpgmvo":
        return [stem + ".ogg", stem + ".m4a"]
    if ext in (".webm", ".mp4"):
        return [stem + ".rpgmvm"]
    if ext == ".rpgmvm":
        return [stem + ".webm", stem + ".mp4"]
    return []

# Collect override files (following symlinks) matching RpgmvVfs::apply_override_directory sort/dedup.
raw_overrides: list[tuple[str, str, pathlib.Path]] = []
for dirpath, _dirnames, filenames in os.walk(ov_root, followlinks=True):
    for fn in filenames:
        full = pathlib.Path(dirpath) / fn
        if not full.is_file():
            continue
        rel = full.relative_to(ov_root).as_posix()
        key = normalize_key(rel)
        if not key or key == INDEX_FILENAME:
            continue
        raw_overrides.append((key, rel, full))

raw_overrides.sort(key=lambda item: (item[0], item[1]))
unique_overrides: list[tuple[str, str, pathlib.Path]] = []
override_keys: set[str] = set()
for item in raw_overrides:
    if item[0] in override_keys:
        continue
    override_keys.add(item[0])
    unique_overrides.append(item)

if unique_overrides:
    staged_by_key: dict[str, list[pathlib.Path]] = {}
    for dirpath, _dirnames, filenames in os.walk(stage_data):
        for fn in filenames:
            full = pathlib.Path(dirpath) / fn
            if not full.is_file():
                continue
            rel = full.relative_to(stage_data).as_posix()
            key = normalize_key(rel)
            if key:
                staged_by_key.setdefault(key, []).append(full)

    removed_stale = 0
    applied_rels: list[str] = []
    for key, rel, src_path in unique_overrides:
        # 1. Remove stale same-stem encrypted/plaintext counterparts unless explicitly overridden too.
        for alt in same_stem_counterparts(key):
            if alt in override_keys:
                continue
            for stale_p in staged_by_key.pop(alt, []):
                if stale_p.exists():
                    stale_p.unlink()
                    removed_stale += 1

        # 2. Remove existing file(s) with identical ASCII-lowercased key (handles ext4 case collisions).
        for old_p in staged_by_key.pop(key, []):
            if old_p.exists():
                old_p.unlink()
                if old_p.relative_to(stage_data).as_posix() != rel:
                    removed_stale += 1

        dst_path = stage_data / rel
        dst_path.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(src_path, dst_path)
        os.chmod(dst_path, 0o644)
        staged_by_key[key] = [dst_path]
        applied_rels.append(rel)

    print(
        f"{log_prefix} Applied {len(applied_rels)} Switch override file(s) from {ov_root} "
        f"(removed {removed_stale} stale counterpart/case-variant file(s)): {' '.join(applied_rels)}"
    )
PY
    fi
    python3 "${ROOT}/scripts/build-vfs-index.py" "${STAGE_DIR}/romfs/data"
fi

# Copy validated baseline 256x256 JPEG icon to CJK/JP language slots
for extra_icon in icon_Japanese.dat icon_SimplifiedChinese.dat icon_TraditionalChinese.dat; do
    cp -f "${ICON_DST}" "${STAGE_DIR}/control/${extra_icon}"
done

# 3. Validate staged ExeFS, Control NACP, Baseline 256x256 RGB SOF0 JPEG Icon, and RomFS
python3 - "${STAGE_DIR}" "${MODE}" "${#DKSH_SRCS[@]}" <<'PY'
import pathlib, struct, sys

stage = pathlib.Path(sys.argv[1])
mode = sys.argv[2]
expected_dksh = int(sys.argv[3])

nso = (stage / "exefs" / "main").read_bytes()
npdm = (stage / "exefs" / "main.npdm").read_bytes()
nacp = (stage / "control" / "control.nacp").read_bytes()
icon = (stage / "control" / "icon_AmericanEnglish.dat").read_bytes()

if nso[:4] != b"NSO0":
    sys.exit("ERROR: staged exefs/main missing NSO0 magic")
if npdm[:4] != b"META":
    sys.exit("ERROR: staged exefs/main.npdm missing META magic")
aci_off = struct.unpack_from("<I", npdm, 0x70)[0]
if npdm[aci_off : aci_off + 4] != b"ACI0":
    sys.exit("ERROR: staged exefs/main.npdm missing ACI0 section")
tid = struct.unpack_from("<Q", npdm, aci_off + 0x10)[0]
if tid != 0x01009D6A00000000:
    sys.exit(f"ERROR: staged NPDM Title ID {tid:#018x} != 0x01009d6a00000000")
if len(nacp) != 0x4000:
    sys.exit("ERROR: staged control.nacp size != 16384")
for slot in range(16):
    base = slot * 0x300
    st = nacp[base : base + 0x200].split(b"\x00", 1)[0].decode("utf-8")
    sa = nacp[base + 0x200 : base + 0x300].split(b"\x00", 1)[0].decode("utf-8")
    if st != "冬日狂想曲" or sa != "Dojin Otome / Switch Port":
        sys.exit(f"ERROR: staged NACP slot {slot} mismatch: {st!r} / {sa!r}")
if nacp[0x3034] != 0 or nacp[0x3035] != 1:
    sys.exit(f"ERROR: staged NACP Screenshot/VideoCapture ({nacp[0x3034]}, {nacp[0x3035]}) != (0, 1)")

# Validate baseline RGB SOF0 256x256 JPEG icon
if len(icon) > 128 * 1024 or icon[:2] != b"\xff\xd8" or icon[-2:] != b"\xff\xd9":
    sys.exit("ERROR: staged icon is not a valid <= 128 KiB JPEG")
pos = 2
sof0 = None
while pos < len(icon):
    if icon[pos] != 0xFF:
        sys.exit("ERROR: malformed JPEG marker in staged icon")
    while pos < len(icon) and icon[pos] == 0xFF:
        pos += 1
    if pos >= len(icon):
        sys.exit("ERROR: truncated JPEG marker in staged icon")
    m = icon[pos]
    pos += 1
    if m == 0xD9:
        break
    if m in (0x01, 0xD8) or (0xD0 <= m <= 0xD7):
        continue
    if pos + 2 > len(icon):
        sys.exit("ERROR: truncated JPEG segment in staged icon")
    seg_len = struct.unpack_from(">H", icon, pos)[0]
    body = icon[pos + 2 : pos + seg_len]
    pos += seg_len
    if m == 0xC2:
        sys.exit("ERROR: staged icon uses progressive SOF2; Switch requires baseline SOF0")
    if m == 0xC0:
        _p, h, w, comps = struct.unpack_from(">BHHB", body, 0)
        sof0 = (w, h, comps)
    elif m == 0xDA:
        break
if sof0 != (256, 256, 3):
    sys.exit(f"ERROR: staged icon SOF0 {sof0} != (256, 256, 3)")

dkshs = sorted((stage / "romfs" / "shaders").glob("*.dksh"))
if len(dkshs) != expected_dksh:
    sys.exit(f"ERROR: staged shader count {len(dkshs)} != {expected_dksh}")

data_summary = "external (sdmc:/switch/WinterMemories/data/)"
if mode == "standalone":
    data_root = stage / "romfs" / "data"
    files = [p for p in data_root.rglob("*") if p.is_file()]
    if not files:
        sys.exit("ERROR: standalone RomFS data is empty")
    if not (data_root / "data" / "System.json").is_file():
        sys.exit("ERROR: standalone RomFS missing data/System.json (expected RPG Maker MV www/ root)")
    if not (data_root / "fonts" / "LOLITA.ttf").is_file():
        sys.exit("ERROR: standalone RomFS missing fonts/LOLITA.ttf")
    if not (data_root / "fonts" / "setofont.ttf").is_file():
        sys.exit("ERROR: standalone RomFS missing fonts/setofont.ttf")
    idx_file = data_root / "winter_vfs.idx"
    if not idx_file.is_file() or idx_file.stat().st_size < 20:
        sys.exit("ERROR: standalone RomFS missing or empty winter_vfs.idx")
    if idx_file.read_bytes()[:8] != b"SVFS1\x00\x00\x00":
        sys.exit("ERROR: standalone RomFS winter_vfs.idx missing SVFS1 magic")
    banned_ext = {".rpgsave", ".exe", ".dll", ".rar", ".psd", ".pak"}
    banned = sorted(str(p.relative_to(data_root)) for p in files if p.suffix.lower() in banned_ext)
    if banned:
        sys.exit(f"ERROR: standalone RomFS contains banned files ({len(banned)}): {banned[:8]}")
    total_mib = sum(p.stat().st_size for p in files) / (1024 * 1024)
    data_summary = (
        f"{len(files)} files ({total_mib:.1f} MiB; data/System.json OK; "
        f"LOLITA+setofont OK; winter_vfs.idx OK {idx_file.stat().st_size} B; "
        f"0 .rpgsave/.exe/.dll/.rar/.psd/.pak) in romfs/data/"
    )

print(
    f"[WinterMemories] Stage VERIFIED ({mode}): exefs/main({len(nso)} B), "
    f"exefs/main.npdm(tid={tid:#018x}, {len(npdm)} B), control.nacp({len(nacp)} B, 16/16 langs), "
    f"icon(256x256 RGB SOF0 JPEG, {len(icon)} B), shaders={len(dkshs)} .dksh, data={data_summary}"
)
PY

# 4. Invoke hacbrewpack ONLY when not --stage-only AND --keys given AND hacbrewpack available
HACBREWPACK_BIN="$(command -v hacbrewpack || true)"
if [[ -z "${HACBREWPACK_BIN}" && -x "${ROOT}/build/tools/hacbrewpack" ]]; then
    HACBREWPACK_BIN="${ROOT}/build/tools/hacbrewpack"
fi
TITLE_ID_LOWER="$(printf '%s' "${TITLE_ID}" | tr 'A-F' 'a-f')"
NSP_TMP_DIR="${ROOT}/build/nsp_tmp"
FINAL_NSP="${OUT_DIR}/WinterMemories.nsp"
EXACT_CMD="bash scripts/package-nsp.sh --mode ${MODE} --keys keys/prod.keys"

if [[ "${STAGE_ONLY}" -eq 0 && -n "${KEYS_PATH}" && -n "${HACBREWPACK_BIN}" ]]; then
    if [[ ! -f "${KEYS_PATH}" ]]; then
        echo "ERROR: prod.keys not found at ${KEYS_PATH}" >&2
        exit 1
    fi
    mkdir -p "${OUT_DIR}"
    rm -rf "${NSP_TMP_DIR}"
    mkdir -p "${NSP_TMP_DIR}/temp" "${NSP_TMP_DIR}/nca"
    rm -f "${OUT_DIR}/${TITLE_ID_LOWER}.nsp" "${FINAL_NSP}"

    HBP_ARGS=(
        -k "${KEYS_PATH}"
        --nologo
        --tempdir "${NSP_TMP_DIR}/temp"
        --ncadir "${NSP_TMP_DIR}/nca"
        --nspdir "${OUT_DIR}"
        --exefsdir "${STAGE_DIR}/exefs"
        --romfsdir "${STAGE_DIR}/romfs"
        --controldir "${STAGE_DIR}/control"
    )
    if "${HACBREWPACK_BIN}" --help 2>&1 | grep -q -- '--titleid'; then
        HBP_ARGS+=(--titleid "${TITLE_ID}")
    fi

    echo "${LOG} Signing NSP with local ${HACBREWPACK_BIN}..."
    # Filter hacbrewpack unknown-key warnings so zero key material is ever printed to logs.
    set +o pipefail
    "${HACBREWPACK_BIN}" "${HBP_ARGS[@]}" 2>&1 | grep -Ev 'Failed to match key|\(value "[0-9a-fA-F]+"'
    HBP_RC="${PIPESTATUS[0]}"
    set -o pipefail
    if [[ "${HBP_RC}" -ne 0 ]]; then
        echo "ERROR: hacbrewpack exited with status ${HBP_RC}" >&2
        exit "${HBP_RC}"
    fi

    RAW_NSP="${OUT_DIR}/${TITLE_ID_LOWER}.nsp"
    if [[ -f "${RAW_NSP}" ]]; then
        mv -f "${RAW_NSP}" "${FINAL_NSP}"
    elif [[ ! -f "${FINAL_NSP}" ]]; then
        echo "ERROR: Expected NSP not produced at ${RAW_NSP}" >&2
        exit 1
    fi
    rm -rf "${NSP_TMP_DIR}"
    NSP_BYTES="$(stat -c%s "${FINAL_NSP}")"
    echo "${LOG} NSP created: ${FINAL_NSP} (${NSP_BYTES} B)"
else
    echo "${LOG} Staging complete (no NSP written; never creates fake NSPs or embeds keys)."
    if [[ "${STAGE_ONLY}" -eq 0 ]]; then
        if [[ -z "${HACBREWPACK_BIN}" ]]; then
            echo "${LOG} Note: 'hacbrewpack' not found in PATH or ${ROOT}/build/tools/hacbrewpack."
        fi
        if [[ -z "${KEYS_PATH}" ]]; then
            echo "${LOG} Note: '--keys keys/prod.keys' not provided."
        fi
    fi
    echo "${LOG} To finish signing locally with your own prod.keys, run:"
    echo "  ${EXACT_CMD}"
fi
