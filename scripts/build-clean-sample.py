#!/usr/bin/env python3
"""Merge Steam original www/ + official CN uncensored patch v1.04 into read-only clean_v104/.

Self-contained Python 3 standard-library tool (zero external pip dependencies).
- Reads read-only `样本/steam_orig/www` without modifying it.
- Parses Setup Factory 9.6 overlay from `样本/patch_v104/Winter Memories CN Patch v1.04.exe`
  with MFC 32-bit count escape (0xFFFF + uint32) and GB18030 filename decoding.
- Verifies decompressed length & CRC32 of every single one of the 67,151 patch entries.
- Strips non-runtime junk (`boku.json`, `img/tilesets/*.txt`, `*.exe`, `*.dll`, `*.rpgsave`).
- Validates all `data/*.json`, `Actors.json`, `System.json`, `Map016.json`, `js/plugins.js`,
  and GB18030 Chinese filenames.
- Writes `样本/clean_v104_manifest.json`, locks `样本/clean_v104/` read-only (`a-w`), and
  creates empty `样本/switch_overrides/`.
"""

from __future__ import annotations

import argparse
import hashlib
import io
import json
import lzma
import os
import shutil
import stat
import struct
import sys
import time
import zlib
from collections import defaultdict
from dataclasses import dataclass
from pathlib import Path

SF_SIGNATURE = b"\xe0\xe0\xe1\xe1\xe2\xe2\xe3\xe3\xe4\xe4\xe5\xe5\xe6\xe6\xe7\xe7"
SF_FILENAME_FIELD_SIZE = 264
SF_SCRIPT_NAME = b"irsetup.dat"

EXPECTED_PATCH_ENTRIES = 67151
EXPECTED_ENCRYPTION_KEY = "a0cc4b4cc30797cd42bec7f8f9c15650"
EXPECTED_ACTOR1_NAME = "弟弟"
EXPECTED_GAUGE_LABELS = ("性欲", "淫乱", "侍奉", "变态")
EXPECTED_SENTINEL_CN_FILE = "img/pictures/22/E_结衣_Horizon1.rpgmvp"
EXPECTED_GB18030_COUNT = 73

COMP_NONE = 0
COMP_LZMA = 1
COMP_LZMA2 = 2


@dataclass(slots=True)
class PatchEntry:
    rel_path: str
    rel_lower: str
    decomp_size: int
    comp_size: int
    crc32: int
    is_compressed: bool
    non_ascii: bool


def find_pe_overlay_offset(fp) -> int:
    fp.seek(0)
    dos = fp.read(64)
    if len(dos) < 64 or dos[:2] != b"MZ":
        raise ValueError("Patch EXE does not have a valid MZ header")
    pe_off = struct.unpack_from("<I", dos, 60)[0]
    fp.seek(pe_off)
    coff = fp.read(24)
    if len(coff) < 24 or coff[:4] != b"PE\x00\x00":
        raise ValueError("Patch EXE does not have a valid PE header")
    num_sections = struct.unpack_from("<H", coff, 6)[0]
    opt_size = struct.unpack_from("<H", coff, 20)[0]
    fp.seek(pe_off + 24 + opt_size)
    max_end = 0
    for _ in range(num_sections):
        sec = fp.read(40)
        if len(sec) < 40:
            raise ValueError("Truncated PE section table")
        raw_size, raw_ptr = struct.unpack_from("<II", sec, 16)
        end = raw_ptr + raw_size
        if end > max_end:
            max_end = end
    return max_end


def detect_compression(header2: bytes) -> int:
    if len(header2) < 2:
        raise ValueError("Truncated compression header")
    if header2[0] == 0x5D and header2[1] == 0x00:
        return COMP_LZMA
    if header2[0] == 0x18:
        return COMP_LZMA2
    raise ValueError(f"Unsupported Setup Factory compression header: {header2.hex()}")


