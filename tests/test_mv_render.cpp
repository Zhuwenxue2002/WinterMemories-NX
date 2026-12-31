#include "core/AtomicFile.hpp"
#include "core/FlatContainers.hpp"
#include "mv/MvCanvas2D.hpp"
#include "mv/MvPixiBridge.hpp"
#include "mv/MvSceneExtractor.hpp"
#include "mv/MvSoftwareRenderer.hpp"
#include "rhi/Deko3dBackend.hpp"
#include "vfs/MvImageDecoder.hpp"
#include "vfs/RpgmvVfs.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

#define TEST_CHECK(expr)                                                                 \
    do {                                                                                 \
        if (!(expr)) {                                                                   \
            std::fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #expr);       \
            std::abort();                                                                \
        }                                                                                \
    } while (0)

void put_be16(std::vector<std::uint8_t>& b, std::uint16_t v) {
    b.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
    b.push_back(static_cast<std::uint8_t>(v & 0xFFu));
}

void put_be32(std::vector<std::uint8_t>& b, std::uint32_t v) {
    b.push_back(static_cast<std::uint8_t>((v >> 24) & 0xFFu));
    b.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFFu));
    b.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
    b.push_back(static_cast<std::uint8_t>(v & 0xFFu));
}

// Synthesizes a minimal, valid, copyright-free TrueType font in memory (unitsPerEm = 1000)
// containing `.notdef` (gid 0) plus one filled rectangular contour glyph for each sorted BMP
// codepoint in `cps`, with configurable advance width (`adv_units`) and box width (`box_w`).
// Lets tests prove exact font-priority routing (NintendoExt PUA, kaku -> SystemCJK vs GameFont)
// deterministically without external system fonts.
std::vector<std::uint8_t> make_synthetic_ttf(std::vector<std::uint16_t> cps,
                                             std::uint16_t adv_units,
                                             std::int16_t box_w,
                                             const std::vector<std::uint16_t>& empty_stub_cps = {},
                                             std::int16_t ascender_units = 800) {
    std::sort(cps.begin(), cps.end());
    cps.erase(std::unique(cps.begin(), cps.end()), cps.end());
    const std::uint16_t num_glyphs = static_cast<std::uint16_t>(1u + cps.size());

    // Build a single simple rectangular glyph contour (0,0)-(box_w,0)-(box_w,700)-(0,700).
    auto make_rect_glyf = [](std::int16_t w, std::int16_t h) {
        std::vector<std::uint8_t> g;
        put_be16(g, 1u);                              // numberOfContours = 1
        put_be16(g, 0u);                              // xMin
        put_be16(g, 0u);                              // yMin
        put_be16(g, static_cast<std::uint16_t>(w));   // xMax
        put_be16(g, static_cast<std::uint16_t>(h));   // yMax
        put_be16(g, 3u);                              // endPtsOfContours[0] = 3
        put_be16(g, 0u);                              // instructionLength = 0
        // 4 on-curve points (flag 0x01 = onCurve, 16-bit signed dx/dy)
        // P0=(0,0), P1=(0,h), P2=(w,h), P3=(w,0) -> CW outer contour for TrueType fill
        g.push_back(0x01u);
        g.push_back(0x01u);
        g.push_back(0x01u);
        g.push_back(0x01u);
        // x deltas: 0, 0, +w, 0
        put_be16(g, 0u);
        put_be16(g, 0u);
        put_be16(g, static_cast<std::uint16_t>(w));
        put_be16(g, 0u);
        // y deltas: 0, +h, 0, -h
        put_be16(g, 0u);
        put_be16(g, static_cast<std::uint16_t>(h));
        put_be16(g, 0u);
        put_be16(g, static_cast<std::uint16_t>(-h));
        while ((g.size() & 3u) != 0u) g.push_back(0u);
        return g;
    };

    const std::vector<std::uint8_t> g_notdef = make_rect_glyf(300, 600);
    const std::vector<std::uint8_t> g_box = make_rect_glyf(box_w, 700);

    std::vector<std::uint8_t> glyf;
    std::vector<std::uint32_t> loca_offs;
    loca_offs.push_back(0u);
    glyf.insert(glyf.end(), g_notdef.begin(), g_notdef.end());
    for (std::size_t i = 0u; i < cps.size(); ++i) {
        loca_offs.push_back(static_cast<std::uint32_t>(glyf.size()));
        const bool is_stub = std::find(empty_stub_cps.begin(), empty_stub_cps.end(), cps[i]) !=
                             empty_stub_cps.end();
        if (!is_stub) {
            glyf.insert(glyf.end(), g_box.begin(), g_box.end());
        }
    }
    loca_offs.push_back(static_cast<std::uint32_t>(glyf.size()));

    std::vector<std::uint8_t> loca;
    for (std::uint32_t off : loca_offs) put_be32(loca, off);

    // cmap: format 4 Unicode BMP subtable with one 1-char segment per codepoint + 0xFFFF sentinel.
    const std::uint16_t seg_count = static_cast<std::uint16_t>(cps.size() + 1u);
    std::vector<std::uint8_t> sub;
    put_be16(sub, 4u); // format 4
    const std::uint16_t sub_len = static_cast<std::uint16_t>(16u + 8u * seg_count);
    put_be16(sub, sub_len);
    put_be16(sub, 0u); // language
    put_be16(sub, static_cast<std::uint16_t>(seg_count * 2u));
    std::uint16_t search_range = 2u;
    std::uint16_t entry_sel = 0u;
    while (search_range * 2u <= seg_count * 2u) {
        search_range = static_cast<std::uint16_t>(search_range * 2u);
        ++entry_sel;
    }
    put_be16(sub, search_range);
    put_be16(sub, entry_sel);
    put_be16(sub, static_cast<std::uint16_t>(seg_count * 2u - search_range));
    for (std::uint16_t cp : cps) put_be16(sub, cp);
    put_be16(sub, 0xFFFFu);
    put_be16(sub, 0u); // reservedPad
    for (std::uint16_t cp : cps) put_be16(sub, cp);
    put_be16(sub, 0xFFFFu);
    for (std::size_t i = 0u; i < cps.size(); ++i) {
        const std::uint16_t gid = static_cast<std::uint16_t>(i + 1u);
        put_be16(sub, static_cast<std::uint16_t>(gid - cps[i]));
    }
    put_be16(sub, 1u); // sentinel delta
    for (std::size_t i = 0u; i < seg_count; ++i) put_be16(sub, 0u); // idRangeOffset

    std::vector<std::uint8_t> cmap;
    put_be16(cmap, 0u); // version
    put_be16(cmap, 1u); // numTables
    put_be16(cmap, 3u); // platformID = Windows
    put_be16(cmap, 1u); // encodingID = Unicode BMP
    put_be32(cmap, 12u); // offset
    cmap.insert(cmap.end(), sub.begin(), sub.end());

    // head (54 bytes, indexToLocFormat = 1 [long offsets])
    std::vector<std::uint8_t> head(54u, 0u);
    head[1] = 1u; // majorVersion = 1
    head[12] = 0x5Fu; head[13] = 0x0Fu; head[14] = 0x3Cu; head[15] = 0xF5u; // magic
    head[17] = 0x0Bu; // flags
    head[18] = static_cast<std::uint8_t>(1000u >> 8);
    head[19] = static_cast<std::uint8_t>(1000u & 0xFFu); // unitsPerEm = 1000
    head[40] = static_cast<std::uint8_t>(static_cast<std::uint16_t>(box_w) >> 8);
    head[41] = static_cast<std::uint8_t>(static_cast<std::uint16_t>(box_w) & 0xFFu);
    head[42] = static_cast<std::uint8_t>(700u >> 8);
    head[43] = static_cast<std::uint8_t>(700u & 0xFFu);
    head[47] = 8u; // lowestRecPPEM
    head[49] = 2u; // fontDirectionHint
    head[51] = 1u; // indexToLocFormat = 1 (Offset32)

    // hhea (36 bytes)
    std::vector<std::uint8_t> hhea;
    put_be32(hhea, 0x00010000u); // version
    put_be16(hhea, static_cast<std::uint16_t>(ascender_units)); // ascender
    put_be16(hhea, static_cast<std::uint16_t>(-200)); // descender
    put_be16(hhea, 0u);          // lineGap
    put_be16(hhea, adv_units);   // advanceWidthMax
    put_be16(hhea, 0u);          // minLeftSideBearing
    put_be16(hhea, 0u);          // minRightSideBearing
    put_be16(hhea, static_cast<std::uint16_t>(box_w));
    put_be16(hhea, 1u);          // caretSlopeRise
    for (int i = 0; i < 6; ++i) put_be16(hhea, 0u);
    put_be16(hhea, 0u);          // metricDataFormat
    put_be16(hhea, num_glyphs);  // numberOfHMetrics

    // maxp (32 bytes, version 1.0)
    std::vector<std::uint8_t> maxp;
    put_be32(maxp, 0x00010000u);
    put_be16(maxp, num_glyphs);
    put_be16(maxp, 4u); // maxPoints
    put_be16(maxp, 1u); // maxContours
    for (int i = 0; i < 11; ++i) put_be16(maxp, 0u);

    // hmtx (num_glyphs * 4 bytes)
    std::vector<std::uint8_t> hmtx;
    for (std::uint16_t g = 0u; g < num_glyphs; ++g) {
        put_be16(hmtx, adv_units);
        put_be16(hmtx, 0u);
    }

    // post (32 bytes, version 3.0)
    std::vector<std::uint8_t> post(32u, 0u);
    post[1] = 3u;

    struct Table {
        const char* tag;
        std::vector<std::uint8_t> data;
    };
    std::vector<Table> tables = {
        {"cmap", std::move(cmap)}, {"glyf", std::move(glyf)}, {"head", std::move(head)},
        {"hhea", std::move(hhea)}, {"hmtx", std::move(hmtx)}, {"loca", std::move(loca)},
        {"maxp", std::move(maxp)}, {"post", std::move(post)},
    };
    std::sort(tables.begin(), tables.end(),
              [](const Table& a, const Table& b) { return std::memcmp(a.tag, b.tag, 4u) < 0; });

    const std::uint16_t nt = static_cast<std::uint16_t>(tables.size());
    std::vector<std::uint8_t> ttf;
    put_be32(ttf, 0x00010000u);
    put_be16(ttf, nt);
    put_be16(ttf, 128u); // searchRange for 8 tables
    put_be16(ttf, 3u);   // entrySelector
    put_be16(ttf, 0u);   // rangeShift

    std::uint32_t cur_off = 12u + 16u * nt;
    for (const Table& t : tables) {
        ttf.insert(ttf.end(), t.tag, t.tag + 4);
        put_be32(ttf, 0u); // checksum (FreeType does not reject 0)
        put_be32(ttf, cur_off);
        put_be32(ttf, static_cast<std::uint32_t>(t.data.size()));
        cur_off += static_cast<std::uint32_t>((t.data.size() + 3u) & ~3u);
    }
    for (const Table& t : tables) {
        ttf.insert(ttf.end(), t.data.begin(), t.data.end());
        while ((ttf.size() & 3u) != 0u) ttf.push_back(0u);
    }
    return ttf;
}

bool read_file_bytes(const std::string& path, std::vector<std::uint8_t>& out) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs) return false;
    const auto sz = ifs.tellg();
    if (sz <= 0) return false;
    out.resize(static_cast<std::size_t>(sz));
    ifs.seekg(0, std::ios::beg);
    return static_cast<bool>(ifs.read(reinterpret_cast<char*>(out.data()), sz));
}

bool read_file_text(const std::string& path, std::string& out) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs) return false;
    const auto sz = ifs.tellg();
    if (sz < 0) return false;
    out.resize(static_cast<std::size_t>(sz));
    ifs.seekg(0, std::ios::beg);
    return static_cast<bool>(ifs.read(out.data(), sz));
}

void collect_cjk_codepoints(std::string_view utf8, winter::FlatSet<std::uint32_t>& out) {
    std::size_t i = 0u;
    while (i < utf8.size()) {
        const auto b0 = static_cast<unsigned char>(utf8[i++]);
        if (b0 < 0x80u) continue;
        if ((b0 & 0xE0u) == 0xC0u && i < utf8.size()) {
            ++i;
            continue;
        }
        if ((b0 & 0xF0u) == 0xE0u && i + 1u < utf8.size()) {
            const auto b1 = static_cast<unsigned char>(utf8[i]);
            const auto b2 = static_cast<unsigned char>(utf8[i + 1u]);
            if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u) {
                i += 2u;
                const std::uint32_t cp = (static_cast<std::uint32_t>(b0 & 0x0Fu) << 12) |
                                         (static_cast<std::uint32_t>(b1 & 0x3Fu) << 6) |
                                         static_cast<std::uint32_t>(b2 & 0x3Fu);
                if (cp >= 0x4E00u && cp <= 0x9FFFu) {
                    out.insert(cp);
                }
            }
        } else if ((b0 & 0xF8u) == 0xF0u && i + 2u < utf8.size()) {
            i += 3u;
        }
    }
}

bool pixel_near(winter::rhi::Color4 a, winter::rhi::Color4 b, int tol = 2) noexcept {
    return std::abs(int(a.r) - int(b.r)) <= tol && std::abs(int(a.g) - int(b.g)) <= tol &&
           std::abs(int(a.b) - int(b.b)) <= tol && std::abs(int(a.a) - int(b.a)) <= tol;
}

winter::mv::MvDrawCmd make_rect_quad(
    float x, float y, float w, float h, winter::mv::SurfaceId surf, bool is_solid,
    winter::rhi::Color4 col = winter::rhi::Color4::rgba(255, 255, 255, 255)) {
    winter::mv::MvDrawCmd c{};
    c.kind = winter::mv::MvDrawCmdKind::Quad;
    c.surface = surf;
    c.is_solid = is_solid;
    c.color = col;
    c.pos_xy[0] = x;     c.pos_xy[1] = y;
    c.pos_xy[2] = x + w; c.pos_xy[3] = y;
    c.pos_xy[4] = x + w; c.pos_xy[5] = y + h;
    c.pos_xy[6] = x;     c.pos_xy[7] = y + h;
    c.uv_xy[0] = 0.0f; c.uv_xy[1] = 0.0f;
    c.uv_xy[2] = 1.0f; c.uv_xy[3] = 0.0f;
    c.uv_xy[4] = 1.0f; c.uv_xy[5] = 1.0f;
    c.uv_xy[6] = 0.0f; c.uv_xy[7] = 1.0f;
    return c;
}

void test_css_parsers() {
    using winter::mv::MvCanvas2D;
    using winter::rhi::Color4;

    Color4 c{};
    TEST_CHECK(MvCanvas2D::parse_css_color("#f08", c) && c.r == 255 && c.g == 0 && c.b == 136 && c.a == 255);
    TEST_CHECK(MvCanvas2D::parse_css_color("#123456", c) && c.r == 0x12 && c.g == 0x34 && c.b == 0x56 && c.a == 255);
    TEST_CHECK(MvCanvas2D::parse_css_color("#11223380", c) && c.r == 0x11 && c.g == 0x22 && c.b == 0x33 && c.a == 0x80);
    TEST_CHECK(MvCanvas2D::parse_css_color("rgb(10, 20, 30)", c) && c.r == 10 && c.g == 20 && c.b == 30 && c.a == 255);
    TEST_CHECK(MvCanvas2D::parse_css_color("rgba(255, 128, 0, 0.5)", c) && c.r == 255 && c.g == 128 && c.b == 0 && std::abs(int(c.a) - 128) <= 1);
    TEST_CHECK(MvCanvas2D::parse_css_color("transparent", c) && c.a == 0);
    TEST_CHECK(MvCanvas2D::parse_css_color("White", c) && c.r == 255 && c.g == 255 && c.b == 255 && c.a == 255);
    TEST_CHECK(MvCanvas2D::parse_css_color("hsl(120, 100%, 50%)", c) && c.r == 0 && c.g == 255 && c.b == 0 && c.a == 255);
    TEST_CHECK(!MvCanvas2D::parse_css_color("not-a-color", c));
    TEST_CHECK(!MvCanvas2D::parse_css_color("#12", c));

    int px = 0;
    bool bold = false, italic = false;
    std::string fam;
    MvCanvas2D::parse_css_font("Italic Bold 28px GameFont", px, bold, italic, fam);
    TEST_CHECK(px == 28 && bold && italic && fam == "GameFont");
    MvCanvas2D::parse_css_font("15px setofont", px, bold, italic, fam);
    TEST_CHECK(px == 15 && !bold && !italic && fam == "setofont");
    MvCanvas2D::parse_css_font("700 24px/1.4 \"LOLITA\"", px, bold, italic, fam);
    TEST_CHECK(px == 24 && bold && !italic && fam == "LOLITA");
    std::printf("[TEST] MvCanvas2D CSS color/font parsers PASS\n");
}

