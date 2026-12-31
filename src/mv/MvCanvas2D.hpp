#pragma once

#include "mv/MvTypes.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace winter::vfs {
class RpgmvVfs;
} // namespace winter::vfs

namespace winter::mv {

// Shared FreeType font registry for RPG Maker MV Canvas2D text rasterization.
// Resolution priority:
//   1. U+E000..U+E1FF -> dedicated NintendoExt face when present (never shadowed by game fonts);
//      host headless fallback uses 4x4 supersampled vector Switch button icons for U+E0E0..U+E105
//   2. Requested CSS family (comma-separated fallback list supported):
//      - registered game fonts (`GameFont`/`LOLITA`, `setofont`, `cour`, `azuki`, `kaku`/`emoir-kaku`)
//      - missing families marked `prefer_system_cjk` try `cjk_fallback` first, then `GameFont`
//   3. `GameFont` (`LOLITA.ttf`) -> `cjk_fallback` (ChineseSimplified -> ExtChineseSimplified ->
//      Standard) -> first registered slot
class MvFontRegistry {
public:
    struct RasterGlyph {
        int width = 0;
        int height = 0;
        int bearing_x = 0;
        int bearing_y = 0;
        float advance = 0.0f;
        float ascender = 0.0f;
        std::vector<std::uint8_t> alpha; // Tightly packed R8 coverage (width * height)
    };

    MvFontRegistry();
    ~MvFontRegistry();

    MvFontRegistry(const MvFontRegistry&) = delete;
    MvFontRegistry& operator=(const MvFontRegistry&) = delete;

    bool init(std::span<const platform::FontFaceSpan> cjk_fallback = {},
              platform::FontFaceSpan nintendo_ext = {});
    void shutdown();

    bool register_font_memory(std::string_view family_name, std::vector<std::uint8_t> ttf_bytes);
    bool register_font_file(std::string_view family_name, const std::string& host_path);
    // Maps `alias_family` to the same loaded FT_Face as `target_family` (zero RAM duplication).
    bool register_font_alias(std::string_view alias_family, std::string_view target_family);
    bool register_font_from_vfs(std::string_view family_name, const vfs::RpgmvVfs& vfs,
                                std::string_view vfs_path);
    // Pre-registers the Winter Memories standard font chain from a mounted VFS:
    //   - `fonts/LOLITA.ttf`     -> `GameFont` + alias `LOLITA`
    //   - `fonts/setofont.ttf`   -> `setofont` (316 D_TEXT refs)
    //   - `fonts/cour.ttf`       -> `cour` (34 refs / FontLoad)
    //   - `fonts/azuki.ttf`      -> `azuki` (FontLoad)
    //   - `fonts/emoir-kaku.ttf` -> `kaku` + alias `emoir-kaku` (or system CJK fallback if absent)
    // Returns the number of unique font files loaded.
    std::size_t register_standard_vfs_fonts(const vfs::RpgmvVfs& vfs);
    void register_missing_font_fallback(std::string_view family_name,
                                        bool prefer_system_cjk = true);

    [[nodiscard]] bool has_font(std::string_view family_name) const;
    // Checks whether `codepoint` has a non-.notdef glyph. When `allow_fallback` is false, checks
    // only the named family token(s) directly; when true, checks the full resolution chain.
    [[nodiscard]] bool has_glyph(std::string_view family, std::uint32_t codepoint,
                                 bool allow_fallback = false) const;
    [[nodiscard]] std::size_t loaded_face_count() const noexcept;
    [[nodiscard]] bool is_initialized() const noexcept;

