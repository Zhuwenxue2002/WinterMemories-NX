#pragma once

#include "mv/MvTypes.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace winter::mv {

// Reference headless software renderer for MvRenderFrame -> tightly packed straight RGBA8.
// Matches shaders/mv_quad_fsh.glsl, shaders/mv_tone_fsh.glsl, and Deko3dBackend premultiplied
// blendFunc equations channel-for-channel. Used by Bitmap.snap / SceneManager.snap and winter_proof.
class MvSoftwareRenderer {
public:
    static constexpr int kMaxRenderDim = 4096;
    static constexpr std::size_t kMaxLayerDepth = 16u;

    static bool render(const MvRenderFrame& frame, vfs::RgbaImage& out, std::string& err);

    static bool render_to_png_bytes(const MvRenderFrame& frame, std::vector<std::uint8_t>& out_png,
                                    std::string& err);
};

} // namespace winter::mv