void test_canvas_ops_and_bitmap_helpers() {
    using namespace winter::mv;
    using winter::rhi::Color4;

    // 1. All 7 CompositeOps
    {
        MvCanvas2D cv(1u, 16, 16);
        const std::uint64_t gen0 = cv.dirty_gen();
        cv.set_fill_color(Color4::rgba(200, 100, 50, 255));
        cv.fill_rect(0, 0, 16, 16);
        TEST_CHECK(cv.dirty_gen() > gen0);
        TEST_CHECK(pixel_near(cv.get_pixel(8, 8), Color4::rgba(200, 100, 50, 255), 0));

        // SourceOver with 0.5 alpha
        cv.set_composite_op("source-over");
        cv.set_global_alpha(0.5f);
        cv.set_fill_color(Color4::rgba(0, 200, 150, 255));
        cv.fill_rect(0, 0, 4, 4);
        TEST_CHECK(pixel_near(cv.get_pixel(2, 2), Color4::rgba(100, 150, 100, 255), 2));

        // Copy (even transparent clears destination)
        cv.set_global_alpha(1.0f);
        cv.set_composite_op("copy");
        cv.set_fill_color(Color4::rgba(0, 0, 0, 0));
        cv.fill_rect(4, 0, 4, 4);
        TEST_CHECK(cv.get_alpha_pixel(5, 1) == 0u);

        // Lighter (additive clamping)
        cv.set_composite_op("lighter");
        cv.set_fill_color(Color4::rgba(100, 200, 100, 255));
        cv.fill_rect(8, 0, 4, 4);
        TEST_CHECK(pixel_near(cv.get_pixel(9, 1), Color4::rgba(255, 255, 150, 255), 2));

        // Difference: |200-50|=150, |100-150|=50, |50-50|=0
        cv.set_composite_op("difference");
        cv.set_fill_color(Color4::rgba(50, 150, 50, 255));
        cv.fill_rect(12, 0, 4, 4);
        TEST_CHECK(pixel_near(cv.get_pixel(13, 1), Color4::rgba(150, 50, 0, 255), 2));

        // Saturation with white (#ffffff -> sat=0 => Rec.601 luma = 0.3*200+0.59*100+0.11*50 = 124.5)
        cv.set_composite_op("saturation");
        cv.set_fill_color(Color4::rgba(255, 255, 255, 255));
        cv.fill_rect(0, 8, 4, 4);
        const Color4 satp = cv.get_pixel(1, 9);
        TEST_CHECK(std::abs(int(satp.r) - int(satp.g)) <= 1 && std::abs(int(satp.g) - int(satp.b)) <= 1);
        TEST_CHECK(std::abs(int(satp.r) - 125) <= 2);

        // SourceAtop preserves destination alpha (0 stays 0, 255 takes tint)
        cv.clear_rect(4, 8, 2, 4);
        cv.set_composite_op("source-atop");
        cv.set_fill_color(Color4::rgba(10, 20, 30, 128));
        cv.fill_rect(4, 8, 4, 4);
        TEST_CHECK(cv.get_alpha_pixel(4, 9) == 0u);
        TEST_CHECK(cv.get_alpha_pixel(6, 9) == 255u);
        TEST_CHECK(pixel_near(cv.get_pixel(6, 9), Color4::rgba(105, 60, 40, 255), 2));

        // DestinationIn multiplies destination alpha by source alpha
        cv.set_composite_op("destination-in");
        cv.set_fill_color(Color4::rgba(0, 0, 0, 128));
        cv.fill_rect(8, 8, 4, 4);
        TEST_CHECK(std::abs(int(cv.get_alpha_pixel(9, 9)) - 128) <= 2);
        TEST_CHECK(cv.get_pixel(9, 9).r == 200u);
    }

    // 2. Gradient, strokeRect, moveTo+lineTo (FTKR_SkillTreeSystem), arc, clip, drawImage & self-copy
    {
        MvCanvas2D cv(2u, 64, 64);
        CanvasGradient grad{};
        grad.x0 = 0.0f; grad.y0 = 0.0f; grad.x1 = 64.0f; grad.y1 = 0.0f;
        grad.add_color_stop(0.0f, Color4::rgba(0, 0, 0, 255));
        grad.add_color_stop(1.0f, Color4::rgba(255, 0, 0, 255));
        cv.set_fill_gradient(grad);
        cv.fill_rect(0, 0, 64, 16);
        TEST_CHECK(cv.get_pixel(0, 8).r < 8u && cv.get_pixel(63, 8).r > 245u);
        TEST_CHECK(std::abs(int(cv.get_pixel(32, 8).r) - 128) <= 4);

        // Clip restricts subsequent fillRect
        cv.save();
        cv.begin_path();
        cv.rect(10, 20, 10, 10);
        cv.clip();
        cv.set_fill_color(Color4::rgba(0, 255, 0, 255));
        cv.fill_rect(0, 16, 64, 24);
        cv.restore();
        TEST_CHECK(cv.get_pixel(15, 25).g == 255u);
        TEST_CHECK(cv.get_alpha_pixel(5, 25) == 0u);
        TEST_CHECK(cv.get_alpha_pixel(25, 25) == 0u);

        // Circle fill (Bitmap.drawCircle)
        cv.set_fill_color(Color4::rgba(0, 0, 255, 255));
        cv.begin_path();
        cv.arc(48.0f, 32.0f, 8.0f, 0.0f, 6.2831853f, false);
        cv.fill();
        TEST_CHECK(cv.get_pixel(48, 32).b == 255u && cv.get_alpha_pixel(48, 32) == 255u);
        TEST_CHECK(cv.get_alpha_pixel(48, 18) == 0u);

        // Skill tree line (moveTo/lineTo + stroke) & strokeRect
        cv.set_stroke_color(Color4::rgba(255, 255, 0, 255));
        cv.set_line_width(3.0f);
        cv.begin_path();
        cv.move_to(4.0f, 50.0f);
        cv.line_to(30.0f, 50.0f);
        cv.stroke();
        TEST_CHECK(cv.get_pixel(16, 50).r == 255u && cv.get_pixel(16, 50).g == 255u);
        TEST_CHECK(cv.get_alpha_pixel(16, 44) == 0u);

        cv.set_stroke_color(Color4::rgba(255, 0, 255, 255));
        cv.set_line_width(2.0f);
        cv.stroke_rect(36.0f, 44.0f, 20.0f, 16.0f);
        TEST_CHECK(cv.get_pixel(46, 44).r == 255u && cv.get_pixel(46, 44).b == 255u);
        TEST_CHECK(cv.get_alpha_pixel(46, 52) == 0u); // interior untouched

        // drawImage scaling + self-copy
        MvCanvas2D dst(3u, 32, 32);
        dst.draw_image(cv, 0, 0, 64, 16, 0, 0, 32, 16, true);
        TEST_CHECK(dst.get_pixel(0, 8).r < 12u && dst.get_pixel(31, 8).r > 240u);
        dst.draw_image(dst, 0, 0, 32, 16, 0, 16, 32, 16, false); // self-blit
        TEST_CHECK(dst.get_pixel(31, 24).r > 240u);
    }

    // 3. getImageData / putImageData / adjustTone / rotateHue / blur / toDataURL round-trip
    {
        MvCanvas2D cv(4u, 16, 16);
        cv.set_fill_color(Color4::rgba(200, 40, 40, 255));
        cv.fill_rect(0, 0, 16, 16);

        std::vector<std::uint8_t> data;
        cv.get_image_data(2, 2, 4, 4, data);
        TEST_CHECK(data.size() == 4u * 4u * 4u && data[0] == 200u && data[3] == 255u);
        data[0] = 10u; data[1] = 20u; data[2] = 30u; data[3] = 255u;
        cv.put_image_data(2, 2, 4, 4, data);
        TEST_CHECK(cv.get_pixel(2, 2).r == 10u && cv.get_pixel(2, 2).g == 20u && cv.get_pixel(2, 2).b == 30u);

        cv.adjust_tone(30, -50, 10);
        TEST_CHECK(cv.get_pixel(0, 0).r == 230u && cv.get_pixel(0, 0).g == 0u && cv.get_pixel(0, 0).b == 50u);

        // rotateHue(120) rotates pure red -> pure green; rotateHue(360) is identity
        MvCanvas2D hue_cv(5u, 4, 4);
        hue_cv.set_fill_color(Color4::rgba(255, 0, 0, 255));
        hue_cv.fill_rect(0, 0, 4, 4);
        hue_cv.rotate_hue(120);
        TEST_CHECK(pixel_near(hue_cv.get_pixel(1, 1), Color4::rgba(0, 255, 0, 255), 2));
        hue_cv.rotate_hue(240);
        TEST_CHECK(pixel_near(hue_cv.get_pixel(1, 1), Color4::rgba(255, 0, 0, 255), 2));

        // blur softens a sharp bright dot into its neighbors
        MvCanvas2D blur_cv(6u, 9, 9);
        blur_cv.set_fill_color(Color4::rgba(0, 0, 0, 255));
        blur_cv.fill_rect(0, 0, 9, 9);
        blur_cv.set_fill_color(Color4::rgba(255, 255, 255, 255));
        blur_cv.fill_rect(4, 4, 1, 1);
        blur_cv.blur();
        TEST_CHECK(blur_cv.get_pixel(4, 4).r < 255u && blur_cv.get_pixel(4, 4).r > 0u);
        TEST_CHECK(blur_cv.get_pixel(5, 4).r > 0u && blur_cv.get_pixel(4, 4).a == 255u);

        // toDataURL PNG + JPEG round-trip via vfs::decode_data_url
        std::string png_url, jpg_url, err;
        TEST_CHECK(cv.to_data_url("image/png", 92, png_url, err));
        TEST_CHECK(png_url.rfind("data:image/png;base64,", 0) == 0);
        winter::vfs::RgbaImage back{};
        TEST_CHECK(winter::vfs::decode_data_url(png_url, back, err));
        TEST_CHECK(back.width == 16 && back.height == 16 && back.rgba == cv.pixels());

        TEST_CHECK(cv.to_data_url("image/jpeg", 90, jpg_url, err));
        TEST_CHECK(jpg_url.rfind("data:image/jpeg;base64,", 0) == 0);
        winter::vfs::RgbaImage jback{};
        TEST_CHECK(winter::vfs::decode_data_url(jpg_url, jback, err));
        TEST_CHECK(jback.width == 16 && jback.height == 16);
    }

    std::printf("[TEST] MvCanvas2D 7 CompositeOps + gradient/clip/circle/stroke/drawImage/tone/hue/blur/DataURL PASS\n");
}

