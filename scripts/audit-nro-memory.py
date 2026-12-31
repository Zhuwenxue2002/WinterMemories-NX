#!/usr/bin/env python3
"""WinterMemories (《冬日狂想曲》) Switch NRO/ELF/Source/Stack/Stdlib 5-Gate Audit Tool.

Enforces:
  - Gate A: Source scan (src/, tools/, tests/) banning <flat_map>, <flat_set>, <bits/flat_*.h>,
            std::flat_(multi)?(map|set), SDL2/TTF/IMG/Mix, EGL/OpenGL (ES), Dear ImGui, ThreadPool,
            direct usbDs* calls and std::filesystem::equivalent
  - Gate B: Raw NON-DEMANGLED aarch64-none-elf-nm ban on _Flat_map_impl, _Flat_set_impl,
            SDL_, TTF_, IMG_, Mix_, egl, ^gl[A-Z0-9_], Dear ImGui and ThreadPool symbols, plus
            undefined usbDs* references from project archives (libwinter_*.a)
  - libmpg123 is BANNED (all 1,262 audio assets are Vorbis OGG): Gate A rejects <mpg123.h> /
            mpg123_* in sources, Gate B rejects mpg123_* / INT123_* symbols in ELF + archives
  - Core 0 audio isolation: 0 audrv*/audren* references outside AudrenMixer (Gate A source scan,
            libwinter_*.a object members and ELF call sites of project functions)
  - Static RAM: .bss + .tbss + .sbss + COMMON <= 4 MiB (and NRO .bss <= 4 MiB)
  - Stack frame audit: aarch64-none-elf-objdump -d checking non-main project functions
            have < 4096 B fixed stack frame and 0 dynamic `sub sp, sp, x*` / `w*`
  - NRO ASET metadata: 256x256 RGB SOF0 baseline JPEG icon (<= 128 KiB) and NACP version
  - Smart Audit C (non-blocking): Host g++ vs Switch devkitA64 C++23 stdlib header drift summary
"""

import argparse
import difflib
import os
import pathlib
import re
import shutil
import struct
import subprocess
import sys

MIB = 1048576.0
NRO_HEADER_MIN_SIZE = 0x3C
NRO_MAGIC_OFFSET = 0x10
NRO_SIZE_OFFSET = 0x18
NRO_SEGMENTS_OFFSET = 0x20

ASET_HEADER_STRUCT = struct.Struct("<4sIQQQQQQ")
NACP_SIZE = 0x4000
NACP_DISPLAY_VERSION_OFFSET = 0x3060
NACP_DISPLAY_VERSION_END = 0x3070
MAX_ICON_BYTES = 128 * 1024


def find_dkp_tool(name: str) -> str | None:
    candidates: list[pathlib.Path] = []
    devkit_a64 = os.environ.get("DEVKITA64")
    if devkit_a64:
        candidates.append(pathlib.Path(devkit_a64) / "bin" / name)
    devkitpro = os.environ.get("DEVKITPRO")
    if devkitpro:
        candidates.append(pathlib.Path(devkitpro) / "devkitA64" / "bin" / name)
    candidates.append(pathlib.Path("/opt/devkitpro/devkitA64/bin") / name)
    for cand in candidates:
        if cand.is_file() and os.access(cand, os.X_OK):
            return str(cand)
    return shutil.which(name)


# ============================================================================
# Gate A: Source scan for banned libstdc++ flat_map / flat_set
# ============================================================================

def _unfold_line_continuations(src: str) -> str:
    out = []
    deferred_nl = 0
    i = 0
    n = len(src)
    while i < n:
        if src[i] == "\\":
            if i + 1 < n and src[i + 1] == "\n":
                deferred_nl += 1
                i += 2
                continue
            if i + 2 < n and src[i + 1] == "\r" and src[i + 2] == "\n":
                deferred_nl += 1
                i += 3
                continue
        c = src[i]
        if c == "\r" and i + 1 < n and src[i + 1] == "\n":
            out.append("\n")
            if deferred_nl:
                out.append("\n" * deferred_nl)
                deferred_nl = 0
            i += 2
            continue
        out.append(c)
        if c == "\n" and deferred_nl:
            out.append("\n" * deferred_nl)
            deferred_nl = 0
        i += 1
    if deferred_nl:
        out.append("\n" * deferred_nl)
    return "".join(out)


def _strip_comments_and_strings(src: str) -> tuple[str, str]:
    hex_digits = "0123456789abcdefABCDEF"
    no_comments = []
    no_strings = []
    i = 0
    n = len(src)
    while i < n:
        c = src[i]
        if c == "R" and i + 1 < n and src[i + 1] == '"':
            j = src.find("(", i + 2)
            if j != -1 and "\n" not in src[i + 2 : j]:
                delim = ")" + src[i + 2 : j] + '"'
                k = src.find(delim, j + 1)
                if k != -1:
                    nl_count = src.count("\n", i, k + len(delim))
                    blank = " " + ("\n" * nl_count)
                    no_comments.append(blank)
                    no_strings.append(blank)
                    i = k + len(delim)
                    continue
        if c == "'":
            is_u8 = (
                i >= 2
                and src[i - 2 : i] == "u8"
                and (i == 2 or not (src[i - 3].isalnum() or src[i - 3] == "_"))
            )
            if (
                not is_u8
                and i > 0
                and src[i - 1] in hex_digits
                and i + 1 < n
                and src[i + 1] in hex_digits
            ):
                no_comments.append(c)
                no_strings.append(c)
                i += 1
                continue
            start = i
            i += 1
            while i < n:
                ch = src[i]
                i += 1
                if ch == "\\" and i < n:
                    i += 1
                elif ch == "'" or ch == "\n":
                    break
            lit = src[start:i]
            no_comments.append(lit)
            no_strings.append("''" + ("\n" if lit.endswith("\n") else ""))
            continue
        if c == '"':
            start = i
            i += 1
            while i < n:
                ch = src[i]
                i += 1
                if ch == "\\" and i < n:
                    i += 1
                elif ch == '"' or ch == "\n":
                    break
            lit = src[start:i]
            no_comments.append(lit)
            no_strings.append('""' + ("\n" if lit.endswith("\n") else ""))
            continue
        if c == "/" and i + 1 < n and src[i + 1] == "/":
            no_comments.append(" ")
            no_strings.append(" ")
            i += 2
            while i < n and src[i] != "\n":
                i += 1
            continue
        if c == "/" and i + 1 < n and src[i + 1] == "*":
            no_comments.append(" ")
            no_strings.append(" ")
            i += 2
            while i + 1 < n and not (src[i] == "*" and src[i + 1] == "/"):
                if src[i] == "\n":
                    no_comments.append("\n")
                    no_strings.append("\n")
                i += 1
            i = min(n, i + 2)
            continue
        no_comments.append(c)
        no_strings.append(c)
        i += 1
    return "".join(no_comments), "".join(no_strings)


