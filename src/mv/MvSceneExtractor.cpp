#include "mv/MvSceneExtractor.hpp"

#include "mv/MvCanvas2D.hpp"
#include "mv/MvPixiBridge.hpp"
#include "mv/MvTilemap.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

namespace winter::mv {

namespace {

constexpr int kMaxSceneDepth = 48;

struct JsVal {
    JSContext* ctx = nullptr;
    JSValue v = JS_UNDEFINED;

    JsVal(JSContext* c, JSValue val) noexcept : ctx(c), v(val) {}
    ~JsVal() {
        if (ctx) JS_FreeValue(ctx, v);
    }
    JsVal(const JsVal&) = delete;
    JsVal& operator=(const JsVal&) = delete;
};

double get_num(JSContext* ctx, JSValueConst obj, JSAtom atom, double def = 0.0) noexcept {
    if (!JS_IsObject(obj)) return def;
    JSValue v = JS_GetProperty(ctx, obj, atom);
    double out = def;
    if (!JS_IsUndefined(v) && !JS_IsNull(v)) {
        double tmp = def;
        if (JS_ToFloat64(ctx, &tmp, v) == 0 && std::isfinite(tmp)) out = tmp;
    }
    JS_FreeValue(ctx, v);
    return out;
}

bool get_bool(JSContext* ctx, JSValueConst obj, JSAtom atom, bool def = false) noexcept {
    if (!JS_IsObject(obj)) return def;
    JSValue v = JS_GetProperty(ctx, obj, atom);
    bool out = def;
    if (!JS_IsUndefined(v)) out = (JS_ToBool(ctx, v) > 0);
    JS_FreeValue(ctx, v);
    return out;
}

int get_int(JSContext* ctx, JSValueConst obj, JSAtom atom, int def = 0) noexcept {
    if (!JS_IsObject(obj)) return def;
    JSValue v = JS_GetProperty(ctx, obj, atom);
    int32_t out = def;
    if (!JS_IsUndefined(v) && !JS_IsNull(v)) {
        int32_t tmp = def;
        if (JS_ToInt32(ctx, &tmp, v) == 0) out = tmp;
    }
    JS_FreeValue(ctx, v);
    return static_cast<int>(out);
}

std::string get_str(JSContext* ctx, JSValueConst obj, JSAtom atom) {
    if (!JS_IsObject(obj)) return {};
    JSValue v = JS_GetProperty(ctx, obj, atom);
    std::string out;
    if (JS_IsString(v)) {
        if (const char* s = JS_ToCString(ctx, v)) {
            out = s;
            JS_FreeCString(ctx, s);
        }
    }
    JS_FreeValue(ctx, v);
    return out;
}

struct Affine2D {
    float a = 1.0f;
    float b = 0.0f;
    float c = 0.0f;
    float d = 1.0f;
    float tx = 0.0f;
    float ty = 0.0f;

    void apply(float x, float y, float& ox, float& oy) const noexcept {
        ox = a * x + c * y + tx;
        oy = b * x + d * y + ty;
    }
};

Affine2D read_world_transform(JSContext* ctx, const MvInternedAtoms& A,
                              JSValueConst node) noexcept {
    Affine2D m{};
    JsVal wt(ctx, JS_GetProperty(ctx, node, A.worldTransform));
    if (JS_IsObject(wt.v)) {
        m.a  = static_cast<float>(get_num(ctx, wt.v, A.a, 1.0));
        m.b  = static_cast<float>(get_num(ctx, wt.v, A.b, 0.0));
        m.c  = static_cast<float>(get_num(ctx, wt.v, A.c, 0.0));
        m.d  = static_cast<float>(get_num(ctx, wt.v, A.d, 1.0));
        m.tx = static_cast<float>(get_num(ctx, wt.v, A.tx, 0.0));
        m.ty = static_cast<float>(get_num(ctx, wt.v, A.ty, 0.0));
    }
    return m;
}

MvBlendMode to_blend(int bm) noexcept {
    switch (bm) {
    case 1: return MvBlendMode::Add;
    case 2: return MvBlendMode::Multiply;
    case 3: return MvBlendMode::Screen;
    default: return MvBlendMode::Normal;
    }
}

bool is_identity_matrix(const MvColorMatrix& m) noexcept {
    const MvColorMatrix id = MvColorMatrix::identity();
    for (int i = 0; i < 20; ++i) {
        if (std::fabs(m.m[i] - id.m[i]) > 1e-4f) return false;
    }
    return true;
}

bool ascii_contains_ci(std::string_view hay, std::string_view needle) noexcept {
    if (needle.empty() || hay.size() < needle.size()) return false;
    auto low = [](char c) noexcept {
        return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    };
    for (std::size_t i = 0u; i + needle.size() <= hay.size(); ++i) {
        bool ok = true;
        for (std::size_t j = 0u; j < needle.size(); ++j) {
            if (low(hay[i + j]) != low(needle[j])) {
                ok = false;
                break;
            }
        }
        if (ok) return true;
    }
    return false;
}

int read_array_i32_at(JSContext* ctx, JSValueConst arr, int idx) noexcept {
    JSValue e = JS_GetPropertyUint32(ctx, arr, static_cast<std::uint32_t>(idx));
    int32_t v = 0;
    if (JS_ToInt32(ctx, &v, e) != 0) v = 0;
    JS_FreeValue(ctx, e);
    return static_cast<int>(v);
}

int compute_tile_sample_hash(JSContext* ctx, JSValueConst md, int md_len,
                             JSValueConst fl, int fl_len) noexcept {
    std::uint32_t h = 2166136261u;
    auto mix = [&](int val) noexcept {
        h ^= static_cast<std::uint32_t>(val);
        h *= 16777619u;
    };
    if (JS_IsArray(md) && md_len > 0) {
        mix(read_array_i32_at(ctx, md, 0));
        mix(read_array_i32_at(ctx, md, md_len / 2));
        mix(read_array_i32_at(ctx, md, md_len - 1));
    }
    if (JS_IsArray(fl) && fl_len > 0) {
        mix(read_array_i32_at(ctx, fl, 0));
        mix(read_array_i32_at(ctx, fl, fl_len / 2));
        mix(read_array_i32_at(ctx, fl, fl_len - 1));
    }
    return static_cast<int>(h);
}

struct ExtractCtx {
    MvPixiBridge& bridge;
    JSContext* ctx = nullptr;
    const MvInternedAtoms& A;
    MvRenderFrame& frame;
    int current_map_id = -1;