    [[nodiscard]] bool rasterize_glyph(std::string_view family, std::uint32_t codepoint,
                                       int pixel_size, bool bold, bool italic,
                                       RasterGlyph& out) const;
    // Zero-copy cached glyph lookup (pointer valid while inside BatchGuard or until next eviction).
    [[nodiscard]] const RasterGlyph* get_cached_glyph(std::string_view family,
                                                      std::uint32_t codepoint,
                                                      int pixel_size, bool bold,
                                                      bool italic) const;
    // Zero-copy cached round-join dilated stroke mask for `radius` (lineWidth * 0.5f).
    [[nodiscard]] const RasterGlyph* get_cached_stroked_glyph(std::string_view family,
                                                              std::uint32_t codepoint,
                                                              int pixel_size, bool bold,
                                                              bool italic, float radius) const;
    [[nodiscard]] float measure_text_width(std::string_view family, std::string_view utf8,
                                           int pixel_size, bool bold, bool italic) const;

    // Keeps cached glyph pointers stable for the duration of a multi-glyph text run.
    class BatchGuard {
    public:
        explicit BatchGuard(const MvFontRegistry* reg) noexcept;
        ~BatchGuard();
        BatchGuard(const BatchGuard&) = delete;
        BatchGuard& operator=(const BatchGuard&) = delete;

    private:
        const MvFontRegistry* reg_ = nullptr;
    };

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

enum class CompositeOp : std::uint8_t {
    SourceOver = 0,
    Copy = 1,
    Lighter = 2,
    Difference = 3,
    Saturation = 4,
    SourceAtop = 5,
    DestinationIn = 6,
};

enum class TextAlign : std::uint8_t { Left = 0, Center = 1, Right = 2 };
enum class TextBaseline : std::uint8_t { Alphabetic = 0, Top = 1, Middle = 2, Bottom = 3 };

struct CanvasGradient {
    float x0 = 0.0f;
    float y0 = 0.0f;
    float x1 = 0.0f;
    float y1 = 0.0f;
    struct Stop {
        float offset = 0.0f;
        rhi::Color4 color{};
    };
    std::vector<Stop> stops;

    void add_color_stop(float offset, rhi::Color4 color);
    [[nodiscard]] rhi::Color4 sample(float x, float y) const noexcept;
};

struct CanvasPaintStyle {
    bool is_gradient = false;
    rhi::Color4 color = rhi::Color4::rgba(0u, 0u, 0u, 255u);
    CanvasGradient gradient;
};

class MvCanvas2D {
public:
    static constexpr int kMaxCanvasDim = 16384;
    static constexpr std::size_t kMaxStateStackDepth = 64u;
    static constexpr std::size_t kDirtyHistoryEpochs = 8u;

    explicit MvCanvas2D(SurfaceId id, int width = 1, int height = 1,
                        const MvFontRegistry* fonts = nullptr,
                        const std::uint64_t* frame_epoch_source = nullptr);

    [[nodiscard]] SurfaceId id() const noexcept { return id_; }
    [[nodiscard]] int width() const noexcept { return width_; }
    [[nodiscard]] int height() const noexcept { return height_; }
    [[nodiscard]] std::uint64_t dirty_gen() const noexcept { return dirty_gen_; }
    void mark_dirty() noexcept { record_dirty_full(); }
    // Advances the per-frame dirty-rect epoch (merges same-epoch writes into one tight MvDirtyRect).
    void begin_frame_epoch() noexcept { ++manual_epoch_; }
    void set_frame_epoch_source(const std::uint64_t* epoch_ptr) noexcept {
        external_epoch_ = epoch_ptr;
    }
    // Strictly const, side-effect-free query of dirty pixels strictly after `prev_gen`.
    // Returns true when `out_rect` covers all mutations since `prev_gen` (empty if unchanged);
    // returns false with full bounds `{0, 0, width_, height_}` when a full upload is required
    // (prev_gen == 0, resize/assign_image/tone/hue/blur/mark_dirty, or > 8 epochs behind).
    [[nodiscard]] bool dirty_rect_since(std::uint64_t prev_gen,
                                        MvDirtyRect& out_rect) const noexcept;
    [[nodiscard]] MvDirtyRect non_empty_bounds() const noexcept { return non_empty_bounds_; }
    void set_font_registry(const MvFontRegistry* fonts) noexcept { fonts_ = fonts; }
    [[nodiscard]] const MvFontRegistry* font_registry() const noexcept { return fonts_; }

