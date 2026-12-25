#ifdef GL_ES
precision highp float;
#endif

uniform sampler2D u_tex;
uniform vec4 u_color;
uniform vec2 u_texelDelta;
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

vec4 sample_clamped(vec2 uv, vec2 halfTexel) {
    vec2 clamped = clamp(uv, halfTexel, vec2(1.0) - halfTexel);
    return apply_swizzle(texture(u_tex, clamped), u_tex_swizzle);
}

void main() {
    vec2 texel = max(u_texelDelta, vec2(1e-6));
    vec2 halfTexel = texel * 0.5;

    vec4 center = sample_clamped(r_texcoord, halfTexel);
    vec3 north = sample_clamped(r_texcoord + vec2(0.0, -texel.y), halfTexel).rgb;
    vec3 south = sample_clamped(r_texcoord + vec2(0.0, texel.y), halfTexel).rgb;
    vec3 west = sample_clamped(r_texcoord + vec2(-texel.x, 0.0), halfTexel).rgb;
    vec3 east = sample_clamped(r_texcoord + vec2(texel.x, 0.0), halfTexel).rgb;

    vec3 detail = center.rgb * 4.0 - north - south - west - east;
    float contrast = max(max(abs(detail.r), abs(detail.g)), abs(detail.b));
    float strength = mix(0.28, 0.12, smoothstep(0.20, 0.75, contrast));
    vec3 sharpened = clamp(center.rgb + detail * strength, 0.0, 1.0);
    o_color = vec4(sharpened * (u_color.rgb / 255.0), 1.0);
}