def decompress_sf(comp: int, data: bytes) -> bytes:
    if not data or comp == COMP_NONE:
        return data
    if comp == COMP_LZMA:
        return lzma.decompress(data)
    if comp == COMP_LZMA2:
        if len(data) < 9:
            raise ValueError("Truncated LZMA2 payload")
        filters = lzma._decode_filter_properties(lzma.FILTER_LZMA2, data[0:1])
        decompressor = lzma.LZMADecompressor(lzma.FORMAT_RAW, filters=[filters])
        return decompressor.decompress(data[9:])
    raise ValueError(f"Unknown compression type: {comp}")


def read_mfc_string(bio: io.BytesIO) -> bytes:
    b0 = bio.read(1)
    if len(b0) != 1:
        raise EOFError("Unexpected EOF reading MFC string length")
    length = b0[0]
    if length == 0xFF:
        w = struct.unpack("<H", bio.read(2))[0]
        if w == 0xFFFF:
            length = struct.unpack("<I", bio.read(4))[0]
        else:
            length = w
    raw = bio.read(length)
    if len(raw) != length:
        raise EOFError(f"Unexpected EOF reading MFC string body ({len(raw)} < {length})")
    return raw.split(b"\x00", 1)[0]


def normalize_dest_to_www_rel(dest_dir: str, base_name: str) -> str:
    d = dest_dir.replace("\\", "/").strip("/")
    prefix = "%AppFolder%/www"
    if d.lower() == prefix.lower():
        rel = base_name
    elif d.lower().startswith((prefix + "/").lower()):
        rel = d[len(prefix) + 1 :] + "/" + base_name
    else:
        raise ValueError(f"Unexpected destination directory outside www/: {dest_dir!r} / {base_name!r}")
    parts = [p for p in rel.split("/") if p and p != "."]
    if any(p == ".." for p in parts):
        raise ValueError(f"Unsafe relative path in archive: {rel!r}")
    return "/".join(parts)


def parse_irsetup_dat(script_bytes: bytes) -> list[PatchEntry]:
    bio = io.BytesIO(script_bytes)
    idx = script_bytes.find(b"CSetupFileData")
    if idx < 12:
        raise ValueError("CSetupFileData marker not found in irsetup.dat")

    # MFC CArchive::ReadCount writes 0xFFFF + uint32 when count >= 0xFFFF.
    # Layout right before "CSetupFileData":
    #   32-bit count: [0xFFFF:u16] [count:u32] [0xFFFF:u16] [0x0001:u16] [0x000E:u16] "CSetupFileData"
    #   16-bit count:              [count:u16] [0xFFFF:u16] [0x0001:u16] [0x000E:u16] "CSetupFileData"
    bio.seek(idx - 12)
    escape_mark = struct.unpack("<H", bio.read(2))[0]
    if escape_mark == 0xFFFF:
        num_entries = struct.unpack("<I", bio.read(4))[0]
    else:
        bio.seek(idx - 8)
        num_entries = struct.unpack("<H", bio.read(2))[0]

    new_class_tag, schema_ver, class_len = struct.unpack("<HHH", bio.read(6))
    class_name = bio.read(class_len)
    if new_class_tag != 0xFFFF or class_name != b"CSetupFileData":
        raise ValueError(
            f"Malformed MFC class header before CSetupFileData: tag=0x{new_class_tag:04x}, "
            f"schema={schema_ver}, name={class_name!r}"
        )

    bio.seek(5, os.SEEK_CUR)

    entries: list[PatchEntry] = []
    seen_lower: set[str] = set()
    for i in range(num_entries):
        _src_full = read_mfc_string(bio)
        base_raw = read_mfc_string(bio)
        _src_dir = read_mfc_string(bio)
        _suffix = read_mfc_string(bio)
        _rt_folder = read_mfc_string(bio)
        _desc = read_mfc_string(bio)
        bio.seek(2, os.SEEK_CUR)
        decomp_size = struct.unpack("<q", bio.read(8))[0]
        bio.seek(1 + 4 + 8 + 16 + 8 + 25, os.SEEK_CUR)
        dest_raw = read_mfc_string(bio)
        # Setup Factory 9.6 (>= 9.3) uses 11-byte gap here.
        bio.seek(11, os.SEEK_CUR)
        for _ in range(5):
            read_mfc_string(bio)  # shortcut fields
        bio.seek(1, os.SEEK_CUR)
        read_mfc_string(bio)  # icon path
        bio.seek(8, os.SEEK_CUR)
        read_mfc_string(bio)  # font reg name
        bio.seek(3, os.SEEK_CUR)
        is_comp, _use_orig_attr, _forced_attr = struct.unpack("<BBB", bio.read(3))
        bio.seek(10, os.SEEK_CUR)
        skip_val = struct.unpack("<H", bio.read(2))[0]
        bio.seek(skip_val * 2, os.SEEK_CUR)
        read_mfc_string(bio)  # script condition
        bio.seek(2, os.SEEK_CUR)
        read_mfc_string(bio)  # install type
        read_mfc_string(bio)  # extra string
        pkg_num = struct.unpack("<H", bio.read(2))[0]
        for _ in range(pkg_num):
            read_mfc_string(bio)  # package name
        read_mfc_string(bio)  # file notes
        comp_size = struct.unpack("<q", bio.read(8))[0]
        crc32_val = struct.unpack("<I", bio.read(4))[0]
        bio.seek(8, os.SEEK_CUR)

        if decomp_size < 0 or comp_size < 0:
            raise ValueError(f"Negative size at entry {i}: decomp={decomp_size}, comp={comp_size}")

        non_ascii = any(b >= 0x80 for b in base_raw) or any(b >= 0x80 for b in dest_raw)
        try:
            dest_str = dest_raw.decode("gb18030", errors="strict")
            base_str = base_raw.decode("gb18030", errors="strict")
        except UnicodeDecodeError as exc:
            raise ValueError(f"GB18030 decode failed at entry {i}: dest={dest_raw!r} base={base_raw!r}") from exc

        rel = normalize_dest_to_www_rel(dest_str, base_str)
        rel_low = rel.lower()
        if rel_low in seen_lower:
            raise ValueError(f"Duplicate patch entry (case-insensitive): {rel}")
        seen_lower.add(rel_low)

        entries.append(
            PatchEntry(
                rel_path=rel,
                rel_lower=rel_low,
                decomp_size=decomp_size,
                comp_size=comp_size,
                crc32=crc32_val,
                is_compressed=(is_comp != 0),
                non_ascii=non_ascii,
            )
        )

    return entries