    SurfaceId register_surface_from_source(JSValueConst src) {
        const SurfaceId id = bridge.surface_id_from_js(src);
        if (id == 0u) return 0u;
        const MvCanvas2D* canvas = bridge.find_surface(id);
        if (!canvas || canvas->width() <= 0 || canvas->height() <= 0) return 0u;
        if (!frame.surfaces.contains(id)) {
            frame.surfaces.insert_or_assign(id, canvas->view());
        }
        return id;
    }

    SurfaceId register_surface_from_bitmap(JSValueConst bmp, int* out_w = nullptr, int* out_h = nullptr) {
        if (!JS_IsObject(bmp)) return 0u;
        JsVal bt(ctx, JS_GetProperty(ctx, bmp, A._baseTexture));
        if (!JS_IsObject(bt.v)) {
            JSValue bt2 = JS_GetProperty(ctx, bmp, A.baseTexture);
            JS_FreeValue(ctx, bt.v);
            bt.v = bt2;
        }
        if (!JS_IsObject(bt.v)) return 0u;
        JsVal src(ctx, JS_GetProperty(ctx, bt.v, A.source));
        const SurfaceId id = register_surface_from_source(src.v);
        if (id != 0u) {
            if (const MvCanvas2D* c = bridge.find_surface(id)) {
                if (out_w) *out_w = c->width();
                if (out_h) *out_h = c->height();
            }
        }
        return id;
    }

    bool extract_filter_matrix(JSValueConst node, MvColorMatrix& out_mat, float& out_mix) {
        JsVal filters(ctx, JS_GetProperty(ctx, node, A.filters));
        if (!JS_IsArray(filters.v)) return false;
        const int len = get_int(ctx, filters.v, A.length, 0);
        if (len <= 0) return false;

        MvColorMatrix acc = MvColorMatrix::identity();
        float mix = 1.0f;
        bool has_any = false;
        for (int i = 0; i < len; ++i) {
            JsVal f(ctx, JS_GetPropertyUint32(ctx, filters.v, static_cast<std::uint32_t>(i)));
            if (!JS_IsObject(f.v)) continue;
            if (!get_bool(ctx, f.v, A.enabled, true)) continue;
            if (get_bool(ctx, f.v, A.isVoid, false)) continue;
            JsVal mat(ctx, JS_GetProperty(ctx, f.v, A.matrix));
            if (!JS_IsArray(mat.v)) continue;
            if (get_int(ctx, mat.v, A.length, 0) < 20) continue;
            MvColorMatrix cur{};
            for (int k = 0; k < 20; ++k) {
                JsVal e(ctx, JS_GetPropertyUint32(ctx, mat.v, static_cast<std::uint32_t>(k)));
                double val = (k % 6 == 0) ? 1.0 : 0.0;
                if (JS_ToFloat64(ctx, &val, e.v) == 0 && std::isfinite(val)) {
                    cur.m[k] = static_cast<float>(val);
                }
            }
            const float f_alpha = static_cast<float>(std::clamp(get_num(ctx, f.v, A.alpha, 1.0), 0.0, 1.0));
            if (!is_identity_matrix(cur) && f_alpha > 1e-4f) {
                acc = has_any ? MvColorMatrix::multiply(cur, acc) : cur;
                mix = has_any ? (mix * f_alpha) : f_alpha;
                has_any = true;
            }
        }
        if (!has_any || is_identity_matrix(acc)) return false;
        out_mat = acc;
        out_mix = mix;
        return true;
    }

