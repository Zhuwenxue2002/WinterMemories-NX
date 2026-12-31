#!/usr/bin/env python3
"""Deterministic local Switch override asset builder for WinterMemories (《冬日狂想曲》).

Reads ONLY from the read-only clean original directory (`样本/clean_v104/`) and writes
16 art-faithful Switch-adapted tutorial image overrides (encrypted `.rpgmvp` matching
original filenames, ZERO pasted top-layer black masks) into `样本/switch_overrides/`
(both directories are `.gitignore`'d and never committed to the repository).

Generated overrides (all 16 Category A tutorial/guide/click images):
  Group 1 — PC mouse diagram -> native Switch button legend card + callout redraw (2):
    1. img/pictures/Rhythmdrill_tutorial.rpgmvp  (Map034 MathDrill, locked A1 controls)
    2. img/pictures/Washdish_tutorial.rpgmvp     (Map036 Dishwash, locked A1 controls)
  Group 2 — Minigame white black-bordered callout box redraws (4):
    3. img/pictures/Suspend_tutorial.rpgmvp      (Map101 PullUp)
    4. img/pictures/waiter_tutorial.rpgmvp       (Map155 WaiterServe)
    5. img/pictures/quoits_tutorial.rpgmvp       (Map156 RingToss)
    6. img/pictures/shooting_tutorial.rpgmvp     (Map157 ShootingGallery, locked A2 controls)
  Group 3 — Transparent calligraphy brush prompts (2):
    7. img/pictures/Booking_ClickStart.rpgmvp    (Map007 Calligraphy, 329x36)
    8. img/pictures/Booking_ClickContinue.rpgmvp (Map007 Calligraphy, 320x22)
  Group 4 — Screenshot card red-fill + white-outline in-place redraws (8):
    9.  img/pictures/Tutorial_0000.rpgmvp
    10. img/pictures/Tutorial_0003.rpgmvp
    11. img/pictures/Tutorial2_0002.rpgmvp
    12. img/pictures/Tutorial2_0009.rpgmvp
    13. img/pictures/Tutorial3_0002.rpgmvp
    14. img/pictures/TutorialMenta_0000.rpgmvp
    15. img/pictures/TutorialMenta_0002.rpgmvp   (also fixes CN patch typo `停不吧` -> `停下吧`)
    16. img/pictures/Tutorial_Invertedoffensive_0001.rpgmvp
"""

from __future__ import annotations

import argparse
import io
import json
import pathlib
import sys
from collections import deque
from typing import Dict, List, Optional, Sequence, Tuple

import numpy as np
from PIL import Image, ImageDraw, ImageFont

RPGMV_HEADER_LEN = 16
PNG_MAGIC = b"\x89PNG\r\n\x1a\n"

# Exact native palette sampled from original tutorial PNGs
BACKDROP_RGBA = (0, 0, 0, 153)
WHITE_RGBA = (255, 255, 255, 255)
BLACK_RGBA = (0, 0, 0, 255)
CHARCOAL_RGBA = (32, 36, 44, 255)
RED_RGBA = (255, 0, 0, 255)
BLUE_RGBA = (0, 37, 255, 255)
ORANGE_RGBA = (255, 112, 0, 255)
CARD_HEADER_RGBA = (34, 38, 46, 255)
CARD_DIVIDER_RGBA = (224, 228, 234, 255)

RunSpec = Tuple[str, Tuple[int, int, int, int]]


def load_encryption_key(clean_dir: pathlib.Path) -> bytes:
    sys_json_path = clean_dir / "data" / "System.json"
    data = json.loads(sys_json_path.read_text(encoding="utf-8"))
    key_hex = data.get("encryptionKey", "")
    if not isinstance(key_hex, str) or len(key_hex) != 32:
        raise ValueError(f"Invalid encryptionKey in {sys_json_path}")
    return bytes.fromhex(key_hex)


def decrypt_rpgmvp(raw: bytes, key: bytes) -> Tuple[bytes, bytes]:
    if len(raw) < RPGMV_HEADER_LEN + 16:
        raise ValueError("Truncated .rpgmvp file")
    header = raw[:RPGMV_HEADER_LEN]
    dec_first16 = bytes(a ^ b for a, b in zip(raw[16:32], key))
    if dec_first16[:8] != PNG_MAGIC:
        raise ValueError("Decrypted .rpgmvp does not begin with PNG magic")
    return header, dec_first16 + raw[32:]


def encrypt_rpgmvp(header: bytes, png_bytes: bytes, key: bytes) -> bytes:
    if len(header) != RPGMV_HEADER_LEN:
        raise ValueError("RPGMV header must be 16 bytes")
    if len(png_bytes) < 16 or png_bytes[:8] != PNG_MAGIC:
        raise ValueError("Input is not a valid PNG")
    enc_first16 = bytes(a ^ b for a, b in zip(png_bytes[:16], key))
    return header + enc_first16 + png_bytes[16:]


class FontBundle:
    """Resolved CJK heavy-sans, bold-sans, and serif/calligraphy fonts with clean fallback."""

    def __init__(self, clean_dir: pathlib.Path) -> None:
        lolita = clean_dir / "fonts" / "LOLITA.ttf"
        if not lolita.is_file():
            raise FileNotFoundError(f"Required game font missing: {lolita}")
        self.lolita = lolita

        self.cjk_black_path, self.cjk_black_idx = self._pick(
            [
                (pathlib.Path("/usr/share/fonts/noto-cjk/NotoSansCJK-Black.ttc"), 2),
                (pathlib.Path("/usr/share/fonts/noto-cjk/NotoSansCJK-Bold.ttc"), 2),
                (lolita, 0),
            ]
        )
        self.cjk_bold_path, self.cjk_bold_idx = self._pick(
            [
                (pathlib.Path("/usr/share/fonts/noto-cjk/NotoSansCJK-Bold.ttc"), 2),
                (pathlib.Path("/usr/share/fonts/sarasa-gothic/Sarasa-Bold.ttc"), 2),
                (lolita, 0),
            ]
        )
        self.cjk_brush_path, self.cjk_brush_idx = self._pick(
            [
                (pathlib.Path("/usr/share/fonts/noto-cjk/NotoSerifCJK-Black.ttc"), 2),
                (pathlib.Path("/usr/share/fonts/noto-cjk/NotoSerifCJK-Bold.ttc"), 2),
                (lolita, 0),
            ]
        )

    @staticmethod
    def _pick(candidates: Sequence[Tuple[pathlib.Path, int]]) -> Tuple[pathlib.Path, int]:
        for path, idx in candidates:
            if path.is_file():
                return path, idx
        raise FileNotFoundError("No usable Chinese font found")

    def black(self, size_px: float) -> ImageFont.FreeTypeFont:
        return ImageFont.truetype(
            str(self.cjk_black_path), max(6, int(round(size_px))), index=self.cjk_black_idx
        )

    def bold(self, size_px: float) -> ImageFont.FreeTypeFont:
        return ImageFont.truetype(
            str(self.cjk_bold_path), max(6, int(round(size_px))), index=self.cjk_bold_idx
        )

    def brush(self, size_px: float) -> ImageFont.FreeTypeFont:
        return ImageFont.truetype(
            str(self.cjk_brush_path), max(6, int(round(size_px))), index=self.cjk_brush_idx
        )