void test_font_registry_and_text_rendering() {
    using namespace winter::mv;
    using winter::rhi::Color4;

    // Synthetic fonts with distinct advance/box widths to prove exact priority routing:
    // - GameFont: 'A' (0x41), '冬' (0x51AC), AND PUA 0xE0A0 with narrow advance 400
    // - SystemCJK: 'A' (0x41), '冬' (0x51AC) with wide advance 800
    // - NintendoExt: PUA 0xE0A0 with extra-wide advance 950
    const auto ttf_game = make_synthetic_ttf({0x0041u, 0x51ACu, 0xE0A0u}, 400u, 320);
    const auto ttf_sys  = make_synthetic_ttf({0x0041u, 0x51ACu}, 800u, 700);
    const auto ttf_ext  = make_synthetic_ttf({0xE0A0u}, 950u, 850);

    // 1. Switch mode (cjk_fallback + NintendoExt present):
    //    - kaku (missing) -> prefers SystemCJK (advance ~25.6px @ 32px) over GameFont (~12.8px)
    //    - U+E0A0 -> ALWAYS routed to NintendoExt (~30.4px) even when requested via GameFont!
    {
        MvFontRegistry reg;
        const winter::platform::FontFaceSpan sys_spans[1] = {{ttf_sys.data(), ttf_sys.size()}};
        const winter::platform::FontFaceSpan ext_span{ttf_ext.data(), ttf_ext.size()};
        TEST_CHECK(reg.init(sys_spans, ext_span));
        TEST_CHECK(reg.register_font_memory("GameFont", ttf_game));
        TEST_CHECK(reg.has_font("gamefont"));
        TEST_CHECK(!reg.has_font("kaku"));
        TEST_CHECK(reg.register_font_alias("LOLITA", "GameFont"));
        TEST_CHECK(reg.has_font("LOLITA"));
        TEST_CHECK(reg.loaded_face_count() == 1u); // Zero RAM duplication via alias!
        reg.register_missing_font_fallback("kaku", /*prefer_system_cjk=*/true);

        MvFontRegistry::RasterGlyph g_game{}, g_alias{}, g_kaku{}, g_pua{};
        TEST_CHECK(reg.rasterize_glyph("GameFont", 0x51ACu, 32, false, false, g_game));
        TEST_CHECK(reg.rasterize_glyph("LOLITA", 0x51ACu, 32, false, false, g_alias));
        TEST_CHECK(reg.rasterize_glyph("kaku", 0x51ACu, 32, false, false, g_kaku));
        TEST_CHECK(reg.rasterize_glyph("GameFont", 0xE0A0u, 32, false, false, g_pua));
        TEST_CHECK(g_game.width > 0 && g_kaku.width > 0 && g_pua.width > 0);
        TEST_CHECK(g_alias.advance == g_game.advance && g_alias.alpha == g_game.alpha);
        // kaku picked SystemCJK (adv ~25.6) instead of GameFont (adv ~12.8)
        TEST_CHECK(g_kaku.advance > g_game.advance * 1.5f);
        // NintendoExt beat GameFont on U+E0A0 (adv ~30.4 vs ~12.8)
        TEST_CHECK(g_pua.advance > g_game.advance * 2.0f);

        // Overwriting an aliased key allocates an independent slot so sibling alias stays intact!
        TEST_CHECK(reg.register_font_memory("LOLITA", ttf_sys));
        TEST_CHECK(reg.loaded_face_count() == 2u);
        MvFontRegistry::RasterGlyph g_game_after{}, g_lolita_after{};
        TEST_CHECK(reg.rasterize_glyph("GameFont", 0x51ACu, 32, false, false, g_game_after));
        TEST_CHECK(reg.rasterize_glyph("LOLITA", 0x51ACu, 32, false, false, g_lolita_after));
        TEST_CHECK(g_game_after.advance == g_game.advance);
        TEST_CHECK(g_lolita_after.advance > g_game_after.advance * 1.5f);

        // 1b. Empty-outline stub glyph regression (like clean_v104 `setofont.ttf` / `azuki.ttf`
        //     where cmap has a non-zero gid whose TrueType outline has 0 contours):
        //     - Printable `过` (0x8FC7) stub in `StubSeto` MUST be rejected and fall back to GameFont.
        //     - Whitespace `' '` (0x0020) and `'　'` (0x3000) empty outlines MUST stay on `StubSeto`.
        {
            const auto ttf_gf_stub = make_synthetic_ttf({0x0020u, 0x3000u, 0x8FC7u}, 420u, 360,
                                                        {0x0020u, 0x3000u});
            const auto ttf_bad_seto = make_synthetic_ttf({0x0020u, 0x3000u, 0x51ACu, 0x8FC7u},
                                                         900u, 760, {0x0020u, 0x3000u, 0x8FC7u});
            MvFontRegistry sreg;
            TEST_CHECK(sreg.init({}, {}));
            TEST_CHECK(sreg.register_font_memory("GameFont", ttf_gf_stub));
            TEST_CHECK(sreg.register_font_memory("StubSeto", ttf_bad_seto));

            // Strict query rejects empty-outline stub for printable `过`, keeps real `冬` and spaces.
            TEST_CHECK(sreg.has_glyph("StubSeto", 0x51ACu, false));
            TEST_CHECK(!sreg.has_glyph("StubSeto", 0x8FC7u, false));
            TEST_CHECK(sreg.has_glyph("StubSeto", 0x8FC7u, true));
            TEST_CHECK(sreg.has_glyph("StubSeto", 0x0020u, false));
            TEST_CHECK(sreg.has_glyph("StubSeto", 0x3000u, false));

            MvFontRegistry::RasterGlyph g_real{}, g_stub_fb{}, g_gf_ref{}, g_sp{}, g_idsp{};
            TEST_CHECK(sreg.rasterize_glyph("StubSeto", 0x51ACu, 32, false, false, g_real));
            TEST_CHECK(sreg.rasterize_glyph("StubSeto", 0x8FC7u, 32, false, false, g_stub_fb));
            TEST_CHECK(sreg.rasterize_glyph("GameFont", 0x8FC7u, 32, false, false, g_gf_ref));
            TEST_CHECK(sreg.rasterize_glyph("StubSeto", 0x0020u, 32, false, false, g_sp));
            TEST_CHECK(sreg.rasterize_glyph("StubSeto", 0x3000u, 32, false, false, g_idsp));
            // `冬` comes from StubSeto (adv ~28.8px); `过` falls back to GameFont (adv ~13.4px, non-empty ink!).
            TEST_CHECK(g_real.advance > g_gf_ref.advance * 1.8f);
            TEST_CHECK(g_stub_fb.width > 0 && g_stub_fb.height > 0 && !g_stub_fb.alpha.empty());
            TEST_CHECK(g_stub_fb.advance == g_gf_ref.advance && g_stub_fb.alpha == g_gf_ref.alpha);
            // Whitespace remains on StubSeto (keeps its wide 900-unit advance ~28.8px, not GameFont ~13.4px).
            TEST_CHECK(g_sp.advance > g_gf_ref.advance * 1.8f);
            TEST_CHECK(g_idsp.advance > g_gf_ref.advance * 1.8f);
        }
    }

    // 2. Host mode without system fonts (cjk_fallback empty) + register_standard_vfs_fonts()
    //    on synthetic mini-VFS (both WITH and WITHOUT `fonts/emoir-kaku.ttf`).
    {
        namespace fs = std::filesystem;
        std::random_device rd;
        const fs::path tmp = fs::temp_directory_path() /
                             ("winter_vfs_font_test_" + std::to_string(rd()) + "_" + std::to_string(rd()));
        fs::create_directories(tmp / "data");
        fs::create_directories(tmp / "fonts");
        const std::string sys_json =
            R"({"hasEncryptedImages":false,"hasEncryptedAudio":false,"encryptionKey":""})";
        TEST_CHECK(winter::write_text_atomic((tmp / "data" / "System.json").string(), sys_json));
        const auto ttf_cour = make_synthetic_ttf({0x0030u, 0x0041u}, 600u, 500);
        TEST_CHECK(winter::write_bytes_atomic((tmp / "fonts" / "LOLITA.ttf").string(),
                                              ttf_game.data(), ttf_game.size()));
        TEST_CHECK(winter::write_bytes_atomic((tmp / "fonts" / "setofont.ttf").string(),
                                              ttf_sys.data(), ttf_sys.size()));
        TEST_CHECK(winter::write_bytes_atomic((tmp / "fonts" / "cour.ttf").string(),
                                              ttf_cour.data(), ttf_cour.size()));
        TEST_CHECK(winter::write_bytes_atomic((tmp / "fonts" / "azuki.ttf").string(),
                                              ttf_game.data(), ttf_game.size()));

        // 2a. Without emoir-kaku.ttf -> 4 loaded faces, kaku uses missing-font fallback cleanly.
        {
            winter::vfs::RpgmvVfs vfs;
            std::string err;
            TEST_CHECK(vfs.mount(tmp.string(), err));
            MvFontRegistry reg;
            TEST_CHECK(reg.init({}, {}));
            TEST_CHECK(reg.register_standard_vfs_fonts(vfs) == 4u);
            TEST_CHECK(reg.loaded_face_count() == 4u);
            TEST_CHECK(reg.has_font("GameFont") && reg.has_font("LOLITA"));
            TEST_CHECK(reg.has_font("setofont") && reg.has_font("cour") && reg.has_font("azuki"));
            TEST_CHECK(!reg.has_font("kaku"));
            TEST_CHECK(reg.has_glyph("cour", 0x0030u, false));
            TEST_CHECK(!reg.has_glyph("cour", 0x51ACu, false));
            TEST_CHECK(reg.has_glyph("cour", 0x51ACu, true)); // falls back to GameFont
            MvFontRegistry::RasterGlyph g_kaku{};
            TEST_CHECK(reg.rasterize_glyph("kaku", 0x51ACu, 32, false, false, g_kaku));
            TEST_CHECK(g_kaku.width > 0 && g_kaku.height > 0 && !g_kaku.alpha.empty());
        }

        // 2b. With emoir-kaku.ttf -> 5 loaded faces, kaku + emoir-kaku share 1 slot.
        TEST_CHECK(winter::write_bytes_atomic((tmp / "fonts" / "emoir-kaku.ttf").string(),
                                              ttf_sys.data(), ttf_sys.size()));
        {
            winter::vfs::RpgmvVfs vfs;
            std::string err;
            TEST_CHECK(vfs.mount(tmp.string(), err));
            MvFontRegistry reg;
            TEST_CHECK(reg.init({}, {}));
            TEST_CHECK(reg.register_standard_vfs_fonts(vfs) == 5u);
            TEST_CHECK(reg.loaded_face_count() == 5u);
            TEST_CHECK(reg.has_font("kaku") && reg.has_font("emoir-kaku"));
        }

        std::error_code ec;
        fs::remove_all(tmp, ec);
    }

    // 3. Real Winter Memories font chain (read-only clean_v104 sample when present):
    //    LOLITA.ttf (GameFont/LOLITA) + setofont.ttf + cour.ttf + azuki.ttf + emoir-kaku.ttf,
    //    verifying 0 missing glyphs across all unique CJK chars in clean_v104 core data JSONs
    //    plus strokeText / fillText / maxWidth / bold / italic / align / baseline.
    const std::string clean_root = std::string(WINTER_SOURCE_DIR) + "/样本/clean_v104";
    std::vector<std::uint8_t> lolita_bytes;
    const bool have_lolita = read_file_bytes(clean_root + "/fonts/LOLITA.ttf", lolita_bytes);
    {
        MvFontRegistry reg;
        const winter::platform::FontFaceSpan ext_span{ttf_ext.data(), ttf_ext.size()};
        TEST_CHECK(reg.init({}, ext_span));
        if (have_lolita) {
            TEST_CHECK(reg.register_font_memory("GameFont", lolita_bytes));
            TEST_CHECK(reg.register_font_alias("LOLITA", "GameFont"));
            TEST_CHECK(reg.register_font_file("setofont", clean_root + "/fonts/setofont.ttf"));
            TEST_CHECK(reg.register_font_file("cour", clean_root + "/fonts/cour.ttf"));
            TEST_CHECK(reg.register_font_file("azuki", clean_root + "/fonts/azuki.ttf"));
            TEST_CHECK(reg.register_font_file("kaku", clean_root + "/fonts/emoir-kaku.ttf"));
            TEST_CHECK(reg.register_font_alias("emoir-kaku", "kaku"));
            TEST_CHECK(reg.loaded_face_count() == 5u);
        } else {
            TEST_CHECK(reg.register_font_memory("GameFont", ttf_game));
            reg.register_missing_font_fallback("kaku", true);
        }

        MvCanvas2D cv(10u, 320, 96, &reg);
        cv.set_font_css("28px GameFont");
        const float w1 = cv.measure_text_width("A");
        const float w2 = cv.measure_text_width("AA");
        TEST_CHECK(w1 > 0.0f && w2 > w1);

        if (have_lolita) {
            // Verify 0 missing AND 0 empty-outline stubs in LOLITA.ttf (`GameFont`) strictly,
            // and 0 missing across `setofont` / `azuki` via automatic GameFont fallback when
            // `setofont.ttf` / `azuki.ttf` contain empty-outline stub glyphs (e.g. `过` U+8FC7,
            // `记` U+8BB0, `话` U+8BDD, `见` U+89C1, `认` U+8BA4, `觉` U+89C9, `❤` U+2764).
            winter::FlatSet<std::uint32_t> cjk_cps;
            for (const char* jf : {"Actors.json", "Armors.json", "Items.json", "MapInfos.json",
                                   "Skills.json", "States.json", "System.json", "Weapons.json"}) {
                std::string txt;
                TEST_CHECK(read_file_text(clean_root + "/data/" + jf, txt));
                collect_cjk_codepoints(txt, cjk_cps);
            }
            TEST_CHECK(cjk_cps.size() >= 1500u);
            std::size_t miss_lolita = 0u;
            std::size_t miss_seto_fb = 0u;
            std::size_t seto_empty_stubs = 0u;
            for (std::uint32_t cp : cjk_cps) {
                if (!reg.has_glyph("GameFont", cp, false)) ++miss_lolita;
                if (!reg.has_glyph("setofont", cp, false)) ++seto_empty_stubs;
                if (!reg.has_glyph("setofont", cp, true)) ++miss_seto_fb;
            }
            TEST_CHECK(miss_lolita == 0u);
            TEST_CHECK(miss_seto_fb == 0u);
            TEST_CHECK(seto_empty_stubs > 100u); // Confirms setofont empty stubs are detected & rejected
            TEST_CHECK(reg.has_glyph("GameFont", 0x2764u, false));
            TEST_CHECK(reg.has_glyph("setofont", 0x2764u, false));

            // Specific diary/dialogue empty-outline stubs in setofont.ttf (`过`/`记`/`话`/`见`/`认`/`觉`)
            // and azuki.ttf (`你` U+4F60 / `❤` U+2764) MUST reject the blank stub and rasterize
            // non-empty ink identical to LOLITA.ttf (`GameFont`)!
            for (std::uint32_t stub_cp : {0x8FC7u, 0x8BB0u, 0x8BDDu, 0x89C1u, 0x8BA4u, 0x89C9u}) {
                TEST_CHECK(!reg.has_glyph("setofont", stub_cp, false));
                TEST_CHECK(reg.has_glyph("setofont", stub_cp, true));
                MvFontRegistry::RasterGlyph g_seto_fb{}, g_lolita_ref{};
                TEST_CHECK(reg.rasterize_glyph("setofont", stub_cp, 28, false, false, g_seto_fb));
                TEST_CHECK(reg.rasterize_glyph("GameFont", stub_cp, 28, false, false, g_lolita_ref));
                TEST_CHECK(g_seto_fb.width > 0 && g_seto_fb.height > 0 && !g_seto_fb.alpha.empty());
                TEST_CHECK(g_seto_fb.alpha == g_lolita_ref.alpha && g_seto_fb.advance == g_lolita_ref.advance);
            }
            for (std::uint32_t az_stub : {0x4F60u, 0x2764u}) {
                TEST_CHECK(!reg.has_glyph("azuki", az_stub, false));
                TEST_CHECK(reg.has_glyph("azuki", az_stub, true));
                MvFontRegistry::RasterGlyph g_az_fb{}, g_lolita_ref{};
                TEST_CHECK(reg.rasterize_glyph("azuki", az_stub, 28, false, false, g_az_fb));
                TEST_CHECK(reg.rasterize_glyph("GameFont", az_stub, 28, false, false, g_lolita_ref));
                TEST_CHECK(g_az_fb.width > 0 && g_az_fb.height > 0 && g_az_fb.alpha == g_lolita_ref.alpha);
            }

            // Verify GameFont & LOLITA alias rasterize identically, and setofont/cour/azuki/kaku
            // all rasterize non-empty glyphs cleanly (with transparent GameFont fallback for CJK).
            MvFontRegistry::RasterGlyph g_gf{}, g_lo{}, g_st{}, g_heart{}, g_cour_d{}, g_kaku_sc{};
            TEST_CHECK(reg.rasterize_glyph("GameFont", 0x51ACu, 28, false, false, g_gf)); // 冬
            TEST_CHECK(reg.rasterize_glyph("LOLITA", 0x51ACu, 28, false, false, g_lo));
            TEST_CHECK(reg.rasterize_glyph("setofont", 0x51ACu, 28, false, false, g_st));
            TEST_CHECK(reg.rasterize_glyph("GameFont", 0x2764u, 28, false, false, g_heart));
            TEST_CHECK(reg.rasterize_glyph("cour", static_cast<std::uint32_t>('7'), 24, false, false, g_cour_d));
            TEST_CHECK(reg.rasterize_glyph("kaku", 0x4E13u, 24, false, false, g_kaku_sc)); // 专 (fallback to GameFont)
            TEST_CHECK(g_gf.width > 0 && g_lo.alpha == g_gf.alpha && g_lo.advance == g_gf.advance);
            TEST_CHECK(g_st.width > 0 && g_heart.width > 0 && g_cour_d.width > 0 && g_kaku_sc.width > 0);
            TEST_CHECK(reg.has_glyph("azuki", 0x4E13u, true));
            TEST_CHECK(reg.has_glyph("cour", 0x51ACu, true));
            std::printf("[TEST] clean_v104 fonts verified: %zu unique CJK chars -> 0 missing/empty in LOLITA.ttf (%zu setofont empty stubs redirected to GameFont)\n",
                        cjk_cps.size(), seto_empty_stubs);
        }

        // "冬日狂想曲❤" when real fonts present, else "AAA"
        const std::string sample =
            have_lolita ? "\xE5\x86\xAC\xE6\x97\xA5\xE7\x8B\x82\xE6\x83\xB3\xE6\x9B\xB2\xE2\x9D\xA4"
                        : "AAA";
        // Stroke + Fill
        cv.set_line_width(4.0f);
        cv.set_stroke_color(Color4::rgba(0, 0, 0, 200));
        cv.stroke_text(sample, 16.0f, 48.0f);
        int stroke_ink = 0;
        for (int y = 0; y < 96; ++y) {
            for (int x = 0; x < 320; ++x) {
                if (cv.get_alpha_pixel(x, y) > 0u) ++stroke_ink;
            }
        }
        TEST_CHECK(stroke_ink > 40);

        cv.set_fill_color(Color4::rgba(255, 255, 255, 255));
        cv.fill_text(sample, 16.0f, 48.0f);
        int white_ink = 0;
        for (int y = 0; y < 96; ++y) {
            for (int x = 0; x < 320; ++x) {
                const Color4 p = cv.get_pixel(x, y);
                if (p.r > 200u && p.g > 200u && p.b > 200u) ++white_ink;
            }
        }
        TEST_CHECK(white_ink > 20 && stroke_ink > white_ink); // outline extends beyond body

        // maxWidth horizontal squeeze keeps ink inside narrow box
        MvCanvas2D sq(11u, 120, 64, &reg);
        sq.set_font_css("28px GameFont");
        sq.set_fill_color(Color4::rgba(255, 255, 255, 255));
        sq.fill_text("AAAAAAAA", 4.0f, 40.0f, /*max_width=*/40.0f);
        int right_overflow = 0;
        for (int y = 0; y < 64; ++y) {
            for (int x = 52; x < 120; ++x) {
                if (sq.get_alpha_pixel(x, y) > 0u) ++right_overflow;
            }
        }
        TEST_CHECK(right_overflow == 0);

        // Bold + Italic + Center/Right align + Top/Middle/Bottom baselines all render cleanly.
        MvCanvas2D styled(12u, 160, 80, &reg);
        styled.set_font_css("Italic Bold 20px GameFont");
        styled.set_fill_color(Color4::rgba(255, 255, 255, 255));
        styled.set_text_align("center");
        styled.set_text_baseline("top");
        styled.fill_text("AA", 80.0f, 4.0f);
        styled.set_text_align("right");
        styled.set_text_baseline("bottom");
        styled.fill_text("AA", 156.0f, 76.0f);
        int top_ink = 0, bottom_ink = 0;
        for (int y = 0; y < 35; ++y)
            for (int x = 50; x < 110; ++x)
                if (styled.get_alpha_pixel(x, y) > 0u) ++top_ink;
        for (int y = 45; y < 80; ++y)
            for (int x = 100; x < 160; ++x)
                if (styled.get_alpha_pixel(x, y) > 0u) ++bottom_ink;
        TEST_CHECK(top_ink > 10 && bottom_ink > 10);
    }

    std::printf("[TEST] MvFontRegistry (NintendoExt PUA + VFS font chain + %s + stroke/fill/maxWidth) PASS\n",
                have_lolita ? "LOLITA+setofont+cour+azuki+kaku" : "synthetic TTF");
}

