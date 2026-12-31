#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace winter::platform {

struct FontFaceSpan {
    const std::uint8_t* data = nullptr;
    std::size_t size = 0u;
};

// Manages Switch firmware `pl:u` shared fonts:
// - UI chain: ChineseSimplified -> ExtChineseSimplified -> Standard (+ optional Traditional/NintendoExt)
// - CJK game fallback chain: game font -> ChineseSimplified -> ExtChineseSimplified -> Standard
class SharedFontService {
public:
    SharedFontService() = default;
    ~SharedFontService();

    SharedFontService(const SharedFontService&) = delete;
    SharedFontService& operator=(const SharedFontService&) = delete;

    bool init();
    void shutdown();

    bool is_initialized() const noexcept { return initialized_; }

    // UI typography chain: ChineseSimplified -> ExtChineseSimplified -> Standard ...
    std::span<const FontFaceSpan> ui_font_chain() const noexcept { return ui_faces_; }

    // CJK game fallback tail: ChineseSimplified -> ExtChineseSimplified -> Standard ...
    std::span<const FontFaceSpan> cjk_fallback_chain() const noexcept { return cjk_fallback_faces_; }

    // Dedicated Horizon OS NintendoExt button-glyph font face (borrowed firmware span; empty on host unless injected).
    FontFaceSpan nintendo_ext_font() const noexcept { return nintendo_ext_face_; }

    // Builds the full CJK game chain: [game_default_font (if valid), ChineseSimplified, ExtChineseSimplified, Standard, ...]
    std::vector<FontFaceSpan> build_game_font_chain(FontFaceSpan game_default_font) const;

#ifndef __SWITCH__
    // Allows host tests to inject synthetic or sample fonts representing Standard/SC/ExtSC.
    void set_host_fonts_for_test(FontFaceSpan standard_face,
                                 FontFaceSpan chinese_simplified_face,
                                 FontFaceSpan ext_chinese_simplified_face);
    void set_host_nintendo_ext_font_for_test(FontFaceSpan ext_face);
#endif

private:
    bool initialized_ = false;
    FontFaceSpan nintendo_ext_face_{};
    std::vector<FontFaceSpan> ui_faces_;
    std::vector<FontFaceSpan> cjk_fallback_faces_;
};

} // namespace winter::platform