    void emit_zlayer(JSValueConst zlayer) {
        JsVal tm(ctx, JS_GetProperty(ctx, zlayer, A.tilemap));
        if (!JS_IsObject(tm.v)) return;
        const int z_idx = get_int(ctx, zlayer, A._winterTileZ, 0);
        const bool upper = (z_idx >= 4);

        MvTilemap::Params p{};
        p.tile_width = get_int(ctx, tm.v, A._tileWidth, 48);
        p.tile_height = get_int(ctx, tm.v, A._tileHeight, 48);
        p.map_width = get_int(ctx, tm.v, A._mapWidth, 0);
        p.map_height = get_int(ctx, tm.v, A._mapHeight, 0);
        p.view_width = get_int(ctx, tm.v, A._width, frame.width);
        p.view_height = get_int(ctx, tm.v, A._height, frame.height);
        p.animation_frame = get_int(ctx, tm.v, A.animationFrame, 0);
        p.horizontal_wrap = get_bool(ctx, tm.v, A.horizontalWrap, false);
        p.vertical_wrap = get_bool(ctx, tm.v, A.verticalWrap, false);

        {
            JsVal orig(ctx, JS_GetProperty(ctx, tm.v, A.origin));
            p.origin_x = static_cast<float>(get_num(ctx, orig.v, A.x, 0.0));
            p.origin_y = static_cast<float>(get_num(ctx, orig.v, A.y, 0.0));
        }

        const Affine2D wt = read_world_transform(ctx, A, tm.v);
        p.world_a = wt.a;
        p.world_b = wt.b;
        p.world_c = wt.c;
        p.world_d = wt.d;
        p.world_tx = wt.tx;
        p.world_ty = wt.ty;
        p.world_alpha = static_cast<float>(std::clamp(get_num(ctx, tm.v, A.worldAlpha, 1.0), 0.0, 1.0));

        // Tileset bitmaps [0..8]
        {
            JsVal bmps(ctx, JS_GetProperty(ctx, tm.v, A.bitmaps));
            if (JS_IsArray(bmps.v)) {
                const int n = std::min<int>(get_int(ctx, bmps.v, A.length, 0),
                                            static_cast<int>(MvTilemap::kTilesetSlotCount));
                for (int i = 0; i < n; ++i) {
                    JsVal b(ctx, JS_GetPropertyUint32(ctx, bmps.v, static_cast<std::uint32_t>(i)));
                    int w = 0, h = 0;
                    const SurfaceId sid = register_surface_from_bitmap(b.v, &w, &h);
                    p.tilesets[static_cast<std::size_t>(i)] = MvTilemap::TilesetSlot{sid, w, h};
                }
            }
        }

        // Static C++ Tilemap `_mapData` & `flags` cache (reused across frames and ZLayer 0 / 4).
        JsVal md(ctx, JS_GetProperty(ctx, tm.v, A._mapData));
        JsVal fl(ctx, JS_GetProperty(ctx, tm.v, A.flags));
        const int md_len = JS_IsArray(md.v) ? get_int(ctx, md.v, A.length, 0) : 0;
        const int fl_len =
            JS_IsArray(fl.v) ? std::min(get_int(ctx, fl.v, A.length, 0), MvTilemap::kTileIdMax) : 0;
        const void* md_ptr = JS_IsArray(md.v) ? JS_VALUE_GET_PTR(md.v) : nullptr;
        const void* fl_ptr = JS_IsArray(fl.v) ? JS_VALUE_GET_PTR(fl.v) : nullptr;
        const int sample_hash = compute_tile_sample_hash(ctx, md.v, md_len, fl.v, fl_len);

        TilemapDataCache& cache = bridge.tilemap_cache();
        const bool cache_hit = (cache.map_id == current_map_id) &&
                               (cache.map_width == p.map_width) &&
                               (cache.map_height == p.map_height) &&
                               (cache.map_data_ptr == md_ptr) &&
                               (cache.map_data_len == md_len) &&
                               (cache.flags_ptr == fl_ptr) &&
                               (cache.flags_len == fl_len) &&
                               (cache.sample_hash == sample_hash);
        if (!cache_hit) {
            cache.map_id = current_map_id;
            cache.map_width = p.map_width;
            cache.map_height = p.map_height;
            cache.map_data_ptr = md_ptr;
            cache.map_data_len = md_len;
            cache.flags_ptr = fl_ptr;
            cache.flags_len = fl_len;
            cache.sample_hash = sample_hash;

            cache.map_data.clear();
            if (JS_IsArray(md.v) && md_len > 0 && md_len <= 1024 * 1024) {
                cache.map_data.resize(static_cast<std::size_t>(md_len), 0);
                for (int i = 0; i < md_len; ++i) {
                    JsVal e(ctx, JS_GetPropertyUint32(ctx, md.v, static_cast<std::uint32_t>(i)));
                    int32_t v = 0;
                    if (JS_ToInt32(ctx, &v, e.v) == 0) {
                        cache.map_data[static_cast<std::size_t>(i)] = static_cast<int>(v);
                    }
                }
            }
            cache.flags.clear();
            if (JS_IsArray(fl.v) && fl_len > 0) {
                cache.flags.resize(static_cast<std::size_t>(fl_len), 0);
                for (int i = 0; i < fl_len; ++i) {
                    JsVal e(ctx, JS_GetPropertyUint32(ctx, fl.v, static_cast<std::uint32_t>(i)));
                    int32_t v = 0;
                    if (JS_ToInt32(ctx, &v, e.v) == 0) {
                        cache.flags[static_cast<std::size_t>(i)] = static_cast<int>(v);
                    }
                }
            }
        }

        p.map_data = cache.map_data;
        p.flags = cache.flags;
        MvTilemap::emit_layer(p, upper, frame.commands);
    }

    void emit_graphics(JSValueConst node, float world_alpha) {
        JsVal rects(ctx, JS_GetProperty(ctx, node, A._rects));
        if (!JS_IsArray(rects.v)) return;
        const int n = get_int(ctx, rects.v, A.length, 0);
        if (n <= 0) return;
        const Affine2D wt = read_world_transform(ctx, A, node);
        const float min_x = -32.0f;
        const float min_y = -32.0f;
        const float max_x = static_cast<float>(frame.width) + 32.0f;
        const float max_y = static_cast<float>(frame.height) + 32.0f;

        for (int i = 0; i < n; ++i) {
            JsVal r(ctx, JS_GetPropertyUint32(ctx, rects.v, static_cast<std::uint32_t>(i)));
            if (!JS_IsObject(r.v)) continue;
            const float x = static_cast<float>(get_num(ctx, r.v, A.x, 0.0));
            const float y = static_cast<float>(get_num(ctx, r.v, A.y, 0.0));
            const float w = static_cast<float>(get_num(ctx, r.v, A.w, 0.0));
            const float h = static_cast<float>(get_num(ctx, r.v, A.h, 0.0));
            if (w <= 0.0f || h <= 0.0f) continue;
            const std::uint32_t rgb = static_cast<std::uint32_t>(get_int(ctx, r.v, A.color, 0));
            const float ra = static_cast<float>(std::clamp(get_num(ctx, r.v, A.alpha, 1.0), 0.0, 1.0));
            const float a = std::clamp(world_alpha * ra, 0.0f, 1.0f);
            if (a <= 0.0f) continue;

            MvDrawCmd cmd{};
            cmd.kind = MvDrawCmdKind::Quad;
            cmd.shader = MvShaderKind::Quad;
            cmd.blend = to_blend(get_int(ctx, node, A.blendMode, 0));
            cmd.sampler = MvSamplerMode::Nearest;
            cmd.is_solid = true;

            wt.apply(x, y, cmd.pos_xy[0], cmd.pos_xy[1]);
            wt.apply(x + w, y, cmd.pos_xy[2], cmd.pos_xy[3]);
            wt.apply(x + w, y + h, cmd.pos_xy[4], cmd.pos_xy[5]);
            wt.apply(x, y + h, cmd.pos_xy[6], cmd.pos_xy[7]);

            // Clamp huge ScreenSprite bounds (-50000..50000) to framebuffer neighbourhood.
            if (std::fabs(wt.b) < 1e-4f && std::fabs(wt.c) < 1e-4f) {
                for (int k = 0; k < 4; ++k) {
                    cmd.pos_xy[k * 2 + 0] = std::clamp(cmd.pos_xy[k * 2 + 0], min_x, max_x);
                    cmd.pos_xy[k * 2 + 1] = std::clamp(cmd.pos_xy[k * 2 + 1], min_y, max_y);
                }
            }

            cmd.color = rhi::Color4::rgba(
                static_cast<std::uint8_t>((rgb >> 16) & 0xFFu),
                static_cast<std::uint8_t>((rgb >> 8) & 0xFFu),
                static_cast<std::uint8_t>(rgb & 0xFFu),
                static_cast<std::uint8_t>(a * 255.0f + 0.5f));
            frame.commands.push_back(cmd);
        }
    }