def load_clean_image(clean_dir: pathlib.Path, rel_path: str, key: bytes) -> Tuple[bytes, Image.Image]:
    src_path = clean_dir / rel_path
    header, png_bytes = decrypt_rpgmvp(src_path.read_bytes(), key)
    img = Image.open(io.BytesIO(png_bytes)).convert("RGBA")
    return header, img


def save_override_rpgmvp(
    img: Image.Image,
    header: bytes,
    key: bytes,
    out_dir: pathlib.Path,
    rel_path: str,
    preview_dir: Optional[pathlib.Path],
) -> pathlib.Path:
    buf = io.BytesIO()
    img.save(buf, format="PNG", optimize=True)
    out_png = buf.getvalue()

    if preview_dir is not None:
        preview_dir.mkdir(parents=True, exist_ok=True)
        stem = pathlib.Path(rel_path).stem
        (preview_dir / f"{stem}.png").write_bytes(out_png)

    out_rpgmvp = encrypt_rpgmvp(header, out_png, key)
    rt_hdr, rt_png = decrypt_rpgmvp(out_rpgmvp, key)
    if rt_hdr != header or rt_png != out_png:
        raise AssertionError(f"RPGMVP round-trip verification failed for {rel_path}")

    dst_path = out_dir / rel_path
    dst_path.parent.mkdir(parents=True, exist_ok=True)
    dst_path.write_bytes(out_rpgmvp)
    return dst_path


def fill_rect_rgba(img: Image.Image, x0: int, y0: int, x1: int, y1: int, rgba: Tuple[int, int, int, int]) -> None:
    """Fill inclusive pixel rectangle [x0..x1] x [y0..y1] with exact RGBA (no alpha blending)."""
    px = img.load()
    for y in range(y0, y1 + 1):
        for x in range(x0, x1 + 1):
            px[x, y] = rgba


def measure_runs_width(font: ImageFont.FreeTypeFont, runs: Sequence[RunSpec], stroke_w: int = 0) -> float:
    total = 0.0
    for text, _col in runs:
        if not text:
            continue
        total += float(font.getlength(text))
    return total + float(stroke_w * 2)


def draw_callout_lines_4x(
    target: Image.Image,
    box_inner: Tuple[int, int, int, int],
    lines: Sequence[Sequence[RunSpec]],
    fonts: FontBundle,
    base_font_size: float = 13.0,
    pad_x: float = 5.0,
    pad_y: float = 4.0,
    use_black: bool = True,
    align: str = "left",
) -> float:
    """Clear `box_inner` (inclusive x0,y0,x1,y1) to pure white and render crisp 4x supersampled
    colored multi-run text lines inside it, guaranteeing zero clipping and zero border bleed.
    """
    x0, y0, x1, y1 = box_inner
    fill_rect_rgba(target, x0, y0, x1, y1, WHITE_RGBA)

    box_w = x1 - x0 + 1
    box_h = y1 - y0 + 1
    avail_w = max(8.0, box_w - 2.0 * pad_x)
    avail_h = max(8.0, box_h - 2.0 * pad_y)

    scale = 4
    n_lines = max(1, len(lines))
    # Auto-fit font size so neither width nor height can ever clip
    font_size = min(base_font_size, avail_h / (n_lines * 1.18))

    def make_font(sz: float) -> ImageFont.FreeTypeFont:
        return fonts.black(sz * scale) if use_black else fonts.bold(sz * scale)

    font = make_font(font_size)
    max_w_1x = max(measure_runs_width(font, ln) / scale for ln in lines) if lines else 0.0
    if max_w_1x > avail_w and max_w_1x > 0.0:
        font_size = font_size * (avail_w / max_w_1x) * 0.985
        font = make_font(font_size)
        max_w_1x = max(measure_runs_width(font, ln) / scale for ln in lines) if lines else 0.0

    hi = Image.new("RGBA", (box_w * scale, box_h * scale), WHITE_RGBA)
    draw = ImageDraw.Draw(hi)

    # Measure visual glyph height of a reference Chinese string
    ref_bb = draw.textbbox((0, 0), "按住指令条吧！", font=font)
    glyph_h = (ref_bb[3] - ref_bb[1]) / scale
    ref_top = ref_bb[1] / scale

    step_y = avail_h / n_lines
    for idx, runs in enumerate(lines):
        row_center_y = pad_y + (idx + 0.5) * step_y
        draw_y = row_center_y - 0.5 * glyph_h - ref_top
        line_w = measure_runs_width(font, runs) / scale
        if align == "center":
            cur_x = max(pad_x, 0.5 * (box_w - line_w))
        else:
            cur_x = pad_x
        for text, col in runs:
            if not text:
                continue
            draw.text((cur_x * scale, draw_y * scale), text, font=font, fill=col)
            cur_x += float(font.getlength(text)) / scale

    lo = hi.resize((box_w, box_h), Image.Resampling.LANCZOS)
    target.paste(lo, (x0, y0))
    return font_size