def audit_sources_flat_containers(root: pathlib.Path) -> list[str]:
    exts = {".hpp", ".h", ".cpp", ".cc", ".cxx", ".inc", ".inl"}
    inc_re = re.compile(
        r'^[ \t]*#[ \t]*include[ \t]*[<"](?:bits/)?flat_(?:multi)?(?:map|set)(?:\.h)?[>"]',
        re.MULTILINE,
    )
    sym_re = re.compile(
        r"(?:^|[^A-Za-z0-9_])(?:::\s*)?std\s*::\s*(?:pmr\s*::\s*)?flat_(?:multi)?(?:map|set)\b"
    )
    violations: list[str] = []
    for top in ("src", "tools", "tests"):
        base = root / top
        if not base.exists():
            continue
        for p in sorted(base.rglob("*")):
            if not p.is_file() or p.suffix not in exts:
                continue
            raw = p.read_text(encoding="utf-8", errors="ignore")
            if "flat_" not in raw and "\\\n" not in raw and "\\\r\n" not in raw:
                continue
            unfolded = _unfold_line_continuations(raw)
            if "flat_" not in unfolded:
                continue
            no_comments, no_strings = _strip_comments_and_strings(unfolded)
            raw_lines = raw.splitlines()
            hit_lines: set[int] = set()
            for m in inc_re.finditer(no_comments):
                lineno = no_comments.count("\n", 0, m.start() + m.group(0).find("#")) + 1
                hit_lines.add(lineno)
            for m in sym_re.finditer(no_strings):
                lineno = no_strings.count("\n", 0, m.start() + m.group(0).find("std")) + 1
                hit_lines.add(lineno)
            for lineno in sorted(hit_lines):
                orig = raw_lines[lineno - 1].strip() if 1 <= lineno <= len(raw_lines) else ""
                violations.append(
                    f"Gate A banned flat_map/flat_set in {p.relative_to(root)}:{lineno}: {orig}"
                )
    return violations


_BANNED_DEP_INCLUDE_RE = re.compile(
    r'^[ \t]*#[ \t]*include[ \t]*[<"][ \t]*'
    r"(?:SDL2?/[^>\"]*|SDL[A-Za-z0-9_]*\.h|GLES[0-9]*/[^>\"]*|GL/[^>\"]*|EGL/[^>\"]*"
    r"|imgui[A-Za-z0-9_]*\.h|(?:[^>\"]*/)?ThreadPool\.h(?:pp)?|mpg123\.h)"
    r'[ \t]*[>"]',
    re.MULTILINE,
)
_BANNED_DEP_SYMBOL_RES: tuple[tuple[str, re.Pattern[str]], ...] = (
    ("SDL2", re.compile(r"\bSDL_[A-Za-z0-9_]+")),
    ("SDL2_ttf/image/mixer", re.compile(r"\b(?:TTF|IMG|Mix)_[A-Z][a-z][A-Za-z0-9_]*")),
    ("EGL", re.compile(r"\begl[A-Z][A-Za-z0-9_]*")),
    ("OpenGL", re.compile(r"\bgl[A-Z][a-z][A-Za-z0-9_]*\s*\(")),
    ("Dear ImGui", re.compile(r"\bImGui\s*::")),
    ("ThreadPool", re.compile(r"\bThreadPool\b")),
    ("usbDs*", re.compile(r"\busbDs[A-Z][A-Za-z0-9_]*")),
    ("libmpg123", re.compile(r"\b(?:mpg123|INT123)_[A-Za-z0-9_]+")),
    (
        "std::filesystem::equivalent",
        re.compile(r"\b(?:filesystem|fs)\s*::\s*equivalent\b"),
    ),
)


_AUDREN_SRC_RE = re.compile(r"\b(?:audrv|audren)[A-Z][A-Za-z0-9_]*")
_BANNED_QJS_RUNTIME_RE = re.compile(r"\bJS_NewRuntime2?\s*\(")


def audit_sources_banned_deps(root: pathlib.Path) -> list[str]:
    """Gate A: ban SDL2/TTF/IMG/Mix/EGL/GL/ImGui/ThreadPool/usbDs*/libmpg123/fs::equivalent
    in sources, audrv*/audren* calls outside src/audio/AudrenMixer.{hpp,cpp} (Core 0 isolation),
    and bare JS_NewRuntime(/JS_NewRuntime2( in src/tools (Horizon OS lacks /dev/urandom; must
    use JS_NewRuntime3 with explicit random_bytes callback).
    """
    exts = {".hpp", ".h", ".cpp", ".cc", ".cxx", ".inc", ".inl"}
    violations: list[str] = []
    for top in ("src", "tools", "tests"):
        base = root / top
        if not base.exists():
            continue
        for p in sorted(base.rglob("*")):
            if not p.is_file() or p.suffix not in exts:
                continue
            raw = p.read_text(encoding="utf-8", errors="ignore")
            unfolded = _unfold_line_continuations(raw)
            no_comments, no_strings = _strip_comments_and_strings(unfolded)
            raw_lines = raw.splitlines()
            hits: dict[int, str] = {}
            for m in _BANNED_DEP_INCLUDE_RE.finditer(no_comments):
                lineno = no_comments.count("\n", 0, m.start() + m.group(0).find("#")) + 1
                hits.setdefault(lineno, "banned #include")
            for label, rx in _BANNED_DEP_SYMBOL_RES:
                for m in rx.finditer(no_strings):
                    lineno = no_strings.count("\n", 0, m.start()) + 1
                    hits.setdefault(lineno, label)
            if p.stem != "AudrenMixer" or p.parent.name != "audio":
                for m in _AUDREN_SRC_RE.finditer(no_strings):
                    lineno = no_strings.count("\n", 0, m.start()) + 1
                    hits.setdefault(lineno, "audrv*/audren* outside AudrenMixer")
            if top in ("src", "tools"):
                for m in _BANNED_QJS_RUNTIME_RE.finditer(no_strings):
                    lineno = no_strings.count("\n", 0, m.start()) + 1
                    hits.setdefault(lineno, "bare JS_NewRuntime/JS_NewRuntime2 (must use JS_NewRuntime3)")
            for lineno in sorted(hits):
                orig = raw_lines[lineno - 1].strip() if 1 <= lineno <= len(raw_lines) else ""
                violations.append(
                    f"Gate A banned dependency ({hits[lineno]}) in {p.relative_to(root)}:{lineno}: {orig}"
                )
    return violations


# ============================================================================
# Smart Audit C (Non-blocking): Host g++ vs Switch devkitA64 stdlib drift
# ============================================================================