    void emit_tiling_sprite(JSValueConst node, float world_alpha) {
        if (world_alpha <= 0.0f) return;
        const float w = static_cast<float>(get_num(ctx, node, A._width, get_num(ctx, node, A.width, 0.0)));
        const float h = static_cast<float>(get_num(ctx, node, A._height, get_num(ctx, node, A.height, 0.0)));
        if (w <= 0.0f || h <= 0.0f) return;

        JsVal tex(ctx, JS_GetProperty(ctx, node, A.texture));
        if (!JS_IsObject(tex.v)) return;
        JsVal bt(ctx, JS_GetProperty(ctx, tex.v, A.baseTexture));
        if (!JS_IsObject(bt.v)) return;
        JsVal src(ctx, JS_GetProperty(ctx, bt.v, A.source));
        const SurfaceId sid = register_surface_from_source(src.v);
        if (sid == 0u) return;
        const MvCanvas2D* canvas = bridge.find_surface(sid);
        if (!canvas || canvas->width() <= 0 || canvas->height() <= 0) return;

        const float bw = static_cast<float>(canvas->width());
        const float bh = static_cast<float>(canvas->height());
        JsVal tp(ctx, JS_GetProperty(ctx, node, A.tilePosition));
        JsVal ts(ctx, JS_GetProperty(ctx, node, A.tileScale));
        const float tpx = static_cast<float>(get_num(ctx, tp.v, A.x, 0.0));
        const float tpy = static_cast<float>(get_num(ctx, tp.v, A.y, 0.0));
        float tsx = static_cast<float>(get_num(ctx, ts.v, A.x, 1.0));
        float tsy = static_cast<float>(get_num(ctx, ts.v, A.y, 1.0));
        if (std::fabs(tsx) < 1e-4f) tsx = 1.0f;
        if (std::fabs(tsy) < 1e-4f) tsy = 1.0f;

        JsVal anc(ctx, JS_GetProperty(ctx, node, A.anchor));
        const float ax = static_cast<float>(get_num(ctx, anc.v, A.x, 0.0));
        const float ay = static_cast<float>(get_num(ctx, anc.v, A.y, 0.0));
        const float lx0 = -ax * w;
        const float ly0 = -ay * h;
        const float lx1 = lx0 + w;
        const float ly1 = ly0 + h;

        const Affine2D wt = read_world_transform(ctx, A, node);
        const std::uint32_t tint = static_cast<std::uint32_t>(get_int(ctx, node, A.tint, 0xFFFFFF));

        MvDrawCmd cmd{};
        cmd.kind = MvDrawCmdKind::Quad;
        cmd.shader = MvShaderKind::Quad;
        cmd.blend = to_blend(get_int(ctx, node, A.blendMode, 0));
        cmd.sampler = MvSamplerMode::Linear; // Parallaxes, MOG_Weather_EX & BMSP_MapFog always Linear
        cmd.surface = sid;
        cmd.is_solid = false;
        cmd.uv_repeat = true;

        wt.apply(lx0, ly0, cmd.pos_xy[0], cmd.pos_xy[1]);
        wt.apply(lx1, ly0, cmd.pos_xy[2], cmd.pos_xy[3]);
        wt.apply(lx1, ly1, cmd.pos_xy[4], cmd.pos_xy[5]);
        wt.apply(lx0, ly1, cmd.pos_xy[6], cmd.pos_xy[7]);

        const float u0 = -tpx / (bw * tsx);
        const float v0 = -tpy / (bh * tsy);
        const float u1 = (w - tpx) / (bw * tsx);
        const float v1 = (h - tpy) / (bh * tsy);
        cmd.uv_xy[0] = u0; cmd.uv_xy[1] = v0;
        cmd.uv_xy[2] = u1; cmd.uv_xy[3] = v0;
        cmd.uv_xy[4] = u1; cmd.uv_xy[5] = v1;
        cmd.uv_xy[6] = u0; cmd.uv_xy[7] = v1;
        cmd.uv_clamp[0] = 0.0f; cmd.uv_clamp[1] = 0.0f;
        cmd.uv_clamp[2] = 1.0f; cmd.uv_clamp[3] = 1.0f;

        cmd.color = rhi::Color4::rgba(
            static_cast<std::uint8_t>((tint >> 16) & 0xFFu),
            static_cast<std::uint8_t>((tint >> 8) & 0xFFu),
            static_cast<std::uint8_t>(tint & 0xFFu),
            static_cast<std::uint8_t>(std::clamp(world_alpha, 0.0f, 1.0f) * 255.0f + 0.5f));
        frame.commands.push_back(cmd);
    }