def is_junk_relpath(rel_path: str) -> bool:
    low = rel_path.lower()
    base = low.rsplit("/", 1)[-1]
    if base == "boku.json":
        return True
    if low.startswith("img/tilesets/") and low.endswith(".txt"):
        return True
    if base.endswith((".exe", ".dll", ".rpgsave")):
        return True
    return False


def make_tree_writable(root: Path) -> None:
    if not root.exists():
        return
    for dirpath, dirnames, filenames in os.walk(root):
        dp = Path(dirpath)
        try:
            os.chmod(dp, dp.stat().st_mode | stat.S_IWUSR)
        except OSError:
            pass
        for fn in filenames:
            fp = dp / fn
            try:
                os.chmod(fp, fp.stat().st_mode | stat.S_IWUSR)
            except OSError:
                pass


def lock_tree_readonly(root: Path) -> None:
    # Remove all write bits (a-w) from files first, then directories bottom-up.
    for dirpath, _dirnames, filenames in os.walk(root, topdown=False):
        dp = Path(dirpath)
        for fn in filenames:
            fp = dp / fn
            mode = fp.stat().st_mode
            os.chmod(fp, mode & ~(stat.S_IWUSR | stat.S_IWGRP | stat.S_IWOTH))
        dmode = dp.stat().st_mode
        os.chmod(dp, dmode & ~(stat.S_IWUSR | stat.S_IWGRP | stat.S_IWOTH))


def read_and_hash_file(path: Path) -> tuple[bytes, str]:
    data = path.read_bytes()
    return data, hashlib.sha256(data).hexdigest()


