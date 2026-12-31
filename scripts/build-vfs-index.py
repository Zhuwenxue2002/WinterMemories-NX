#!/usr/bin/env python3
"""Generate sorted binary SVFS1 index (`winter_vfs.idx`) for RpgmvVfs zero-walk mount."""

from __future__ import annotations

import argparse
import os
import struct
import sys
from pathlib import Path

MAGIC = b"SVFS1\x00\x00\x00"
INDEX_FILENAME = "winter_vfs.idx"
ENCRYPTED_EXTS = (".rpgmvp", ".rpgmvo", ".rpgmvm")


def normalize_index_key(rel_path: str) -> str:
    """Exact match to RpgmvVfs::normalize_impl(rel, decode=false)."""
    raw = rel_path.replace("\\", "/")
    parts: list[str] = []
    for seg in raw.split("/"):
        if not seg or seg == ".":
            continue
        if seg == "..":
            if parts:
                parts.pop()
            continue
        # ASCII lower-case only; UTF-8 bytes >= 0x80 untouched.
        low = "".join(chr(ord(c) + 32) if "A" <= c <= "Z" else c for c in seg)
        parts.append(low)
    return "/".join(parts)


def is_encrypted_key(key: str) -> bool:
    return any(key.endswith(ext) for ext in ENCRYPTED_EXTS)


def build_index(data_root: Path, out_path: Path) -> tuple[int, int]:
    root_resolved = data_root.resolve()
    if not root_resolved.is_dir():
        raise FileNotFoundError(f"data_root is not a directory: {data_root}")
    out_resolved = out_path.resolve()

    raw_entries: list[tuple[bytes, bytes, int, int]] = []
    for dirpath, _dirnames, filenames in os.walk(root_resolved):
        for fn in filenames:
            full = Path(dirpath) / fn
            if full.resolve() == out_resolved:
                continue
            try:
                st = full.stat()
            except OSError:
                continue
            if not full.is_file():
                continue
            rel = full.relative_to(root_resolved).as_posix()
            key = normalize_index_key(rel)
            if not key or key == INDEX_FILENAME:
                continue
            key_b = key.encode("utf-8")
            rel_b = rel.encode("utf-8")
            if len(key_b) > 0xFFFF or len(rel_b) > 0xFFFF:
                raise ValueError(f"path exceeds uint16 length limit: {rel}")
            enc = 1 if is_encrypted_key(key) else 0
            raw_entries.append((key_b, rel_b, st.st_size, enc))

    # Exact match to RpgmvVfs::mount sort & dedup (first sorted entry wins on case collision).
    raw_entries.sort(key=lambda item: (item[0], item[1]))
    deduped: list[tuple[bytes, bytes, int, int]] = []
    total_raw_bytes = 0
    for item in raw_entries:
        if deduped and deduped[-1][0] == item[0]:
            continue
        deduped.append(item)
        total_raw_bytes += item[2]

    if not deduped:
        raise RuntimeError(f"no regular files found under {data_root}")

    buf = bytearray()
    buf += MAGIC
    buf += struct.pack("<IQ", len(deduped), total_raw_bytes)
    for key_b, rel_b, raw_size, enc in deduped:
        buf += struct.pack("<HHQB", len(key_b), len(rel_b), raw_size, enc)
        buf += key_b
        buf += rel_b

    out_path.parent.mkdir(parents=True, exist_ok=True)
    tmp_path = out_path.with_name(out_path.name + ".tmp")
    with open(tmp_path, "wb") as fp:
        fp.write(buf)
        fp.flush()
        os.fsync(fp.fileno())
    os.replace(tmp_path, out_path)
    return len(deduped), total_raw_bytes


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(description="Build SVFS1 binary VFS index for RpgmvVfs")
    ap.add_argument("data_root", help="Root directory containing MV data/img/audio/js")
    ap.add_argument("--out", default=None, help="Output index path (default: <data_root>/winter_vfs.idx)")
    args = ap.parse_args(argv)

    data_root = Path(args.data_root)
    out_path = Path(args.out) if args.out else (data_root / INDEX_FILENAME)
    count, total_bytes = build_index(data_root, out_path)
    idx_size = out_path.stat().st_size
    print(
        f"[SVFS1] wrote {out_path} ({idx_size} B): entries={count}, total_raw_bytes={total_bytes}"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