    MvSamplerMode choose_sprite_sampler(JSValueConst node, JSValueConst bt,
                                        JSValueConst bmp, bool in_window) {
        // Explicit pixel-art layers -> Nearest (Red Line #5)
        {
            JsVal ch(ctx, JS_GetProperty(ctx, node, A._character));
            if (JS_IsObject(ch.v)) return MvSamplerMode::Nearest;
        }
        // Cached per-Bitmap/BaseTexture sampler tag (1=Nearest, 2=Linear, 3=NoUrl) avoids
        // per-frame std::string allocation and _url substring scanning.
        if (JS_IsObject(bmp)) {
            int tag = get_int(ctx, bmp, A._winterSampler, 0);
            if (tag == 1) return MvSamplerMode::Nearest;
            if (tag == 2) return MvSamplerMode::Linear;
            if (tag == 0) {
                JsVal uv(ctx, JS_GetProperty(ctx, bmp, A._url));
                if (JS_IsString(uv.v)) {
                    std::size_t ulen = 0u;
                    const char* ustr = JS_ToCStringLen(ctx, &ulen, uv.v);
                    if (ustr && ulen > 0u) {
                        const std::string_view sv(ustr, ulen);
                        if (ascii_contains_ci(sv, "img/characters/") ||
                            ascii_contains_ci(sv, "img/tilesets/") ||
                            ascii_contains_ci(sv, "iconset")) {
                            tag = 1;
                        } else if (ascii_contains_ci(sv, "img/pictures/") ||
                                   ascii_contains_ci(sv, "img/titles") ||
                                   ascii_contains_ci(sv, "img/parallaxes/") ||
                                   ascii_contains_ci(sv, "img/weather/") ||
                                   ascii_contains_ci(sv, "img/fogs/") ||
                                   ascii_contains_ci(sv, "img/animations/") ||
                                   ascii_contains_ci(sv, "img/faces/")) {
                            tag = 2;
                        } else {
                            tag = 3;
                        }
                        JS_FreeCString(ctx, ustr);
                    } else {
                        if (ustr) JS_FreeCString(ctx, ustr);
                        tag = 3;
                    }
                    JS_SetProperty(ctx, bmp, A._winterSampler, JS_NewInt32(ctx, tag));
                    if (tag == 1) return MvSamplerMode::Nearest;
                    if (tag == 2) return MvSamplerMode::Linear;
                }
            }
        } else if (JS_IsObject(bt)) {
            const int btag = get_int(ctx, bt, A._winterSampler, 0);
            if (btag == 1) return MvSamplerMode::Nearest;
            if (btag == 2) return MvSamplerMode::Linear;
        }
        // Windows (baked text, frames, cursors) and DText pictures -> Linear
        if (in_window) return MvSamplerMode::Linear;
        if (get_int(ctx, node, A._pictureId, 0) > 0) return MvSamplerMode::Linear;
        const int sm = get_int(ctx, bt, A.scaleMode, 0);
        return (sm == 1) ? MvSamplerMode::Nearest : MvSamplerMode::Linear;
    }

