#version 460 core

// RPG Maker MV ToneFilter / PIXI ColorMatrixFilter fragment shader (SM53 zero-spill).
// Applies a 4x5 colour matrix (tone via the alpha column, hue rotation, saturation / gray)
// to the straight-alpha texel modulated by the vertex colour, then mixes by PIXI `uAlpha`
// and emits premultiplied alpha exactly like PIXI v4 (`rgb *= result.a`).
layout(location = 0) in vec2 v_uv;
layout(location = 1) in vec4 v_col;
layout(location = 2) in vec2 v_pos;

layout(std140, binding = 3) uniform MvToneFragUbo {
    vec4 u_uv_clamp; // (min_u, min_v, max_u, max_v)
    vec4 u_row_r;    // matrix row r: coefficients on (r, g, b, a)
    vec4 u_row_g;    // matrix row g
    vec4 u_row_b;    // matrix row b
    vec4 u_row_a;    // matrix row a
    vec4 u_offset;   // matrix column 4: normalized offsets (r, g, b, a)
    vec4 u_flags;    // x: is_solid (> 0.5), y: matrix mix [0, 1], z: src_premultiplied (> 0.5), w: unused
};

layout(binding = 0) uniform sampler2D u_tex;

layout(location = 0) out vec4 o_color;

void main() {
    vec4 t = (u_flags.x > 0.5)
        ? vec4(1.0)
        : texture(u_tex, clamp(v_uv, u_uv_clamp.xy, u_uv_clamp.zw));
    if (u_flags.z > 0.5 && t.a > 1e-4) {
        t.rgb = clamp(t.rgb / t.a, 0.0, 1.0);
    }
    vec4 c = t * v_col;

    vec4 r = vec4(dot(u_row_r, c), dot(u_row_g, c), dot(u_row_b, c), dot(u_row_a, c)) + u_offset;
    r = clamp(r, 0.0, 1.0);

    vec3 rgb = mix(c.rgb, r.rgb, clamp(u_flags.y, 0.0, 1.0));
    o_color = vec4(rgb * r.a, r.a);
}
