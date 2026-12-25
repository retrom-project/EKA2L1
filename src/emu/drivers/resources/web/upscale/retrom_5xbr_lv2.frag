/*
   Hyllian's xBR-lv2 Shader Accuracy (tweak by guest.r), WebGL2 hardened
   (highp coordinates, exact texel-center snapping, edge clamping, swizzle).

   Copyright (C) 2011-2015 Hyllian - sergiogdb@gmail.com

   Permission is hereby granted, free of charge, to any person obtaining a copy
   of this software and associated documentation files (the "Software"), to deal
   in the Software without restriction, including without limitation the rights
   to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
   copies of the Software, and to permit persons to whom the Software is
   furnished to do so, subject to the following conditions:

   The above copyright notice and this permission notice shall be included in
   all copies or substantial portions of the Software.

   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
   IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
   FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
   AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
   LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
   OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
   THE SOFTWARE.

   Incorporates some of the ideas from SABR shader. Thanks to Joshua Street.
*/

#ifdef GL_ES
precision highp float;
precision highp int;
#endif

const float XBR_SCALE = 3.0;
const float lv2_cf    = 2.0;

const vec3  rgbw          = vec3(14.352, 28.176, 5.472);
const vec4  eq_threshold  = vec4(15.0, 15.0, 15.0, 15.0);

const vec4 Ao = vec4( 1.0, -1.0, -1.0, 1.0 );
const vec4 Bo = vec4( 1.0,  1.0, -1.0,-1.0 );
const vec4 Co = vec4( 1.5,  0.5, -0.5, 0.5 );
const vec4 Ax = vec4( 1.0, -1.0, -1.0, 1.0 );
const vec4 Bx = vec4( 0.5,  2.0, -0.5,-2.0 );
const vec4 Cx = vec4( 1.0,  1.0, -0.5, 0.0 );
const vec4 Ay = vec4( 1.0, -1.0, -1.0, 1.0 );
const vec4 By = vec4( 2.0,  0.5, -2.0,-0.5 );
const vec4 Cy = vec4( 2.0,  0.0, -1.0, 0.5 );
const vec4 Ci = vec4(0.25, 0.25, 0.25, 0.25);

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

vec3 sample_clamped(vec2 uv, vec2 halfTexel) {
    vec2 clamped = clamp(uv, halfTexel, vec2(1.0) - halfTexel);
    return apply_swizzle(texture(u_tex, clamped), u_tex_swizzle).rgb;
}

vec4 df(vec4 A, vec4 B) {
    return abs(A - B);
}

vec4 diff(vec4 A, vec4 B) {
    return vec4(notEqual(A, B));
}

vec4 eq(vec4 A, vec4 B) {
    return step(df(A, B), eq_threshold);
}

vec4 neq(vec4 A, vec4 B) {
    return vec4(1.0) - eq(A, B);
}

float c_df(vec3 c1, vec3 c2) {
    vec3 d = abs(c1 - c2);
    return d.r + d.g + d.b;
}

