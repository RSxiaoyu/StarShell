#version 450

layout(set = 0, binding = 0) uniform sampler2D u_rgba_tex;

layout(location = 0) in vec2 in_uv;
layout(location = 1) flat in vec4 in_fg;
layout(location = 2) flat in vec4 in_bg;
layout(location = 3) flat in uint in_flags;

layout(location = 0) out vec4 out_color;

void main() {
    out_color = texture(u_rgba_tex, in_uv);
}