def draw_switch_control_card(
    target: Image.Image,
    card_rect: Tuple[int, int, int, int],
    rows: Sequence[Tuple[str, Tuple[int, int, int, int], str, Tuple[int, int, int, int]]],
    fonts: FontBundle,
) -> None:
    """Draw a clean native-style Switch button legend card onto the translucent gray backdrop.

    `rows` is a sequence of `(pill_text, pill_bg_rgba, label_text, label_rgba)`.
    Matches the exact crisp 1-2px black-bordered white callout aesthetic of the tutorial screen.
    """
    x0, y0, x1, y1 = card_rect
    w = x1 - x0 + 1
    h = y1 - y0 + 1
    scale = 4

    # Render card on transparent canvas at 4x, then alpha-composite onto target backdrop
    pad = 4
    cw = (w + pad * 2) * scale
    ch = (h + pad * 2) * scale
    hi = Image.new("RGBA", (cw, ch), (0, 0, 0, 0))
    d = ImageDraw.Draw(hi)

    ox = pad * scale
    oy = pad * scale
    bw = w * scale
    bh = h * scale
    rad = 8 * scale

    # Subtle drop shadow
    d.rounded_rectangle(
        [ox + 2 * scale, oy + 3 * scale, ox + bw + 2 * scale, oy + bh + 3 * scale],
        radius=rad,
        fill=(0, 0, 0, 96),
    )

    # White card body with crisp 2px black border
    d.rounded_rectangle(
        [ox, oy, ox + bw, oy + bh],
        radius=rad,
        fill=WHITE_RGBA,
        outline=BLACK_RGBA,
        width=2 * scale,
    )

    # Top dark header bar
    hdr_h = 26 * scale
    d.rounded_rectangle(
        [ox + 1 * scale, oy + 1 * scale, ox + bw - 1 * scale, oy + hdr_h],
        radius=max(1, rad - 2 * scale),
        fill=CARD_HEADER_RGBA,
    )
    # Square off bottom corners of header bar
    d.rectangle(
        [ox + 1 * scale, oy + hdr_h - 8 * scale, ox + bw - 1 * scale, oy + hdr_h],
        fill=CARD_HEADER_RGBA,
    )
    # Thin bottom line under header
    d.line([ox + 1 * scale, oy + hdr_h, ox + bw - 1 * scale, oy + hdr_h], fill=BLACK_RGBA, width=scale)

    hdr_font = fonts.black(12.5 * scale)
    hdr_text = "Switch 操作说明"
    hbb = d.textbbox((0, 0), hdr_text, font=hdr_font)
    hw = hbb[2] - hbb[0]
    hh = hbb[3] - hbb[1]
    d.text(
        (ox + 0.5 * (bw - hw) - hbb[0], oy + 0.5 * (hdr_h - hh) - hbb[1]),
        hdr_text,
        font=hdr_font,
        fill=WHITE_RGBA,
    )

    # Rows
    body_top = oy + hdr_h + 4 * scale
    body_h = bh - hdr_h - 8 * scale
    n_rows = len(rows)
    row_h = body_h / max(1, n_rows)

    pill_font = fonts.black(12.0 * scale)
    lbl_font = fonts.black(13.0 * scale)

    for idx, (pill_txt, pill_col, lbl_txt, lbl_col) in enumerate(rows):
        ry_mid = body_top + (idx + 0.5) * row_h
        if idx > 0:
            div_y = int(round(body_top + idx * row_h))
            d.line(
                [ox + 10 * scale, div_y, ox + bw - 10 * scale, div_y],
                fill=CARD_DIVIDER_RGBA,
                width=scale,
            )

        # Pill capsule on left
        px0 = ox + 10 * scale
        pw = 58 * scale
        ph = 24 * scale
        py0 = ry_mid - 0.5 * ph
        d.rounded_rectangle(
            [px0, py0, px0 + pw, py0 + ph],
            radius=ph * 0.48,
            fill=pill_col,
            outline=BLACK_RGBA,
            width=int(round(1.5 * scale)),
        )
        pbb = d.textbbox((0, 0), pill_txt, font=pill_font)
        p_w = pbb[2] - pbb[0]
        p_h = pbb[3] - pbb[1]
        d.text(
            (px0 + 0.5 * (pw - p_w) - pbb[0], py0 + 0.5 * (ph - p_h) - pbb[1]),
            pill_txt,
            font=pill_font,
            fill=WHITE_RGBA,
        )

        # Action label on right
        lx = px0 + pw + 10 * scale
        lbb = d.textbbox((0, 0), lbl_txt, font=lbl_font)
        l_h = lbb[3] - lbb[1]
        d.text(
            (lx - lbb[0], ry_mid - 0.5 * l_h - lbb[1]),
            lbl_txt,
            font=lbl_font,
            fill=lbl_col,
        )

    lo = hi.resize((w + pad * 2, h + pad * 2), Image.Resampling.LANCZOS)
    target.alpha_composite(lo, (x0 - pad, y0 - pad))