void test_software_renderer() {
    using namespace winter::mv;
    using winter::rhi::Color4;

    // 1. All 4 MvBlendMode modes (Normal, Add, Multiply, Screen) + Quad tone/gray/blendColor
    {
        MvRenderFrame frame{};
        frame.width = 40;
        frame.height = 10;
        frame.clear_color = Color4::rgba(100, 100, 100, 255);

        // Normal (x=0..10): 50% red over (100,100,100) -> (178, 50, 50)
        auto q_norm = make_rect_quad(0, 0, 10, 10, 0u, true, Color4::rgba(255, 0, 0, 128));
        q_norm.blend = MvBlendMode::Normal;
        frame.commands.push_back(q_norm);

        // Add (x=10..20): (100, 50, 200) over (100,100,100) -> (200, 150, 255)
        auto q_add = make_rect_quad(10, 0, 10, 10, 0u, true, Color4::rgba(100, 50, 200, 255));
        q_add.blend = MvBlendMode::Add;
        frame.commands.push_back(q_add);

        // Multiply (x=20..30): (128, 255, 0) * (100,100,100) -> (50, 100, 0)
        auto q_mul = make_rect_quad(20, 0, 10, 10, 0u, true, Color4::rgba(128, 255, 0, 255));
        q_mul.blend = MvBlendMode::Multiply;
        frame.commands.push_back(q_mul);

        // Screen (x=30..40): s=0.5, d=100/255=0.392 -> 0.5 + 0.392*0.5 = 0.696 (~178)
        auto q_scr = make_rect_quad(30, 0, 10, 10, 0u, true, Color4::rgba(128, 128, 128, 255));
        q_scr.blend = MvBlendMode::Screen;
        frame.commands.push_back(q_scr);

        winter::vfs::RgbaImage out{};
        std::string err;
        TEST_CHECK(MvSoftwareRenderer::render(frame, out, err));
        auto at = [&](int x, int y) {
            const std::uint8_t* p = out.rgba.data() + (y * out.width + x) * 4;
            return Color4::rgba(p[0], p[1], p[2], p[3]);
        };
        TEST_CHECK(pixel_near(at(5, 5), Color4::rgba(178, 50, 50, 255), 2));
        TEST_CHECK(pixel_near(at(15, 5), Color4::rgba(200, 150, 255, 255), 2));
        TEST_CHECK(pixel_near(at(25, 5), Color4::rgba(50, 100, 0, 255), 2));
        TEST_CHECK(pixel_near(at(35, 5), Color4::rgba(178, 178, 178, 255), 2));
    }

    // 2. PushLayer + ClearRect + PopLayer (WindowLayer overlapping window mask: ZERO double darkening!)
    {
        MvRenderFrame frame{};
        frame.width = 32;
        frame.height = 32;
        frame.clear_color = Color4::rgba(200, 200, 200, 255);

        MvDrawCmd push{};
        push.kind = MvDrawCmdKind::PushLayer;
        frame.commands.push_back(push);

        // Bottom window (0..24, 0..24) with 50% black back
        frame.commands.push_back(make_rect_quad(0, 0, 24, 24, 0u, true, Color4::rgba(0, 0, 0, 128)));

        // Top window (8..32, 8..32): ClearRect punches out bottom window first!
        MvDrawCmd clr{};
        clr.kind = MvDrawCmdKind::ClearRect;
        clr.clip_rect = winter::rhi::RectF{8, 8, 24, 24};
        frame.commands.push_back(clr);
        frame.commands.push_back(make_rect_quad(8, 8, 24, 24, 0u, true, Color4::rgba(0, 0, 0, 128)));

        MvDrawCmd pop{};
        pop.kind = MvDrawCmdKind::PopLayer;
        frame.commands.push_back(pop);

        winter::vfs::RgbaImage out{};
        std::string err;
        TEST_CHECK(MvSoftwareRenderer::render(frame, out, err));
        auto at = [&](int x, int y) {
            const std::uint8_t* p = out.rgba.data() + (y * out.width + x) * 4;
            return Color4::rgba(p[0], p[1], p[2], p[3]);
        };
        // Overlap region (16, 16) must have the EXACT same brightness as non-overlap (4, 4) (~100)!
        TEST_CHECK(pixel_near(at(4, 4), Color4::rgba(100, 100, 100, 255), 2));
        TEST_CHECK(pixel_near(at(16, 16), at(4, 4), 1));
    }

    // 3. ToneFilter ColorMatrix45 (via PopLayer), uv_repeat, clip_rect, Nearest vs Linear
    {
        MvCanvas2D tex(99u, 2, 2);
        tex.set_fill_color(Color4::rgba(255, 0, 0, 255));
        tex.fill_rect(0, 0, 1, 2);
        tex.set_fill_color(Color4::rgba(0, 0, 255, 255));
        tex.fill_rect(1, 0, 1, 2);

        MvRenderFrame frame{};
        frame.width = 48;
        frame.height = 16;
        frame.clear_color = Color4::rgba(0, 0, 0, 255);
        frame.surfaces.insert_or_assign(99u, tex.view());

        // Left [0..16): Nearest scaling (sharp red/blue split, zero purple)
        auto q_near = make_rect_quad(0, 0, 16, 16, 99u, false);
        q_near.sampler = MvSamplerMode::Nearest;
        frame.commands.push_back(q_near);

        // Middle [16..32): Linear scaling (boundary pixels at x=23/24 blend red+blue -> purple!)
        auto q_lin = make_rect_quad(16, 0, 16, 16, 99u, false);
        q_lin.sampler = MvSamplerMode::Linear;
        frame.commands.push_back(q_lin);

        // Right [32..48): uv_repeat 2x horizontally + clip_rect restricting to y in [4..12)
        auto q_rep = make_rect_quad(32, 0, 16, 16, 99u, false);
        q_rep.sampler = MvSamplerMode::Nearest;
        q_rep.uv_repeat = true;
        q_rep.uv_xy[2] = 2.0f;
        q_rep.uv_xy[4] = 2.0f;
        q_rep.clip_enabled = true;
        q_rep.clip_rect = winter::rhi::RectF{32, 4, 16, 8};
        frame.commands.push_back(q_rep);

        winter::vfs::RgbaImage out{};
        std::string err;
        TEST_CHECK(MvSoftwareRenderer::render(frame, out, err));
        auto at = [&](int x, int y) {
            const std::uint8_t* p = out.rgba.data() + (y * out.width + x) * 4;
            return Color4::rgba(p[0], p[1], p[2], p[3]);
        };
        // Nearest: pure red at x=7, pure blue at x=8
        TEST_CHECK(at(7, 8).r == 255u && at(7, 8).b == 0u);
        TEST_CHECK(at(8, 8).r == 0u && at(8, 8).b == 255u);
        // Linear: transition pixel x=23 has both R > 0 and B > 0
        TEST_CHECK(at(23, 8).r > 20u && at(23, 8).b > 20u);
        // Repeat 2x inside [32..48): [32..36)=red, [36..40)=blue, [40..44)=red, [44..48)=blue
        TEST_CHECK(at(33, 8).r == 255u && at(37, 8).b == 255u && at(41, 8).r == 255u && at(45, 8).b == 255u);
        // Clipped outside y=[4..12): stays clear black
        TEST_CHECK(at(33, 1).r == 0u && at(33, 14).r == 0u);

        // ToneFilter ColorMatrix45 (via PopLayer, matching MvSceneExtractor) + rotated quad + Quad tone/blendColor + PNG export
        MvRenderFrame tone_frame{};
        tone_frame.width = 24;
        tone_frame.height = 8;
        tone_frame.clear_color = Color4::rgba(0, 0, 0, 255);

        // [0..8): PushLayer + red quad + PopLayer(ToneFilter hue 120 -> green)
        MvDrawCmd push_t{};
        push_t.kind = MvDrawCmdKind::PushLayer;
        tone_frame.commands.push_back(push_t);
        tone_frame.commands.push_back(make_rect_quad(0, 0, 8, 8, 0u, true, Color4::rgba(255, 0, 0, 255)));
        MvDrawCmd pop_t{};
        pop_t.kind = MvDrawCmdKind::PopLayer;
        pop_t.shader = MvShaderKind::Tone;
        pop_t.color_matrix = MvColorMatrix::hue(120.0f);
        tone_frame.commands.push_back(pop_t);

        // [8..16): Quad MvToneParams (gray=1 + tone_r=+0.2 + blendColor blue@0.5)
        auto q_tone = make_rect_quad(8, 0, 8, 8, 0u, true, Color4::rgba(255, 255, 255, 255));
        q_tone.tone.tone[0] = -0.5f;
        q_tone.tone.tone[1] = -0.5f;
        q_tone.tone.tone[2] = -0.5f;
        q_tone.tone.blend_color[2] = 1.0f;
        q_tone.tone.blend_color[3] = 0.5f; // mix(0.5, (0,0,1), 0.5) = (0.25, 0.25, 0.75)
        tone_frame.commands.push_back(q_tone);

        // [16..24): 90-degree rotated solid quad (exercises general triangle rasterizer)
        MvDrawCmd q_rot{};
        q_rot.kind = MvDrawCmdKind::Quad;
        q_rot.is_solid = true;
        q_rot.color = Color4::rgba(0, 200, 255, 255);
        q_rot.pos_xy[0] = 24.0f; q_rot.pos_xy[1] = 0.0f;
        q_rot.pos_xy[2] = 24.0f; q_rot.pos_xy[3] = 8.0f;
        q_rot.pos_xy[4] = 16.0f; q_rot.pos_xy[5] = 8.0f;
        q_rot.pos_xy[6] = 16.0f; q_rot.pos_xy[7] = 0.0f;
        tone_frame.commands.push_back(q_rot);

        std::vector<std::uint8_t> png_bytes;
        TEST_CHECK(MvSoftwareRenderer::render_to_png_bytes(tone_frame, png_bytes, err));
        winter::vfs::RgbaImage decoded{};
        TEST_CHECK(winter::vfs::decode_image_rgba(png_bytes, decoded, err));
        TEST_CHECK(decoded.width == 24 && decoded.height == 8);
        auto dat = [&](int x, int y) {
            const std::uint8_t* p = decoded.rgba.data() + (y * decoded.width + x) * 4;
            return Color4::rgba(p[0], p[1], p[2], p[3]);
        };
        TEST_CHECK(pixel_near(dat(4, 4), Color4::rgba(0, 255, 0, 255), 2));
        TEST_CHECK(pixel_near(dat(12, 4), Color4::rgba(64, 64, 191, 255), 3));
        TEST_CHECK(pixel_near(dat(20, 4), Color4::rgba(0, 200, 255, 255), 1));
    }

    std::printf("[TEST] MvSoftwareRenderer 4 blends + PushLayer/ClearRect/PopLayer + ToneMatrix + uv_repeat + clip + Nearest/Linear PASS\n");
}

void test_software_renderer_add_blend_parity() {
    using namespace winter::mv;
    using winter::rhi::Color4;
    using winter::rhi::Deko3dBackend;
    using BF = Deko3dBackend::BlendFactorTag;

    // 0. Compile-time & runtime contract parity with Deko3dBackend::mv_blend_factors(Add) = (One, One, One, One).
    static_assert(Deko3dBackend::kMvAddUsesOneOne);
    static_assert(Deko3dBackend::mv_blend_factors(winter::rhi::MvBlend::Add) ==
                  Deko3dBackend::MvBlendFactors{BF::One, BF::One, BF::One, BF::One});

    // Helper: inside a transparent PushLayer, prime destination to straight rgba(100, 50, 20, 128)
    // (premultiplied dst ~= (0.1969, 0.0984, 0.0394, 0.5020)), apply Add command(s), then PopLayer
    // onto opaque black (0, 0, 0, 255). Because PopLayer composites premul over black:
    //   out_rgb = round(layer_premul_rgb * 255)
    //   - Unchanged semi-transparent dst (a==0 src pixel):
    //       Porter-Duff (One, One) -> premul (50, 25, 10, 128) => over black: (50, 25, 10, 255)
    //       Old broken (One, DstAlpha) -> premul (25, 13, 5, 64) => over black: (25, 13, 5, 255)
    //   - Semi-transparent Add src rgba(80, 40, 200, 128) -> src_premul (40, 20, 100, 128):
    //       Porter-Duff (One, One) -> premul (90, 45, 110, 255) => over black: (90, 45, 110, 255)
    //       Old broken (One, DstAlpha) -> premul (65, 32, 105, 192) => over black: (65, 32, 105, 255)
    // And if composited over opaque white (255, 255, 255, 255), alpha differences show cleanly too:
    //   out = layer_premul + white * (1 - layer_a):
    //   - Unchanged dst (a=0.502): (50+127, 25+127, 10+127) = (177, 152, 137)
    //   - Added semi-trans (a=1.0): (90, 45, 110) (vs old broken a=0.75: (129, 96, 169)!)
    MvCanvas2D add_tex(701u, 2, 1);
    {
        const std::vector<std::uint8_t> px = {
            0u, 0u, 0u, 0u,       // texel 0: fully transparent (must be strict no-op under One, One!)
            80u, 40u, 200u, 128u, // texel 1: semi-transparent additive glow
        };
        add_tex.put_image_data(0, 0, 2, 1, px);
    }

    MvRenderFrame frame{};
    frame.width = 80;
    frame.height = 16;
    frame.clear_color = Color4::rgba(255, 255, 255, 255); // White base exposes layer alpha directly!
    frame.surfaces.insert_or_assign(701u, add_tex.view());

    MvDrawCmd push{};
    push.kind = MvDrawCmdKind::PushLayer;
    frame.commands.push_back(push);

    // Base semi-transparent layer fill across [0..80) x [0..16)
    auto base = make_rect_quad(0, 0, 80, 16, 0u, true, Color4::rgba(100, 50, 20, 128));
    base.blend = MvBlendMode::Normal;
    frame.commands.push_back(base);

    // 1. [0..16): Solid Add quad (exercises blend_premul directly)
    auto q_solid = make_rect_quad(0, 0, 16, 16, 0u, true, Color4::rgba(80, 40, 200, 128));
    q_solid.blend = MvBlendMode::Add;
    frame.commands.push_back(q_solid);

    // 2. [16..32): Scaled Nearest textured Add quad (exercises Fast Path 3 Nearest)
    //    Left half [16..24) samples texel 0 (a==0), right half [24..32) samples texel 1 (a==128).
    auto q_near = make_rect_quad(16, 0, 16, 16, 701u, false);
    q_near.blend = MvBlendMode::Add;
    q_near.sampler = MvSamplerMode::Nearest;
    frame.commands.push_back(q_near);

    // 3. [32..48): Scaled Linear textured Add quad (exercises Fast Path 3 Bilinear)
    //    Far-left [32..36) samples pure texel 0 (a==0), far-right [44..48) samples pure texel 1.
    auto q_lin = make_rect_quad(32, 0, 16, 16, 701u, false);
    q_lin.blend = MvBlendMode::Add;
    q_lin.sampler = MvSamplerMode::Linear;
    frame.commands.push_back(q_lin);

    // 4. [48..64): Toned axis-aligned textured Add quad (exercises General axis-aligned path)
    auto q_toned = make_rect_quad(48, 0, 16, 16, 701u, false);
    q_toned.blend = MvBlendMode::Add;
    q_toned.sampler = MvSamplerMode::Nearest;
    q_toned.tone.tone[0] = 0.0001f; // Non-identity tone forces General axis-aligned path
    frame.commands.push_back(q_toned);

    // 5. [64..80): 180-degree rotated textured Add quad (exercises rasterize_triangle + blend_premul)
    //    Flipped horizontally: left [64..72) samples texel 1 (a==128), right [72..80) samples texel 0 (a==0).
    MvDrawCmd q_rot{};
    q_rot.kind = MvDrawCmdKind::Quad;
    q_rot.surface = 701u;
    q_rot.is_solid = false;
    q_rot.blend = MvBlendMode::Add;
    q_rot.sampler = MvSamplerMode::Nearest;
    q_rot.color = Color4::rgba(255, 255, 255, 255);
    q_rot.pos_xy[0] = 80.0f; q_rot.pos_xy[1] = 16.0f;
    q_rot.pos_xy[2] = 64.0f; q_rot.pos_xy[3] = 16.0f;
    q_rot.pos_xy[4] = 64.0f; q_rot.pos_xy[5] = 0.0f;
    q_rot.pos_xy[6] = 80.0f; q_rot.pos_xy[7] = 0.0f;
    q_rot.uv_xy[0] = 0.0f; q_rot.uv_xy[1] = 0.0f;
    q_rot.uv_xy[2] = 1.0f; q_rot.uv_xy[3] = 0.0f;
    q_rot.uv_xy[4] = 1.0f; q_rot.uv_xy[5] = 1.0f;
    q_rot.uv_xy[6] = 0.0f; q_rot.uv_xy[7] = 1.0f;
    frame.commands.push_back(q_rot);

    MvDrawCmd pop{};
    pop.kind = MvDrawCmdKind::PopLayer;
    frame.commands.push_back(pop);

    winter::vfs::RgbaImage out{};
    std::string err;
    TEST_CHECK(MvSoftwareRenderer::render(frame, out, err));
    auto at = [&](int x, int y) {
        const std::uint8_t* p = out.rgba.data() + (y * out.width + x) * 4;
        return Color4::rgba(p[0], p[1], p[2], p[3]);
    };

    const Color4 kExpectedAdded = Color4::rgba(90, 45, 110, 255);
    const Color4 kExpectedUnchanged = Color4::rgba(177, 152, 137, 255);

    // 1. Solid Add
    TEST_CHECK(pixel_near(at(8, 8), kExpectedAdded, 2));
    // 2. Nearest Add: a==0 leaves semi-transparent dst untouched; a==128 adds under (One, One)
    TEST_CHECK(pixel_near(at(18, 8), kExpectedUnchanged, 2));
    TEST_CHECK(pixel_near(at(28, 8), kExpectedAdded, 2));
    // 3. Linear Add: a==0 leaves semi-transparent dst untouched; a==128 adds under (One, One)
    TEST_CHECK(pixel_near(at(33, 8), kExpectedUnchanged, 2));
    TEST_CHECK(pixel_near(at(46, 8), kExpectedAdded, 2));
    // 4. General toned Add: a==0 untouched; a==128 adds under (One, One)
    TEST_CHECK(pixel_near(at(50, 8), kExpectedUnchanged, 2));
    TEST_CHECK(pixel_near(at(60, 8), kExpectedAdded, 2));
    // 5. Rotated triangle Add: [66,8] is texel 1 (added); [76,8] is texel 0 (untouched)
    TEST_CHECK(pixel_near(at(66, 8), kExpectedAdded, 2));
    TEST_CHECK(pixel_near(at(76, 8), kExpectedUnchanged, 2));

    // 6. PopLayer with MvBlendMode::Add onto a semi-transparent parent layer
    {
        MvRenderFrame lf{};
        lf.width = 16;
        lf.height = 16;
        lf.clear_color = Color4::rgba(255, 255, 255, 255);

        MvDrawCmd p1{}; p1.kind = MvDrawCmdKind::PushLayer;
        lf.commands.push_back(p1);
        lf.commands.push_back(make_rect_quad(0, 0, 16, 16, 0u, true, Color4::rgba(100, 50, 20, 128)));

        MvDrawCmd p2{}; p2.kind = MvDrawCmdKind::PushLayer;
        lf.commands.push_back(p2);
        // Left half empty (a==0), right half semi-transparent glow (80, 40, 200, 128)
        lf.commands.push_back(make_rect_quad(8, 0, 8, 16, 0u, true, Color4::rgba(80, 40, 200, 128)));

        MvDrawCmd pop_add{};
        pop_add.kind = MvDrawCmdKind::PopLayer;
        pop_add.blend = MvBlendMode::Add;
        lf.commands.push_back(pop_add);

        MvDrawCmd pop_root{};
        pop_root.kind = MvDrawCmdKind::PopLayer;
        lf.commands.push_back(pop_root);

        winter::vfs::RgbaImage lout{};
        TEST_CHECK(MvSoftwareRenderer::render(lf, lout, err));
        auto lat = [&](int x, int y) {
            const std::uint8_t* p = lout.rgba.data() + (y * lout.width + x) * 4;
            return Color4::rgba(p[0], p[1], p[2], p[3]);
        };
        TEST_CHECK(pixel_near(lat(4, 8), kExpectedUnchanged, 2));
        TEST_CHECK(pixel_near(lat(12, 8), kExpectedAdded, 2));
    }

    std::printf("[TEST] MvSoftwareRenderer MvBlendMode::Add Porter-Duff (One, One) parity across all 6 paths PASS\n");
}