def report_stdlib_drift(root: pathlib.Path) -> None:
    try:
        sw_cxx = find_dkp_tool("aarch64-none-elf-g++")
        ho_cxx = shutil.which("g++")
        if not sw_cxx or not ho_cxx:
            print("[WinterMemories] Smart Audit C (stdlib drift): compiler unavailable; skipped")
            return

        def cxx_ver(cxx: str) -> str:
            env = dict(os.environ, LC_ALL="C")
            p = subprocess.run(
                [cxx, "--version"],
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
                env=env,
                timeout=10,
                check=False,
            )
            return p.stdout.splitlines()[0].strip() if p.stdout else "unknown"

        def cpp_inc_dir(cxx: str) -> pathlib.Path | None:
            env = dict(os.environ, LC_ALL="C")
            p = subprocess.run(
                [cxx, "-std=c++23", "-E", "-x", "c++", "-Wp,-v", "/dev/null"],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.PIPE,
                text=True,
                env=env,
                timeout=10,
                check=False,
            )
            in_list = False
            for line in p.stderr.splitlines():
                if "#include <...> search starts here:" in line:
                    in_list = True
                    continue
                if "End of search list." in line:
                    break
                if in_list:
                    d = pathlib.Path(line.strip())
                    if (d / "vector").is_file():
                        return d.resolve()
            return None

        sw_ver = cxx_ver(sw_cxx)
        ho_ver = cxx_ver(ho_cxx)
        sw_dir = cpp_inc_dir(sw_cxx)
        ho_dir = cpp_inc_dir(ho_cxx)
        if not sw_dir or not ho_dir:
            print(
                f"[WinterMemories] Smart Audit C (stdlib drift): Switch={sw_ver} vs Host={ho_ver} (inc lookup skipped)"
            )
            return

        inc_re = re.compile(r"^[ \t]*#[ \t]*include[ \t]*<([A-Za-z0-9_./+-]+)>", re.MULTILINE)
        bits_re = re.compile(r'^[ \t]*#[ \t]*include[ \t]*[<"](bits/[A-Za-z0-9_./+-]+)[>"]', re.MULTILINE)
        exts = {".hpp", ".h", ".cpp", ".cc", ".cxx", ".inc", ".inl"}
        top_headers: set[str] = set()
        for top in ("src", "tools"):
            base = root / top
            if not base.exists():
                continue
            for p in base.rglob("*"):
                if not p.is_file() or p.suffix not in exts:
                    continue
                no_c, _ = _strip_comments_and_strings(p.read_text(encoding="utf-8", errors="ignore"))
                for m in inc_re.finditer(no_c):
                    h = m.group(1)
                    if ".." in pathlib.PurePosixPath(h).parts:
                        continue
                    if (sw_dir / h).is_file() or (ho_dir / h).is_file():
                        top_headers.add(h)

        bits_headers: set[str] = set()
        queue = list(top_headers)
        seen = set(top_headers)
        while queue:
            cur = queue.pop()
            for bdir in (sw_dir, ho_dir):
                fp = bdir / cur
                if not fp.is_file():
                    continue
                no_c, _ = _strip_comments_and_strings(fp.read_text(encoding="utf-8", errors="ignore"))
                for m in bits_re.finditer(no_c):
                    bh = m.group(1)
                    if ".." in pathlib.PurePosixPath(bh).parts:
                        continue
                    if (sw_dir / bh).is_file() or (ho_dir / bh).is_file():
                        if bh not in top_headers:
                            bits_headers.add(bh)
                        if bh not in seen:
                            seen.add(bh)
                            queue.append(bh)

        def summarize(hdrs: set[str], max_show: int = 8) -> str:
            identical = 0
            differing: list[tuple[str, int]] = []
            missing: list[str] = []
            for h in sorted(hdrs):
                sf = sw_dir / h
                hf = ho_dir / h
                if not sf.is_file():
                    missing.append(f"{h}(host-only)")
                    continue
                if not hf.is_file():
                    missing.append(f"{h}(switch-only)")
                    continue
                a = sf.read_text(encoding="utf-8", errors="ignore").splitlines()
                b = hf.read_text(encoding="utf-8", errors="ignore").splitlines()
                if a == b:
                    identical += 1
                else:
                    changed = sum(
                        1
                        for line in difflib.unified_diff(a, b, n=0)
                        if (line.startswith("+") or line.startswith("-"))
                        and not line.startswith(("+++", "---"))
                    )
                    differing.append((h, changed))
            ordered = sorted(differing, key=lambda x: (-x[1], x[0]))
            shown = [f"{h}({c}L)" for h, c in ordered[:max_show]]
            if len(ordered) > max_show:
                shown.append(f"+{len(ordered) - max_show} more")
            diff_str = ", ".join(shown) or "none"
            extra = f", missing=[{', '.join(missing)}]" if missing else ""
            return f"total={len(hdrs)}, identical={identical}, differing({len(differing)})={diff_str}{extra}"

        print(
            f"[WinterMemories] Smart Audit C (stdlib drift, Switch {sw_ver} vs Host {ho_ver}): "
            f"top[{summarize(top_headers)}]; bits[{summarize(bits_headers)}]"
        )
    except Exception as exc:
        print(f"[WinterMemories] Smart Audit C (stdlib drift): skipped ({exc})")


# ============================================================================
# NRO0 & ASET metadata audit
# ============================================================================

def read_nro_layout(nro_path: pathlib.Path) -> tuple[int, int, int, int, int]:
    with nro_path.open("rb") as f:
        hdr = f.read(NRO_HEADER_MIN_SIZE)
    if len(hdr) < NRO_HEADER_MIN_SIZE or hdr[NRO_MAGIC_OFFSET : NRO_MAGIC_OFFSET + 4] != b"NRO0":
        raise ValueError(f"Not a valid NRO0 file: {nro_path}")
    text_off, text_sz, ro_off, ro_sz, data_off, data_sz, bss_sz = struct.unpack_from(
        "<7I", hdr, NRO_SEGMENTS_OFFSET
    )
    del text_off, ro_off, data_off
    return text_sz, ro_sz, data_sz, bss_sz, text_sz + ro_sz + data_sz + bss_sz


