#ifdef GL_ES
precision highp float;
#endif

uniform sampler2D u_tex;
uniform vec4 u_color;
uniform vec2 u_texelDelta;
uniform vec2 u_pixelDelta;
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
    vec2 texelDelta = max(u_texelDelta, vec2(1e-6));
    vec2 pixelDelta = max(u_pixelDelta, vec2(1e-6));
    vec2 textureDimensions = vec2(1.0) / texelDelta;
    vec2 outputScale = max(texelDelta / pixelDelta, vec2(1.0));

    vec2 texel = r_texcoord * textureDimensions;
    vec2 center = floor(texel) + vec2(0.5);
    vec2 centerDistance = texel - center;
    vec2 linearRegion = vec2(0.5) - vec2(0.5) / outputScale;
    vec2 offset = (centerDistance - clamp(centerDistance, -linearRegion, linearRegion)) * outputScale;
    vec2 coordinate = clamp((center + offset) * texelDelta, texelDelta * 0.5, vec2(1.0) - texelDelta * 0.5);

    vec4 sampled = apply_swizzle(texture(u_tex, coordinate), u_tex_swizzle);
    o_color = vec4(sampled.rgb * (u_color.rgb / 255.0), 1.0);
}