void test_dirty_rect_ring_and_equivalence() {
    using namespace winter::mv;
    using winter::rhi::Color4;

    MvCanvas2D cv(42u, 64, 64);
    const std::uint64_t g0 = cv.dirty_gen();
    MvDirtyRect r{};

    // 1. Fresh canvas: prev_gen == 0 -> full upload; prev_gen == g0 -> empty (unchanged).
    TEST_CHECK(!cv.view().dirty_rect_since(0u, r));
    TEST_CHECK(r.x == 0 && r.y == 0 && r.w == 64 && r.h == 64);
    TEST_CHECK(cv.view().dirty_rect_since(g0, r) && r.empty());

    // Maintain a GPU-side shadow buffer updated ONLY via dirty_rect_since partial subrect copies.
    std::vector<std::uint8_t> gpu_shadow = cv.pixels();
    std::uint64_t gpu_gen = g0;
    auto sync_shadow = [&]() {
        const MvSurfaceView v = cv.view();
        MvDirtyRect dr{};
        if (v.dirty_rect_since(gpu_gen, dr)) {
            if (!dr.empty()) {
                for (int y = dr.y; y < dr.y + dr.h; ++y) {
                    const std::size_t off = (static_cast<std::size_t>(y) * 64u +
                                             static_cast<std::size_t>(dr.x)) * 4u;
                    std::memcpy(gpu_shadow.data() + off, v.rgba + off,
                                static_cast<std::size_t>(dr.w) * 4u);
                }
            }
        } else {
            gpu_shadow.assign(v.rgba, v.rgba + 64u * 64u * 4u);
        }
        gpu_gen = v.dirty_gen;
        TEST_CHECK(gpu_shadow == cv.pixels());
    };

    // 2. Two draws in the SAME epoch merge into ONE tight bounding rect.
    cv.begin_frame_epoch();
    cv.set_fill_color(Color4::rgba(255, 0, 0, 255));
    cv.fill_rect(4, 6, 8, 6);    // [4..12) x [6..12)
    cv.set_fill_color(Color4::rgba(0, 255, 0, 255));
    cv.fill_rect(20, 10, 4, 10); // [20..24) x [10..20)
    TEST_CHECK(cv.view().dirty_rect_since(gpu_gen, r));
    TEST_CHECK(r.x == 4 && r.y == 6 && r.w == 20 && r.h == 14);

    // 3. Const read-only invariance: running MvSoftwareRenderer::render (simulating snapForBackground)
    //    MUST NOT advance dirty_gen or clear/perturb dirty_rect_since for the GPU consumer!
    {
        MvRenderFrame frame{};
        frame.width = 64;
        frame.height = 64;
        frame.surfaces.insert_or_assign(42u, cv.view());
        frame.commands.push_back(make_rect_quad(0, 0, 64, 64, 42u, false));
        winter::vfs::RgbaImage sw_out{};
        std::string err;
        TEST_CHECK(MvSoftwareRenderer::render(frame, sw_out, err));
        MvDirtyRect r_after{};
        TEST_CHECK(cv.view().dirty_rect_since(gpu_gen, r_after));
        TEST_CHECK(r_after.x == r.x && r_after.y == r.y && r_after.w == r.w && r_after.h == r.h);
    }
    sync_shadow();

    // 4. Multi-epoch tracking across exactly 8 epochs, then overflow on the 9th epoch.
    const std::uint64_t before_8 = gpu_gen;
    std::uint64_t after_epoch1 = 0u;
    for (int ep = 0; ep < 8; ++ep) {
        cv.begin_frame_epoch();
        cv.set_fill_color(Color4::rgba(static_cast<std::uint8_t>(20 * ep + 40), 100, 200, 255));
        cv.fill_rect(static_cast<float>(ep * 4), static_cast<float>(30 + ep), 4.0f, 4.0f);
        if (ep == 0) after_epoch1 = cv.dirty_gen();
    }
    // 8 epochs behind -> STILL returns true with tight union [0..32) x [30..41)!
    TEST_CHECK(cv.view().dirty_rect_since(before_8, r));
    TEST_CHECK(r.x == 0 && r.y == 30 && r.w == 32 && r.h == 11);

    // 9th epoch overflows the 8-epoch ring for `before_8`, while `after_epoch1` (8 behind) stays partial!
    cv.begin_frame_epoch();
    cv.set_fill_color(Color4::rgba(255, 255, 0, 255));
    cv.fill_rect(50, 50, 6, 6);
    TEST_CHECK(!cv.view().dirty_rect_since(before_8, r));
    TEST_CHECK(r.x == 0 && r.y == 0 && r.w == 64 && r.h == 64);
    TEST_CHECK(cv.view().dirty_rect_since(after_epoch1, r));
    TEST_CHECK(r.x == 4 && r.y == 31 && r.w == 52 && r.h == 25);
    sync_shadow();

    // 5. Full-canvas operations (adjust_tone / mark_dirty) force full upload (`false`),
    //    and subsequent partial draws after syncing resume tight partial rects.
    cv.adjust_tone(10, -10, 5);
    TEST_CHECK(!cv.view().dirty_rect_since(gpu_gen, r));
    sync_shadow();

    cv.fill_rect(1, 2, 3, 4);
    TEST_CHECK(cv.view().dirty_rect_since(gpu_gen, r));
    TEST_CHECK(r.x == 1 && r.y == 2 && r.w == 3 && r.h == 4);
    sync_shadow();

    // Final software-render equivalence between live canvas and shadow-synced copy.
    MvRenderFrame f_live{}, f_shadow{};
    f_live.width = f_shadow.width = 64;
    f_live.height = f_shadow.height = 64;
    f_live.surfaces.insert_or_assign(42u, cv.view());
    f_shadow.surfaces.insert_or_assign(
        42u, MvSurfaceView{42u, gpu_gen, 64, 64, gpu_shadow.data(), nullptr});
    f_live.commands.push_back(make_rect_quad(0, 0, 64, 64, 42u, false));
    f_shadow.commands.push_back(make_rect_quad(0, 0, 64, 64, 42u, false));
    winter::vfs::RgbaImage img_live{}, img_shadow{};
    std::string err;
    TEST_CHECK(MvSoftwareRenderer::render(f_live, img_live, err));
    TEST_CHECK(MvSoftwareRenderer::render(f_shadow, img_shadow, err));
    TEST_CHECK(img_live.rgba == img_shadow.rgba);

    std::printf("[TEST] MvCanvas2D 8-epoch read-only dirty rect ring + subrect render equivalence PASS\n");
}