def read_nro_aset(nro_path: pathlib.Path) -> dict:
    file_size = nro_path.stat().st_size
    with nro_path.open("rb") as f:
        hdr = f.read(NRO_HEADER_MIN_SIZE)
        if len(hdr) < NRO_HEADER_MIN_SIZE or hdr[NRO_MAGIC_OFFSET : NRO_MAGIC_OFFSET + 4] != b"NRO0":
            raise ValueError(f"Not a valid NRO0 file: {nro_path}")
        nro_size = struct.unpack_from("<I", hdr, NRO_SIZE_OFFSET)[0]
        if nro_size < NRO_HEADER_MIN_SIZE or nro_size + ASET_HEADER_STRUCT.size > file_size:
            raise ValueError(
                f"Missing ASET header in {nro_path} (nro_size={nro_size:#x}, file_size={file_size:#x})"
            )
        f.seek(nro_size)
        aset_raw = f.read(ASET_HEADER_STRUCT.size)
        magic, ver, ic_off, ic_sz, nacp_off, nacp_sz, rf_off, rf_sz = ASET_HEADER_STRUCT.unpack(
            aset_raw
        )
        if magic != b"ASET":
            raise ValueError(
                f"Invalid ASET magic at offset {nro_size:#x} in {nro_path}: {magic!r}"
            )
        icon_bytes = b""
        if ic_sz > 0:
            if ic_off < ASET_HEADER_STRUCT.size or nro_size + ic_off + ic_sz > file_size:
                raise ValueError(f"ASET icon slice out of bounds: off={ic_off:#x}, size={ic_sz}")
            f.seek(nro_size + ic_off)
            icon_bytes = f.read(ic_sz)
        nacp_bytes = b""
        if nacp_sz > 0:
            if nacp_off < ASET_HEADER_STRUCT.size or nro_size + nacp_off + nacp_sz > file_size:
                raise ValueError(f"ASET NACP slice out of bounds: off={nacp_off:#x}, size={nacp_sz}")
            f.seek(nro_size + nacp_off)
            nacp_bytes = f.read(nacp_sz)
    return {
        "nro_size": nro_size,
        "ver": ver,
        "ic_sz": ic_sz,
        "icon_bytes": icon_bytes,
        "nacp_sz": nacp_sz,
        "nacp_bytes": nacp_bytes,
        "rf_sz": rf_sz,
    }


def validate_jpeg_icon(icon_bytes: bytes) -> tuple[tuple[int, int, int] | None, list[str]]:
    errors: list[str] = []
    if len(icon_bytes) > MAX_ICON_BYTES:
        errors.append(f"ASET icon size {len(icon_bytes)} exceeds 128 KiB ({MAX_ICON_BYTES})")
    if len(icon_bytes) < 4 or icon_bytes[:2] != b"\xff\xd8":
        errors.append("ASET icon missing JPEG SOI marker (0xFFD8)")
    if len(icon_bytes) < 4 or icon_bytes[-2:] != b"\xff\xd9":
        errors.append("ASET icon missing JPEG EOI marker (0xFFD9)")

    sof0_dims: tuple[int, int, int] | None = None
    has_sof2 = False
    saw_sos = False
    pos = 2
    while pos < len(icon_bytes):
        if icon_bytes[pos] != 0xFF:
            errors.append(f"Malformed JPEG marker byte at offset {pos:#x}: {icon_bytes[pos]:#x}")
            break
        while pos < len(icon_bytes) and icon_bytes[pos] == 0xFF:
            pos += 1
        if pos >= len(icon_bytes):
            errors.append("Truncated JPEG marker at end of icon")
            break
        marker = icon_bytes[pos]
        pos += 1
        if marker == 0xD9:
            break
        if marker == 0x00:
            errors.append(f"Unexpected stuffed byte 0xFF00 outside scan at {pos - 2:#x}")
            break
        if marker == 0x01 or marker == 0xD8 or (0xD0 <= marker <= 0xD7):
            continue
        if pos + 2 > len(icon_bytes):
            errors.append(f"Truncated JPEG segment length for marker 0x{marker:02x}")
            break
        seg_len = struct.unpack_from(">H", icon_bytes, pos)[0]
        if seg_len < 2 or pos + seg_len > len(icon_bytes):
            errors.append(f"Invalid JPEG segment length {seg_len} for marker 0x{marker:02x}")
            break
        seg_body = icon_bytes[pos + 2 : pos + seg_len]
        pos += seg_len
        if marker == 0xC0:
            if len(seg_body) < 6:
                errors.append("Truncated JPEG SOF0 segment")
            else:
                _prec, height, width, comps = struct.unpack_from(">BHHB", seg_body, 0)
                sof0_dims = (width, height, comps)
        elif marker == 0xC2:
            has_sof2 = True
        elif marker == 0xDA:
            saw_sos = True
            while pos < len(icon_bytes) - 1:
                if icon_bytes[pos] == 0xFF:
                    nxt = icon_bytes[pos + 1]
                    if nxt == 0x00:
                        pos += 2
                        continue
                    if nxt == 0xFF:
                        pos += 1
                        continue
                    if 0xD0 <= nxt <= 0xD7:
                        pos += 2
                        continue
                    break
                pos += 1

    if has_sof2:
        errors.append("ASET icon uses progressive JPEG SOF2; baseline SOF0 required")
    if sof0_dims is None:
        errors.append("ASET icon missing baseline JPEG SOF0 marker")
    else:
        w, h, comps = sof0_dims
        if (w, h) != (256, 256):
            errors.append(f"ASET icon dimensions {w}x{h} != 256x256")
        if comps != 3:
            errors.append(f"ASET icon components={comps} != 3 (RGB)")
    if not saw_sos:
        errors.append("ASET icon missing JPEG SOS marker")
    return sof0_dims, errors


# ============================================================================
# Gate B: Raw NON-DEMANGLED nm symbol ban, static RAM, & AArch64 stack frames
# ============================================================================

def _scan_raw_nm_output(
    stdout: str,
    ban_prefix_re: re.Pattern[str],
    ban_substr_re: re.Pattern[str],
    ban_imgui_re: re.Pattern[str],
    label: str,
    banned_flat: list[str],
    banned_gfx: list[str],
    banned_imgui: list[str],
    banned_misc: list[str] | None = None,
    check_usbds_undefined: bool = False,
) -> int:
    common_bytes = 0
    for line in stdout.splitlines():
        parts = line.split()
        if len(parts) < 2:
            continue
        # Skip archive object headers ("foo.o:") from nm output
        if parts[-1].endswith(":"):
            continue
        sym = parts[-1]
        sym_type = parts[-2]
        if sym_type == "C" and len(parts) >= 4:
            try:
                common_bytes += int(parts[1], 16)
            except ValueError:
                pass
        if ban_substr_re.search(sym):
            banned_flat.append(f"{label}:{sym}")
        if ban_prefix_re.match(sym):
            banned_gfx.append(f"{label}:{sym}")
        if ban_imgui_re.search(sym):
            banned_imgui.append(f"{label}:{sym}")
        if banned_misc is not None:
            if _BAN_THREADPOOL_RE.search(sym):
                banned_misc.append(f"{label}:{sym}")
            # Project archives must never reference usbDs* directly (only libnx usbComms*).
            if check_usbds_undefined and sym_type == "U" and _BAN_USBDS_RE.match(sym):
                banned_misc.append(f"{label}:U {sym}")
            if _BAN_MPG123_RE.match(sym):
                banned_misc.append(f"{label}:{sym_type} {sym}")
    return common_bytes


_BAN_THREADPOOL_RE = re.compile(r"ThreadPool")
_BAN_USBDS_RE = re.compile(r"^usbDs[A-Z]")
_BAN_MPG123_RE = re.compile(r"^(?:mpg123_|INT123_)")
_AUDREN_SYM_RE = re.compile(r"^(?:audrv|audren)[A-Z]")
_AUDREN_OWNER_STEM = "AudrenMixer"


