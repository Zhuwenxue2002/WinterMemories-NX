#include "platform/SharedFontService.hpp"

#ifdef __SWITCH__
#include <switch.h>
#endif

namespace winter::platform {

SharedFontService::~SharedFontService() {
    shutdown();
}

bool SharedFontService::init() {
    shutdown();
#ifdef __SWITCH__
    if (R_FAILED(plInitialize(PlServiceType_User))) {
        return false;
    }
    initialized_ = true;

    auto fetch_font = [](PlSharedFontType ft) noexcept -> FontFaceSpan {
        PlFontData fd{};
        if (R_SUCCEEDED(plGetSharedFontByType(&fd, ft)) && fd.address != nullptr && fd.size > 0u) {
            return FontFaceSpan{
                static_cast<const std::uint8_t*>(fd.address),
                static_cast<std::size_t>(fd.size),
            };
        }
        return FontFaceSpan{};
    };

    const FontFaceSpan f_std = fetch_font(PlSharedFontType_Standard);
    const FontFaceSpan f_sc = fetch_font(PlSharedFontType_ChineseSimplified);
    const FontFaceSpan f_ext_sc = fetch_font(PlSharedFontType_ExtChineseSimplified);
    const FontFaceSpan f_tc = fetch_font(PlSharedFontType_ChineseTraditional);
    const FontFaceSpan f_nx_ext = fetch_font(PlSharedFontType_NintendoExt);
    nintendo_ext_face_ = f_nx_ext;

    // UI chain: ChineseSimplified -> ExtChineseSimplified -> Standard (+ optional Traditional / NintendoExt)
    // ChineseSimplified MUST precede Standard so Simplified Chinese glyphs never fall back to Japanese kanji variants.
    const FontFaceSpan ui_order[] = {f_sc, f_ext_sc, f_std, f_tc, f_nx_ext};
    for (const FontFaceSpan& sp : ui_order) {
        if (sp.data != nullptr && sp.size > 0u) {
            ui_faces_.push_back(sp);
        }
    }

    // CJK game fallback chain tail: ChineseSimplified -> ExtChineseSimplified -> Standard (+ optional Traditional)
    const FontFaceSpan cjk_order[] = {f_sc, f_ext_sc, f_std, f_tc};
    for (const FontFaceSpan& sp : cjk_order) {
        if (sp.data != nullptr && sp.size > 0u) {
            cjk_fallback_faces_.push_back(sp);
        }
    }

    return !ui_faces_.empty();
#else
    return false;
#endif
}

void SharedFontService::shutdown() {
    ui_faces_.clear();
    cjk_fallback_faces_.clear();
    nintendo_ext_face_ = FontFaceSpan{};
#ifdef __SWITCH__
    if (initialized_) {
        plExit();
        initialized_ = false;
    }
#else
    initialized_ = false;
#endif
}

std::vector<FontFaceSpan> SharedFontService::build_game_font_chain(FontFaceSpan game_default_font) const {
    std::vector<FontFaceSpan> chain;
    chain.reserve(1u + cjk_fallback_faces_.size());
    if (game_default_font.data != nullptr && game_default_font.size > 0u) {
        chain.push_back(game_default_font);
    }
    for (const FontFaceSpan& sp : cjk_fallback_faces_) {
        if (sp.data != nullptr && sp.size > 0u) {
            chain.push_back(sp);
        }
    }
    return chain;
}

#ifndef __SWITCH__
void SharedFontService::set_host_fonts_for_test(FontFaceSpan standard_face,
                                                FontFaceSpan chinese_simplified_face,
                                                FontFaceSpan ext_chinese_simplified_face) {
    ui_faces_.clear();
    cjk_fallback_faces_.clear();

    const FontFaceSpan ui_order[] = {chinese_simplified_face, ext_chinese_simplified_face, standard_face};
    for (const FontFaceSpan& sp : ui_order) {
        if (sp.data != nullptr && sp.size > 0u) {
            ui_faces_.push_back(sp);
        }
    }

    const FontFaceSpan cjk_order[] = {chinese_simplified_face, ext_chinese_simplified_face, standard_face};
    for (const FontFaceSpan& sp : cjk_order) {
        if (sp.data != nullptr && sp.size > 0u) {
            cjk_fallback_faces_.push_back(sp);
        }
    }

    initialized_ = !ui_faces_.empty();
}

void SharedFontService::set_host_nintendo_ext_font_for_test(FontFaceSpan ext_face) {
    nintendo_ext_face_ = ext_face;
}
#endif

} // namespace winter::platform