void test_non_empty_bounds_clear_rect_and_sprite_trim_equivalence() {
    using namespace winter::mv;
    using winter::rhi::Color4;

    // 1. MvCanvas2D non_empty_bounds_ & tight clear_rect no-op / intersection behavior.
    {
        MvCanvas2D cv(77u, 128, 64);
        TEST_CHECK(cv.non_empty_bounds().empty());
        const std::uint64_t g0 = cv.dirty_gen();

        // Clearing an already-empty canvas is a pure no-op (dirty_gen unchanged).
        cv.clear_rect(0, 0, 128, 64);
        TEST_CHECK(cv.dirty_gen() == g0);

        // Draw a small box inside [20..36) x [12..22).
        cv.begin_frame_epoch();
        cv.set_fill_color(Color4::rgba(220, 80, 40, 255));
        cv.fill_rect(20, 12, 16, 10);
        const MvDirtyRect nb1 = cv.non_empty_bounds();
        TEST_CHECK(nb1.x == 20 && nb1.y == 12 && nb1.w == 16 && nb1.h == 10);
        const std::uint64_t g1 = cv.dirty_gen();

        // Clearing a disjoint corner is a no-op.
        cv.begin_frame_epoch();
        cv.clear_rect(0, 0, 10, 10);
        TEST_CHECK(cv.dirty_gen() == g1);

        // Full-canvas clear_rect(0,0,128,64) only clears & marks dirty the tight non_empty_bounds!
        cv.begin_frame_epoch();
        cv.clear_rect(0, 0, 128, 64);
        TEST_CHECK(cv.non_empty_bounds().empty());
        MvDirtyRect dr{};
        TEST_CHECK(cv.view().dirty_rect_since(g1, dr));
        TEST_CHECK(dr.x == 20 && dr.y == 12 && dr.w == 16 && dr.h == 10);
        for (std::uint8_t b : cv.pixels()) TEST_CHECK(b == 0u);
    }

    // 2. End-to-end MvSceneExtractor 1px-margin transparent trim pixel equivalence
    //    across Linear/Nearest, scaling, rotation, atlas sub-rect, and empty/Multiply guards.
    {
        namespace fs = std::filesystem;
        std::random_device rd;
        const fs::path tmp = fs::temp_directory_path() /
                             ("winter_trim_test_" + std::to_string(rd()) + "_" + std::to_string(rd()));
        fs::create_directories(tmp / "data");
        const std::string sys_json =
            R"({"hasEncryptedImages":false,"hasEncryptedAudio":false,"encryptionKey":""})";
        TEST_CHECK(winter::write_text_atomic((tmp / "data" / "System.json").string(), sys_json));

        winter::vfs::RpgmvVfs vfs;
        std::string err;
        TEST_CHECK(vfs.mount(tmp.string(), err));

        MvBridgeConfig cfg{};
        cfg.vfs = &vfs;
        MvPixiBridge bridge;
        TEST_CHECK(bridge.init(cfg, err));

        // Build a stage with 64x64 sparse canvas (ink only at [18..36) x [20..34)) and a 100% empty canvas.
        const std::string js = R"JS(
          (function() {
            var c = document.createElement('canvas');
            c.width = 64; c.height = 64;
            var ctx = c.getContext('2d');
            ctx.fillStyle = 'rgba(230, 60, 40, 1.0)';
            ctx.fillRect(18, 20, 18, 14);
            ctx.fillStyle = 'rgba(40, 210, 250, 0.55)';
            ctx.fillRect(22, 23, 10, 8);

            var emptyC = document.createElement('canvas');
            emptyC.width = 32; emptyC.height = 32;

            var stage = new PIXI.Container();
            // 1. Nearest, unrotated, full frame
            var btN = new PIXI.BaseTexture(c, PIXI.SCALE_MODES.NEAREST);
            var s1 = new PIXI.Sprite(new PIXI.Texture(btN, new PIXI.Rectangle(0, 0, 64, 64)));
            s1.position.set(2, 4);
            stage.addChild(s1);

            // 2. Linear, scaled 1.5x, full frame (must preserve uv_clamp={0,0,1,1})
            var btL = new PIXI.BaseTexture(c, PIXI.SCALE_MODES.LINEAR);
            var s2 = new PIXI.Sprite(new PIXI.Texture(btL, new PIXI.Rectangle(0, 0, 64, 64)));
            s2.position.set(48, 6);
            s2.scale.set(1.5, 1.25);
            stage.addChild(s2);

            // 3. Linear, rotated 0.37 rad around anchor(0.5, 0.5), full frame
            var s3 = new PIXI.Sprite(new PIXI.Texture(btL, new PIXI.Rectangle(0, 0, 64, 64)));
            s3.position.set(56, 86);
            s3.anchor.set(0.5, 0.5);
            s3.rotation = 0.37;
            stage.addChild(s3);

            // 4. Linear, sub-rect atlas frame [10, 10, 40, 40] (must preserve half-texel uv_clamp)
            var s4 = new PIXI.Sprite(new PIXI.Texture(btL, new PIXI.Rectangle(10, 10, 40, 40)));
            s4.position.set(82, 74);
            stage.addChild(s4);

            // 5. Empty canvas, Normal blend -> must be culled (0 commands)
            var sEmpty = new PIXI.Sprite(new PIXI.Texture(new PIXI.BaseTexture(emptyC), new PIXI.Rectangle(0, 0, 32, 32)));
            sEmpty.position.set(0, 0);
            stage.addChild(sEmpty);

            // 6. Empty canvas, Multiply blend -> must NOT be culled
            var sMul = new PIXI.Sprite(new PIXI.Texture(new PIXI.BaseTexture(emptyC), new PIXI.Rectangle(0, 0, 32, 32)));
            sMul.blendMode = PIXI.BLEND_MODES.MULTIPLY;
            sMul.position.set(100, 100);
            stage.addChild(sMul);

            globalThis.__trimStage = stage;
            globalThis.__trimCanvas = c;
          })();
        )JS";
        TEST_CHECK(bridge.eval_code(js, "<trim_test>", err));

        JSContext* ctx = bridge.context();
        JSValue g = JS_GetGlobalObject(ctx);
        JSValue stage = JS_GetPropertyStr(ctx, g, "__trimStage");
        JSValue canv = JS_GetPropertyStr(ctx, g, "__trimCanvas");
        const SurfaceId sid = bridge.surface_id_from_js(canv);
        TEST_CHECK(sid != 0u);

        MvRenderFrame trimmed{};
        TEST_CHECK(MvSceneExtractor::extract(bridge, stage, 144, 144, trimmed));
        JS_FreeValue(ctx, canv);
        JS_FreeValue(ctx, stage);
        JS_FreeValue(ctx, g);

        // Expect 5 commands: s1, s2, s3, s4, sMul (sEmpty was culled!).
        TEST_CHECK(trimmed.commands.size() == 5u);
        // s1 (Nearest) trimmed to [17..37) x [19..35) -> width=20, height=16 (strictly < 64x64)
        TEST_CHECK(std::fabs((trimmed.commands[0].pos_xy[2] - trimmed.commands[0].pos_xy[0]) - 20.0f) < 1e-3f);
        TEST_CHECK(std::fabs((trimmed.commands[0].pos_xy[5] - trimmed.commands[0].pos_xy[1]) - 16.0f) < 1e-3f);
        // Full-image sprites s1, s2, s3 keep canonical uv_clamp={0,0,1,1} for Deko3D MvQuad batching!
        for (int ci : {0, 1, 2}) {
            TEST_CHECK(trimmed.commands[static_cast<std::size_t>(ci)].uv_clamp[0] == 0.0f &&
                       trimmed.commands[static_cast<std::size_t>(ci)].uv_clamp[1] == 0.0f &&
                       trimmed.commands[static_cast<std::size_t>(ci)].uv_clamp[2] == 1.0f &&
                       trimmed.commands[static_cast<std::size_t>(ci)].uv_clamp[3] == 1.0f);
        }
        // Sub-rect atlas sprite s4 preserves original frame [10..50) half-texel uv_clamp!
        TEST_CHECK(std::fabs(trimmed.commands[3].uv_clamp[0] - (10.5f / 64.0f)) < 1e-4f);
        TEST_CHECK(std::fabs(trimmed.commands[3].uv_clamp[2] - (49.5f / 64.0f)) < 1e-4f);
        // sMul preserved as Multiply
        TEST_CHECK(trimmed.commands[4].blend == MvBlendMode::Multiply);

        // Build untrimmed reference frame for s1..s4 (drop sMul since both frames have identical sMul).
        MvRenderFrame trimmed4 = trimmed;
        trimmed4.commands.pop_back();

        MvRenderFrame ref{};
        ref.width = 144;
        ref.height = 144;
        ref.clear_color = Color4::rgba(0, 0, 0, 255);
        ref.surfaces = trimmed4.surfaces;

        auto make_full = [&](float tx, float ty, float sx, float sy, float rot, float ax, float ay,
                             float fx, float fy, float fw, float fh, MvSamplerMode samp) {
            MvDrawCmd q{};
            q.kind = MvDrawCmdKind::Quad;
            q.shader = MvShaderKind::Quad;
            q.blend = MvBlendMode::Normal;
            q.sampler = samp;
            q.surface = sid;
            const float lx0 = -ax * fw, ly0 = -ay * fh, lx1 = lx0 + fw, ly1 = ly0 + fh;
            const float cr = std::cos(rot), sr = std::sin(rot);
            const float a = cr * sx, b = sr * sx, c = -sr * sy, d = cr * sy;
            auto ap = [&](float x, float y, float& ox, float& oy) {
                ox = a * x + c * y + tx;
                oy = b * x + d * y + ty;
            };
            ap(lx0, ly0, q.pos_xy[0], q.pos_xy[1]);
            ap(lx1, ly0, q.pos_xy[2], q.pos_xy[3]);
            ap(lx1, ly1, q.pos_xy[4], q.pos_xy[5]);
            ap(lx0, ly1, q.pos_xy[6], q.pos_xy[7]);
            const float u0 = fx / 64.0f, v0 = fy / 64.0f, u1 = (fx + fw) / 64.0f, v1 = (fy + fh) / 64.0f;
            q.uv_xy[0] = u0; q.uv_xy[1] = v0;
            q.uv_xy[2] = u1; q.uv_xy[3] = v0;
            q.uv_xy[4] = u1; q.uv_xy[5] = v1;
            q.uv_xy[6] = u0; q.uv_xy[7] = v1;
            if (fx == 0.0f && fy == 0.0f && fw == 64.0f && fh == 64.0f) {
                q.uv_clamp[0] = 0.0f; q.uv_clamp[1] = 0.0f; q.uv_clamp[2] = 1.0f; q.uv_clamp[3] = 1.0f;
            } else {
                const float h = 0.5f / 64.0f;
                q.uv_clamp[0] = u0 + h; q.uv_clamp[1] = v0 + h; q.uv_clamp[2] = u1 - h; q.uv_clamp[3] = v1 - h;
            }
            return q;
        };
        ref.commands.push_back(make_full(2, 4, 1, 1, 0, 0, 0, 0, 0, 64, 64, MvSamplerMode::Nearest));
        ref.commands.push_back(make_full(48, 6, 1.5f, 1.25f, 0, 0, 0, 0, 0, 64, 64, MvSamplerMode::Linear));
        ref.commands.push_back(make_full(56, 86, 1, 1, 0.37f, 0.5f, 0.5f, 0, 0, 64, 64, MvSamplerMode::Linear));
        ref.commands.push_back(make_full(82, 74, 1, 1, 0, 0, 0, 10, 10, 40, 40, MvSamplerMode::Linear));

        winter::vfs::RgbaImage out_trim{}, out_ref{};
        TEST_CHECK(MvSoftwareRenderer::render(trimmed4, out_trim, err));
        TEST_CHECK(MvSoftwareRenderer::render(ref, out_ref, err));
        TEST_CHECK(out_trim.rgba.size() == out_ref.rgba.size());
        int max_diff = 0;
        for (std::size_t i = 0u; i < out_trim.rgba.size(); ++i) {
            const int d = std::abs(static_cast<int>(out_trim.rgba[i]) - static_cast<int>(out_ref.rgba[i]));
            if (d > max_diff) max_diff = d;
        }
        TEST_CHECK(max_diff <= 1);

        bridge.shutdown();
        std::error_code ec;
        fs::remove_all(tmp, ec);
    }

    std::printf("[TEST] non_empty_bounds clear_rect + 1px transparent sprite trim pixel equivalence PASS\n");
}

void test_host_nintendo_ext_vector_fallback() {
    using namespace winter::mv;

    MvFontRegistry reg;
    TEST_CHECK(reg.init({}, {})); // No Switch firmware NintendoExt face -> host 4x4 SDF fallback!
    for (std::uint32_t cp : {0xE0E0u, 0xE0E1u, 0xE0E2u, 0xE0E3u, 0xE0E4u, 0xE0E5u, 0xE0E6u,
                             0xE0E7u, 0xE0EAu, 0xE0EFu, 0xE0F0u, 0xE101u, 0xE102u}) {
        MvFontRegistry::RasterGlyph g{};
        TEST_CHECK(reg.rasterize_glyph("GameFont", cp, 20, false, false, g));
        TEST_CHECK(g.width >= 10 && g.height >= 10);
        TEST_CHECK(g.advance > static_cast<float>(g.width));
        TEST_CHECK(g.alpha.size() == static_cast<std::size_t>(g.width) * static_cast<std::size_t>(g.height));
        int opaque_px = 0;
        int cutout_px = 0;
        const int cy = g.height / 2;
        for (int y = 0; y < g.height; ++y) {
            for (int x = 0; x < g.width; ++x) {
                const std::uint8_t a = g.alpha[static_cast<std::size_t>(y) * static_cast<std::size_t>(g.width) +
                                               static_cast<std::size_t>(x)];
                if (a >= 200u) ++opaque_px;
                if (y >= cy - 2 && y <= cy + 2 && x >= g.width / 4 && x <= (g.width * 3) / 4 && a < 64u) {
                    ++cutout_px;
                }
            }
        }
        TEST_CHECK(opaque_px >= 24);
        TEST_CHECK(cutout_px >= 1); // Confirms crisp cutout interior letter/symbol rather than solid blob
    }
    const float w_str = reg.measure_text_width("GameFont", "\xEE\x83\xA0\xEE\x83\xA1\xEE\x83\xA4\xEE\x83\xAF\xEE\x83\xB0",
                                               18, false, false);
    TEST_CHECK(w_str > 60.0f);
    reg.shutdown();
    std::printf("[TEST] MvFontRegistry host 4x4 vector NintendoExt PUA fallback (0xE0E0..0xE102) PASS\n");
}

void test_canvas_cow_assign_image_shared() {
    using namespace winter::mv;
    using winter::rhi::Color4;

    // Build an immutable 16x16 shared image with an opaque red square at [4..12) x [4..12).
    auto make_shared_img = [](bool precomputed_bounds) {
        auto img = std::make_shared<winter::vfs::RgbaImage>();
        img->width = 16;
        img->height = 16;
        img->rgba.assign(16u * 16u * 4u, 0u);
        for (int y = 4; y < 12; ++y) {
            for (int x = 4; x < 12; ++x) {
                const std::size_t off = (static_cast<std::size_t>(y) * 16u + static_cast<std::size_t>(x)) * 4u;
                img->rgba[off + 0u] = 220u;
                img->rgba[off + 1u] = 40u;
                img->rgba[off + 2u] = 60u;
                img->rgba[off + 3u] = 255u;
            }
        }
        if (precomputed_bounds) {
            img->has_non_empty_bounds = true;
            img->non_empty_bounds = winter::vfs::ImageBounds{4, 4, 8, 8};
        }
        return std::shared_ptr<const winter::vfs::RgbaImage>(std::move(img));
    };

    const auto sp_pre = make_shared_img(true);
    const auto sp_scan = make_shared_img(false);
    const std::vector<std::uint8_t> orig_bytes = sp_pre->rgba;

    // 1. Zero-copy sharing: pixels().data() and view().rgba point directly to sp->rgba.data();
    //    both precomputed and scanned non_empty_bounds match {4, 4, 8, 8}; const reads never detach.
    {
        MvCanvas2D cv(200u, 1, 1);
        cv.assign_image_shared(sp_scan);
        TEST_CHECK(cv.width() == 16 && cv.height() == 16);
        TEST_CHECK(cv.pixels().data() == sp_scan->rgba.data());
        TEST_CHECK(cv.view().rgba == sp_scan->rgba.data());
        const MvDirtyRect nb_scan = cv.non_empty_bounds();
        TEST_CHECK(nb_scan.x == 4 && nb_scan.y == 4 && nb_scan.w == 8 && nb_scan.h == 8);

        cv.assign_image_shared(sp_pre);
        TEST_CHECK(cv.pixels().data() == sp_pre->rgba.data());
        TEST_CHECK(cv.view().rgba == sp_pre->rgba.data());
        const MvDirtyRect nb_pre = cv.non_empty_bounds();
        TEST_CHECK(nb_pre.x == 4 && nb_pre.y == 4 && nb_pre.w == 8 && nb_pre.h == 8);

        // Const reads (get_alpha_pixel, get_pixel, get_image_data, to_data_url, draw_image src)
        // MUST keep zero-copy sharing intact.
        TEST_CHECK(cv.get_alpha_pixel(6, 6) == 255u && cv.get_alpha_pixel(1, 1) == 0u);
        TEST_CHECK(pixel_near(cv.get_pixel(6, 6), Color4::rgba(220, 40, 60, 255), 0));
        std::vector<std::uint8_t> sub;
        cv.get_image_data(4, 4, 4, 4, sub);
        TEST_CHECK(sub.size() == 64u && sub[0] == 220u && sub[3] == 255u);
        std::string url, err;
        TEST_CHECK(cv.to_data_url("image/png", 90, url, err));
        MvCanvas2D blit_dst(201u, 16, 16);
        blit_dst.draw_image(cv, 0, 0, 16, 16, 0, 0, 16, 16, false);
        TEST_CHECK(pixel_near(blit_dst.get_pixel(6, 6), Color4::rgba(220, 40, 60, 255), 0));

        // No-op mutators (disjoint clear_rect, adjust_tone(0,0,0), rotate_hue(0)) MUST NOT detach.
        cv.clear_rect(0, 0, 3, 3);
        cv.adjust_tone(0, 0, 0);
        cv.rotate_hue(0);
        TEST_CHECK(cv.pixels().data() == sp_pre->rgba.data());
        TEST_CHECK(sp_pre->rgba == orig_bytes);
    }

    // Helper: attach sp_pre, run a mutator, verify COW detached & original shared image untouched.
    auto check_cow_detach = [&](const char* label, auto&& mutator) {
        MvFontRegistry reg;
        const auto ttf = make_synthetic_ttf({0x0041u}, 500u, 400);
        TEST_CHECK(reg.init({}, {}));
        TEST_CHECK(reg.register_font_memory("GameFont", ttf));
        MvCanvas2D cv(202u, 1, 1, &reg);
        cv.assign_image_shared(sp_pre);
        TEST_CHECK(cv.pixels().data() == sp_pre->rgba.data());
        mutator(cv);
        if (cv.pixels().data() == sp_pre->rgba.data()) {
            std::fprintf(stderr, "[FAIL] COW did not detach for %s\n", label);
            std::abort();
        }
        TEST_CHECK(cv.view().rgba == cv.pixels().data());
        TEST_CHECK(sp_pre->rgba == orig_bytes);
        reg.shutdown();
    };

    check_cow_detach("clear_rect(overlap)", [](MvCanvas2D& c) {
        c.clear_rect(4, 4, 4, 4);
        TEST_CHECK(c.get_alpha_pixel(5, 5) == 0u && c.get_alpha_pixel(10, 10) == 255u);
    });
    check_cow_detach("fill_rect", [](MvCanvas2D& c) {
        c.set_fill_color(Color4::rgba(0, 255, 0, 255));
        c.fill_rect(0, 0, 4, 4);
        TEST_CHECK(c.get_pixel(1, 1).g == 255u);
    });
    check_cow_detach("stroke_rect", [](MvCanvas2D& c) {
        c.set_stroke_color(Color4::rgba(0, 0, 255, 255));
        c.set_line_width(2.0f);
        c.stroke_rect(1, 1, 14, 14);
        TEST_CHECK(c.get_pixel(8, 1).b == 255u);
    });
    check_cow_detach("fill(arc)", [](MvCanvas2D& c) {
        c.set_fill_color(Color4::rgba(10, 20, 250, 255));
        c.begin_path();
        c.arc(2.0f, 2.0f, 2.0f, 0.0f, 6.2831853f, false);
        c.fill();
        TEST_CHECK(c.get_pixel(2, 2).b == 250u);
    });
    check_cow_detach("stroke(line)", [](MvCanvas2D& c) {
        c.set_stroke_color(Color4::rgba(255, 255, 0, 255));
        c.set_line_width(2.0f);
        c.begin_path();
        c.move_to(0.0f, 1.0f);
        c.line_to(15.0f, 1.0f);
        c.stroke();
        TEST_CHECK(c.get_pixel(8, 1).r == 255u);
    });
    check_cow_detach("draw_image(dst)", [](MvCanvas2D& c) {
        MvCanvas2D s(203u, 4, 4);
        s.set_fill_color(Color4::rgba(0, 200, 200, 255));
        s.fill_rect(0, 0, 4, 4);
        c.draw_image(s, 0, 0, 4, 4, 0, 0, 4, 4, false);
        TEST_CHECK(c.get_pixel(1, 1).g == 200u);
    });
    check_cow_detach("draw_image(self-blit)", [](MvCanvas2D& c) {
        // Self-blit while backed by shared_ro_image_ must read from pinned source & copy cleanly!
        c.draw_image(c, 4, 4, 8, 8, 0, 0, 8, 8, false);
        TEST_CHECK(pixel_near(c.get_pixel(1, 1), Color4::rgba(220, 40, 60, 255), 0));
    });
    check_cow_detach("fill_text", [](MvCanvas2D& c) {
        c.set_font_css("12px GameFont");
        c.set_fill_color(Color4::rgba(255, 255, 255, 255));
        c.fill_text("A", 1.0f, 12.0f);
    });
    check_cow_detach("stroke_text", [](MvCanvas2D& c) {
        c.set_font_css("12px GameFont");
        c.set_stroke_color(Color4::rgba(255, 255, 255, 255));
        c.set_line_width(2.0f);
        c.stroke_text("A", 1.0f, 12.0f);
    });
    check_cow_detach("put_image_data", [](MvCanvas2D& c) {
        const std::vector<std::uint8_t> px = {11u, 22u, 33u, 255u};
        c.put_image_data(0, 0, 1, 1, px);
        TEST_CHECK(c.get_pixel(0, 0).r == 11u && c.get_pixel(0, 0).g == 22u);
    });
    check_cow_detach("adjust_tone", [](MvCanvas2D& c) {
        c.adjust_tone(20, -20, 10);
        TEST_CHECK(c.get_pixel(6, 6).r == 240u && c.get_pixel(6, 6).g == 20u);
    });
    check_cow_detach("rotate_hue", [](MvCanvas2D& c) {
        c.rotate_hue(120);
        TEST_CHECK(c.get_pixel(6, 6).g > 180u);
    });
    check_cow_detach("blur", [](MvCanvas2D& c) {
        c.blur();
        TEST_CHECK(c.get_pixel(3, 6).r > 0u);
    });

    std::printf("[TEST] MvCanvas2D zero-copy assign_image_shared + COW detach (all 13 mutators + self-blit) PASS\n");
}