def _is_audren_owner_member(member: str) -> bool:
    """AudrenMixer object member (`AudrenMixer.o` on devkitA64 CMake, `AudrenMixer.cpp.o` on host)."""
    return pathlib.PurePosixPath(member).name.split(".", 1)[0] == _AUDREN_OWNER_STEM


def audit_elf_raw_nm(
    elf_path: pathlib.Path,
    build_dir: pathlib.Path | None = None,
) -> tuple[list[str], int, list[str], bool]:
    """Raw NON-DEMANGLED aarch64-none-elf-nm audit on ELF + libwinter_*.a archives + strings check.

    mpg123_* / INT123_* (libmpg123) symbols are BANNED (OGG/WAV-only audio stack).
    When libwinter_mv.a is present, also enforces:
      - 0 undefined JS_NewRuntime / JS_NewRuntime2 across project archives
      - mandatory undefined JS_NewRuntime3 + randomGet + malloc_usable_size in libwinter_mv.a
    """
    errors: list[str] = []
    audited_archives: list[str] = []
    qjs_runtime3_ok = False
    nm_bin = find_dkp_tool("aarch64-none-elf-nm")
    if not nm_bin:
        return ["aarch64-none-elf-nm not found"], 0, audited_archives, False

    ban_prefix_re = re.compile(r"^(?:SDL_|TTF_|IMG_|Mix_|egl|gl[A-Z0-9_])")
    ban_substr_re = re.compile(r"_Flat_map_impl|_Flat_set_impl")
    ban_imgui_re = re.compile(r"(?:^ImGui|5ImGui)")

    banned_flat: list[str] = []
    banned_gfx: list[str] = []
    banned_imgui: list[str] = []
    banned_misc: list[str] = []
    banned_qjs_rt: list[str] = []
    mv_undef_syms: set[str] = set()
    saw_mv_archive = False
    saw_decode_worker = False
    decode_worker_core_mask_ok = False

    # CRITICAL: Raw NON-DEMANGLED nm (NO -C flag!) on final ELF
    res = subprocess.run(
        [nm_bin, "--print-size", str(elf_path)],
        capture_output=True,
        text=True,
        check=False,
    )
    if res.returncode != 0:
        return [f"Failed to run {nm_bin} on {elf_path}: {res.stderr.strip()}"], 0, audited_archives, False

    common_bytes = _scan_raw_nm_output(
        res.stdout,
        ban_prefix_re,
        ban_substr_re,
        ban_imgui_re,
        elf_path.name,
        banned_flat,
        banned_gfx,
        banned_imgui,
        banned_misc,
    )

    # Also audit all libwinter_*.a archives BEFORE --gc-sections stripping so
    # unreferenced project modules are 100% Gate-B verified.
    if build_dir and build_dir.is_dir():
        archives = sorted(build_dir.glob("libwinter_*.a"))
        for archive in archives:
            ares = subprocess.run(
                [nm_bin, str(archive)],
                capture_output=True,
                text=True,
                check=False,
            )
            if ares.returncode != 0:
                errors.append(f"Failed to run {nm_bin} on {archive}: {ares.stderr.strip()}")
                continue
            audited_archives.append(archive.name)
            _scan_raw_nm_output(
                ares.stdout,
                ban_prefix_re,
                ban_substr_re,
                ban_imgui_re,
                archive.name,
                banned_flat,
                banned_gfx,
                banned_imgui,
                banned_misc,
                check_usbds_undefined=True,
            )
            is_mv = archive.name == "libwinter_mv.a"
            if is_mv:
                saw_mv_archive = True
            is_vfs = archive.name == "libwinter_vfs.a"
            cur_member = ""
            for line in ares.stdout.splitlines():
                stripped = line.strip()
                if not stripped:
                    continue
                if stripped.endswith(":") and " " not in stripped:
                    cur_member = stripped[:-1]
                    if is_vfs and pathlib.PurePosixPath(cur_member).name.split(".", 1)[0] == "MvImageDecodeWorker":
                        saw_decode_worker = True
                    continue
                parts = stripped.split()
                if len(parts) < 2:
                    continue
                sym_type, sym = parts[-2], parts[-1]
                if sym_type == "U":
                    if sym in ("JS_NewRuntime", "JS_NewRuntime2"):
                        banned_qjs_rt.append(f"{archive.name}:U {sym}")
                    if is_mv:
                        mv_undef_syms.add(sym)
                    if is_vfs and pathlib.PurePosixPath(cur_member).name.split(".", 1)[0] == "MvImageDecodeWorker":
                        if sym == "svcSetThreadCoreMask":
                            decode_worker_core_mask_ok = True

    # Also inspect raw binary strings for _Flat_map_impl / _Flat_set_impl in case of LTO/inlining
    strings_bin = find_dkp_tool("aarch64-none-elf-strings")
    if strings_bin:
        scan_bins = [elf_path]
        if build_dir and build_dir.is_dir():
            scan_bins.extend(sorted(build_dir.glob("libwinter_*.a")))
        for bpath in scan_bins:
            sres = subprocess.run(
                [strings_bin, str(bpath)], capture_output=True, text=True, check=False
            )
            if sres.returncode == 0:
                for sline in sres.stdout.splitlines():
                    if "_Flat_map_impl" in sline or "_Flat_set_impl" in sline:
                        banned_flat.append(f"strings:{bpath.name}:{sline[:80]}")
                        break

    if banned_flat:
        errors.append(
            f"Gate B banned libstdc++ flat_map/flat_set symbols ({len(banned_flat)}): {banned_flat[:6]}"
        )
    if banned_gfx:
        errors.append(
            f"Gate B banned SDL2/TTF/IMG/Mix/EGL/OpenGL symbols ({len(banned_gfx)}): {banned_gfx[:8]}"
        )
    if banned_imgui:
        errors.append(
            f"Gate B banned Dear ImGui symbols ({len(banned_imgui)}): {banned_imgui[:6]}"
        )
    if banned_misc:
        errors.append(
            f"Gate B banned ThreadPool / direct usbDs* / libmpg123 symbols ({len(banned_misc)}): {banned_misc[:6]}"
        )
    if banned_qjs_rt:
        errors.append(
            f"Gate B banned bare QuickJS runtime constructors ({len(banned_qjs_rt)}): {banned_qjs_rt[:6]}"
        )
    if saw_mv_archive:
        req_mv_syms = ("JS_NewRuntime3", "randomGet", "malloc_usable_size")
        missing_mv = [s for s in req_mv_syms if s not in mv_undef_syms]
        if missing_mv:
            errors.append(
                f"Gate B libwinter_mv.a missing mandatory Switch QuickJS symbols: {missing_mv} "
                "(must link JS_NewRuntime3 + randomGet + malloc_usable_size)"
            )
        elif not banned_qjs_rt:
            qjs_runtime3_ok = True
    if saw_decode_worker and not decode_worker_core_mask_ok:
        errors.append(
            "Gate B libwinter_vfs.a(MvImageDecodeWorker) missing mandatory Core 1 pinning symbol "
            "'svcSetThreadCoreMask'"
        )
    return errors, common_bytes, audited_archives, qjs_runtime3_ok


