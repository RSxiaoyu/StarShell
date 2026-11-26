#version 450

layout(location = 0) in vec4 in_rect;     // x, y, w, h in NDC [-1, 1]
layout(location = 1) in vec4 in_uv;       // u0, v0, u1, v1
layout(location = 2) in uint in_fg;       // RGBA8 packed
layout(location = 3) in uint in_bg;       // RGBA8 packed
layout(location = 4) in uint in_flags;    // decoration / cursor flags

layout(location = 0) out vec2 out_uv;
layout(location = 1) flat out vec4 out_fg;
layout(location = 2) flat out vec4 out_bg;
layout(location = 3) flat out uint out_flags;

const vec2 QUAD_POS[6] = vec2[](
    vec2(0.0, 0.0),
    vec2(1.0, 0.0),
    vec2(0.0, 1.0),
    vec2(1.0, 0.0),
    vec2(1.0, 1.0),
    vec2(0.0, 1.0)
);

void main() {
    vec2 corner = QUAD_POS[gl_VertexIndex];
    vec2 pos = in_rect.xy + corner * in_rect.zw;
    gl_Position = vec4(pos, 0.0, 1.0);
    out_uv = mix(in_uv.xy, in_uv.zw, corner);
    out_fg = unpackUnorm4x8(in_fg);
    out_bg = unpackUnorm4x8(in_bg);
    out_flags = in_flags;
}