def inpaint_red_white_text_line(
    img: Image.Image,
    roi: Tuple[int, int, int, int],
    extra_white_dist: int = 4,
    dilate_px: int = 1,
    iterations: int = 160,
    solid_fill: Optional[Tuple[int, int, int, int]] = None,
) -> None:
    """Detect ONLY red text + its connected white stroke halo inside `roi` and reconstruct the
    underlying pixels smoothly via harmonic diffusion (preserving all clean surrounding pixels).
    If `solid_fill` is given (e.g. uniform white paper gap), fills the mask directly with that RGBA.
    """
    arr = np.array(img, dtype=np.uint8)
    x0, y0, x1, y1 = roi
    # Work with a small context border around ROI for clean harmonic boundary conditions
    margin = 10
    bx0 = max(0, x0 - margin)
    by0 = max(0, y0 - margin)
    bx1 = min(arr.shape[1] - 1, x1 + margin)
    by1 = min(arr.shape[0] - 1, y1 + margin)

    patch = arr[by0 : by1 + 1, bx0 : bx1 + 1].copy()
    ph, pw = patch.shape[:2]

    rx0, ry0 = x0 - bx0, y0 - by0
    rx1, ry1 = x1 - bx0, y1 - by0

    sub = patch[ry0 : ry1 + 1, rx0 : rx1 + 1]
    r = sub[:, :, 0].astype(np.int16)
    g = sub[:, :, 1].astype(np.int16)
    b = sub[:, :, 2].astype(np.int16)
    a = sub[:, :, 3]

    # 1. Red glyph core + pinkish AA transition pixels
    is_red = (a > 128) & (((r > 155) & (r - g > 65) & (r - b > 65)) | ((r > 205) & (r - g > 38) & (r - b > 38)))

    # 2. Flood-fill ONLY connected white/light outline pixels within `extra_white_dist` of red
    is_bright = (a > 128) & (r > 185) & (g > 185) & (b > 185)
    sh, sw = is_red.shape
    mask_sub = is_red.copy()
    dist = np.full((sh, sw), 999, dtype=np.int16)
    q: deque[Tuple[int, int]] = deque()
    ry_idx, rx_idx = np.where(is_red)
    for yy, xx in zip(ry_idx.tolist(), rx_idx.tolist()):
        dist[yy, xx] = 0
        q.append((yy, xx))

    while q:
        cy, cx = q.popleft()
        nd = dist[cy, cx] + 1
        if nd > extra_white_dist:
            continue
        for dy, dx in ((-1, 0), (1, 0), (0, -1), (0, 1), (-1, -1), (-1, 1), (1, -1), (1, 1)):
            ny, nx = cy + dy, cx + dx
            if 0 <= ny < sh and 0 <= nx < sw and nd < dist[ny, nx] and is_bright[ny, nx]:
                dist[ny, nx] = nd
                mask_sub[ny, nx] = True
                q.append((ny, nx))

    # 3. Dilate mask by `dilate_px` to catch dark-over-white AA rim
    if dilate_px > 0:
        dil = mask_sub.copy()
        for _ in range(dilate_px):
            nxt = dil.copy()
            nxt[1:, :] |= dil[:-1, :]
            nxt[:-1, :] |= dil[1:, :]
            nxt[:, 1:] |= dil[:, :-1]
            nxt[:, :-1] |= dil[:, 1:]
            dil = nxt
        mask_sub = dil

    if not mask_sub.any():
        return

    full_mask = np.zeros((ph, pw), dtype=bool)
    full_mask[ry0 : ry1 + 1, rx0 : rx1 + 1] = mask_sub

    if solid_fill is not None:
        patch[full_mask] = np.array(solid_fill, dtype=np.uint8)
        arr[by0 : by1 + 1, bx0 : bx1 + 1] = patch
        img.paste(Image.fromarray(arr, mode="RGBA"))
        return

    # 4. Initialize masked pixels via vertical/horizontal nearest unmasked interpolation
    work = patch[:, :, :3].astype(np.float32)
    alpha_work = patch[:, :, 3].astype(np.float32)

    # Compute top/bottom vertical interpolation per column for natural horizontal lines/tiles
    for x in range(rx0, rx1 + 1):
        col_m = full_mask[:, x]
        if not col_m.any():
            continue
        valid_ys = np.where(~col_m)[0]
        if len(valid_ys) == 0:
            continue
        my = np.where(col_m)[0]
        for c in range(3):
            work[my, x, c] = np.interp(my, valid_ys, work[valid_ys, x, c])
        alpha_work[my, x] = np.interp(my, valid_ys, alpha_work[valid_ys, x])

    # 5. Iterative Jacobi / SOR harmonic smoothing strictly inside `full_mask`
    inner_m = full_mask[1:-1, 1:-1]
    for _ in range(iterations):
        avg = 0.25 * (
            work[:-2, 1:-1, :] + work[2:, 1:-1, :] + work[1:-1, :-2, :] + work[1:-1, 2:, :]
        )
        work[1:-1, 1:-1, :][inner_m] = avg[inner_m]
        a_avg = 0.25 * (
            alpha_work[:-2, 1:-1] + alpha_work[2:, 1:-1] + alpha_work[1:-1, :-2] + alpha_work[1:-1, 2:]
        )
        alpha_work[1:-1, 1:-1][inner_m] = a_avg[inner_m]

    patch[:, :, :3] = np.clip(np.round(work), 0, 255).astype(np.uint8)
    patch[:, :, 3] = np.clip(np.round(alpha_work), 0, 255).astype(np.uint8)
    arr[by0 : by1 + 1, bx0 : bx1 + 1] = patch
    img.paste(Image.fromarray(arr, mode="RGBA"))


def draw_red_white_outlined_line_4x(
    target: Image.Image,
    x: float,
    y_top: float,
    text: str,
    fonts: FontBundle,
    font_size: float = 14.0,
    stroke_px: float = 2.4,
    max_width: Optional[float] = None,
    align_center_x: Optional[float] = None,
) -> float:
    """Render bold red-fill (`#FF0000`) + thick pure-white stroke (`#FFFFFF`) text at 4x
    supersampling matching the exact Kagura CN screenshot-card overlay style.
    """
    scale = 4
    sz = font_size
    font = fonts.black(sz * scale)
    sw = max(1, int(round(stroke_px * scale)))

    # Measure width with stroke
    tmp = Image.new("RGBA", (8, 8), (0, 0, 0, 0))
    td = ImageDraw.Draw(tmp)
    bb = td.textbbox((0, 0), text, font=font, stroke_width=sw)
    w_1x = (bb[2] - bb[0]) / scale
    if max_width is not None and w_1x > max_width and w_1x > 0.0:
        sz = sz * (max_width / w_1x) * 0.985
        font = fonts.black(sz * scale)
        bb = td.textbbox((0, 0), text, font=font, stroke_width=sw)
        w_1x = (bb[2] - bb[0]) / scale

    h_1x = (bb[3] - bb[1]) / scale
    pad = 4
    cw = int(np.ceil(w_1x)) + pad * 2
    ch = int(np.ceil(h_1x)) + pad * 2
    hi = Image.new("RGBA", (cw * scale, ch * scale), (0, 0, 0, 0))
    d = ImageDraw.Draw(hi)

    draw_x = pad * scale - bb[0]
    draw_y = pad * scale - bb[1]
    d.text(
        (draw_x, draw_y),
        text,
        font=font,
        fill=RED_RGBA,
        stroke_width=sw,
        stroke_fill=WHITE_RGBA,
    )

    lo = hi.resize((cw, ch), Image.Resampling.LANCZOS)
    dst_x = int(round((align_center_x - 0.5 * w_1x) if align_center_x is not None else x)) - pad
    dst_y = int(round(y_top)) - pad
    target.alpha_composite(lo, (dst_x, dst_y))
    return w_1x


# ---------------------------------------------------------------------------
# Group 1: Giant PC-Mouse Minigame Tutorials (2)
# ---------------------------------------------------------------------------