def verify_output_tree(out_dir: Path) -> dict:
    # 1. Verify zero junk files remain and check all data/*.json + package.json.
    data_dir = out_dir / "data"
    if not data_dir.is_dir():
        raise RuntimeError(f"Missing data/ directory in {out_dir}")

    json_files = sorted(data_dir.glob("*.json"))
    if not json_files:
        raise RuntimeError("No data/*.json files found")

    parsed_jsons: dict[str, object] = {}
    for jf in json_files:
        raw_text = jf.read_bytes().decode("utf-8-sig")
        try:
            parsed = json.loads(raw_text)
        except json.JSONDecodeError as exc:
            raise RuntimeError(f"Invalid JSON in {jf.relative_to(out_dir)}: {exc}") from exc
        if jf.name in ("System.json", "Actors.json", "Map016.json", "CommonEvents.json"):
            parsed_jsons[jf.name] = parsed

    pkg_json = out_dir / "package.json"
    if pkg_json.is_file():
        json.loads(pkg_json.read_bytes().decode("utf-8-sig"))

    # Explicit semantic checks on merged v1.04 content.
    sys_obj = parsed_jsons.get("System.json")
    if not isinstance(sys_obj, dict):
        raise RuntimeError("data/System.json is not a JSON object")
    enc_key = sys_obj.get("encryptionKey")
    if enc_key != EXPECTED_ENCRYPTION_KEY:
        raise RuntimeError(f"System.json encryptionKey mismatch: {enc_key!r} != {EXPECTED_ENCRYPTION_KEY!r}")

    actors_obj = parsed_jsons.get("Actors.json")
    if not isinstance(actors_obj, list) or len(actors_obj) < 2 or not isinstance(actors_obj[1], dict):
        raise RuntimeError("data/Actors.json is malformed")
    actor1_name = actors_obj[1].get("name")
    if actor1_name != EXPECTED_ACTOR1_NAME:
        raise RuntimeError(f"Actors.json Actor 1 name mismatch: {actor1_name!r} != {EXPECTED_ACTOR1_NAME!r}")

    if "Map016.json" not in parsed_jsons or not isinstance(parsed_jsons["Map016.json"], dict):
        raise RuntimeError("data/Map016.json failed to parse as a JSON object")

    plugins_path = out_dir / "js" / "plugins.js"
    plugins_text = plugins_path.read_bytes().decode("utf-8-sig")
    if "TMMapHpGauge" not in plugins_text:
        raise RuntimeError("js/plugins.js missing TMMapHpGauge")
    tm_idx = plugins_text.find("TMMapHpGauge")
    tm_line_end = plugins_text.find("\n", tm_idx)
    tm_line = plugins_text[tm_idx : (tm_line_end if tm_line_end != -1 else len(plugins_text))]
    missing_labels = [lbl for lbl in EXPECTED_GAUGE_LABELS if lbl not in tm_line]
    if missing_labels:
        raise RuntimeError(f"js/plugins.js TMMapHpGauge missing uncensored labels: {missing_labels}")

    sentinel_path = out_dir / EXPECTED_SENTINEL_CN_FILE
    if not sentinel_path.is_file():
        raise RuntimeError(f"Missing GB18030 Chinese sentinel file: {EXPECTED_SENTINEL_CN_FILE}")
    sentinel_hdr = sentinel_path.read_bytes()[:8]
    if sentinel_hdr != b"RPGMV\x00\x00\x00":
        raise RuntimeError(f"Sentinel file does not have RPGMV header: {sentinel_hdr!r}")

    # Verify zero junk files remain anywhere in out_dir.
    for dirpath, _dirnames, filenames in os.walk(out_dir):
        for fn in filenames:
            rel = (Path(dirpath) / fn).relative_to(out_dir).as_posix()
            if is_junk_relpath(rel):
                raise RuntimeError(f"Junk file survived in output tree: {rel}")

    return {
        "data_json_count": len(json_files),
        "map016_valid": True,
        "actor1_name": actor1_name,
        "encryption_key": enc_key,
        "tm_map_hp_gauge_labels": list(EXPECTED_GAUGE_LABELS),
        "sentinel_cn_file": EXPECTED_SENTINEL_CN_FILE,
        "sentinel_cn_rpgmv_header_ok": True,
    }