    void emit_sprite(JSValueConst node, float world_alpha, bool in_window) {
        if (world_alpha <= 0.0f) return;
        JsVal bmp(ctx, JS_GetProperty(ctx, node, A._bitmap));
        JsVal tex(ctx, JS_GetProperty(ctx, node, A.texture));
        if (!JS_IsObject(tex.v)) return;
        JsVal frm(ctx, JS_GetProperty(ctx, tex.v, A.frame));
        if (!JS_IsObject(frm.v)) return;
        const float fx = static_cast<float>(get_num(ctx, frm.v, A.x, 0.0));
        const float fy = static_cast<float>(get_num(ctx, frm.v, A.y, 0.0));
        const float fw = static_cast<float>(get_num(ctx, frm.v, A.width, 0.0));
        const float fh = static_cast<float>(get_num(ctx, frm.v, A.height, 0.0));
        if (fw <= 0.0f || fh <= 0.0f) return;

        JsVal bt(ctx, JS_GetProperty(ctx, tex.v, A.baseTexture));
        if (!JS_IsObject(bt.v)) return;
        JsVal src(ctx, JS_GetProperty(ctx, bt.v, A.source));
        const SurfaceId sid = register_surface_from_source(src.v);
        if (sid == 0u) return;
        const MvCanvas2D* canvas = bridge.find_surface(sid);
        if (!canvas || canvas->width() <= 0 || canvas->height() <= 0) return;

        const float bw = static_cast<float>(canvas->width());
        const float bh = static_cast<float>(canvas->height());
        const MvBlendMode blend = to_blend(get_int(ctx, node, A.blendMode, 0));

        // 1px-padded transparent margin trimming (skip for Multiply blend).
        float ix0 = fx;
        float iy0 = fy;
        float ix1 = fx + fw;
        float iy1 = fy + fh;
        if (blend != MvBlendMode::Multiply) {
            const MvDirtyRect nb = canvas->non_empty_bounds();
            if (nb.empty()) return;
            const float bx0 = static_cast<float>(std::max(0, nb.x - 1));
            const float by0 = static_cast<float>(std::max(0, nb.y - 1));
            const float bx1 = static_cast<float>(std::min(canvas->width(), nb.x + nb.w + 1));
            const float by1 = static_cast<float>(std::min(canvas->height(), nb.y + nb.h + 1));
            ix0 = std::max(fx, bx0);
            iy0 = std::max(fy, by0);
            ix1 = std::min(fx + fw, bx1);
            iy1 = std::min(fy + fh, by1);
            if (ix0 >= ix1 || iy0 >= iy1) return;
        }

        JsVal anc(ctx, JS_GetProperty(ctx, node, A.anchor));
        const float ax = static_cast<float>(get_num(ctx, anc.v, A.x, 0.0));
        const float ay = static_cast<float>(get_num(ctx, anc.v, A.y, 0.0));
        const float lx0 = -ax * fw;
        const float ly0 = -ay * fh;
        const float tlx0 = lx0 + (ix0 - fx);
        const float tly0 = ly0 + (iy0 - fy);
        const float tlx1 = lx0 + (ix1 - fx);
        const float tly1 = ly0 + (iy1 - fy);

        const Affine2D wt = read_world_transform(ctx, A, node);
        const std::uint32_t tint = static_cast<std::uint32_t>(get_int(ctx, node, A.tint, 0xFFFFFF));

        MvDrawCmd cmd{};
        cmd.kind = MvDrawCmdKind::Quad;
        cmd.shader = MvShaderKind::Quad;
        cmd.blend = blend;
        cmd.sampler = choose_sprite_sampler(node, bt.v, bmp.v, in_window);
        cmd.surface = sid;
        cmd.is_solid = false;

        wt.apply(tlx0, tly0, cmd.pos_xy[0], cmd.pos_xy[1]);
        wt.apply(tlx1, tly0, cmd.pos_xy[2], cmd.pos_xy[3]);
        wt.apply(tlx1, tly1, cmd.pos_xy[4], cmd.pos_xy[5]);
        wt.apply(tlx0, tly1, cmd.pos_xy[6], cmd.pos_xy[7]);

        const float inv_w = 1.0f / bw;
        const float inv_h = 1.0f / bh;
        const float u0 = ix0 * inv_w;
        const float v0 = iy0 * inv_h;
        const float u1 = ix1 * inv_w;
        const float v1 = iy1 * inv_h;
        cmd.uv_xy[0] = u0; cmd.uv_xy[1] = v0;
        cmd.uv_xy[2] = u1; cmd.uv_xy[3] = v0;
        cmd.uv_xy[4] = u1; cmd.uv_xy[5] = v1;
        cmd.uv_xy[6] = u0; cmd.uv_xy[7] = v1;

        // Full-image original frames keep canonical uv_clamp = {0, 0, 1, 1} to preserve Deko3D MvQuad
        // batching; atlas sub-rects keep original frame half-texel uv_clamp to prevent cell bleed.
        if (fx == 0.0f && fy == 0.0f && fw == bw && fh == bh) {
            cmd.uv_clamp[0] = 0.0f;
            cmd.uv_clamp[1] = 0.0f;
            cmd.uv_clamp[2] = 1.0f;
            cmd.uv_clamp[3] = 1.0f;
        } else {
            const float orig_u0 = fx * inv_w;
            const float orig_v0 = fy * inv_h;
            const float orig_u1 = (fx + fw) * inv_w;
            const float orig_v1 = (fy + fh) * inv_h;
            const float hu = 0.5f * inv_w;
            const float hv = 0.5f * inv_h;
            cmd.uv_clamp[0] = std::min(orig_u0 + hu, orig_u1);
            cmd.uv_clamp[1] = std::min(orig_v0 + hv, orig_v1);
            cmd.uv_clamp[2] = std::max(orig_u1 - hu, orig_u0);
            cmd.uv_clamp[3] = std::max(orig_v1 - hv, orig_v0);
        }

        cmd.color = rhi::Color4::rgba(
            static_cast<std::uint8_t>((tint >> 16) & 0xFFu),
            static_cast<std::uint8_t>((tint >> 8) & 0xFFu),
            static_cast<std::uint8_t>(tint & 0xFFu),
            static_cast<std::uint8_t>(std::clamp(world_alpha, 0.0f, 1.0f) * 255.0f + 0.5f));

        // Fast-path: MV sprites tracked with _hasToneOrBlend === false skip 10 array property reads.
        bool check_tone = true;
        {
            JsVal htb(ctx, JS_GetProperty(ctx, node, A._hasToneOrBlend));
            if (JS_IsBool(htb.v) && !JS_ToBool(ctx, htb.v)) {
                check_tone = false;
            }
        }
        if (check_tone) {
            JsVal ct(ctx, JS_GetProperty(ctx, node, A._colorTone));
            if (JS_IsArray(ct.v) && get_int(ctx, ct.v, A.length, 0) >= 4) {
                for (int k = 0; k < 4; ++k) {
                    JsVal e(ctx, JS_GetPropertyUint32(ctx, ct.v, static_cast<std::uint32_t>(k)));
                    double v = 0.0;
                    if (JS_ToFloat64(ctx, &v, e.v) == 0 && std::isfinite(v)) {
                        const float norm = static_cast<float>(v / 255.0);
                        cmd.tone.tone[k] = (k == 3) ? std::clamp(norm, 0.0f, 1.0f)
                                                    : std::clamp(norm, -1.0f, 1.0f);
                    }
                }
            }
            // Map017 Title white-background calligraphy buttons (`Title_Beginning`, `Title_Continue`,
            // `Title_Options`, `Title_Remarksroom`, 176x15 opaque white PNGs): CE0325 applies
            // `[+85, +85, +85, 0]` additive tone on hover which washes thin 1px anti-aliased strokes
            // straight into white. Suppress positive white-washout RGB tone exclusively on these
            // Map017 title buttons so black calligraphy stays razor-sharp inside the Switch focus ring
            // (zero JS/game-state mutation, zero impact on any other map or sprite).
            if (current_map_id == 17 &&
                cmd.tone.tone[0] > 0.0f && cmd.tone.tone[1] > 0.0f && cmd.tone.tone[2] > 0.0f &&
                JS_IsObject(bmp.v)) {
                JsVal uv(ctx, JS_GetProperty(ctx, bmp.v, A._url));
                if (JS_IsString(uv.v)) {
                    std::size_t ulen = 0u;
                    const char* ustr = JS_ToCStringLen(ctx, &ulen, uv.v);
                    if (ustr && ulen > 0u) {
                        const std::string_view sv(ustr, ulen);
                        if (ascii_contains_ci(sv, "img/pictures/title_beginning") ||
                            ascii_contains_ci(sv, "img/pictures/title_continue") ||
                            ascii_contains_ci(sv, "img/pictures/title_options") ||
                            ascii_contains_ci(sv, "img/pictures/title_remarksroom") ||
                            ascii_contains_ci(sv, "img/pictures/eniki")) {
                            cmd.tone.tone[0] = 0.0f;
                            cmd.tone.tone[1] = 0.0f;
                            cmd.tone.tone[2] = 0.0f;
                        }
                    }
                    if (ustr) JS_FreeCString(ctx, ustr);
                }
            }
            JsVal bc(ctx, JS_GetProperty(ctx, node, A._blendColor));
            if (JS_IsArray(bc.v) && get_int(ctx, bc.v, A.length, 0) >= 4) {
                for (int k = 0; k < 4; ++k) {
                    JsVal e(ctx, JS_GetPropertyUint32(ctx, bc.v, static_cast<std::uint32_t>(k)));
                    double v = 0.0;
                    if (JS_ToFloat64(ctx, &v, e.v) == 0 && std::isfinite(v)) {
                        cmd.tone.blend_color[k] = std::clamp(static_cast<float>(v / 255.0), 0.0f, 1.0f);
                    }
                }
            }
        }
        frame.commands.push_back(cmd);
    }