def build_rhythmdrill_tutorial(
    clean_dir: pathlib.Path, out_dir: pathlib.Path, key: bytes, fonts: FontBundle, preview_dir: Optional[pathlib.Path]
) -> pathlib.Path:
    rel = "img/pictures/Rhythmdrill_tutorial.rpgmvp"
    header, orig = load_clean_image(clean_dir, rel, key)
    img = orig.copy()

    # 1. Erase PC mouse & vertical 选择/回答 text cleanly onto flat (0,0,0,153) backdrop
    fill_rect_rgba(img, 120, 125, 224, 258, BACKDROP_RGBA)

    # 2. Draw native-style Switch button legend card (locked A1 controls)
    draw_switch_control_card(
        img,
        (36, 114, 214, 256),
        [
            ("↑ ↓", BLUE_RGBA, "选择 ①②③ 档", BLUE_RGBA),
            ("ZR", CHARCOAL_RGBA, "手控 / 触屏", BLACK_RGBA),
            ("A·B", RED_RGBA, "提交回答", RED_RGBA),
        ],
        fonts,
    )

    # 3. Redraw top-right callout box interior (border [513..677, 63..188] bit-exact)
    draw_callout_lines_4x(
        img,
        (515, 65, 675, 186),
        [
            [("用 ", BLACK_RGBA), ("↑↓", BLUE_RGBA), (" 选 ", BLACK_RGBA), ("①", BLUE_RGBA), ("②", ORANGE_RGBA), ("③", RED_RGBA), (" 档位", BLACK_RGBA)],
            [("或按住 ", BLACK_RGBA), ("ZR / 触屏", RED_RGBA)],
            [("手动让指示条上下浮动", BLACK_RGBA)],
            [("按照 ", BLACK_RGBA), ("弱", BLUE_RGBA), ("~", ORANGE_RGBA), ("强", RED_RGBA), (" 的顺序", BLACK_RGBA)],
            [("选择正确答案吧！", BLACK_RGBA)],
        ],
        fonts,
        base_font_size=14.2,
        pad_x=6.0,
        pad_y=6.0,
    )

    # 4. Redraw bottom-left callout box interior (border [229..464, 275..361] bit-exact)
    draw_callout_lines_4x(
        img,
        (231, 277, 462, 359),
        [
            [("按下 A / B / ZL 键", RED_RGBA)],
            [("来提交问题的答案获得分数吧！", BLACK_RGBA)],
            [("根据分数多少", ORANGE_RGBA)],
            [("能获得不等量的零花钱哦！", ORANGE_RGBA)],
        ],
        fonts,
        base_font_size=14.5,
        pad_x=8.0,
        pad_y=5.0,
    )

    return save_override_rpgmvp(img, header, key, out_dir, rel, preview_dir)


def build_washdish_tutorial(
    clean_dir: pathlib.Path, out_dir: pathlib.Path, key: bytes, fonts: FontBundle, preview_dir: Optional[pathlib.Path]
) -> pathlib.Path:
    rel = "img/pictures/Washdish_tutorial.rpgmvp"
    header, orig = load_clean_image(clean_dir, rel, key)
    img = orig.copy()

    # 1. Erase PC mouse & vertical 强度调整/强度固定 text cleanly onto flat (0,0,0,153) backdrop
    fill_rect_rgba(img, 120, 92, 224, 254, BACKDROP_RGBA)

    # 2. Draw native-style Switch button legend card (locked A1 controls)
    draw_switch_control_card(
        img,
        (36, 102, 214, 244),
        [
            ("↑ ↓", BLUE_RGBA, "0~3 档调力", BLUE_RGBA),
            ("ZR", CHARCOAL_RGBA, "手控 / 触屏", BLACK_RGBA),
            ("ZL·B", RED_RGBA, "锁定力度", RED_RGBA),
        ],
        fonts,
    )

    # 3. Redraw top-right callout box interior (border [502..688, 75..195] bit-exact)
    draw_callout_lines_4x(
        img,
        (504, 77, 686, 193),
        [
            [("用 ", BLACK_RGBA), ("↑↓", BLUE_RGBA), (" 选择 0~3 档位，", BLACK_RGBA)],
            [("或按住 ", BLACK_RGBA), ("ZR / 触屏", RED_RGBA), (" 调力道！", BLACK_RGBA)],
            [("按 ZL / B 锁定力度！", RED_RGBA)],
            [("按照 ", BLACK_RGBA), ("弱", BLUE_RGBA), ("~", ORANGE_RGBA), ("强", RED_RGBA), (" (", BLACK_RGBA), ("①", BLUE_RGBA), ("②", ORANGE_RGBA), ("③", RED_RGBA), (")", BLACK_RGBA)],
            [("就能调整力气大小哦！", BLACK_RGBA)],
        ],
        fonts,
        base_font_size=14.0,
        pad_x=6.0,
        pad_y=5.0,
    )

    return save_override_rpgmvp(img, header, key, out_dir, rel, preview_dir)


# ---------------------------------------------------------------------------
# Group 2: Minigame White Callout Overlays (4)
# ---------------------------------------------------------------------------


def build_suspend_tutorial(
    clean_dir: pathlib.Path, out_dir: pathlib.Path, key: bytes, fonts: FontBundle, preview_dir: Optional[pathlib.Path]
) -> pathlib.Path:
    rel = "img/pictures/Suspend_tutorial.rpgmvp"
    header, orig = load_clean_image(clean_dir, rel, key)
    img = orig.copy()

    # Top-right callout box interior (border [491..687, 126..219] bit-exact)
    draw_callout_lines_4x(
        img,
        (493, 128, 685, 217),
        [
            [("长按或松开 ZR / A / 触屏", RED_RGBA)],
            [("来让指示条上下浮动", BLACK_RGBA)],
            [("多做几个引体向上吧！", BLACK_RGBA)],
            [("注意体力是不断减少的！", RED_RGBA)],
        ],
        fonts,
        base_font_size=14.5,
        pad_x=6.0,
        pad_y=5.0,
    )

    return save_override_rpgmvp(img, header, key, out_dir, rel, preview_dir)


