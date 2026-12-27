// from https://github.com/BreadFish64/ScaleFish/tree/master/scale_force

// MIT License
//
// Copyright (c) 2020 BreadFish64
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

//? #version 320 es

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

layout(binding = 0) uniform sampler2D input_texture;

mat4x3 center_matrix;
vec4 center_alpha;

// Finds the distance between four colors and cc in YCbCr space
vec4 ColorDist(vec4 A, vec4 B, vec4 C, vec4 D) {
    // https://en.wikipedia.org/wiki/YCbCr#ITU-R_BT.2020_conversion
    const vec3 K = vec3(0.2627, 0.6780, 0.0593);
    const float LUMINANCE_WEIGHT = .6;
    const mat3 YCBCR_MATRIX =
        mat3(K * LUMINANCE_WEIGHT, -.5 * K.r / (1.0 - K.b), -.5 * K.g / (1.0 - K.b), .5, .5,
             -.5 * K.g / (1.0 - K.r), -.5 * K.b / (1.0 - K.r));

    mat4x3 colors = mat4x3(A.rgb, B.rgb, C.rgb, D.rgb) - center_matrix;
    // Columns of the transform are the Y, Cb and Cr basis vectors.
    // Accumulate their squared magnitudes before combining with coverage.
    mat4x3 diff = transpose(YCBCR_MATRIX) * colors;
    vec4 color_dist = vec4(dot(diff[0], diff[0]), dot(diff[1], diff[1]),
                           dot(diff[2], diff[2]), dot(diff[3], diff[3]));
    vec4 alpha = vec4(A.a, B.a, C.a, D.a);

    vec4 coverage = center_alpha - alpha;
    return sqrt(color_dist * alpha * center_alpha + coverage * coverage);
}

void main() {
    vec2 inv_tex_size = 1.0 / vec2(textureSize(input_texture, 0));
#ifdef VULKAN
    vec2 lo = src_origin + 0.5 * inv_tex_size;
    vec2 hi = max(lo, src_origin + src_span - 0.5 * inv_tex_size);
#define tap(x, y) textureLod(input_texture, clamp(tex_coord + vec2(x, y) * inv_tex_size, lo, hi), 0.0)
#else
#define tap(x, y) textureLodOffset(input_texture, tex_coord, 0.0, ivec2(x, y))
#endif
    vec4 bl = tap(-1, -1);
    vec4 bc = tap(0, -1);
    vec4 br = tap(1, -1);
    vec4 cl = tap(-1, 0);
    vec4 cc = tap(0, 0);
    vec4 cr = tap(1, 0);
    vec4 tl = tap(-1, 1);
    vec4 tc = tap(0, 1);
    vec4 tr = tap(1, 1);
#undef tap
    center_matrix = mat4x3(cc.rgb, cc.rgb, cc.rgb, cc.rgb);
    center_alpha = cc.aaaa;

    vec4 offset_tl = ColorDist(tl, tc, tr, cr);
    vec4 offset_br = ColorDist(br, bc, bl, cl);

    // Calculate how different cc is from the texels around it
    float total_dist = dot(offset_tl + offset_br, vec4(1.0));

    // Add together all the distances with direction taken into account
    vec4 tmp = offset_tl - offset_br;
    vec2 total_offset = tmp.wy + tmp.zz + vec2(-tmp.x, tmp.x);

    if (total_dist == 0.0) {
        frag_color = cc;
        return;
    }
    // Each component of the signed sum is bounded by total_dist. A single
    // linear lookup follows the edge without a second cubic smoothing pass.
    vec2 uv = tex_coord - (total_offset / total_dist) * inv_tex_size;
#ifdef VULKAN
    uv = clamp(uv, lo, hi);
#endif
    frag_color = textureLod(input_texture, uv, 0.0);
}
