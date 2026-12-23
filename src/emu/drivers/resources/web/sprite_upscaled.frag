#version 300 es

precision highp float;

uniform sampler2D u_tex;
uniform vec4 u_color;
uniform ivec4 u_tex_swizzle;

in vec2 r_texcoord;
out vec4 o_color;

float pick_channel(vec4 c, int sel) {
    if (sel == 0) return c.r;
    if (sel == 1) return c.g;
    if (sel == 2) return c.b;
    if (sel == 3) return c.a;
    if (sel == 4) return 0.0;
    return 1.0;
}

vec4 apply_swizzle(vec4 c, ivec4 sw) {
    return vec4(
        pick_channel(c, sw.x),
        pick_channel(c, sw.y),
        pick_channel(c, sw.z),
        pick_channel(c, sw.w)
    );
}

void main() {
    vec4 sampled = apply_swizzle(texture(u_tex, r_texcoord), u_tex_swizzle);
    o_color = sampled * (u_color / 255.0);
}