def audit_elf_static_ram(elf_path: pathlib.Path, common_bytes: int, max_bss_mib: float) -> tuple[int, list[str]]:
    """Sum .bss + .tbss + .sbss + COMMON via aarch64-none-elf-readelf -S -W."""
    readelf_bin = find_dkp_tool("aarch64-none-elf-readelf")
    if not readelf_bin:
        return 0, ["aarch64-none-elf-readelf not found"]
    res = subprocess.run(
        [readelf_bin, "-S", "-W", str(elf_path)],
        capture_output=True,
        text=True,
        check=False,
    )
    if res.returncode != 0:
        return 0, [f"Failed to run {readelf_bin}: {res.stderr.strip()}"]

    sec_re = re.compile(
        r"^\s*\[\s*\d+\]\s+(\S+)\s+(\S+)\s+[0-9a-fA-F]+\s+[0-9a-fA-F]+\s+([0-9a-fA-F]+)\b"
    )
    static_ram = common_bytes
    breakdown: dict[str, int] = {}
    for line in res.stdout.splitlines():
        m = sec_re.match(line)
        if not m:
            continue
        name, stype, size_hex = m.group(1), m.group(2), m.group(3)
        if name in (".bss", ".tbss", ".sbss") or name.startswith((".bss.", ".tbss.", ".sbss.")):
            sz = int(size_hex, 16)
            static_ram += sz
            breakdown[name] = breakdown.get(name, 0) + sz
        elif stype == "NOBITS" and name not in (".bss", ".tbss", ".sbss"):
            sz = int(size_hex, 16)
            static_ram += sz
            breakdown[name] = breakdown.get(name, 0) + sz

    errors: list[str] = []
    limit_bytes = int(max_bss_mib * MIB)
    print(
        f"[WinterMemories] ELF static RAM (.bss+.tbss+.sbss+COMMON): {static_ram / MIB:.3f} MiB "
        f"({static_ram} bytes, limit <= {max_bss_mib:.2f} MiB) {breakdown}"
    )
    if static_ram > limit_bytes:
        errors.append(
            f"Static RAM (.bss+.tbss+.sbss+COMMON) {static_ram / MIB:.2f} MiB exceeds "
            f"limit {max_bss_mib:.2f} MiB"
        )
    return static_ram, errors


def _collect_project_symbols(build_dir: pathlib.Path | None) -> set[str]:
    """Collect raw defined function symbols from project-built .a/.o files when build_dir is given."""
    syms: set[str] = set()
    if not build_dir or not build_dir.is_dir():
        return syms
    nm_bin = find_dkp_tool("aarch64-none-elf-nm")
    if not nm_bin:
        return syms
    targets: list[pathlib.Path] = []
    for pat in (
        "libwinter_*.a",
        "CMakeFiles/winter_switch.dir/**/*.o",
    ):
        targets.extend(build_dir.glob(pat))
    for t in targets:
        res = subprocess.run([nm_bin, "--defined-only", str(t)], capture_output=True, text=True, check=False)
        if res.returncode != 0:
            continue
        for line in res.stdout.splitlines():
            parts = line.split()
            if len(parts) >= 3 and parts[-2] in ("T", "t", "W", "w"):
                syms.add(parts[-1])
    return syms


def _is_project_symbol(raw_sym: str, known_project_syms: set[str]) -> bool:
    if raw_sym == "main":
        return False
    if known_project_syms:
        return raw_sym in known_project_syms
    # Fallback heuristic when invoked standalone on an ELF without --build-dir:
    # every project symbol lives in namespace `winter` (raw mangled `6winter`).
    return "6winter" in raw_sym


def _scan_disasm_stack_frames(
    stdout: str,
    filter_fn,
    max_stack_bytes: int,
    seen_frames: dict[str, int],
    oversize_fns: list[tuple[str, int]],
    dynamic_fns: list[tuple[str, str]],
) -> None:
    fn_hdr_re = re.compile(r"^[0-9a-fA-F]+\s+<([^>]+)>:")
    sub_imm_re = re.compile(
        r"\bsub\s+sp,\s*sp,\s*#(0x[0-9a-fA-F]+|\d+)(?:,\s*lsl\s*#(\d+))?",
        re.IGNORECASE,
    )
    pre_idx_re = re.compile(r"\b(?:stp|str)\b.*\[sp,\s*#-(0x[0-9a-fA-F]+|\d+)\]!", re.IGNORECASE)
    dyn_sub_re = re.compile(r"\bsub\s+sp,\s*sp,\s*[xw]\d+", re.IGNORECASE)

    cur_fn: str | None = None
    cur_audited = False
    cur_fixed = 0
    cur_max_depth = 0
    cur_dyn: list[str] = []

    def finalize_fn() -> None:
        if not cur_fn or not cur_audited:
            return
        frame_bytes = max(cur_fixed, cur_max_depth)
        prev = seen_frames.get(cur_fn, -1)
        if frame_bytes > prev:
            seen_frames[cur_fn] = frame_bytes
        if frame_bytes >= max_stack_bytes:
            oversize_fns.append((cur_fn, frame_bytes))
        if cur_dyn:
            dynamic_fns.append((cur_fn, cur_dyn[0]))

    for line in stdout.splitlines():
        hm = fn_hdr_re.match(line)
        if hm:
            finalize_fn()
            cur_fn = hm.group(1)
            cur_audited = filter_fn(cur_fn)
            cur_fixed = 0
            cur_max_depth = 0
            cur_dyn = []
            continue
        if not cur_audited:
            continue
        if dyn_sub_re.search(line):
            cur_dyn.append(line.strip())
            continue
        sm = sub_imm_re.search(line)
        if sm:
            val = int(sm.group(1), 0)
            shift = int(sm.group(2), 0) if sm.group(2) else 0
            cur_fixed += val << shift
            if cur_fixed > cur_max_depth:
                cur_max_depth = cur_fixed
            continue
        pm = pre_idx_re.search(line)
        if pm:
            val = int(pm.group(1), 0)
            cur_fixed += val
            if cur_fixed > cur_max_depth:
                cur_max_depth = cur_fixed
            continue
        if "\tret" in line or " ret " in line or line.rstrip().endswith("\tret"):
            cur_fixed = 0

    finalize_fn()