    void visit_window_layer(JSValueConst node, int depth) {
        JsVal children(ctx, JS_GetProperty(ctx, node, A.children));
        if (!JS_IsArray(children.v)) return;
        const int n = get_int(ctx, children.v, A.length, 0);
        if (n <= 0) return;

        const Affine2D wt = read_world_transform(ctx, A, node);
        const float lw = static_cast<float>(get_num(ctx, node, A._width, get_num(ctx, node, A.width, frame.width)));
        const float lh = static_cast<float>(get_num(ctx, node, A._height, get_num(ctx, node, A.height, frame.height)));

        bool through_window = false;
        {
            JsVal ctor(ctx, JS_GetProperty(ctx, node, A.constructor));
            if (JS_IsObject(ctor.v)) {
                JsVal tw(ctx, JS_GetPropertyStr(ctx, ctor.v, "throughWindow"));
                through_window = (JS_ToBool(ctx, tw.v) > 0);
            }
        }

        struct OpenWinInfo {
            int child_index = 0;
            rhi::RectF rect{};
            bool has_rect = false;
            bool clears_rect = false;
        };
        std::vector<OpenWinInfo> open_wins;
        open_wins.reserve(static_cast<std::size_t>(std::min(n, 32)));
        for (int i = 0; i < n; ++i) {
            JsVal ch(ctx, JS_GetPropertyUint32(ctx, children.v, static_cast<std::uint32_t>(i)));
            if (!JS_IsObject(ch.v)) continue;
            if (!get_bool(ctx, ch.v, A._isWindow, false)) continue;
            if (!get_bool(ctx, ch.v, A.visible, true)) continue;
            if (!get_bool(ctx, ch.v, A.renderable, true)) continue;
            if (get_num(ctx, ch.v, A.worldAlpha, 1.0) <= 0.0) continue;
            const float openness = static_cast<float>(std::clamp(get_num(ctx, ch.v, A.openness, 255.0), 0.0, 255.0));
            if (openness <= 0.0f) continue;

            OpenWinInfo info{};
            info.child_index = i;
            const float wx = static_cast<float>(get_num(ctx, ch.v, A.x, 0.0));
            const float wy = static_cast<float>(get_num(ctx, ch.v, A.y, 0.0));
            const float ww = static_cast<float>(get_num(ctx, ch.v, A.width, 0.0));
            const float wh = static_cast<float>(get_num(ctx, ch.v, A.height, 0.0));
            if (ww > 0.0f && wh > 0.0f) {
                const float open_frac = openness / 255.0f;
                info.rect = rhi::RectF{
                    wt.tx + wx,
                    wt.ty + wy + wh * 0.5f * (1.0f - open_frac),
                    ww,
                    wh * open_frac,
                };
                info.has_rect = true;

                // Transparent-background windows (opacity <= 0 and no visible _dimmerSprite, e.g.
                // background === 2 FTKR_ExMessageWindow2 / ContainerProperties opacity:0) have no
                // windowskin backdrop and MUST NOT punch ClearRect holes through speech bubbles or
                // underlying windows. Also honor WindowLayer.throughWindow and _underMessage.
                if (!through_window) {
                    const float win_opacity =
                        static_cast<float>(std::clamp(get_num(ctx, ch.v, A.opacity, 255.0), 0.0, 255.0));
                    bool has_backdrop = (win_opacity > 0.0f);
                    if (!has_backdrop) {
                        JsVal dim(ctx, JS_GetPropertyStr(ctx, ch.v, "_dimmerSprite"));
                        if (JS_IsObject(dim.v) && get_bool(ctx, dim.v, A.visible, true) &&
                            get_num(ctx, dim.v, A.worldAlpha, 1.0) > 0.0) {
                            has_backdrop = true;
                        }
                    }
                    if (has_backdrop) {
                        JsVal um(ctx, JS_GetPropertyStr(ctx, ch.v, "_underMessage"));
                        info.clears_rect = (JS_ToBool(ctx, um.v) <= 0);
                    }
                }
            }
            open_wins.push_back(info);
        }

        // Smart offscreen bypass: skip PushLayer/ClearRect/PopLayer unless a later clearing window
        // (`j > i`, `clears_rect == true`) actually overlaps an earlier open window (`i < j`).
        bool any_overlap = false;
        for (std::size_t j = 1u; j < open_wins.size() && !any_overlap; ++j) {
            if (!open_wins[j].clears_rect) continue;
            const rhi::RectF& b = open_wins[j].rect;
            const float bx1 = b.x + b.w;
            const float by1 = b.y + b.h;
            for (std::size_t i = 0u; i < j; ++i) {
                if (!open_wins[i].has_rect) continue;
                const rhi::RectF& a = open_wins[i].rect;
                if (a.x < bx1 && b.x < a.x + a.w && a.y < by1 && b.y < a.y + a.h) {
                    any_overlap = true;
                    break;
                }
            }
        }

        if (!open_wins.empty()) {
            if (any_overlap) {
                MvDrawCmd push_cmd{};
                push_cmd.kind = MvDrawCmdKind::PushLayer;
                if (lw > 0.0f && lh > 0.0f) {
                    push_cmd.clip_enabled = true;
                    push_cmd.clip_rect = rhi::RectF{wt.tx, wt.ty, lw, lh};
                }
                frame.commands.push_back(push_cmd);

                for (const OpenWinInfo& ow : open_wins) {
                    JsVal ch(ctx, JS_GetPropertyUint32(ctx, children.v, static_cast<std::uint32_t>(ow.child_index)));
                    if (!JS_IsObject(ch.v)) continue;
                    if (ow.clears_rect) {
                        MvDrawCmd clr{};
                        clr.kind = MvDrawCmdKind::ClearRect;
                        clr.clip_enabled = true;
                        clr.clip_rect = ow.rect;
                        frame.commands.push_back(clr);
                    }
                    visit_node(ch.v, true, depth + 1);
                }

                MvDrawCmd pop_cmd{};
                pop_cmd.kind = MvDrawCmdKind::PopLayer;
                pop_cmd.shader = MvShaderKind::Quad;
                pop_cmd.blend = MvBlendMode::Normal;
                // Children already incorporate WindowLayer.worldAlpha; composite at full alpha.
                pop_cmd.color = rhi::Color4::rgba(255u, 255u, 255u, 255u);
                frame.commands.push_back(pop_cmd);
            } else {
                for (const OpenWinInfo& ow : open_wins) {
                    JsVal ch(ctx, JS_GetPropertyUint32(ctx, children.v, static_cast<std::uint32_t>(ow.child_index)));
                    if (JS_IsObject(ch.v)) visit_node(ch.v, true, depth + 1);
                }
            }
        }

        // Non-window children render above the WindowLayer composite (exact PIXI v4 order).
        for (int i = 0; i < n; ++i) {
            JsVal ch(ctx, JS_GetPropertyUint32(ctx, children.v, static_cast<std::uint32_t>(i)));
            if (!JS_IsObject(ch.v)) continue;
            if (get_bool(ctx, ch.v, A._isWindow, false)) continue;
            visit_node(ch.v, false, depth + 1);
        }
    }