    [[nodiscard]] MvSurfaceView view() const noexcept {
        const auto& px = pixels();
        return MvSurfaceView{id_, dirty_gen_, width_, height_, px.data(), this};
    }
    [[nodiscard]] const std::vector<std::uint8_t>& pixels() const noexcept {
        return shared_ro_image_ ? shared_ro_image_->rgba : rgba_;
    }

    // Resizes canvas, clears to transparent black, resets drawing state and increments dirty_gen.
    void resize(int width, int height);
    void assign_image(vfs::RgbaImage&& img);
    void assign_image_copy(const vfs::RgbaImage& img);
    // Zero-copy read-only sharing (COW: detaches to owned `rgba_` automatically on first pixel write).
    void assign_image_shared(std::shared_ptr<const vfs::RgbaImage> img);

    // Pure CSS parsers (#rgb/#rgba/#rrggbb/#rrggbbaa, rgb/rgba, hsl/hsla, named colors).
    [[nodiscard]] static bool parse_css_color(std::string_view css, rhi::Color4& out) noexcept;
    static void parse_css_font(std::string_view css, int& out_px, bool& out_bold,
                               bool& out_italic, std::string& out_family);

    // State stack & drawing style
    void save();
    void restore();
    void set_global_alpha(float a) noexcept;
    [[nodiscard]] float global_alpha() const noexcept { return state_.global_alpha; }
    void set_composite_op(CompositeOp op) noexcept;
    void set_composite_op(std::string_view css_name) noexcept;
    [[nodiscard]] CompositeOp composite_op() const noexcept { return state_.composite; }
    void set_transform(float a, float b, float c, float d, float e, float f) noexcept;
    void set_fill_color(rhi::Color4 c) noexcept;
    void set_fill_color_css(std::string_view css);
    void set_fill_gradient(CanvasGradient grad);
    void set_stroke_color(rhi::Color4 c) noexcept;
    void set_stroke_color_css(std::string_view css);
    void set_line_width(float w) noexcept;
    [[nodiscard]] float line_width() const noexcept { return state_.line_width; }
    void set_font_css(std::string_view css);
    void set_text_align(TextAlign a) noexcept;
    void set_text_align(std::string_view css) noexcept;
    void set_text_baseline(TextBaseline b) noexcept;
    void set_text_baseline(std::string_view css) noexcept;

    // Geometry, paths & clipping
    void clear_rect(float x, float y, float w, float h);
    void fill_rect(float x, float y, float w, float h);
    void stroke_rect(float x, float y, float w, float h);
    void begin_path();
    void close_path();
    void move_to(float x, float y);
    void line_to(float x, float y);
    void rect(float x, float y, float w, float h);
    void arc(float cx, float cy, float r, float start_rad, float end_rad, bool ccw = false);
    void clip();
    void fill();
    void stroke();

    // Image blitting (supports scaling, sub-rect cropping, all 7 CompositeOps, globalAlpha, self-blit)
    void draw_image(const MvCanvas2D& src, float sx, float sy, float sw, float sh,
                    float dx, float dy, float dw, float dh, bool smooth = true);

    // Text measurement & rendering (maxWidth horizontal squeeze + round-join strokeText)
    [[nodiscard]] float measure_text_width(std::string_view utf8) const;
    void fill_text(std::string_view utf8, float x, float y, float max_width = 0.0f);
    void stroke_text(std::string_view utf8, float x, float y, float max_width = 0.0f);

