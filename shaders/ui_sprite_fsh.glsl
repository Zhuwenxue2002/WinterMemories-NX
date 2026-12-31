#version 460 core

layout(location = 0) in vec2 v_uv;
layout(location = 1) in vec4 v_col;
layout(location = 2) in vec2 v_pos;

layout(std140, binding = 3) uniform SpriteFragUbo {
    vec4 u_params;       // x: mode (0=RGBA8, 1=GlyphR8), y: gamma, z: px_size_x, w: px_size_y
    vec4 u_rclip_bounds; // (x, y, w, h); w<=0 disables rounded clip
    vec4 u_rclip_params; // x: radius, yzw: unused
};

layout(binding = 0) uniform sampler2D u_tex;

layout(location = 0) out vec4 o_color;

float sdf_rbox(vec2 p, vec2 b, float r) {
    vec2 q = abs(p) - (b - vec2(r));
    return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - r;
}

float eval_clip(vec2 pos) {
    if (u_rclip_bounds.z <= 0.0 || u_rclip_bounds.w <= 0.0) {
        return 1.0;
    }
    float px = max(0.5 * (u_params.z + u_params.w), 0.5);
    vec2 half_ext = max(0.5 * u_rclip_bounds.zw, vec2(0.5));
    vec2 center = u_rclip_bounds.xy + half_ext;
    float r = clamp(u_rclip_params.x, 0.0, min(half_ext.x, half_ext.y));
    float d = sdf_rbox(pos - center, half_ext, r);
    return clamp(0.5 - d / px, 0.0, 1.0);
}

void main() {
    float clip_a = eval_clip(v_pos);
    if (clip_a <= 1e-4) {
        o_color = vec4(0.0);
        return;
    }

    vec4 t = texture(u_tex, v_uv);
    int mode = int(u_params.x + 0.5);
    if (mode == 1) {
        float luma = dot(v_col.rgb, vec3(0.2126, 0.7152, 0.0722));
        float g = mix(1.0, max(u_params.y, 1.0), smoothstep(0.35, 0.70, luma));
        float cov = (t.r > 0.0 && g > 1.001) ? pow(t.r, 1.0 / g) : t.r;
        o_color = vec4(v_col.rgb, v_col.a * cov * clip_a);
    } else {
        vec4 c = t * v_col;
        o_color = vec4(c.rgb, c.a * clip_a);
    }
}