def build_waiter_tutorial(
    clean_dir: pathlib.Path, out_dir: pathlib.Path, key: bytes, fonts: FontBundle, preview_dir: Optional[pathlib.Path]
) -> pathlib.Path:
    rel = "img/pictures/waiter_tutorial.rpgmvp"
    header, orig = load_clean_image(clean_dir, rel, key)
    img = orig.copy()

    # Top-left callout box interior (border [9..379, 13..73] bit-exact)
    draw_callout_lines_4x(
        img,
        (11, 15, 377, 71),
        [
            [("用 ←→ / L·R 选餐道，", BLACK_RGBA), ("按 A / ZR 或触屏送餐！", RED_RGBA)],
            [("为客人送来对应的料理就能得到分数！", BLACK_RGBA)],
            [("争取为客人提供没有失误的服务吧！", RED_RGBA)],
        ],
        fonts,
        base_font_size=13.6,
        pad_x=5.0,
        pad_y=3.0,
    )

    # Bottom-right callout box interior (border [423..729, 279..321] bit-exact)
    draw_callout_lines_4x(
        img,
        (425, 281, 727, 319),
        [
            [("当前持有的料理会直接显示在手上！", BLACK_RGBA)],
            [("按下 B / ZL 键就能切换到下一道料理！", RED_RGBA)],
        ],
        fonts,
        base_font_size=13.5,
        pad_x=5.0,
        pad_y=3.0,
    )

    return save_override_rpgmvp(img, header, key, out_dir, rel, preview_dir)


def build_quoits_tutorial(
    clean_dir: pathlib.Path, out_dir: pathlib.Path, key: bytes, fonts: FontBundle, preview_dir: Optional[pathlib.Path]
) -> pathlib.Path:
    rel = "img/pictures/quoits_tutorial.rpgmvp"
    header, orig = load_clean_image(clean_dir, rel, key)
    img = orig.copy()

    # Left callout box interior (border [3..362, 244..286] bit-exact)
    draw_callout_lines_4x(
        img,
        (5, 246, 360, 284),
        [
            [("用十字键 / 摇杆或触屏选择想要套哪个奖品吧！", BLACK_RGBA)],
            [("准星移动到目标位置上，就会出现准星图标哦！", RED_RGBA)],
        ],
        fonts,
        base_font_size=13.4,
        pad_x=5.0,
        pad_y=3.0,
    )

    # Bottom-right callout box interior (border [402..696, 302..364] bit-exact)
    draw_callout_lines_4x(
        img,
        (404, 304, 694, 362),
        [
            [("按住 A / ZR 键蓄力", RED_RGBA), ("，指示条就会上下移动！", BLACK_RGBA)],
            [("松开键", RED_RGBA), ("就会停下将环投出，", BLACK_RGBA)],
            [("看准了让指示条停在红色的区域吧！", RED_RGBA)],
        ],
        fonts,
        base_font_size=13.6,
        pad_x=5.0,
        pad_y=3.0,
    )

    return save_override_rpgmvp(img, header, key, out_dir, rel, preview_dir)


def build_shooting_tutorial(
    clean_dir: pathlib.Path, out_dir: pathlib.Path, key: bytes, fonts: FontBundle, preview_dir: Optional[pathlib.Path]
) -> pathlib.Path:
    rel = "img/pictures/shooting_tutorial.rpgmvp"
    header, orig = load_clean_image(clean_dir, rel, key)
    img = orig.copy()

    # Top-right callout box interior (border [460..738, 54..143] bit-exact)
    draw_callout_lines_4x(
        img,
        (462, 56, 736, 141),
        [
            [("在", BLACK_RGBA), ("限时60秒", RED_RGBA), ("内，用十字键跳靶 / 摇杆微调", BLACK_RGBA)],
            [("或触屏，", BLACK_RGBA), ("按 A / ZR", RED_RGBA), (" 射中尽量多的靶子吧！", BLACK_RGBA)],
            [("射中红色部分能得到高分！", RED_RGBA)],
            [("金色标靶分数还能翻倍！", RED_RGBA)],
        ],
        fonts,
        base_font_size=14.0,
        pad_x=6.0,
        pad_y=4.0,
    )

    return save_override_rpgmvp(img, header, key, out_dir, rel, preview_dir)


# ---------------------------------------------------------------------------
# Group 3: Transparent Calligraphy Brush Prompts (2)
# ---------------------------------------------------------------------------


def build_booking_prompt(
    clean_dir: pathlib.Path,
    out_dir: pathlib.Path,
    key: bytes,
    fonts: FontBundle,
    rel: str,
    text: str,
    target_w: int,
    target_h: int,
    preview_dir: Optional[pathlib.Path],
) -> pathlib.Path:
    header, orig = load_clean_image(clean_dir, rel, key)
    if orig.size != (target_w, target_h):
        raise AssertionError(f"Unexpected dimensions for {rel}: {orig.size}")

    scale = 4
    hi = Image.new("RGBA", (target_w * scale, target_h * scale), (0, 0, 0, 0))
    d = ImageDraw.Draw(hi)

    pad_x = 6.0
    pad_y = 2.0
    avail_w = target_w - 2.0 * pad_x
    avail_h = target_h - 2.0 * pad_y

    sz = avail_h * 0.86
    font = fonts.brush(sz * scale)
    bb = d.textbbox((0, 0), text, font=font)
    w_1x = (bb[2] - bb[0]) / scale
    if w_1x > avail_w and w_1x > 0.0:
        sz *= (avail_w / w_1x) * 0.98
        font = fonts.brush(sz * scale)
        bb = d.textbbox((0, 0), text, font=font)
        w_1x = (bb[2] - bb[0]) / scale
    h_1x = (bb[3] - bb[1]) / scale

    # Subtle 0.4px ink weight gives brush presence matching the calligraphic originals
    ink_stroke = max(1, int(round(0.35 * scale)))
    draw_x = (0.5 * (target_w - w_1x)) * scale - bb[0]
    draw_y = (0.5 * (target_h - h_1x)) * scale - bb[1]
    d.text(
        (draw_x, draw_y),
        text,
        font=font,
        fill=(10, 10, 10, 255),
        stroke_width=ink_stroke,
        stroke_fill=(10, 10, 10, 255),
    )

    lo = hi.resize((target_w, target_h), Image.Resampling.LANCZOS)
    return save_override_rpgmvp(lo, header, key, out_dir, rel, preview_dir)


