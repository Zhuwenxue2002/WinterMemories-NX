#!/usr/bin/env bash
set -euo pipefail

# Gate 5: End-to-end Switch WinterMemories (《冬日狂想曲》) build + 5-gate audit pipeline:
#   1. Gate A source scan (zero libstdc++ flat_map/flat_set, SDL2/TTF/IMG/Mix/EGL/GL/ImGui,
#      ThreadPool, usbDs*, libmpg123, std::filesystem::equivalent, audrv*/audren* outside
#      AudrenMixer) + Smart Audit C drift report
#   2. Gate 4 shader build & scr=0/cb1=0 verification (if shaders/*.glsl exist)
#   3. devkitA64 Switch CMake/Ninja Release build -> WinterMemories.elf
#   4. Package control.nacp + dev WinterMemories.nro + NSP exefs/{main,main.npdm}
#   5. Gate B raw non-demangled nm (incl. mpg123_* ban) + Core 0 audrv*/audren* isolation +
#      .bss/.tbss/.sbss/COMMON <= 4 MiB + project stack frame < 4 KiB + DKSH embed
# Outputs: build/switch/{WinterMemories.elf,WinterMemories.nro,control.nacp,exefs/{main,main.npdm}}

ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${ROOT}/build/switch"
TITLE_ID="01009D6A00000000"
NACP_TITLE="冬日狂想曲"
NACP_AUTHOR="Dojin Otome / Switch Port"
NACP_VERSION="1.0.0"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --build-dir)
            if [[ $# -lt 2 ]]; then
                echo "Usage: $0 [--build-dir <dir>]" >&2
                exit 2
            fi
            BUILD_DIR="$2"
            shift 2
            ;;
        *)
            echo "Usage: $0 [--build-dir <dir>]" >&2
            exit 2
            ;;
    esac
done

export DEVKITPRO="${DEVKITPRO:-/opt/devkitpro}"
export DEVKITA64="${DEVKITPRO}/devkitA64"

echo "[WinterMemories] Step 1/5: Gate A source audit & Smart Audit C stdlib drift..."
python3 "${ROOT}/scripts/audit-nro-memory.py" --source-root "${ROOT}" --source-only

echo "[WinterMemories] Step 2/5: Checking/compiling SM53 DKSH shaders..."
shopt -s nullglob
SHADER_GLSLS=("${ROOT}"/shaders/*.glsl)
EXISTING_DKSHS=("${ROOT}"/romfs/shaders/*.dksh)
shopt -u nullglob
if [[ ${#SHADER_GLSLS[@]} -gt 0 ]]; then
    NEED_SHADERS=0
    if [[ ${#EXISTING_DKSHS[@]} -ne ${#SHADER_GLSLS[@]} ]]; then
        NEED_SHADERS=1
    else
        for src in "${SHADER_GLSLS[@]}"; do
            base="$(basename "${src}" .glsl)"
            if [[ ! -f "${ROOT}/romfs/shaders/${base}.dksh" || "${src}" -nt "${ROOT}/romfs/shaders/${base}.dksh" ]]; then
                NEED_SHADERS=1
                break
            fi
        done
    fi
    if [[ "${NEED_SHADERS}" -ne 0 ]]; then
        bash "${ROOT}/scripts/build-shaders.sh"
    fi
fi

echo "[WinterMemories] Step 3/5: Building native C++23 Switch ELF & static libraries into ${BUILD_DIR}..."
cmake -S "${ROOT}" -B "${BUILD_DIR}" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="${DEVKITPRO}/cmake/Switch.cmake" \
    -DCMAKE_BUILD_TYPE="${WINTER_BUILD_TYPE:-Release}" \
    -DWINTER_SD_LOG="${WINTER_SD_LOG:-OFF}" \
    -DWINTER_BUILD_TESTS=OFF
# Build every Switch target (winter_switch + all project archives). Later phases add
# winter_vfs / winter_mv / winter_app through cmake/mv_runtime.cmake and src/app/.
cmake --build "${BUILD_DIR}"

REQUIRED_SWITCH_ARCHIVES=(
    "libwinter_core.a"
    "libwinter_rhi_audio.a"
    "libwinter_ui_kit.a"
)
# Later-phase modules become mandatory archives as soon as CMake defines their target, so every
# project archive is Gate B / stack audited. Source dirs not yet wired into CMake only warn.
for opt_mod in vfs mv app; do
    if grep -q "libwinter_${opt_mod}\.a" "${BUILD_DIR}/build.ninja" 2>/dev/null; then
        REQUIRED_SWITCH_ARCHIVES+=("libwinter_${opt_mod}.a")
    elif [[ -d "${ROOT}/src/${opt_mod}" ]]; then
        echo "[WinterMemories] Note: src/${opt_mod}/ exists but target winter_${opt_mod} is not defined in CMake yet (Gate A source scan still covers it)."
    fi
done
for req_arch in "${REQUIRED_SWITCH_ARCHIVES[@]}"; do
    if [[ ! -f "${BUILD_DIR}/${req_arch}" ]]; then
        echo "ERROR: expected Switch static archive not found at ${BUILD_DIR}/${req_arch}" >&2
        exit 1
    fi
done
if grep -q "libqjs\.a" "${BUILD_DIR}/build.ninja" 2>/dev/null; then
    if [[ ! -f "${BUILD_DIR}/libqjs.a" ]]; then
        echo "ERROR: expected QuickJS-ng archive not found at ${BUILD_DIR}/libqjs.a" >&2
        exit 1
    fi
fi

ICON_JPG="${ROOT}/assets/icon.jpg"
if [[ ! -f "${ICON_JPG}" ]]; then
    echo "ERROR: missing ${ICON_JPG}" >&2
    exit 1
fi

NPDM_JSON="${ROOT}/switch/winter_npdm.json"
if [[ ! -f "${NPDM_JSON}" ]]; then
    echo "ERROR: missing ${NPDM_JSON}" >&2
    exit 1
fi

mkdir -p "${ROOT}/romfs"
cp -f "${ICON_JPG}" "${ROOT}/romfs/icon.jpg"

ROMFS_STAGE="${BUILD_DIR}/romfs"
rm -rf "${ROMFS_STAGE}"
mkdir -p "${ROMFS_STAGE}"
if [[ -d "${ROOT}/romfs" ]]; then
    cp -a "${ROOT}/romfs/." "${ROMFS_STAGE}/"
fi
cp -f "${ICON_JPG}" "${ROMFS_STAGE}/icon.jpg"

ELF_OUT="${BUILD_DIR}/WinterMemories.elf"
if [[ ! -f "${ELF_OUT}" ]]; then
    echo "ERROR: expected Switch ELF not found at ${ELF_OUT}" >&2
    exit 1
fi

# Prune stale non-WinterMemories Switch artifacts (old output names)
shopt -s nullglob
for stale_art in "${BUILD_DIR}"/*.elf "${BUILD_DIR}"/*.nacp "${BUILD_DIR}"/*.nro; do
    case "$(basename "${stale_art}")" in
        WinterMemories.elf|WinterMemories.nro|control.nacp) ;;
        *)
            echo "[WinterMemories] Removing stale artifact: ${stale_art}"
            rm -f "${stale_art}"
            ;;
    esac
done
shopt -u nullglob

CONTROL_NACP="${BUILD_DIR}/control.nacp"
NRO_OUT="${BUILD_DIR}/WinterMemories.nro"
EXEFS_DIR="${BUILD_DIR}/exefs"
NSO_OUT="${EXEFS_DIR}/main"
NPDM_OUT="${EXEFS_DIR}/main.npdm"

echo "[WinterMemories] Step 4/5: Packaging control.nacp + dev ${NRO_OUT} + ExeFS (${NSO_OUT}, ${NPDM_OUT})..."
"${DEVKITPRO}/tools/bin/nacptool" --create \
    "${NACP_TITLE}" "${NACP_AUTHOR}" "${NACP_VERSION}" "${CONTROL_NACP}" \
    "--titleid=${TITLE_ID}"

# Populate ALL 16 NACP language slots (incl. TraditionalChinese #13 & SimplifiedChinese #14)
# and set SupportedLanguageFlag to 0x0000FFFF so Switch Home Menu shows 冬日狂想曲 in Chinese.
python3 - "${CONTROL_NACP}" "${NACP_TITLE}" "${NACP_AUTHOR}" <<'PY'
import pathlib, struct, sys

nacp_p = pathlib.Path(sys.argv[1])
title_b = sys.argv[2].encode("utf-8")
author_b = sys.argv[3].encode("utf-8")
buf = bytearray(nacp_p.read_bytes())
if len(buf) != 0x4000:
    sys.exit(f"ERROR: {nacp_p} unexpected size {len(buf)}")
if len(title_b) >= 0x200 or len(author_b) >= 0x100:
    sys.exit("ERROR: NACP title/author exceeds field limit")

for slot in range(16):
    base = slot * 0x300
    buf[base : base + 0x200] = b"\x00" * 0x200
    buf[base : base + len(title_b)] = title_b
    buf[base + 0x200 : base + 0x300] = b"\x00" * 0x100
    buf[base + 0x200 : base + 0x200 + len(author_b)] = author_b

struct.pack_into("<I", buf, 0x302C, 0x0000FFFF)
buf[0x3034] = 0  # Screenshot = Allow
buf[0x3035] = 1  # VideoCapture = Manual (safe with system_resource_size=0; initialized via libnx appletInitializeGamePlayRecording)
nacp_p.write_bytes(buf)
PY

"${DEVKITPRO}/tools/bin/elf2nro" "${ELF_OUT}" "${NRO_OUT}" \
    "--icon=${ICON_JPG}" "--nacp=${CONTROL_NACP}" "--romfsdir=${ROMFS_STAGE}"

mkdir -p "${EXEFS_DIR}"
"${DEVKITPRO}/tools/bin/elf2nso" "${ELF_OUT}" "${NSO_OUT}"
"${DEVKITPRO}/tools/bin/npdmtool" "${NPDM_JSON}" "${NPDM_OUT}"

# Verify ExeFS & NACP magic / header integrity
python3 - "${NSO_OUT}" "${NPDM_OUT}" "${CONTROL_NACP}" <<'PY'
import pathlib, struct, sys

nso_p, npdm_p, nacp_p = [pathlib.Path(a) for a in sys.argv[1:4]]
nso = nso_p.read_bytes()
npdm = npdm_p.read_bytes()
nacp = nacp_p.read_bytes()

if nso[:4] != b"NSO0":
    sys.exit(f"ERROR: {nso_p} invalid NSO0 magic: {nso[:4]!r}")
if npdm[:4] != b"META":
    sys.exit(f"ERROR: {npdm_p} invalid META magic: {npdm[:4]!r}")
if len(nacp) != 0x4000:
    sys.exit(f"ERROR: {nacp_p} invalid NACP size: {len(nacp)} != 16384")

# Verify NPDM ACI0 Title ID matches 0x01009D6A00000000
aci_off = struct.unpack_from("<I", npdm, 0x70)[0]
if npdm[aci_off : aci_off + 4] != b"ACI0":
    sys.exit(f"ERROR: {npdm_p} missing ACI0 section at {aci_off:#x}")
tid = struct.unpack_from("<Q", npdm, aci_off + 0x10)[0]
if tid != 0x01009D6A00000000:
    sys.exit(f"ERROR: {npdm_p} ACI0 Title ID {tid:#018x} != 0x01009d6a00000000")

# Verify all 16 NACP language slots, SupportedLanguageFlag, SaveDataSize, Version, PresenceGroupId
for slot in range(16):
    base = slot * 0x300
    st = nacp[base : base + 0x200].split(b"\x00", 1)[0].decode("utf-8")
    sa = nacp[base + 0x200 : base + 0x300].split(b"\x00", 1)[0].decode("utf-8")
    if st != "冬日狂想曲" or sa != "Dojin Otome / Switch Port":
        sys.exit(f"ERROR: NACP slot {slot} mismatch: {st!r} / {sa!r}")
lang_flag = struct.unpack_from("<I", nacp, 0x302C)[0]
if lang_flag != 0x0000FFFF:
    sys.exit(f"ERROR: NACP SupportedLanguageFlag {lang_flag:#010x} != 0x0000ffff")
if nacp[0x3035] == 2:
    sys.exit("ERROR: NACP VideoCapture=2 (Automatic) is forbidden with system_resource_size=0")
if nacp[0x3034] != 0 or nacp[0x3035] != 1:
    sys.exit(f"ERROR: NACP Screenshot/VideoCapture ({nacp[0x3034]}, {nacp[0x3035]}) != (0, 1)")
save_sz = struct.unpack_from("<Q", nacp, 0x3080)[0]
if save_sz != 0x3E00000:
    sys.exit(f"ERROR: NACP UserAccountSaveDataSize {save_sz:#x} != 0x3e00000")
nacp_title = nacp[0x0000:0x0200].split(b"\x00", 1)[0].decode("utf-8")
nacp_author = nacp[0x0200:0x0300].split(b"\x00", 1)[0].decode("utf-8")
nacp_ver = nacp[0x3060:0x3070].split(b"\x00", 1)[0].decode("utf-8")
nacp_pgid = struct.unpack_from("<Q", nacp, 0x3038)[0]
if nacp_title != "冬日狂想曲" or nacp_author != "Dojin Otome / Switch Port" or nacp_ver != "1.0.0":
    sys.exit(f"ERROR: unexpected NACP metadata: {nacp_title!r} / {nacp_author!r} / {nacp_ver!r}")
if nacp_pgid != 0x01009D6A00000000:
    sys.exit(f"ERROR: NACP PresenceGroupId {nacp_pgid:#018x} != 0x01009d6a00000000")

print(
    f"[WinterMemories] ExeFS & NACP verified: main(NSO0, {len(nso)} B), "
    f"main.npdm(META/ACI0 tid={tid:#018x}, {len(npdm)} B), "
    f"control.nacp({nacp_title} / {nacp_author} / {nacp_ver}, 16/16 langs={lang_flag:#010x}, "
    f"save={save_sz:#x}, tid={nacp_pgid:#018x}, {len(nacp)} B)"
)
PY

echo "[WinterMemories] Step 5/5: Running DKSH embed & NRO/ELF/RAM/Stack final audits..."
shopt -s nullglob
DKSH_FILES=("${ROOT}"/romfs/shaders/*.dksh)
shopt -u nullglob
if [[ ${#DKSH_FILES[@]} -gt 0 ]]; then
    python3 "${ROOT}/scripts/audit-dksh.py" --nro "${NRO_OUT}" "${DKSH_FILES[@]}"
fi

# Gate B (raw nm incl. usbDs* direct-call ban on libwinter_*.a), static RAM <= 4 MiB, stack < 4 KiB
python3 "${ROOT}/scripts/audit-nro-memory.py" \
    --elf "${ELF_OUT}" \
    --build-dir "${BUILD_DIR}" \
    --require-icon \
    --expect-version "${NACP_VERSION}" \
    --max-bss-mib 4.0 \
    --max-stack-bytes 4096 \
    "${NRO_OUT}"

echo "[WinterMemories] Gate 5 PASSED: Built and verified ${NRO_OUT}, ${NSO_OUT}, ${NPDM_OUT}, ${CONTROL_NACP}"
