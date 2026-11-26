#version 450

layout(set = 0, binding = 0) uniform sampler2D u_r8_atlas;

layout(location = 0) in vec2 in_uv;
layout(location = 1) flat in vec4 in_fg;
layout(location = 2) flat in vec4 in_bg;
layout(location = 3) flat in uint in_flags;

layout(location = 0) out vec4 out_color;

void main() {
    float alpha = texture(u_r8_atlas, in_uv).r;
    out_color = vec4(in_fg.rgb, in_fg.a * alpha);
}