void test_window_layer_clear_rect_rules() {
    using namespace winter::mv;
    using winter::rhi::Color4;

    namespace fs = std::filesystem;
    std::random_device rd;
    const fs::path tmp = fs::temp_directory_path() /
                         ("winter_wlayer_test_" + std::to_string(rd()) + "_" + std::to_string(rd()));
    fs::create_directories(tmp / "data");
    const std::string sys_json =
        R"({"hasEncryptedImages":false,"hasEncryptedAudio":false,"encryptionKey":""})";
    TEST_CHECK(winter::write_text_atomic((tmp / "data" / "System.json").string(), sys_json));

    winter::vfs::RpgmvVfs vfs;
    std::string err;
    TEST_CHECK(vfs.mount(tmp.string(), err));

    MvBridgeConfig cfg{};
    cfg.vfs = &vfs;
    MvPixiBridge bridge;
    TEST_CHECK(bridge.init(cfg, err));

    const std::string js = R"JS(
      (function() {
        function makeWinSprite(w, h, fillCss, borderCss) {
          var c = document.createElement('canvas');
          c.width = w; c.height = h;
          var ctx = c.getContext('2d');
          if (fillCss) {
            ctx.fillStyle = fillCss;
            ctx.fillRect(0, 0, w, h);
          }
          if (borderCss) {
            ctx.fillStyle = borderCss;
            ctx.fillRect(0, 0, w, 3);
            ctx.fillRect(0, h - 3, w, 3);
            ctx.fillRect(0, 0, 3, h);
            ctx.fillRect(w - 3, 0, 3, h);
          }
          var bt = new PIXI.BaseTexture(c, PIXI.SCALE_MODES.NEAREST);
          return new PIXI.Sprite(new PIXI.Texture(bt, new PIXI.Rectangle(0, 0, w, h)));
        }

        function FakeWindowLayer() {
          PIXI.Container.call(this);
          this._winterKind = 'WindowLayer';
          this._winterKindId = 5;
          this._width = 160;
          this._height = 120;
        }
        FakeWindowLayer.prototype = Object.create(PIXI.Container.prototype);
        FakeWindowLayer.prototype.constructor = FakeWindowLayer;

        function makeWin(x, y, w, h, opacity, fillCss, borderCss) {
          var win = new PIXI.Container();
          win._isWindow = true;
          win.x = x; win.y = y;
          win.width = w; win.height = h;
          win.openness = 255;
          win._openness = 255;
          win.opacity = opacity;
          win.visible = true;
          win.renderable = true;
          if (fillCss || borderCss) {
            win.addChild(makeWinSprite(w, h, fillCss, borderCss));
          }
          return win;
        }

        // Case 1: Speech bubble (opacity=255) overlapped by transparent ExWindow (opacity=0, no dimmer).
        // Bottom white border of bubble MUST NOT be erased and PushLayer/ClearRect MUST be bypassed!
        var stage1 = new PIXI.Container();
        var wl1 = new FakeWindowLayer();
        var bubble = makeWin(10, 10, 80, 40, 255, 'rgba(20,20,20,0.8)', 'rgba(255,255,255,1.0)');
        var transWin = makeWin(24, 42, 120, 60, 0, null, null);
        // Floating text mark inside transparent window below bubble
        var mark = makeWinSprite(20, 10, 'rgba(0,255,0,1.0)', null);
        mark.x = 10; mark.y = 20;
        transWin.addChild(mark);
        wl1.addChild(bubble);
        wl1.addChild(transWin);
        stage1.addChild(wl1);
        globalThis.__wlStageTransparent = stage1;

        // Case 2: Two normal overlapping windows (opacity=255 each) -> MUST emit PushLayer+ClearRect+PopLayer
        // and prevent double-darkening in overlap zone!
        var stage2 = new PIXI.Container();
        var wl2 = new FakeWindowLayer();
        wl2.addChild(makeWin(10, 10, 60, 60, 255, 'rgba(0,0,0,0.5)', null));
        wl2.addChild(makeWin(30, 30, 60, 60, 255, 'rgba(0,0,0,0.5)', null));
        stage2.addChild(wl2);
        globalThis.__wlStageOpaqueOverlap = stage2;

        // Case 3: Dim-background window (opacity=0 WITH visible _dimmerSprite) -> MUST still emit ClearRect!
        var stage3 = new PIXI.Container();
        var wl3 = new FakeWindowLayer();
        wl3.addChild(makeWin(10, 10, 60, 60, 255, 'rgba(255,0,0,1.0)', null));
        var dimWin = makeWin(30, 30, 60, 60, 0, null, null);
        var dimmer = makeWinSprite(60, 60, 'rgba(0,0,0,0.5)', null);
        dimWin._dimmerSprite = dimmer;
        dimWin.addChild(dimmer);
        wl3.addChild(dimWin);
        stage3.addChild(wl3);
        globalThis.__wlStageDimOverlap = stage3;

        // Case 4: WindowLayer.throughWindow = true -> bypass ClearRect even for opacity=255 windows.
        function ThroughWindowLayer() {
          FakeWindowLayer.call(this);
        }
        ThroughWindowLayer.prototype = Object.create(FakeWindowLayer.prototype);
        ThroughWindowLayer.prototype.constructor = ThroughWindowLayer;
        ThroughWindowLayer.throughWindow = true;
        var stage4 = new PIXI.Container();
        var wl4 = new ThroughWindowLayer();
        wl4.addChild(makeWin(10, 10, 60, 60, 255, 'rgba(255,255,255,1.0)', null));
        wl4.addChild(makeWin(30, 30, 60, 60, 255, 'rgba(0,0,0,0.5)', null));
        stage4.addChild(wl4);
        globalThis.__wlStageThrough = stage4;

        // Case 5: MPP_ChoiceEX _underMessage = true -> bypass ClearRect on top choice window.
        var stage5 = new PIXI.Container();
        var wl5 = new FakeWindowLayer();
        wl5.addChild(makeWin(10, 10, 60, 60, 255, 'rgba(255,255,255,1.0)', null));
        var underWin = makeWin(30, 30, 60, 60, 255, 'rgba(0,0,0,0.5)', null);
        underWin._underMessage = true;
        wl5.addChild(underWin);
        stage5.addChild(wl5);
        globalThis.__wlStageUnderMsg = stage5;
      })();
    )JS";
    TEST_CHECK(bridge.eval_code(js, "<wlayer_test>", err));

    auto count_kind = [](const MvRenderFrame& f, MvDrawCmdKind k) {
        int n = 0;
        for (const auto& c : f.commands) {
            if (c.kind == k) ++n;
        }
        return n;
    };

    JSContext* ctx = bridge.context();
    JSValue g = JS_GetGlobalObject(ctx);

    // 1. Transparent overlap: ZERO PushLayer / ClearRect, bubble bottom white border preserved!
    {
        JSValue st = JS_GetPropertyStr(ctx, g, "__wlStageTransparent");
        MvRenderFrame frame{};
        TEST_CHECK(MvSceneExtractor::extract(bridge, st, 160, 120, frame));
        JS_FreeValue(ctx, st);
        TEST_CHECK(count_kind(frame, MvDrawCmdKind::PushLayer) == 0);
        TEST_CHECK(count_kind(frame, MvDrawCmdKind::ClearRect) == 0);
        winter::vfs::RgbaImage out{};
        TEST_CHECK(MvSoftwareRenderer::render(frame, out, err));
        auto at = [&](int x, int y) {
            const std::uint8_t* p = out.rgba.data() + (y * out.width + x) * 4;
            return Color4::rgba(p[0], p[1], p[2], p[3]);
        };
        // Bottom white border of bubble at y=48 inside transparent window rect (x=24..144, y=42..102)
        // MUST remain pure white (255,255,255), NOT cleared to black!
        TEST_CHECK(pixel_near(at(50, 48), Color4::rgba(255, 255, 255, 255), 2));
        // Transparent window's own text/mark at (38, 66) still renders cleanly!
        TEST_CHECK(pixel_near(at(38, 66), Color4::rgba(0, 255, 0, 255), 2));
    }

    // 2. Opaque overlap: emits PushLayer + 2 ClearRects + PopLayer, zero double-darkening.
    {
        JSValue st = JS_GetPropertyStr(ctx, g, "__wlStageOpaqueOverlap");
        MvRenderFrame frame{};
        TEST_CHECK(MvSceneExtractor::extract(bridge, st, 160, 120, frame));
        frame.clear_color = Color4::rgba(200, 200, 200, 255);
        JS_FreeValue(ctx, st);
        TEST_CHECK(count_kind(frame, MvDrawCmdKind::PushLayer) == 1);
        TEST_CHECK(count_kind(frame, MvDrawCmdKind::ClearRect) == 2);
        winter::vfs::RgbaImage out{};
        TEST_CHECK(MvSoftwareRenderer::render(frame, out, err));
        auto at = [&](int x, int y) {
            const std::uint8_t* p = out.rgba.data() + (y * out.width + x) * 4;
            return Color4::rgba(p[0], p[1], p[2], p[3]);
        };
        TEST_CHECK(pixel_near(at(15, 15), Color4::rgba(100, 100, 100, 255), 2));
        TEST_CHECK(pixel_near(at(45, 45), at(15, 15), 2));
    }

    // 3. Dim window overlap (opacity=0 + visible _dimmerSprite): emits PushLayer + ClearRect.
    {
        JSValue st = JS_GetPropertyStr(ctx, g, "__wlStageDimOverlap");
        MvRenderFrame frame{};
        TEST_CHECK(MvSceneExtractor::extract(bridge, st, 160, 120, frame));
        JS_FreeValue(ctx, st);
        TEST_CHECK(count_kind(frame, MvDrawCmdKind::PushLayer) == 1);
        TEST_CHECK(count_kind(frame, MvDrawCmdKind::ClearRect) == 2);
    }

    // 4. WindowLayer.throughWindow = true: 0 PushLayer / 0 ClearRect.
    {
        JSValue st = JS_GetPropertyStr(ctx, g, "__wlStageThrough");
        MvRenderFrame frame{};
        TEST_CHECK(MvSceneExtractor::extract(bridge, st, 160, 120, frame));
        JS_FreeValue(ctx, st);
        TEST_CHECK(count_kind(frame, MvDrawCmdKind::PushLayer) == 0);
        TEST_CHECK(count_kind(frame, MvDrawCmdKind::ClearRect) == 0);
    }

    // 5. _underMessage = true: 0 PushLayer / 0 ClearRect.
    {
        JSValue st = JS_GetPropertyStr(ctx, g, "__wlStageUnderMsg");
        MvRenderFrame frame{};
        TEST_CHECK(MvSceneExtractor::extract(bridge, st, 160, 120, frame));
        JS_FreeValue(ctx, st);
        TEST_CHECK(count_kind(frame, MvDrawCmdKind::PushLayer) == 0);
        TEST_CHECK(count_kind(frame, MvDrawCmdKind::ClearRect) == 0);
    }

    JS_FreeValue(ctx, g);
    bridge.shutdown();
    std::error_code ec;
    fs::remove_all(tmp, ec);
    std::printf("[TEST] MvSceneExtractor WindowLayer transparent/dim/opaque/throughWindow/_underMessage ClearRect rules PASS\n");
}

void test_map017_title_button_anti_washout() {
    using namespace winter::mv;
    using winter::rhi::Color4;

    namespace fs = std::filesystem;
    std::random_device rd;
    const fs::path tmp = fs::temp_directory_path() /
                         ("winter_title_tone_test_" + std::to_string(rd()) + "_" + std::to_string(rd()));
    fs::create_directories(tmp / "data");
    const std::string sys_json =
        R"({"hasEncryptedImages":false,"hasEncryptedAudio":false,"encryptionKey":""})";
    TEST_CHECK(winter::write_text_atomic((tmp / "data" / "System.json").string(), sys_json));

    winter::vfs::RpgmvVfs vfs;
    std::string err;
    TEST_CHECK(vfs.mount(tmp.string(), err));

    MvBridgeConfig cfg{};
    cfg.vfs = &vfs;
    MvPixiBridge bridge;
    TEST_CHECK(bridge.init(cfg, err));

    const std::string js = R"JS(
      (function() {
        function makeBtnSprite(url, tone, x) {
          var c = document.createElement('canvas');
          c.width = 16; c.height = 16;
          var ctx = c.getContext('2d');
          ctx.fillStyle = '#ffffff';
          ctx.fillRect(0, 0, 16, 16);
          ctx.fillStyle = '#000000';
          ctx.fillRect(4, 4, 8, 8);
          var bt = new PIXI.BaseTexture(c, PIXI.SCALE_MODES.NEAREST);
          var sp = new PIXI.Sprite(new PIXI.Texture(bt, new PIXI.Rectangle(0, 0, 16, 16)));
          sp._bitmap = { _url: url };
          sp._colorTone = tone;
          sp._blendColor = [0, 0, 0, 0];
          sp._hasToneOrBlend = true;
          sp.x = x; sp.y = 0;
          return sp;
        }
        var stage = new PIXI.Container();
        stage.addChild(makeBtnSprite('img/pictures/Title_Beginning.png', [85, 85, 85, 0], 0));
        stage.addChild(makeBtnSprite('img/pictures/Title_Continue.png', [85, 85, 85, 0], 16));
        stage.addChild(makeBtnSprite('img/pictures/Title_Options.png', [85, 85, 85, 0], 32));
        stage.addChild(makeBtnSprite('img/pictures/Title_Remarksroom.png', [85, 85, 85, 0], 48));
        stage.addChild(makeBtnSprite('img/pictures/eniki.png', [85, 85, 85, 0], 64));
        stage.addChild(makeBtnSprite('img/pictures/Title_Beginning.png', [-60, -60, -60, 0], 80));
        stage.addChild(makeBtnSprite('img/pictures/other_prop.png', [85, 85, 85, 0], 96));
        globalThis.__titleStage = stage;
        globalThis.$gameMap = { _mapId: 17 };
      })();
    )JS";
    TEST_CHECK(bridge.eval_code(js, "<title_tone_test>", err));

    JSContext* ctx = bridge.context();
    JSValue g = JS_GetGlobalObject(ctx);
    JSValue stage = JS_GetPropertyStr(ctx, g, "__titleStage");

    // On Map017: the 4 white-bg Title_* buttons AND eniki suppress positive +85 washout tone;
    // negative tone keeps -60/255; unrelated non-title sprite keeps authentic +85/255!
    {
        MvRenderFrame frame{};
        TEST_CHECK(MvSceneExtractor::extract(bridge, stage, 112, 16, frame));
        TEST_CHECK(frame.commands.size() == 7u);
        for (std::size_t i = 0u; i < 5u; ++i) {
            TEST_CHECK(frame.commands[i].tone.tone[0] == 0.0f &&
                       frame.commands[i].tone.tone[1] == 0.0f &&
                       frame.commands[i].tone.tone[2] == 0.0f);
        }
        TEST_CHECK(std::fabs(frame.commands[5].tone.tone[0] - (-60.0f / 255.0f)) < 1e-3f);
        TEST_CHECK(std::fabs(frame.commands[6].tone.tone[0] - (85.0f / 255.0f)) < 1e-3f);

        winter::vfs::RgbaImage out{};
        TEST_CHECK(MvSoftwareRenderer::render(frame, out, err));
        auto at = [&](int x, int y) {
            const std::uint8_t* p = out.rgba.data() + (y * out.width + x) * 4;
            return Color4::rgba(p[0], p[1], p[2], p[3]);
        };
        // Title_Beginning ink pixel (8, 8) stays crisp pure black (0, 0, 0), NOT washed out to 85!
        TEST_CHECK(pixel_near(at(8, 8), Color4::rgba(0, 0, 0, 255), 1));
        // eniki ink pixel (72, 8) also suppresses positive +85 washout (#69 P1-2)!
        TEST_CHECK(pixel_near(at(72, 8), Color4::rgba(0, 0, 0, 255), 1));
        // Unrelated Map017 sprite other_prop ink pixel (104, 8) still receives authentic +85 tone!
        TEST_CHECK(pixel_near(at(104, 8), Color4::rgba(85, 85, 85, 255), 2));
    }

    // On other maps (e.g. Map010): Title_Beginning and eniki keep authentic +85/255 tone untouched.
    TEST_CHECK(bridge.eval_code("$gameMap._mapId = 10;", "<title_tone_map10>", err));
    {
        MvRenderFrame frame{};
        TEST_CHECK(MvSceneExtractor::extract(bridge, stage, 112, 16, frame));
        TEST_CHECK(frame.commands.size() == 7u);
        TEST_CHECK(std::fabs(frame.commands[0].tone.tone[0] - (85.0f / 255.0f)) < 1e-3f);
        TEST_CHECK(std::fabs(frame.commands[4].tone.tone[0] - (85.0f / 255.0f)) < 1e-3f);
    }

    JS_FreeValue(ctx, stage);
    JS_FreeValue(ctx, g);
    bridge.shutdown();
    std::error_code ec;
    fs::remove_all(tmp, ec);
    std::printf("[TEST] MvSceneExtractor Map017 Title_*/eniki anti-washout tone guard PASS\n");
}

