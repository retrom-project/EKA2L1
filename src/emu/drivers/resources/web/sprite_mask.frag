#version 300 es

precision highp float;

uniform sampler2D u_tex;
uniform sampler2D u_mask;
uniform float u_invert;
uniform float u_flat;
uniform vec4 u_color;
uniform ivec4 u_tex_swizzle;
uniform ivec4 u_mask_swizzle;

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
    vec4 maskValue = apply_swizzle(texture(u_mask, r_texcoord), u_mask_swizzle);
    maskValue = mix(maskValue, vec4(1.0) - maskValue, vec4(u_invert));

    vec4 colorOriginal = apply_swizzle(texture(u_tex, r_texcoord), u_tex_swizzle) * (u_color / 255.0);
    colorOriginal.a = mix(maskValue.r, 1.0 - step(maskValue.r, 0.0), step(1.0, u_flat));

    o_color = colorOriginal;
}