def build_clean_sample(
    steam_www: Path,
    patch_exe: Path,
    out_dir: Path,
    manifest_path: Path,
    overrides_dir: Path,
    force: bool,
) -> dict:
    t0 = time.monotonic()

    if not (steam_www / "data" / "System.json").is_file():
        raise FileNotFoundError(f"Invalid steam_orig/www directory: {steam_www}")
    if not patch_exe.is_file():
        raise FileNotFoundError(f"Patch EXE not found: {patch_exe}")

    if out_dir.exists():
        if not force:
            raise FileExistsError(f"Output directory already exists (pass --force to rebuild): {out_dir}")
        make_tree_writable(out_dir)
        shutil.rmtree(out_dir)

    staging_dir = out_dir.with_name(out_dir.name + ".staging")
    if staging_dir.exists():
        make_tree_writable(staging_dir)
        shutil.rmtree(staging_dir)
    staging_dir.mkdir(parents=True, exist_ok=True)

    # 1. Open patch EXE, validate Setup Factory 9.6 overlay, extract & parse irsetup.dat.
    with open(patch_exe, "rb") as fp:
        overlay_offset = find_pe_overlay_offset(fp)
        fp.seek(overlay_offset)
        sig = fp.read(len(SF_SIGNATURE))
        if sig != SF_SIGNATURE:
            raise ValueError(
                f"Setup Factory signature mismatch at 0x{overlay_offset:x}: {sig.hex()}"
            )
        fp.seek(overlay_offset + 26)

        # Special file 1: irsetup.exe
        sz1 = struct.unpack("<q", fp.read(8))[0]
        if sz1 <= 0:
            raise ValueError(f"Invalid embedded installer size: {sz1}")
        fp.seek(sz1, os.SEEK_CUR)

        # Special file 2 (optional lua5.1.dll) + archive file count
        num_archive_files = struct.unpack("<I", fp.read(4))[0]
        if num_archive_files > 1000:
            fp.seek(-4, os.SEEK_CUR)
            sz2 = struct.unpack("<q", fp.read(8))[0]
            if sz2 <= 0:
                raise ValueError(f"Invalid embedded Lua DLL size: {sz2}")
            fp.seek(sz2, os.SEEK_CUR)
            num_archive_files = struct.unpack("<I", fp.read(4))[0]

        script_bytes: bytes | None = None
        script_comp = COMP_NONE
        for _ in range(num_archive_files):
            raw_name = fp.read(SF_FILENAME_FIELD_SIZE).split(b"\x00", 1)[0]
            file_size = struct.unpack("<q", fp.read(8))[0]
            file_crc = struct.unpack("<I", fp.read(4))[0]
            fp.seek(4, os.SEEK_CUR)
            comp_hdr = fp.read(2)
            fp.seek(-2, os.SEEK_CUR)
            comp = detect_compression(comp_hdr)
            comp_data = fp.read(file_size)
            if len(comp_data) != file_size:
                raise EOFError(f"Truncated archive member {raw_name!r}")
            dec_data = decompress_sf(comp, comp_data)
            actual_crc = zlib.crc32(dec_data) & 0xFFFFFFFF
            if file_crc and actual_crc != file_crc:
                raise ValueError(
                    f"CRC32 mismatch on archive member {raw_name!r}: "
                    f"expected 0x{file_crc:08x}, got 0x{actual_crc:08x}"
                )
            if raw_name == SF_SCRIPT_NAME:
                script_bytes = dec_data
                script_comp = comp

        if script_bytes is None:
            raise ValueError("irsetup.dat not found in Setup Factory overlay")

        patch_entries = parse_irsetup_dat(script_bytes)
        if len(patch_entries) != EXPECTED_PATCH_ENTRIES:
            raise ValueError(
                f"Patch entry count mismatch: parsed {len(patch_entries)}, "
                f"expected {EXPECTED_PATCH_ENTRIES}"
            )
        gb18030_count = sum(1 for e in patch_entries if e.non_ascii)
        if gb18030_count != EXPECTED_GB18030_COUNT:
            raise ValueError(
                f"GB18030 non-ASCII filename count mismatch: {gb18030_count} != {EXPECTED_GB18030_COUNT}"
            )

        patch_map_lower = {e.rel_lower: e.rel_path for e in patch_entries}

        # 2. Scan read-only steam_orig/www and copy only non-junk files not replaced by the patch.
        steam_total = 0
        steam_kept = 0
        steam_overwritten_lower: set[str] = set()
        stripped_junk: list[str] = []
        file_hashes: dict[str, tuple[int, str]] = {}

        created_dirs: set[Path] = set()

        def ensure_parent(dst: Path) -> None:
            parent = dst.parent
            if parent not in created_dirs:
                parent.mkdir(parents=True, exist_ok=True)
                created_dirs.add(parent)

        for dirpath, _dirnames, filenames in os.walk(steam_www):
            for fn in filenames:
                steam_total += 1
                src = Path(dirpath) / fn
                rel = src.relative_to(steam_www).as_posix()
                if is_junk_relpath(rel):
                    stripped_junk.append(rel)
                    continue
                low = rel.lower()
                if low in patch_map_lower:
                    steam_overwritten_lower.add(low)
                    continue
                dst = staging_dir / rel
                ensure_parent(dst)
                data = src.read_bytes()
                dst.write_bytes(data)
                file_hashes[rel] = (len(data), hashlib.sha256(data).hexdigest())
                steam_kept += 1

        # 3. Extract all 67,151 patch entries with strict size + CRC32 verification.
        patch_overwrote = 0
        patch_added = 0
        patch_stripped = 0
        crc_verified = 0

        for idx, entry in enumerate(patch_entries):
            raw_chunk = fp.read(entry.comp_size)
            if len(raw_chunk) != entry.comp_size:
                raise EOFError(
                    f"Truncated payload for patch entry #{idx} ({entry.rel_path}): "
                    f"expected {entry.comp_size}, got {len(raw_chunk)}"
                )
            data = decompress_sf(script_comp, raw_chunk) if entry.is_compressed else raw_chunk
            if len(data) != entry.decomp_size:
                raise ValueError(
                    f"Decompressed size mismatch at #{idx} ({entry.rel_path}): "
                    f"expected {entry.decomp_size}, got {len(data)}"
                )
            actual_crc = zlib.crc32(data) & 0xFFFFFFFF
            if actual_crc != entry.crc32:
                raise ValueError(
                    f"CRC32 mismatch at #{idx} ({entry.rel_path}): "
                    f"expected 0x{entry.crc32:08x}, got 0x{actual_crc:08x}"
                )
            crc_verified += 1

            if is_junk_relpath(entry.rel_path):
                stripped_junk.append(entry.rel_path)
                patch_stripped += 1
                continue

            dst = staging_dir / entry.rel_path
            ensure_parent(dst)
            dst.write_bytes(data)
            file_hashes[entry.rel_path] = (len(data), hashlib.sha256(data).hexdigest())
            if entry.rel_lower in steam_overwritten_lower:
                patch_overwrote += 1
            else:
                patch_added += 1

    # 4. Run full verification over staged output before finalizing.
    verification = verify_output_tree(staging_dir)
    verification["gb18030_files_count"] = gb18030_count
    verification["crc32_verified_count"] = crc_verified
    verification["pe_overlay_offset"] = f"0x{overlay_offset:x}"

    # 5. Build format stats + deterministic SHA-256 summary over all output files.
    ext_counts: dict[str, int] = defaultdict(int)
    ext_bytes: dict[str, int] = defaultdict(int)
    non_ascii_total = 0
    total_bytes = 0
    tree_hasher = hashlib.sha256()

    for rel in sorted(file_hashes.keys()):
        sz, digest = file_hashes[rel]
        total_bytes += sz
        base = rel.rsplit("/", 1)[-1]
        ext = os.path.splitext(base)[1].lower() if "." in base else "(none)"
        ext_counts[ext] += 1
        ext_bytes[ext] += sz
        if any(ord(c) >= 128 for c in rel):
            non_ascii_total += 1
        tree_hasher.update(f"{rel}\0{sz}\0{digest}\n".encode("utf-8"))

    sentinel_keys = [
        "data/System.json",
        "data/Actors.json",
        "data/Map016.json",
        "data/CommonEvents.json",
        "js/plugins.js",
        "index.html",
        EXPECTED_SENTINEL_CN_FILE,
    ]
    sentinel_hashes = {
        k: {"bytes": file_hashes[k][0], "sha256": file_hashes[k][1]}
        for k in sentinel_keys
        if k in file_hashes
    }

    # 6. Move staging -> final out_dir, lock a-w, create empty switch_overrides/, write manifest.
    os.rename(staging_dir, out_dir)
    lock_tree_readonly(out_dir)
    overrides_dir.mkdir(parents=True, exist_ok=True)

    elapsed_sec = round(time.monotonic() - t0, 2)
    manifest = {
        "schema_version": 1,
        "target": "clean_v104",
        "sources": {
            "steam_orig_www": str(steam_www),
            "patch_exe": str(patch_exe),
            "pe_overlay_offset": f"0x{overlay_offset:x}",
        },
        "total_files": len(file_hashes),
        "total_bytes": total_bytes,
        "non_ascii_files_total": non_ascii_total,
        "merge_stats": {
            "steam_orig_files": steam_total,
            "patch_entries": len(patch_entries),
            "steam_kept": steam_kept,
            "patch_overwrote": patch_overwrote,
            "patch_added": patch_added,
            "patch_stripped_junk": patch_stripped,
            "stripped_junk_count": len(stripped_junk),
            "stripped_junk_files": sorted(stripped_junk),
        },
        "format_stats": {
            ext: {"files": ext_counts[ext], "bytes": ext_bytes[ext]}
            for ext in sorted(ext_counts.keys())
        },
        "sha256_summary": {
            "tree_sha256": tree_hasher.hexdigest(),
            "sentinel_files": sentinel_hashes,
        },
        "verification": verification,
        "read_only_locked": True,
        "elapsed_seconds": elapsed_sec,
    }

    manifest_path.parent.mkdir(parents=True, exist_ok=True)
    tmp_manifest = manifest_path.with_name(manifest_path.name + ".tmp")
    tmp_manifest.write_text(json.dumps(manifest, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    os.replace(tmp_manifest, manifest_path)
    return manifest


def main(argv: list[str]) -> int:
    repo_root = Path(__file__).resolve().parent.parent
    sample_root = repo_root / "样本"

    ap = argparse.ArgumentParser(description="Build read-only 样本/clean_v104 from steam_orig + CN Patch v1.04")
    ap.add_argument("--steam-www", type=Path, default=sample_root / "steam_orig" / "www")
    ap.add_argument(
        "--patch-exe",
        type=Path,
        default=sample_root / "patch_v104" / "Winter Memories CN Patch v1.04.exe",
    )
    ap.add_argument("--out", type=Path, default=sample_root / "clean_v104")
    ap.add_argument("--manifest", type=Path, default=sample_root / "clean_v104_manifest.json")
    ap.add_argument("--overrides-dir", type=Path, default=sample_root / "switch_overrides")
    ap.add_argument("--force", action="store_true", help="Rebuild if output directory already exists")
    args = ap.parse_args(argv)

    manifest = build_clean_sample(
        steam_www=args.steam_www,
        patch_exe=args.patch_exe,
        out_dir=args.out,
        manifest_path=args.manifest,
        overrides_dir=args.overrides_dir,
        force=args.force,
    )
    print(
        f"[clean_v104] OK: files={manifest['total_files']} "
        f"bytes={manifest['total_bytes']} ({manifest['total_bytes'] / (1024**3):.3f} GiB) "
        f"crc32_verified={manifest['verification']['crc32_verified_count']} "
        f"non_ascii={manifest['non_ascii_files_total']} "
        f"stripped_junk={manifest['merge_stats']['stripped_junk_count']} "
        f"tree_sha256={manifest['sha256_summary']['tree_sha256'][:16]}... "
        f"in {manifest['elapsed_seconds']}s"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
