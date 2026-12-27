// MIT License
//
// Copyright (c) 2019 bloc97
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.

//? #version 430 core
#ifdef VULKAN
precision highp float;
#else
precision mediump float;
#endif

#ifdef VULKAN
// The full-screen triangle covers only the uploaded source rectangle.
layout(push_constant) uniform FilterRect {
    vec2 src_span;
    vec2 src_origin;
};
#endif

layout(location = 0) in vec2 tex_coord;
layout(location = 0) out vec4 frag_color;

layout(binding = 0) uniform sampler2D HOOKED;
#ifndef VULKAN
layout(binding = 1) uniform sampler2D LUMAD;
#endif

const float LINE_DETECT_THRESHOLD = 0.4;
const float STRENGTH = 0.6;

// the original shader used the alpha channel for luminance,
// which doesn't work for our use case
struct RGBAL {
    vec4 c;
    float l;
};

vec4 getAverage(vec4 cc, vec4 a, vec4 b, vec4 c) {
    return cc * (1.0 - STRENGTH) + ((a + b + c) / 3.0) * STRENGTH;
}

#ifdef VULKAN
// Fuse the X/Y Sobel passes. Share the inner 3x3 samples with refinement
// and fetch the outer ring only where a line was detected.
float luminance(vec4 c) {
    return dot(c.rgb, vec3(0.2627, 0.6780, 0.0593));
}

float gradient(vec3 a, vec3 b, vec3 c) {
    vec3 weights = vec3(1.0, 2.0, 1.0);
    float dx = dot(vec3(a.z - a.x, b.z - b.x, c.z - c.x), weights);
    // All remaining comparisons only use gradient ordering.
    float dy = dot(c - a, weights);
    return -(dx * dx + dy * dy);
}
#else
#define GetRGBAL(x_offset, y_offset)                                                               \
    RGBAL(textureLodOffset(HOOKED, tex_coord, 0.0, ivec2(x_offset, y_offset)),                     \
          textureLodOffset(LUMAD, tex_coord, 0.0, ivec2(x_offset, y_offset)).x)

#endif

float min3v(float a, float b, float c) {
    return min(min(a, b), c);
}

float max3v(float a, float b, float c) {
    return max(max(a, b), c);
}