void main() {
    vec2 texelDelta = max(u_texelDelta, vec2(1e-6));
    vec2 pixelDelta = max(u_pixelDelta, vec2(1e-6));
    vec2 halfTexel = texelDelta * 0.5;

    bool upscale = texelDelta.x > (1.6 * pixelDelta.x) && texelDelta.y > (1.6 * pixelDelta.y);
    vec3 res = sample_clamped(r_texcoord.xy, halfTexel);

    if (upscale) {
        vec2 pS = vec2(1.0) / texelDelta;
        vec2 texelPos = r_texcoord.xy * pS;
        vec2 fp = fract(texelPos);
        // Snap strictly to the center of the current source texel so GL_NEAREST never jitters on borders.
        vec2 TexCoord_0 = (floor(texelPos) + vec2(0.5)) * texelDelta;
        vec2 dx = vec2(texelDelta.x, 0.0);
        vec2 dy = vec2(0.0, texelDelta.y);
        vec2 y2 = dy + dy;
        vec2 x2 = dx + dx;

        vec4 delta   = vec4(1.0 / XBR_SCALE);
        vec4 delta_l = vec4(0.5 / XBR_SCALE, 1.0 / XBR_SCALE, 0.5 / XBR_SCALE, 1.0 / XBR_SCALE);
        vec4 delta_u = delta_l.yxwz;

        vec3 A  = sample_clamped(TexCoord_0 - dx - dy, halfTexel);
        vec3 B  = sample_clamped(TexCoord_0      - dy, halfTexel);
        vec3 C  = sample_clamped(TexCoord_0 + dx - dy, halfTexel);
        vec3 D  = sample_clamped(TexCoord_0 - dx     , halfTexel);
        vec3 E  = sample_clamped(TexCoord_0          , halfTexel);
        vec3 F  = sample_clamped(TexCoord_0 + dx     , halfTexel);
        vec3 G  = sample_clamped(TexCoord_0 - dx + dy, halfTexel);
        vec3 H  = sample_clamped(TexCoord_0      + dy, halfTexel);
        vec3 I  = sample_clamped(TexCoord_0 + dx + dy, halfTexel);
        vec3 A1 = sample_clamped(TexCoord_0 - dx - y2, halfTexel);
        vec3 C1 = sample_clamped(TexCoord_0 + dx - y2, halfTexel);
        vec3 A0 = sample_clamped(TexCoord_0 - x2 - dy, halfTexel);
        vec3 G0 = sample_clamped(TexCoord_0 - x2 + dy, halfTexel);
        vec3 C4 = sample_clamped(TexCoord_0 + x2 - dy, halfTexel);
        vec3 I4 = sample_clamped(TexCoord_0 + x2 + dy, halfTexel);
        vec3 G5 = sample_clamped(TexCoord_0 - dx + y2, halfTexel);
        vec3 I5 = sample_clamped(TexCoord_0 + dx + y2, halfTexel);
        vec3 B1 = sample_clamped(TexCoord_0      - y2, halfTexel);
        vec3 D0 = sample_clamped(TexCoord_0 - x2     , halfTexel);
        vec3 H5 = sample_clamped(TexCoord_0      + y2, halfTexel);
        vec3 F4 = sample_clamped(TexCoord_0 + x2     , halfTexel);

        vec4 b  = vec4(dot(B, rgbw), dot(D, rgbw), dot(H, rgbw), dot(F, rgbw));
        vec4 c  = vec4(dot(C, rgbw), dot(A, rgbw), dot(G, rgbw), dot(I, rgbw));
        vec4 d  = b.yzwx;
        vec4 e  = vec4(dot(E, rgbw));
        vec4 f  = b.wxyz;
        vec4 g  = c.zwxy;
        vec4 h  = b.zwxy;
        vec4 i  = c.wxyz;
        vec4 i4 = vec4(dot(I4, rgbw), dot(C1, rgbw), dot(A0, rgbw), dot(G5, rgbw));
        vec4 i5 = vec4(dot(I5, rgbw), dot(C4, rgbw), dot(A1, rgbw), dot(G0, rgbw));
        vec4 h5 = vec4(dot(H5, rgbw), dot(F4, rgbw), dot(B1, rgbw), dot(D0, rgbw));
        vec4 f4 = h5.yzwx;

        vec4 fx   = (Ao * fp.y + Bo * fp.x);
        vec4 fx_l = (Ax * fp.y + Bx * fp.x);
        vec4 fx_u = (Ay * fp.y + By * fp.x);

        vec4 irlv0 = diff(e, f) * diff(e, h);
        vec4 irlv1 = irlv0 * (neq(f, b) * neq(f, c) + neq(h, d) * neq(h, g)
            + eq(e, i) * (neq(f, f4) * neq(f, i4) + neq(h, h5) * neq(h, i5))
            + eq(e, g) + eq(e, c));
        vec4 irlv2l = diff(e, g) * diff(d, g);
        vec4 irlv2u = diff(e, c) * diff(b, c);

        vec4 fx45i = clamp((fx   + delta   - Co - Ci) / (2.0 * delta  ), 0.0, 1.0);
        vec4 fx45  = clamp((fx   + delta   - Co     ) / (2.0 * delta  ), 0.0, 1.0);
        vec4 fx30  = clamp((fx_l + delta_l - Cx     ) / (2.0 * delta_l), 0.0, 1.0);
        vec4 fx60  = clamp((fx_u + delta_u - Cy     ) / (2.0 * delta_u), 0.0, 1.0);

        vec4 w1, w2;
        w1.x = dot(abs(E - C), rgbw) + dot(abs(E - G), rgbw) + dot(abs(I - H5), rgbw) + dot(abs(I - F4), rgbw) + 4.0 * dot(abs(H - F), rgbw);
        w1.y = dot(abs(E - A), rgbw) + dot(abs(E - I), rgbw) + dot(abs(C - F4), rgbw) + dot(abs(C - B1), rgbw) + 4.0 * dot(abs(F - B), rgbw);
        w1.z = dot(abs(E - G), rgbw) + dot(abs(E - C), rgbw) + dot(abs(A - B1), rgbw) + dot(abs(A - D0), rgbw) + 4.0 * dot(abs(B - D), rgbw);
        w1.w = dot(abs(E - I), rgbw) + dot(abs(E - A), rgbw) + dot(abs(G - D0), rgbw) + dot(abs(G - H5), rgbw) + 4.0 * dot(abs(D - H), rgbw);
        w2.x = dot(abs(H - D), rgbw) + dot(abs(H - I5), rgbw) + dot(abs(F - I4), rgbw) + dot(abs(F - B), rgbw) + 4.0 * dot(abs(E - I), rgbw);
        w2.y = dot(abs(F - H), rgbw) + dot(abs(F - C4), rgbw) + dot(abs(B - C1), rgbw) + dot(abs(B - D), rgbw) + 4.0 * dot(abs(E - C), rgbw);
        w2.z = dot(abs(B - F), rgbw) + dot(abs(B - A1), rgbw) + dot(abs(D - A0), rgbw) + dot(abs(D - H), rgbw) + 4.0 * dot(abs(E - A), rgbw);
        w2.w = dot(abs(D - B), rgbw) + dot(abs(D - G0), rgbw) + dot(abs(H - G5), rgbw) + dot(abs(H - F), rgbw) + 4.0 * dot(abs(E - G), rgbw);

        vec4 edri = step(w1, w2) * irlv0;
        vec4 edr  = step(w1 + vec4(0.1), w2) * step(vec4(0.5), irlv1);

        w1.x = dot(abs(F - G), rgbw); w1.y = dot(abs(B - I), rgbw); w1.z = dot(abs(D - C), rgbw); w1.w = dot(abs(H - A), rgbw);
        w2.x = dot(abs(H - C), rgbw); w2.y = dot(abs(F - A), rgbw); w2.z = dot(abs(B - G), rgbw); w2.w = dot(abs(D - I), rgbw);

        vec4 edr_l = step(lv2_cf * w1, w2) * irlv2l * edr;
        vec4 edr_u = step(lv2_cf * w2, w1) * irlv2u * edr;

        fx45  = edr   * fx45;
        fx30  = edr_l * fx30;
        fx60  = edr_u * fx60;
        fx45i = edri  * fx45i;

        w1.x = dot(abs(E - F), rgbw); w1.y = dot(abs(E - B), rgbw); w1.z = dot(abs(E - D), rgbw); w1.w = dot(abs(E - H), rgbw);
        w2.x = dot(abs(E - H), rgbw); w2.y = dot(abs(E - F), rgbw); w2.z = dot(abs(E - B), rgbw); w2.w = dot(abs(E - D), rgbw);

        vec4 px = step(w1, w2);
        vec4 maximos = max(max(fx30, fx60), max(fx45, fx45i));

        vec3 res1 = E;
        res1 = mix(res1, mix(H, F, px.x), maximos.x);
        res1 = mix(res1, mix(B, D, px.z), maximos.z);

        vec3 res2 = E;
        res2 = mix(res2, mix(F, B, px.y), maximos.y);
        res2 = mix(res2, mix(D, H, px.w), maximos.w);

        res = mix(res1, res2, step(c_df(E, res1), c_df(E, res2)));
    }

    o_color = vec4(res * (u_color.rgb / 255.0), 1.0);
}
