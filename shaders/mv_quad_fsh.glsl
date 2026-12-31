#version 460 core

// RPG Maker MV sprite fragment shader (SM53 zero-spill, premultiplied-alpha output).
// Mirrors MV `Sprite._executeTint` on straight-alpha textures:
//   1. gray     : mix towards luma by colorTone[3] / 255 (canvas 'saturation' blend)
//   2. tone     : additive RGB offset colorTone[0..2] / 255 in [-1, 1] ('lighter' / 'difference')
//   3. blend    : mix towards blendColor.rgb by blendColor[3] / 255 ('source-atop')
//   4. modulate : vertex colour (rgb tint multiplier, a = opacity)
// Output is premultiplied (rgb * a) so Normal / Add / Multiply / Screen are pure fixed-function
// PIXI v4 blendFunc pairs on the Deko3D side.
layout(location = 0) in vec2 v_uv;
layout(location = 1) in vec4 v_col;
layout(location = 2) in vec2 v_pos;

layout(std140, binding = 3) uniform MvQuadFragUbo {
    vec4 u_uv_clamp;    // (min_u, min_v, max_u, max_v)
    vec4 u_tone;        // rgb: additive offset [-1, 1], w: gray amount [0, 1]
    vec4 u_blend_color; // rgb: blend colour, w: blend amount [0, 1]
    vec4 u_flags;       // x: is_solid (> 0.5), y: src_premultiplied (> 0.5), zw: unused
};

layout(binding = 0) uniform sampler2D u_tex;

layout(location = 0) out vec4 o_color;

void main() {
    vec4 t = (u_flags.x > 0.5)
        ? vec4(1.0)
        : texture(u_tex, clamp(v_uv, u_uv_clamp.xy, u_uv_clamp.zw));
    if (u_flags.y > 0.5 && t.a > 1e-4) {
        t.rgb = clamp(t.rgb / t.a, 0.0, 1.0);
    }
    vec3 rgb = t.rgb;

    float luma = dot(rgb, vec3(0.299, 0.587, 0.114));
    rgb = mix(rgb, vec3(luma), clamp(u_tone.w, 0.0, 1.0));
    rgb = clamp(rgb + u_tone.rgb, 0.0, 1.0);
    rgb = mix(rgb, u_blend_color.rgb, clamp(u_blend_color.w, 0.0, 1.0));

    rgb *= v_col.rgb;
    float a = t.a * v_col.a;
    o_color = vec4(rgb * a, a);
}
