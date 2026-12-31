#pragma once

#include "mv/MvTypes.hpp"

#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace winter::mv {

// Native C++23 RPG Maker MV 48x48 Tilemap batch emitter:
// - Implements A1 (animated water / waterfall), A2 (floor + table edge), A3 (roof/wall),
//   A4 (wall top/side), A5 and B..E normal tiles, shadow bits (RGBA 0,0,0,128), higher-tile
//   flag (0x10), table flag (0x80), and horizontal/vertical wrap.
// - Emits crisp `MvSamplerMode::Nearest` `MvDrawCmd` quads straight into `MvRenderFrame`,
//   eliminating JS per-tile canvas copies and `pixi-tilemap` WebGL buffers.
class MvTilemap {
public:
    static constexpr int kTileIdB   = 0;
    static constexpr int kTileIdC   = 256;
    static constexpr int kTileIdD   = 512;
    static constexpr int kTileIdE   = 768;
    static constexpr int kTileIdA5  = 1536;
    static constexpr int kTileIdA1  = 2048;
    static constexpr int kTileIdA2  = 2816;
    static constexpr int kTileIdA3  = 4352;
    static constexpr int kTileIdA4  = 5888;
    static constexpr int kTileIdMax = 8192;

    static constexpr std::size_t kTilesetSlotCount = 9u; // [0..3]=A1..A4, [4]=A5, [5..8]=B..E

    struct TilesetSlot {
        SurfaceId surface = 0u;
        int width = 0;
        int height = 0;
    };

    struct Params {
        int tile_width = 48;
        int tile_height = 48;
        int map_width = 0;
        int map_height = 0;
        int view_width = kMvLogicalW;
        int view_height = kMvLogicalH;
        float origin_x = 0.0f;
        float origin_y = 0.0f;
        int animation_frame = 0;
        bool horizontal_wrap = false;
        bool vertical_wrap = false;
        // 2D world transform of the Tilemap container: [a, b, c, d, tx, ty]
        float world_a = 1.0f;
        float world_b = 0.0f;
        float world_c = 0.0f;
        float world_d = 1.0f;
        float world_tx = 0.0f;
        float world_ty = 0.0f;
        float world_alpha = 1.0f;
        std::array<TilesetSlot, kTilesetSlotCount> tilesets{};
        std::span<const int> map_data; // (6 * map_height * map_width)
        std::span<const int> flags;    // tileset flags indexed by tileId
    };

    [[nodiscard]] static constexpr bool is_visible_tile(int tile_id) noexcept {
        return tile_id > 0 && tile_id < kTileIdMax;
    }
    [[nodiscard]] static constexpr bool is_autotile(int tile_id) noexcept {
        return tile_id >= kTileIdA1 && tile_id < kTileIdMax;
    }
    [[nodiscard]] static constexpr int autotile_kind(int tile_id) noexcept {
        return (tile_id - kTileIdA1) / 48;
    }
    [[nodiscard]] static constexpr int autotile_shape(int tile_id) noexcept {
        return (tile_id - kTileIdA1) % 48;
    }
    [[nodiscard]] static constexpr bool is_tile_a1(int tile_id) noexcept {
        return tile_id >= kTileIdA1 && tile_id < kTileIdA2;
    }
    [[nodiscard]] static constexpr bool is_tile_a2(int tile_id) noexcept {
        return tile_id >= kTileIdA2 && tile_id < kTileIdA3;
    }
    [[nodiscard]] static constexpr bool is_tile_a3(int tile_id) noexcept {
        return tile_id >= kTileIdA3 && tile_id < kTileIdA4;
    }
    [[nodiscard]] static constexpr bool is_tile_a4(int tile_id) noexcept {
        return tile_id >= kTileIdA4 && tile_id < kTileIdMax;
    }
    [[nodiscard]] static constexpr bool is_tile_a5(int tile_id) noexcept {
        return tile_id >= kTileIdA5 && tile_id < kTileIdA1;
    }
    [[nodiscard]] static constexpr bool is_shadowing_tile(int tile_id) noexcept {
        return is_tile_a3(tile_id) || is_tile_a4(tile_id);
    }

    // Emits either the lower layer (upper_layer == false, z=0) or upper layer (upper_layer == true, z=4).
    static void emit_layer(const Params& params, bool upper_layer, std::vector<MvDrawCmd>& out_cmds);
};

} // namespace winter::mv