def audit_elf_stack_frames(
    elf_path: pathlib.Path,
    build_dir: pathlib.Path | None,
    max_stack_bytes: int = 4096,
) -> list[str]:
    """Audit AArch64 disassembly of non-main project functions (ELF + libwinter_*.a) for < 4096 B stack & 0 dynamic sub sp."""
    objdump_bin = find_dkp_tool("aarch64-none-elf-objdump")
    if not objdump_bin:
        return ["aarch64-none-elf-objdump not found"]

    known_project_syms = _collect_project_symbols(build_dir)
    seen_frames: dict[str, int] = {}
    oversize_fns: list[tuple[str, int]] = []
    dynamic_fns: list[tuple[str, str]] = []
    audited_archives: list[str] = []

    res = subprocess.run([objdump_bin, "-d", str(elf_path)], capture_output=True, text=True, check=False)
    if res.returncode != 0:
        return [f"Failed to run {objdump_bin}: {res.stderr.strip()}"]
    _scan_disasm_stack_frames(
        res.stdout,
        lambda fn: _is_project_symbol(fn, known_project_syms),
        max_stack_bytes,
        seen_frames,
        oversize_fns,
        dynamic_fns,
    )

    # Also disassemble every libwinter_*.a archive directly so --gc-sections
    # stripped library functions are 100% stack-audited.
    if build_dir and build_dir.is_dir():
        archives = sorted(build_dir.glob("libwinter_*.a"))
        for archive in archives:
            ares = subprocess.run(
                [objdump_bin, "-d", str(archive)], capture_output=True, text=True, check=False
            )
            if ares.returncode != 0:
                return [f"Failed to run {objdump_bin} on {archive}: {ares.stderr.strip()}"]
            audited_archives.append(archive.name)
            _scan_disasm_stack_frames(
                ares.stdout,
                lambda fn: fn != "main",
                max_stack_bytes,
                seen_frames,
                oversize_fns,
                dynamic_fns,
            )

    max_seen_fn = "<none>"
    max_seen_bytes = 0
    for fn, sz in seen_frames.items():
        if sz > max_seen_bytes:
            max_seen_bytes = sz
            max_seen_fn = fn

    arch_note = f", archives={audited_archives}" if audited_archives else ""
    print(
        f"[WinterMemories] ELF+archive stack frame audit ({len(seen_frames)} unique project functions{arch_note}): "
        f"max={max_seen_bytes} B ({max_seen_fn}), limit < {max_stack_bytes} B, "
        f"dynamic sub sp={len(dynamic_fns)}"
    )

    errors: list[str] = []
    if oversize_fns:
        sample = ", ".join(f"{fn}={sz}B" for fn, sz in oversize_fns[:6])
        errors.append(
            f"Worker/project functions exceeding {max_stack_bytes} B fixed stack ({len(oversize_fns)}): {sample}"
        )
    if dynamic_fns:
        sample = "; ".join(f"{fn}: {insn}" for fn, insn in dynamic_fns[:6])
        errors.append(
            f"Dynamic stack allocation (`sub sp, sp, x*`) found in {len(dynamic_fns)} function(s): {sample}"
        )
    return errors


def _archive_members_symbols(nm_bin: str, archive: pathlib.Path) -> list[tuple[str, str, str]]:
    """Return (member, sym_type, sym) triples from raw `nm` output of a static archive."""
    res = subprocess.run([nm_bin, str(archive)], capture_output=True, text=True, check=False)
    out: list[tuple[str, str, str]] = []
    if res.returncode != 0:
        return out
    member = ""
    for line in res.stdout.splitlines():
        stripped = line.strip()
        if not stripped:
            continue
        if stripped.endswith(":") and " " not in stripped:
            member = stripped[:-1]
            continue
        parts = stripped.split()
        if len(parts) >= 2:
            out.append((member, parts[-2], parts[-1]))
    return out


def audit_audren_isolation(elf_path: pathlib.Path, build_dir: pathlib.Path | None) -> list[str]:
    """Core 0 audio isolation: 0 audrv*/audren* references outside AudrenMixer.

    1. Every libwinter_*.a object member other than AudrenMixer.o must not reference
       (define or import) any audrv*/audren* symbol.
    2. In the final ELF, no project function outside AudrenMixer.o may branch to audrv*/audren*.
    """
    errors: list[str] = []
    nm_bin = find_dkp_tool("aarch64-none-elf-nm")
    objdump_bin = find_dkp_tool("aarch64-none-elf-objdump")
    if not nm_bin or not objdump_bin:
        return ["aarch64-none-elf-nm/objdump not found for audrv*/audren* isolation audit"]
    if not build_dir or not build_dir.is_dir():
        return ["--build-dir is required for audrv*/audren* isolation audit"]

    archives = sorted(build_dir.glob("libwinter_*.a"))
    owner_syms: set[str] = set()
    violations: list[str] = []
    owner_refs = 0
    for archive in archives:
        for member, sym_type, sym in _archive_members_symbols(nm_bin, archive):
            if _is_audren_owner_member(member):
                if sym_type in ("T", "t", "W", "w"):
                    owner_syms.add(sym)
                if _AUDREN_SYM_RE.match(sym):
                    owner_refs += 1
                continue
            if _AUDREN_SYM_RE.match(sym):
                violations.append(f"{archive.name}({member}):{sym_type} {sym}")

    project_syms = _collect_project_symbols(build_dir)
    call_re = re.compile(r"\b(?:bl|b)\s+[0-9a-fA-F]+\s+<((?:audrv|audren)[A-Z][^>+]*)")
    fn_hdr_re = re.compile(r"^[0-9a-fA-F]+\s+<([^>]+)>:")
    res = subprocess.run([objdump_bin, "-d", str(elf_path)], capture_output=True, text=True, check=False)
    if res.returncode != 0:
        return [f"Failed to run {objdump_bin}: {res.stderr.strip()}"]
    cur_fn = ""
    cur_audited = False
    elf_owner_calls = 0
    for line in res.stdout.splitlines():
        hm = fn_hdr_re.match(line)
        if hm:
            cur_fn = hm.group(1)
            cur_audited = cur_fn == "main" or _is_project_symbol(cur_fn, project_syms)
            continue
        if not cur_audited:
            continue
        cm = call_re.search(line)
        if not cm:
            continue
        if cur_fn in owner_syms:
            elf_owner_calls += 1
            continue
        violations.append(f"{elf_path.name}:{cur_fn} -> {cm.group(1)}")

    print(
        f"[WinterMemories] Core 0 audio isolation audit: {len(violations)} audrv*/audren* references "
        f"outside AudrenMixer (owner member refs={owner_refs}, owner ELF call sites={elf_owner_calls}, "
        f"archives={[a.name for a in archives]})"
    )
    if violations:
        errors.append(
            f"audrv*/audren* referenced outside AudrenMixer ({len(violations)}): {violations[:6]}"
        )
    return errors