    // Direct pixel access & MV Bitmap helpers
    [[nodiscard]] std::uint8_t get_alpha_pixel(int x, int y) const noexcept;
    [[nodiscard]] rhi::Color4 get_pixel(int x, int y) const noexcept;
    void get_image_data(int x, int y, int w, int h, std::vector<std::uint8_t>& out_rgba) const;
    void put_image_data(int dx, int dy, int w, int h, std::span<const std::uint8_t> rgba);
    void adjust_tone(int r, int g, int b);
    void rotate_hue(int offset_deg);
    void blur();

    // DataURL export (PNG / JPEG)
    [[nodiscard]] bool to_data_url(std::string_view mime, int jpeg_quality,
                                   std::string& out_url, std::string& err) const;

private:
    struct State {
        float global_alpha = 1.0f;
        CompositeOp composite = CompositeOp::SourceOver;
        float mat[6]{1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f}; // a, b, c, d, e, f
        CanvasPaintStyle fill_style{};
        CanvasPaintStyle stroke_style{};
        float line_width = 1.0f;
        int font_px = 16;
        bool font_bold = false;
        bool font_italic = false;
        std::string font_family = "GameFont";
        TextAlign text_align = TextAlign::Left;
        TextBaseline text_baseline = TextBaseline::Alphabetic;
        bool clip_enabled = false;
        rhi::RectF clip_rect{};
    };

    struct PathPt {
        float x = 0.0f;
        float y = 0.0f;
    };

    struct Subpath {
        std::vector<PathPt> pts;
        bool closed = false;
    };

    struct PureCircle {
        bool valid = false;
        float cx = 0.0f;
        float cy = 0.0f;
        float r = 0.0f;
    };

    struct DirtyEpochEntry {
        std::uint64_t epoch_id = 0u;
        std::uint64_t prev_gen = 0u; // dirty_gen_ immediately before this epoch's first write
        std::uint64_t gen_hi = 0u;   // latest dirty_gen_ after writes in this epoch
        MvDirtyRect rect{};
        bool full = false;
    };

    [[nodiscard]] std::uint64_t effective_epoch() const noexcept {
        return (external_epoch_ ? *external_epoch_ : 0u) + manual_epoch_;
    }
    void record_dirty_rect(int x, int y, int w, int h) noexcept;
    void record_dirty_full() noexcept;
    void expand_non_empty_bounds(int x0, int y0, int x1, int y1) noexcept;
    void scan_non_empty_bounds() noexcept;
    void ensure_mutable_rgba();

    void reset_state_and_path();
    void transform_pt(float x, float y, float& out_x, float& out_y) const noexcept;
    bool is_identity_or_translate() const noexcept;
    void compute_clipped_bounds(int& out_x0, int& out_y0, int& out_x1, int& out_y1) const noexcept;
    void blend_pixel_unchecked(int x, int y, float sr, float sg, float sb, float sa) noexcept;
    rhi::Color4 eval_paint(const CanvasPaintStyle& style, float x, float y) const noexcept;
    void stroke_subpaths(const std::vector<Subpath>& paths);
    void render_text_internal(std::string_view utf8, float x, float y, float max_width,
                              bool is_stroke);

    SurfaceId id_ = 0u;
    int width_ = 1;
    int height_ = 1;
    std::uint64_t dirty_gen_ = 1u;
    std::uint64_t manual_epoch_ = 0u;
    const std::uint64_t* external_epoch_ = nullptr;
    std::array<DirtyEpochEntry, kDirtyHistoryEpochs> dirty_ring_{};
    std::size_t dirty_ring_head_ = 0u;
    std::size_t dirty_ring_count_ = 0u;
    const MvFontRegistry* fonts_ = nullptr;
    std::shared_ptr<const vfs::RgbaImage> shared_ro_image_;
    std::vector<std::uint8_t> rgba_;
    MvDirtyRect non_empty_bounds_{};

    State state_{};
    std::vector<State> state_stack_;
    std::vector<Subpath> subpaths_;
    PureCircle pure_circle_{};
};

} // namespace winter::mv
