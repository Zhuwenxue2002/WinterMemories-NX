#version 460 core

// RPG Maker MV sprite / picture quad vertex shader (SM53 zero-spill).
// Positions are pre-transformed (anchor / scale / rotation / skew) on the CPU in current
// render-target logical coordinates (745x400 MV canvas or offscreen RT size).
layout(location = 0) in vec2 a_pos;
layout(location = 1) in vec2 a_uv;
layout(location = 2) in vec4 a_col;

layout(std140, binding = 0) uniform MvQuadVertUbo {
    vec4 u_viewport; // (2.0 / logical_w, 2.0 / logical_h, logical_w, logical_h)
};

layout(location = 0) out vec2 v_uv;
layout(location = 1) out vec4 v_col;
layout(location = 2) out vec2 v_pos;

void main() {
    vec2 ndc = vec2(a_pos.x * u_viewport.x - 1.0, 1.0 - a_pos.y * u_viewport.y);
    gl_Position = vec4(ndc, 0.0, 1.0);
    v_uv = a_uv;
    v_col = a_col;
    v_pos = a_pos;
}