def main() -> int:
    parser = argparse.ArgumentParser(
        description="WinterMemories Switch NRO/ELF/Source/Stack/Stdlib 5-gate audit tool."
    )
    parser.add_argument("nro_path", type=pathlib.Path, nargs="?", default=None, help="Path to Switch NRO binary")
    parser.add_argument("--elf", type=pathlib.Path, default=None, help="Path to Switch ELF binary")
    parser.add_argument("--source-root", type=pathlib.Path, default=None, help="Repo root for Gate A source scan & Smart Audit C")
    parser.add_argument("--build-dir", type=pathlib.Path, default=None, help="Switch build dir containing libwinter_*.a for exact stack filtering")
    parser.add_argument("--source-only", action="store_true", help="Run only Gate A source scan and Smart Audit C")
    parser.add_argument("--max-total-mib", type=float, default=128.0, help="Max total mapped MiB (default: 128)")
    parser.add_argument("--max-bss-mib", type=float, default=4.0, help="Max .bss+.tbss+.sbss+COMMON MiB (default: 4.0)")
    parser.add_argument("--max-stack-bytes", type=int, default=4096, help="Max non-main fixed stack frame bytes (default: 4096)")
    parser.add_argument("--require-icon", action="store_true", help="Fail if NRO ASET icon is missing or invalid")
    parser.add_argument("--expect-version", type=str, default=None, help="Expected NACP display_version string")
    args = parser.parse_args()

    errors: list[str] = []

    if args.source_root is not None:
        src_errors = audit_sources_flat_containers(args.source_root)
        src_errors.extend(audit_sources_banned_deps(args.source_root))
        errors.extend(src_errors)
        if not src_errors:
            print(
                f"[WinterMemories] Gate A source scan ({args.source_root}): OK (0 flat_map/flat_set, "
                "0 SDL2/TTF/IMG/Mix/EGL/GL/ImGui/ThreadPool/usbDs*/libmpg123/std::filesystem::equivalent, "
                "0 audrv*/audren* outside AudrenMixer, 0 bare JS_NewRuntime/JS_NewRuntime2 in src/tools)"
            )
        report_stdlib_drift(args.source_root)
        if args.source_only:
            if errors:
                for err in errors:
                    print(f"ERROR: {err}", file=sys.stderr)
                return 1
            return 0

    if args.nro_path is None:
        print("ERROR: nro_path is required unless --source-only is passed", file=sys.stderr)
        return 2
    if not args.nro_path.is_file():
        print(f"ERROR: NRO file not found: {args.nro_path}", file=sys.stderr)
        return 1

    try:
        text_sz, ro_sz, data_sz, bss_sz, total = read_nro_layout(args.nro_path)
        aset = read_nro_aset(args.nro_path)
    except (OSError, ValueError, struct.error) as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1

    print(f"[WinterMemories] NRO memory layout ({args.nro_path}):")
    print(f"  .text        : {text_sz / MIB:7.2f} MiB ({text_sz} bytes)")
    print(f"  .rodata      : {ro_sz / MIB:7.2f} MiB ({ro_sz} bytes)")
    print(f"  .data        : {data_sz / MIB:7.2f} MiB ({data_sz} bytes)")
    print(f"  .bss         : {bss_sz / MIB:7.2f} MiB ({bss_sz} bytes)")
    print(
        f"  total_mapped : {total / MIB:7.2f} MiB ({total} bytes) "
        f"[limits: total<={args.max_total_mib:.2f} MiB, bss<={args.max_bss_mib:.2f} MiB]"
    )

    if total > args.max_total_mib * MIB:
        errors.append(f"total_mapped {total / MIB:.2f} MiB exceeds {args.max_total_mib:.2f} MiB")
    if bss_sz > args.max_bss_mib * MIB:
        errors.append(f"NRO .bss {bss_sz / MIB:.2f} MiB exceeds {args.max_bss_mib:.2f} MiB")

    ic_sz = aset["ic_sz"]
    if ic_sz == 0:
        icon_summary = "none (0 bytes)"
        if args.require_icon:
            errors.append("NRO ASET icon is missing (ic_sz == 0)")
    else:
        sof0_dims, icon_errors = validate_jpeg_icon(aset["icon_bytes"])
        errors.extend(icon_errors)
        if not icon_errors and sof0_dims is not None:
            w, h, comps = sof0_dims
            icon_summary = f"{w}x{h} RGB({comps}ch) SOF0 JPEG ({ic_sz} bytes)"
        else:
            icon_summary = f"INVALID ({ic_sz} bytes)"

    nacp_sz = aset["nacp_sz"]
    nacp_summary = f"none (nacp_sz={nacp_sz:#x})"
    if nacp_sz == 0:
        if args.expect_version is not None:
            errors.append("NRO ASET NACP section is missing")
    elif nacp_sz != NACP_SIZE:
        nacp_summary = f"INVALID size ({nacp_sz:#x})"
        if args.expect_version is not None:
            errors.append(f"Unexpected NACP size {nacp_sz:#x} (expected {NACP_SIZE:#x})")
    else:
        raw_ver = aset["nacp_bytes"][NACP_DISPLAY_VERSION_OFFSET:NACP_DISPLAY_VERSION_END]
        try:
            nacp_version = raw_ver.rstrip(b"\x00").decode("utf-8")
        except UnicodeDecodeError as exc:
            nacp_summary = f"INVALID UTF-8 ({exc})"
            if args.expect_version is not None:
                errors.append(f"Invalid UTF-8 in NACP display_version: {exc}")
        else:
            nacp_summary = f"{nacp_version!r} (nacp_sz={nacp_sz:#x})"
            if args.expect_version is not None and nacp_version != args.expect_version:
                errors.append(
                    f"NACP display_version {nacp_version!r} != expected {args.expect_version!r}"
                )

    print(f"[WinterMemories] NRO ASET metadata (nro_size={aset['nro_size']:#x}, ver={aset['ver']}):")
    print(f"  aset_icon    : {icon_summary}")
    print(f"  nacp_version : {nacp_summary}")

    if args.elf is not None:
        if not args.elf.is_file():
            errors.append(f"ELF file not found: {args.elf}")
        else:
            nm_errors, common_bytes, audited_archives, qjs_runtime3_ok = audit_elf_raw_nm(
                args.elf, args.build_dir
            )
            errors.extend(nm_errors)
            if not nm_errors:
                arch_note = f" + archives={audited_archives}" if audited_archives else ""
                qjs_note = (
                    ", libwinter_mv.a: JS_NewRuntime3+randomGet+malloc_usable_size OK & 0 JS_NewRuntime/2"
                    if qjs_runtime3_ok
                    else ""
                )
                print(
                    f"[WinterMemories] Gate B raw non-demangled nm audit ({args.elf}{arch_note}): OK "
                    "(0 _Flat_map_impl/_Flat_set_impl, 0 SDL/TTF/IMG/Mix/EGL/GL/ImGui/ThreadPool, "
                    f"0 direct usbDs*, 0 mpg123_*/INT123_*{qjs_note})"
                )
            _, ram_errors = audit_elf_static_ram(args.elf, common_bytes, args.max_bss_mib)
            errors.extend(ram_errors)
            errors.extend(audit_audren_isolation(args.elf, args.build_dir))
            stack_errors = audit_elf_stack_frames(
                args.elf, args.build_dir, max_stack_bytes=args.max_stack_bytes
            )
            errors.extend(stack_errors)

    if errors:
        for err in errors:
            print(f"ERROR: {err}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