vec4 Compute() {
#ifdef VULKAN
    vec2 step_uv = 1.0 / vec2(textureSize(HOOKED, 0));
    vec2 lo = src_origin + 0.5 * step_uv;
    vec2 hi = max(lo, src_origin + src_span - 0.5 * step_uv);
#define pixel(x, y) textureLod(HOOKED, clamp(tex_coord + vec2(x, y) * step_uv, lo, hi), 0.0)
#define lum(x, y) luminance(pixel(x, y))
    vec4 c00 = pixel(-1, -1), c10 = pixel(0, -1), c20 = pixel(1, -1);
    vec4 c01 = pixel(-1,  0), c11 = pixel(0,  0), c21 = pixel(1,  0);
    vec4 c02 = pixel(-1,  1), c12 = pixel(0,  1), c22 = pixel(1,  1);
    vec3 row0 = vec3(luminance(c00), luminance(c10), luminance(c20));
    vec3 row1 = vec3(luminance(c01), luminance(c11), luminance(c21));
    vec3 row2 = vec3(luminance(c02), luminance(c12), luminance(c22));
    RGBAL cc = RGBAL(c11, gradient(row0, row1, row2));
    const float edge = 1.0 - LINE_DETECT_THRESHOLD;
    if (cc.l > -edge * edge) {
        return cc.c;
    }
    vec3 above = vec3(lum(-1, -2), lum(0, -2), lum(1, -2));
    vec3 below = vec3(lum(-1,  2), lum(0,  2), lum(1,  2));
    vec3 a0 = vec3(lum(-2, -2), above.xy), a1 = vec3(above.yz, lum(2, -2));
    vec3 b0 = vec3(lum(-2, -1), row0.xy), b1 = vec3(row0.yz, lum(2, -1));
    vec3 c0 = vec3(lum(-2,  0), row1.xy), c1 = vec3(row1.yz, lum(2,  0));
    vec3 d0 = vec3(lum(-2,  1), row2.xy), d1 = vec3(row2.yz, lum(2,  1));
    vec3 e0 = vec3(lum(-2,  2), below.xy), e1 = vec3(below.yz, lum(2,  2));
#undef lum
#undef pixel
    RGBAL tl = RGBAL(c00, gradient(a0, b0, c0));
    RGBAL t  = RGBAL(c10, gradient(above, row0, row1));
    RGBAL tr = RGBAL(c20, gradient(a1, b1, c1));
    RGBAL l  = RGBAL(c01, gradient(b0, c0, d0));
    RGBAL r  = RGBAL(c21, gradient(b1, c1, d1));
    RGBAL bl = RGBAL(c02, gradient(c0, d0, e0));
    RGBAL b  = RGBAL(c12, gradient(row1, row2, below));
    RGBAL br = RGBAL(c22, gradient(c1, d1, e1));
#else
    RGBAL cc = GetRGBAL(0, 0);

    if (cc.l > LINE_DETECT_THRESHOLD) {
        return cc.c;
    }

    RGBAL tl = GetRGBAL(-1, -1);
    RGBAL t = GetRGBAL(0, -1);
    RGBAL tr = GetRGBAL(1, -1);

    RGBAL l = GetRGBAL(-1, 0);

    RGBAL r = GetRGBAL(1, 0);

    RGBAL bl = GetRGBAL(-1, 1);
    RGBAL b = GetRGBAL(0, 1);
    RGBAL br = GetRGBAL(1, 1);

#endif

    // Kernel 0 and 4
    float maxDark = max3v(br.l, b.l, bl.l);
    float minLight = min3v(tl.l, t.l, tr.l);

    if (minLight > cc.l && minLight > maxDark) {
        return getAverage(cc.c, tl.c, t.c, tr.c);
    } else {
        maxDark = max3v(tl.l, t.l, tr.l);
        minLight = min3v(br.l, b.l, bl.l);
        if (minLight > cc.l && minLight > maxDark) {
            return getAverage(cc.c, br.c, b.c, bl.c);
        }
    }

    // Kernel 1 and 5
    maxDark = max3v(cc.l, l.l, b.l);
    minLight = min3v(r.l, t.l, tr.l);

    if (minLight > maxDark) {
        return getAverage(cc.c, r.c, t.c, tr.c);
    } else {
        maxDark = max3v(cc.l, r.l, t.l);
        minLight = min3v(bl.l, l.l, b.l);
        if (minLight > maxDark) {
            return getAverage(cc.c, bl.c, l.c, b.c);
        }
    }

    // Kernel 2 and 6
    maxDark = max3v(l.l, tl.l, bl.l);
    minLight = min3v(r.l, br.l, tr.l);

    if (minLight > cc.l && minLight > maxDark) {
        return getAverage(cc.c, r.c, br.c, tr.c);
    } else {
        maxDark = max3v(r.l, br.l, tr.l);
        minLight = min3v(l.l, tl.l, bl.l);
        if (minLight > cc.l && minLight > maxDark) {
            return getAverage(cc.c, l.c, tl.c, bl.c);
        }
    }

    // Kernel 3 and 7
    maxDark = max3v(cc.l, l.l, t.l);
    minLight = min3v(r.l, br.l, b.l);

    if (minLight > maxDark) {
        return getAverage(cc.c, r.c, br.c, b.c);
    } else {
        maxDark = max3v(cc.l, r.l, b.l);
        minLight = min3v(t.l, l.l, tl.l);
        if (minLight > maxDark) {
            return getAverage(cc.c, t.c, l.c, tl.c);
        }
    }

    return cc.c;
}

void main() {
    frag_color = Compute();
}
