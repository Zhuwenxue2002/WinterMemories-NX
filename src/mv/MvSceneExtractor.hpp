#pragma once

#include "mv/MvTypes.hpp"

#include "quickjs.h"

namespace winter::mv {

class MvPixiBridge;

// Extracts the current PIXI v4 display tree from QuickJS into a backend-neutral `MvRenderFrame`:
// - Honors full 2D affine transforms, worldAlpha, visibility, blendMode (Normal/Add/Multiply/Screen),
//   Sprite `_colorTone` + `_blendColor` (GPU shader accelerated, bypassing CPU `_executeTint`),
//   non-identity `ToneFilter` / `ColorMatrixFilter` (via PushLayer/PopLayer with MvShaderKind::Tone),
//   `WindowLayer` overlap masking (PushLayer / ClearRect / PopLayer, bypassed when non-overlapping),
//   `ScreenSprite` / `PIXI.Graphics` solid rects, `TilingSprite` / `MOG_Weather_EX` / `BMSP_MapFog`
//   (`uv_repeat = true`), and native `MvTilemap` layers.
// - Enforces dual-sampler policy: Tilemap / Sprite_Character / tilesets / characters / IconSet use
//   `MvSamplerMode::Nearest`; Pictures / CG / Titles / Parallaxes / Weather / Fogs / Windows use `Linear`.
class MvSceneExtractor {
public:
    static bool extract(MvPixiBridge& bridge, JSValueConst stage, int width, int height,
                        MvRenderFrame& out_frame, bool suppress_replaced_pc_buttons = false);
};

} // namespace winter::mv