void test_canvas2d_perf_paths_blur_and_pua_ascender() {
    using namespace winter::mv;
    using winter::rhi::Color4;

    // 1. PUA NintendoExt ascender isolation (#69 P2-3) + zero-copy glyph/stroke cache + BatchGuard
    {
        MvFontRegistry reg;
        // NintendoExt PUA font with exaggerated ascender (1200) vs regular text font (700)
        const auto pua_ttf = make_synthetic_ttf({0xE0E0u}, 1000u, 700, {}, 1200);
        const auto txt_ttf = make_synthetic_ttf({'A', 'B', 'C'}, 600u, 450, {}, 700);
        const winter::platform::FontFaceSpan ext_span{pua_ttf.data(), pua_ttf.size()};
        TEST_CHECK(reg.init({}, ext_span));
        TEST_CHECK(reg.register_font_memory("GameFont", txt_ttf));

        // Zero-copy BatchGuard pointer stability + stroked glyph dilation
        {
            MvFontRegistry::BatchGuard guard(&reg);
            const auto* g1 = reg.get_cached_glyph("GameFont", 'A', 20, false, false);
            const auto* g2 = reg.get_cached_glyph("GameFont", 'A', 20, false, false);
            TEST_CHECK(g1 != nullptr && g1 == g2 && g1->width > 0 && g1->height > 0);
            const auto* sg1 = reg.get_cached_stroked_glyph("GameFont", 'A', 20, false, false, 2.0f);
            const auto* sg2 = reg.get_cached_stroked_glyph("GameFont", 'A', 20, false, false, 2.0f);
            TEST_CHECK(sg1 != nullptr && sg1 == sg2);
            TEST_CHECK(sg1->width >= g1->width + 4 && sg1->height >= g1->height + 4);
        }

        // Render "A" alone vs "\uE0E0A" with TextBaseline::Top at y=10:
        // The top-most lit pixel of glyph 'A' MUST land on the exact same row (PUA ascender ignored).
        auto find_top_y_in_xrange = [](const MvCanvas2D& c, int x0, int x1) {
            const auto& px = c.pixels();
            for (int y = 0; y < c.height(); ++y) {
                for (int x = x0; x < x1; ++x) {
                    if (px[(y * c.width() + x) * 4 + 3] > 128u) return y;
                }
            }
            return -1;
        };

        MvCanvas2D c_plain(501u, 64, 48, &reg);
        c_plain.set_font_css("20px GameFont");
        c_plain.set_text_baseline(TextBaseline::Top);
        c_plain.set_fill_color(Color4::rgba(255, 255, 255, 255));
        c_plain.fill_text("A", 4.0f, 10.0f);
        const int y_plain = find_top_y_in_xrange(c_plain, 0, 24);
        TEST_CHECK(y_plain >= 0);

        MvCanvas2D c_pua(502u, 64, 48, &reg);
        c_pua.set_font_css("20px GameFont");
        c_pua.set_text_baseline(TextBaseline::Top);
        c_pua.set_fill_color(Color4::rgba(255, 255, 255, 255));
        // "\xEE\x83\xA0" == U+E0E0 (NintendoExt A-button icon)
        c_pua.fill_text("\xEE\x83\xA0" "A", 4.0f, 10.0f);
        // 'A' starts after U+E0E0 advance (20px) -> x in [22, 48)
        const int y_after_pua = find_top_y_in_xrange(c_pua, 22, 48);
        TEST_CHECK(y_after_pua == y_plain);

        // Single-glyph & multi-glyph stroked text rendering produce non-empty stroke halo + fill
        MvCanvas2D c_stroke(503u, 64, 48, &reg);
        c_stroke.set_font_css("20px GameFont");
        c_stroke.set_line_width(4.0f);
        c_stroke.set_stroke_color(Color4::rgba(0, 0, 0, 200));
        c_stroke.set_fill_color(Color4::rgba(255, 220, 80, 255));
        c_stroke.stroke_text("A", 8.0f, 30.0f);
        c_stroke.fill_text("A", 8.0f, 30.0f);
        c_stroke.stroke_text("BC", 24.0f, 30.0f);
        c_stroke.fill_text("BC", 24.0f, 30.0f);
        int dark_halo_px = 0;
        int warm_fill_px = 0;
        const auto& spx = c_stroke.pixels();
        for (std::size_t i = 0; i < spx.size(); i += 4u) {
            const std::uint8_t r = spx[i + 0];
            const std::uint8_t g = spx[i + 1];
            const std::uint8_t b = spx[i + 2];
            const std::uint8_t a = spx[i + 3];
            if (a > 100u && r < 20u && g < 20u && b < 20u) ++dark_halo_px;
            if (a > 240u && r > 220u && g > 180u && b < 110u) ++warm_fill_px;
        }
        TEST_CHECK(dark_halo_px > 20 && warm_fill_px > 40);
    }

    // 2. Semi-transparent smooth bilinear draw_image fast path (Window.png alpha==199 pattern)
    {
        std::vector<std::uint8_t> src_rgba(4u * 4u * 4u, 0u);
        for (int y = 0; y < 4; ++y) {
            for (int x = 0; x < 4; ++x) {
                auto* p = src_rgba.data() + (y * 4 + x) * 4;
                p[0] = (x < 2) ? 200u : 40u;
                p[1] = 100u;
                p[2] = (y < 2) ? 60u : 220u;
                p[3] = 199u;
            }
        }
        MvCanvas2D src(504u, 4, 4);
        src.put_image_data(0, 0, 4, 4, src_rgba);
        MvCanvas2D dst(505u, 16, 16);
        dst.set_fill_color(Color4::rgba(20, 40, 60, 255));
        dst.fill_rect(0.0f, 0.0f, 16.0f, 16.0f);
        dst.draw_image(src, 0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 0.0f, 16.0f, 16.0f, true);

        // Top-left corner (0,0) blends (200,100,60,199) over (20,40,60,255):
        // out_r = (200*199 + 20*(255-199))/255 ~= 160
        const std::uint8_t* p0 = dst.pixels().data();
        TEST_CHECK(p0[3] == 255u);
        TEST_CHECK(std::abs(static_cast<int>(p0[0]) - 160) <= 2);
        TEST_CHECK(std::abs(static_cast<int>(p0[1]) - 87) <= 2);
        // Center transition (8,8) must smoothly interpolate between left/right & top/bottom
        const std::uint8_t* pm = dst.pixels().data() + (8 * 16 + 8) * 4;
        TEST_CHECK(pm[0] > 80u && pm[0] < 150u);
        TEST_CHECK(pm[2] > 90u && pm[2] < 160u);
    }

    // 3. Separable 1D integer blur(): premultiplies semi-transparent pixels over black & outputs alpha=255
    {
        MvCanvas2D b(506u, 9, 9);
        b.set_fill_color(Color4::rgba(180, 90, 0, 128));
        b.fill_rect(3.0f, 3.0f, 3.0f, 3.0f);
        b.blur();
        const auto& bpx = b.pixels();
        for (std::size_t i = 0; i < bpx.size(); i += 4u) {
            TEST_CHECK(bpx[i + 3] == 255u);
        }
        const std::uint8_t* c4 = bpx.data() + (4 * 9 + 4) * 4;
        const std::uint8_t* c2 = bpx.data() + (2 * 9 + 2) * 4;
        TEST_CHECK(c4[0] > 40u && c4[0] < 110u && c4[1] > 18u && c4[1] < 60u);
        TEST_CHECK(c2[0] > 0u && c2[0] < c4[0]);

        // 1x1 edge-case blur must not crash or read out of bounds
        MvCanvas2D b1(507u, 1, 1);
        b1.set_fill_color(Color4::rgba(200, 100, 50, 128));
        b1.fill_rect(0.0f, 0.0f, 1.0f, 1.0f);
        b1.blur();
        TEST_CHECK(b1.pixels()[3] == 255u && b1.pixels()[0] >= 95u && b1.pixels()[0] <= 105u);
    }

    // 4. MvSoftwareRenderer fast paths: solid quad, 1:1 unscaled integer untoned Normal,
    //    scaled Nearest with zero-alpha skip, and premultiplied PopLayer
    {
        MvCanvas2D tex_cv(601u, 4, 4);
        std::vector<std::uint8_t> tex_rgba(4u * 4u * 4u, 0u);
        auto set_px = [&](int x, int y, std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t a) {
            auto* p = tex_rgba.data() + (y * 4 + x) * 4;
            p[0] = r; p[1] = g; p[2] = b; p[3] = a;
        };
        set_px(1, 1, 20u, 220u, 40u, 255u);
        set_px(2, 1, 240u, 20u, 20u, 128u);
        tex_cv.put_image_data(0, 0, 4, 4, tex_rgba);

        auto set_rect_quad = [](MvDrawCmd& cmd, float x, float y, float w, float h) {
            cmd.pos_xy[0] = x;     cmd.pos_xy[1] = y;
            cmd.pos_xy[2] = x + w; cmd.pos_xy[3] = y;
            cmd.pos_xy[4] = x + w; cmd.pos_xy[5] = y + h;
            cmd.pos_xy[6] = x;     cmd.pos_xy[7] = y + h;
            cmd.uv_xy[0] = 0.0f; cmd.uv_xy[1] = 0.0f;
            cmd.uv_xy[2] = 1.0f; cmd.uv_xy[3] = 0.0f;
            cmd.uv_xy[4] = 1.0f; cmd.uv_xy[5] = 1.0f;
            cmd.uv_xy[6] = 0.0f; cmd.uv_xy[7] = 1.0f;
        };

        MvRenderFrame frame{};
        frame.width = 32;
        frame.height = 16;
        frame.clear_color = Color4::rgba(10, 20, 30, 255);
        frame.surfaces[601u] = tex_cv.view();

        // (a) Solid quad
        MvDrawCmd solid{};
        solid.kind = MvDrawCmdKind::Quad;
        solid.is_solid = true;
        set_rect_quad(solid, 0.0f, 0.0f, 32.0f, 16.0f);
        solid.color = Color4::rgba(40, 40, 40, 255);
        frame.commands.push_back(solid);

        // (b) 1:1 unscaled integer untoned Normal textured quad at (4, 4)
        MvDrawCmd q11{};
        q11.kind = MvDrawCmdKind::Quad;
        q11.surface = 601u;
        q11.sampler = MvSamplerMode::Nearest;
        set_rect_quad(q11, 4.0f, 4.0f, 4.0f, 4.0f);
        frame.commands.push_back(q11);

        // (c) Scaled 2x Nearest untoned quad at (12, 4)
        MvDrawCmd q2n = q11;
        set_rect_quad(q2n, 12.0f, 4.0f, 8.0f, 8.0f);
        frame.commands.push_back(q2n);

        // (d) PushLayer + solid + PopLayer (premultiplied identity Normal)
        MvDrawCmd pl{};
        pl.kind = MvDrawCmdKind::PushLayer;
        frame.commands.push_back(pl);
        MvDrawCmd ls{};
        ls.kind = MvDrawCmdKind::Quad;
        ls.is_solid = true;
        set_rect_quad(ls, 22.0f, 4.0f, 8.0f, 8.0f);
        ls.color = Color4::rgba(0, 100, 200, 128);
        frame.commands.push_back(ls);
        MvDrawCmd pop{};
        pop.kind = MvDrawCmdKind::PopLayer;
        pop.blend = MvBlendMode::Normal;
        pop.shader = MvShaderKind::Quad;
        pop.color = Color4::rgba(255, 255, 255, 255);
        frame.commands.push_back(pop);

        winter::vfs::RgbaImage out{};
        std::string err;
        TEST_CHECK(MvSoftwareRenderer::render(frame, out, err));
        auto at = [&](int x, int y) {
            const std::uint8_t* p = out.rgba.data() + (y * out.width + x) * 4;
            return Color4::rgba(p[0], p[1], p[2], p[3]);
        };
        // Transparent pixel in 1:1 quad preserves solid background (40,40,40,255)
        TEST_CHECK(pixel_near(at(4, 4), Color4::rgba(40, 40, 40, 255), 1));
        // Opaque pixel (1,1) -> (5,5) overwrites directly with (20,220,40,255)
        TEST_CHECK(pixel_near(at(5, 5), Color4::rgba(20, 220, 40, 255), 1));
        // Semi-transparent pixel (2,1) -> (6,5) blends (240,20,20,128) over (40,40,40,255) -> ~(140,30,30,255)
        TEST_CHECK(pixel_near(at(6, 5), Color4::rgba(140, 30, 30, 255), 3));
        // Scaled 2x Nearest: (14,6) maps to (1,1) opaque green
        TEST_CHECK(pixel_near(at(14, 6), Color4::rgba(20, 220, 40, 255), 1));
        // Premultiplied PopLayer at (24,6): (0,100,200,128) over (40,40,40,255) -> ~(20,70,120,255)
        TEST_CHECK(pixel_near(at(24, 6), Color4::rgba(20, 70, 120, 255), 3));
    }

    std::printf("[TEST] MvCanvas2D fast paths + separable blur + PUA ascender + MvSoftwareRenderer PASS\n");
}

} // namespace

int main() {
    test_css_parsers();
    test_canvas_ops_and_bitmap_helpers();
    test_font_registry_and_text_rendering();
    test_software_renderer();
    test_software_renderer_add_blend_parity();
    test_dirty_rect_ring_and_equivalence();
    test_non_empty_bounds_clear_rect_and_sprite_trim_equivalence();
    test_host_nintendo_ext_vector_fallback();
    test_canvas_cow_assign_image_shared();
    test_window_layer_clear_rect_rules();
    test_map017_title_button_anti_washout();
    test_canvas2d_perf_paths_blur_and_pua_ascender();
    std::printf("[TEST] ALL MV RENDER (MODULE B) TESTS PASSED!\n");
    return 0;
}
