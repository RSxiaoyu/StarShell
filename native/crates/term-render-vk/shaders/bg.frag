#version 450

layout(location = 0) in vec2 in_uv;
layout(location = 1) flat in vec4 in_fg;
layout(location = 2) flat in vec4 in_bg;
layout(location = 3) flat in uint in_flags;

layout(location = 0) out vec4 out_color;

void main() {
    bool is_cursor = (in_flags & (1u << 5)) != 0u;
    out_color = is_cursor ? in_fg : in_bg;
}