# ---------------------------------------------------------------------------
# Group 4: 8 Screenshot Card Red-White Outlined Overlays
# ---------------------------------------------------------------------------


def build_tutorial_0000(
    clean_dir: pathlib.Path, out_dir: pathlib.Path, key: bytes, fonts: FontBundle, preview_dir: Optional[pathlib.Path]
) -> pathlib.Path:
    rel = "img/pictures/Tutorial_0000.rpgmvp"
    header, orig = load_clean_image(clean_dir, rel, key)
    img = orig.copy()

    # Top-left line 2 ONLY (`直接用鼠标点击即可！` -> `触屏或按 A 键确认即可！`); matches exact 10-char span!
    inpaint_red_white_text_line(img, (162, 73, 318, 91), extra_white_dist=4, dilate_px=1)
    draw_red_white_outlined_line_4x(
        img, 165.0, 73.5, "触屏或按 A 键确认即可！", fonts, font_size=14.4, stroke_px=2.5, max_width=166.0
    )

    # Mid-right line 1 ONLY (`←遇到可以点击的地方` -> `←遇到可以互动的地方`); matches exact 10-char span!
    # Keep x >= 361 and y in [150..167] so red door/window borders & blue `!` cursor stay bit-exact!
    inpaint_red_white_text_line(img, (361, 150, 517, 167), extra_white_dist=4, dilate_px=1)
    draw_red_white_outlined_line_4x(
        img, 363.0, 150.5, "←遇到可以互动的地方", fonts, font_size=14.4, stroke_px=2.5, max_width=160.0
    )

    return save_override_rpgmvp(img, header, key, out_dir, rel, preview_dir)


def build_tutorial_0003(
    clean_dir: pathlib.Path, out_dir: pathlib.Path, key: bytes, fonts: FontBundle, preview_dir: Optional[pathlib.Path]
) -> pathlib.Path:
    rel = "img/pictures/Tutorial_0003.rpgmvp"
    header, orig = load_clean_image(clean_dir, rel, key)
    img = orig.copy()

    # Line 1 ONLY (`点击右键就能打开菜单` -> `按下 B 键就能打开菜单`); lines 2-3 kept bit-exact!
    inpaint_red_white_text_line(img, (231, 152, 392, 170), extra_white_dist=4, dilate_px=1)
    draw_red_white_outlined_line_4x(
        img, 235.0, 153.5, "按下 B 键就能打开菜单", fonts, font_size=14.0, stroke_px=2.4, max_width=158.0
    )

    return save_override_rpgmvp(img, header, key, out_dir, rel, preview_dir)


def build_tutorial2_0002(
    clean_dir: pathlib.Path, out_dir: pathlib.Path, key: bytes, fonts: FontBundle, preview_dir: Optional[pathlib.Path]
) -> pathlib.Path:
    rel = "img/pictures/Tutorial2_0002.rpgmvp"
    header, orig = load_clean_image(clean_dir, rel, key)
    img = orig.copy()

    # Right panel line 2 ONLY (`试着左键点击女主角` -> `按 A / 触屏选择女主角`); left panel & line 1 kept bit-exact!
    inpaint_red_white_text_line(img, (403, 77, 549, 96), extra_white_dist=4, dilate_px=1)
    draw_red_white_outlined_line_4x(
        img, 404.0, 78.0, "按 A / 触屏选择女主角", fonts, font_size=14.2, stroke_px=2.4, max_width=147.0
    )

    return save_override_rpgmvp(img, header, key, out_dir, rel, preview_dir)


def build_tutorial2_0009(
    clean_dir: pathlib.Path, out_dir: pathlib.Path, key: bytes, fonts: FontBundle, preview_dir: Optional[pathlib.Path]
) -> pathlib.Path:
    rel = "img/pictures/Tutorial2_0009.rpgmvp"
    header, orig = load_clean_image(clean_dir, rel, key)
    img = orig.copy()

    # Left panel lines 1-2 (`左键点击正在` / `做爱的角色的话` -> `按 A / 触屏选择` / `正在做爱的角色的话`)
    inpaint_red_white_text_line(img, (167, 64, 285, 102), extra_white_dist=4, dilate_px=1)
    draw_red_white_outlined_line_4x(
        img, 171.0, 66.0, "按 A / 触屏选择", fonts, font_size=13.4, stroke_px=2.3, max_width=116.0
    )
    draw_red_white_outlined_line_4x(
        img, 171.0, 82.0, "正在做爱的角色的话", fonts, font_size=13.4, stroke_px=2.3, max_width=124.0
    )

    # Right-bottom panel line 1 ONLY (`接着再点击左键` -> `接着再按 A / 触屏`); line 2 kept bit-exact!
    # Keep x <= 462 so we never touch the big red downward arrow at x >= 463!
    inpaint_red_white_text_line(img, (347, 156, 461, 174), extra_white_dist=4, dilate_px=1)
    draw_red_white_outlined_line_4x(
        img, 350.0, 157.0, "接着再按 A / 触屏", fonts, font_size=13.8, stroke_px=2.5, max_width=111.0
    )

    return save_override_rpgmvp(img, header, key, out_dir, rel, preview_dir)


def build_tutorial3_0002(
    clean_dir: pathlib.Path, out_dir: pathlib.Path, key: bytes, fonts: FontBundle, preview_dir: Optional[pathlib.Path]
) -> pathlib.Path:
    rel = "img/pictures/Tutorial3_0002.rpgmvp"
    header, orig = load_clean_image(clean_dir, rel, key)
    img = orig.copy()

    # Center gap line 1 ONLY (`点击鼠标右键` -> `按下 B 键`); sits over pure solid white gap!
    # Lines 2-3 (`就能重新绘制` / `今天的日记！`) kept bit-exact!
    inpaint_red_white_text_line(img, (318, 76, 416, 95), extra_white_dist=4, dilate_px=1, solid_fill=WHITE_RGBA)
    draw_red_white_outlined_line_4x(
        img, 322.0, 78.0, "按下 B 键", fonts, font_size=14.2, stroke_px=2.2, max_width=90.0, align_center_x=366.0
    )

    return save_override_rpgmvp(img, header, key, out_dir, rel, preview_dir)