    void visit_children(JSValueConst node, bool in_window, int depth) {
        JsVal children(ctx, JS_GetProperty(ctx, node, A.children));
        if (!JS_IsArray(children.v)) return;
        const int n = get_int(ctx, children.v, A.length, 0);
        for (int i = 0; i < n; ++i) {
            JsVal ch(ctx, JS_GetPropertyUint32(ctx, children.v, static_cast<std::uint32_t>(i)));
            if (JS_IsObject(ch.v)) visit_node(ch.v, in_window, depth + 1);
        }
    }

    void visit_node(JSValueConst node, bool in_window, int depth) {
        if (depth >= kMaxSceneDepth || !JS_IsObject(node)) return;
        if (!get_bool(ctx, node, A.visible, true)) return;
        if (!get_bool(ctx, node, A.renderable, true)) return;
        const float world_alpha = static_cast<float>(std::clamp(get_num(ctx, node, A.worldAlpha, 1.0), 0.0, 1.0));
        if (world_alpha <= 0.0f) return;
        const bool is_window = get_bool(ctx, node, A._isWindow, false);
        if (is_window && get_num(ctx, node, A.openness, 255.0) <= 0.0) return;

        // Check non-identity ToneFilter / ColorMatrixFilter on this container.
        MvColorMatrix filter_mat{};
        float filter_mix = 1.0f;
        const bool has_filter = extract_filter_matrix(node, filter_mat, filter_mix);
        if (has_filter) {
            MvDrawCmd push_cmd{};
            push_cmd.kind = MvDrawCmdKind::PushLayer;
            frame.commands.push_back(push_cmd);
        }

        const bool child_in_window = in_window || is_window;
        int kind_id = get_int(ctx, node, A._winterKindId, -1);
        if (kind_id < 0) {
            // Fallback for synthetic test nodes that only set string `_winterKind`.
            const std::string kind = get_str(ctx, node, A._winterKind);
            if (kind == "WindowLayer") kind_id = 5;
            else if (kind == "ZLayer") kind_id = 4;
            else if (kind == "Graphics") kind_id = 3;
            else if (kind == "TilingSprite") kind_id = 2;
            else if (kind == "Sprite") kind_id = 1;
            else kind_id = 0;
        }

        switch (kind_id) {
        case 5: // WindowLayer
            visit_window_layer(node, depth);
            break;
        case 4: // ZLayer
            emit_zlayer(node);
            break;
        case 2: // TilingSprite
            emit_tiling_sprite(node, world_alpha);
            visit_children(node, child_in_window, depth);
            break;
        case 1: // Sprite
            emit_sprite(node, world_alpha, child_in_window);
            visit_children(node, child_in_window, depth);
            break;
        case 3: // Graphics
            emit_graphics(node, world_alpha);
            visit_children(node, child_in_window, depth);
            break;
        default: // 0 = Container
            visit_children(node, child_in_window, depth);
            break;
        }

        if (has_filter) {
            MvDrawCmd pop_cmd{};
            pop_cmd.kind = MvDrawCmdKind::PopLayer;
            pop_cmd.shader = MvShaderKind::Tone;
            pop_cmd.blend = MvBlendMode::Normal;
            pop_cmd.color = rhi::Color4::rgba(255u, 255u, 255u, 255u);
            pop_cmd.color_matrix = filter_mat;
            pop_cmd.matrix_mix = filter_mix;
            frame.commands.push_back(pop_cmd);
        }
    }
};

} // namespace

bool MvSceneExtractor::extract(MvPixiBridge& bridge, JSValueConst stage, int width, int height,
                               MvRenderFrame& out_frame, bool suppress_replaced_pc_buttons) {
    (void)suppress_replaced_pc_buttons; // Reserved for Phase 3B Switch HUD integration
    out_frame.clear();
    out_frame.width = (width > 0) ? width : kMvLogicalW;
    out_frame.height = (height > 0) ? height : kMvLogicalH;
    out_frame.clear_color = rhi::Color4::rgba(0u, 0u, 0u, 255u);

    JSContext* ctx = bridge.context();
    const MvInternedAtoms& atoms = bridge.atoms();
    if (!ctx || !JS_IsObject(stage) || atoms.worldTransform == JS_ATOM_NULL) return false;

    // Skip redundant second stage.updateTransform() when Graphics.render() already updated
    // this exact stage during the current frame.
    const bool already_updated =
        bridge.rendered_stage_this_frame() &&
        JS_IsObject(bridge.last_rendered_stage()) &&
        (JS_VALUE_GET_PTR(stage) == JS_VALUE_GET_PTR(bridge.last_rendered_stage()));
    if (!already_updated) {
        bridge.call_stage_update_transform(stage);
    }

    int cur_map_id = -1;
    {
        JsVal global(ctx, JS_GetGlobalObject(ctx));
        JsVal gmap(ctx, JS_GetProperty(ctx, global.v, atoms.gameMap));
        if (JS_IsObject(gmap.v)) {
            cur_map_id = get_int(ctx, gmap.v, atoms._mapId, -1);
        }
    }

    ExtractCtx ex{bridge, ctx, atoms, out_frame, cur_map_id};
    ex.visit_node(stage, false, 0);
    return true;
}

} // namespace winter::mv