def build_tutorial_menta_0000(
    clean_dir: pathlib.Path, out_dir: pathlib.Path, key: bytes, fonts: FontBundle, preview_dir: Optional[pathlib.Path]
) -> pathlib.Path:
    rel = "img/pictures/TutorialMenta_0000.rpgmvp"
    header, orig = load_clean_image(clean_dir, rel, key)
    img = orig.copy()

    # Left panel line 2 ONLY (`按下鼠标右键！` -> `按下 B 键！`); line 1 kept bit-exact!
    inpaint_red_white_text_line(img, (194, 96, 308, 115), extra_white_dist=4, dilate_px=1)
    draw_red_white_outlined_line_4x(
        img, 199.0, 97.5, "按下 B 键！", fonts, font_size=13.8, stroke_px=2.3, max_width=112.0
    )

    return save_override_rpgmvp(img, header, key, out_dir, rel, preview_dir)


def build_tutorial_menta_0002(
    clean_dir: pathlib.Path, out_dir: pathlib.Path, key: bytes, fonts: FontBundle, preview_dir: Optional[pathlib.Path]
) -> pathlib.Path:
    rel = "img/pictures/TutorialMenta_0002.rpgmvp"
    header, orig = load_clean_image(clean_dir, rel, key)
    img = orig.copy()

    # Line 3 ONLY (`左键点击停不吧！` -> `按 A 或触屏停下吧！`, also fixing CN typo `停不吧` -> `停下吧`)
    # Start ROI at y=136 so line 2's bottom white border stays 100% untouched!
    inpaint_red_white_text_line(img, (350, 136, 514, 159), extra_white_dist=4, dilate_px=1)
    draw_red_white_outlined_line_4x(
        img, 355.0, 136.5, "按 A 或触屏停下吧！", fonts, font_size=17.4, stroke_px=2.8, max_width=202.0
    )

    return save_override_rpgmvp(img, header, key, out_dir, rel, preview_dir)


def build_tutorial_inverted_0001(
    clean_dir: pathlib.Path, out_dir: pathlib.Path, key: bytes, fonts: FontBundle, preview_dir: Optional[pathlib.Path]
) -> pathlib.Path:
    rel = "img/pictures/Tutorial_Invertedoffensive_0001.rpgmvp"
    header, orig = load_clean_image(clean_dir, rel, key)
    img = orig.copy()

    # Line 2 ONLY (`按下左键！` -> `按 A 或触屏！`); start ROI at y=94 so line 1's bottom outline stays intact!
    inpaint_red_white_text_line(img, (210, 94, 344, 123), extra_white_dist=5, dilate_px=1)
    draw_red_white_outlined_line_4x(
        img, 216.0, 94.0, "按 A 或触屏！", fonts, font_size=22.5, stroke_px=3.0, max_width=154.0
    )

    return save_override_rpgmvp(img, header, key, out_dir, rel, preview_dir)


def build_all_overrides(
    clean_dir: pathlib.Path, out_dir: pathlib.Path, preview_dir: Optional[pathlib.Path]
) -> List[pathlib.Path]:
    key = load_encryption_key(clean_dir)
    fonts = FontBundle(clean_dir)

    outputs: List[pathlib.Path] = [
        # Group 1: PC mouse -> Switch button legend card + callouts (2)
        build_rhythmdrill_tutorial(clean_dir, out_dir, key, fonts, preview_dir),
        build_washdish_tutorial(clean_dir, out_dir, key, fonts, preview_dir),
        # Group 2: Minigame white black-bordered callout boxes (4)
        build_suspend_tutorial(clean_dir, out_dir, key, fonts, preview_dir),
        build_waiter_tutorial(clean_dir, out_dir, key, fonts, preview_dir),
        build_quoits_tutorial(clean_dir, out_dir, key, fonts, preview_dir),
        build_shooting_tutorial(clean_dir, out_dir, key, fonts, preview_dir),
        # Group 3: Transparent calligraphy brush prompts (2)
        build_booking_prompt(
            clean_dir, out_dir, key, fonts, "img/pictures/Booking_ClickStart.rpgmvp",
            "按住 A / ZR 或触屏后即开始", 329, 36, preview_dir,
        ),
        build_booking_prompt(
            clean_dir, out_dir, key, fonts, "img/pictures/Booking_ClickContinue.rpgmvp",
            "按住 A / ZR 或触屏在适当时机松开！", 320, 22, preview_dir,
        ),
        # Group 4: Screenshot card red-fill + white-outline overlays (8)
        build_tutorial_0000(clean_dir, out_dir, key, fonts, preview_dir),
        build_tutorial_0003(clean_dir, out_dir, key, fonts, preview_dir),
        build_tutorial2_0002(clean_dir, out_dir, key, fonts, preview_dir),
        build_tutorial2_0009(clean_dir, out_dir, key, fonts, preview_dir),
        build_tutorial3_0002(clean_dir, out_dir, key, fonts, preview_dir),
        build_tutorial_menta_0000(clean_dir, out_dir, key, fonts, preview_dir),
        build_tutorial_menta_0002(clean_dir, out_dir, key, fonts, preview_dir),
        build_tutorial_inverted_0001(clean_dir, out_dir, key, fonts, preview_dir),
    ]

    for p in outputs:
        print(f"[switch-overrides] Built {p} ({p.stat().st_size} B)")
    print(f"[switch-overrides] DONE: {len(outputs)}/16 art-faithful overrides built in {out_dir}")
    return outputs


def main(argv: Sequence[str]) -> int:
    repo_root = pathlib.Path(__file__).resolve().parent.parent
    parser = argparse.ArgumentParser(
        description="Build all 16 art-faithful Switch UI/tutorial asset overrides for WinterMemories."
    )
    parser.add_argument(
        "--clean-dir",
        type=pathlib.Path,
        default=repo_root / "样本" / "clean_v104",
        help="Read-only clean game data root (default: 样本/clean_v104)",
    )
    parser.add_argument(
        "--out-dir",
        type=pathlib.Path,
        default=repo_root / "样本" / "switch_overrides",
        help="Output override directory (default: 样本/switch_overrides)",
    )
    parser.add_argument(
        "--preview-dir",
        type=pathlib.Path,
        default=None,
        help="Optional directory to write decrypted PNG previews of all 16 overrides",
    )
    args = parser.parse_args(argv)
    build_all_overrides(args.clean_dir, args.out_dir, args.preview_dir)
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
