// Copyright 2023 Citra Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

//? #version 330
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

// Separable Catmull-Rom. Merge the two positive weights on each axis
// with hardware bilinear filtering. Omit the four small corner products
// and renormalize the five remaining taps so flat areas stay constant.
void main() {
    vec2 size = vec2(textureSize(input_texture, 0));
    vec2 p = tex_coord * size - 0.5;
    vec2 base = floor(p) + 0.5;
    vec2 f = fract(p);
    vec2 k = 0.5 * f * (1.0 - f);
    vec2 outer0 = -k * (1.0 - f);
    vec2 outer3 = -k * f;
    vec2 inner = 1.0 + k;
    vec2 mid = base + f * (0.5 + f * (2.0 - 1.5 * f)) / inner;
    vec2 low = base - 1.0;
    vec2 high = base + 2.0;
#ifdef VULKAN
    vec2 lo = src_origin * size + 0.5;
    vec2 hi = max(lo, (src_origin + src_span) * size - 0.5);
    mid = clamp(mid, lo, hi);
    low = clamp(low, lo, hi);
    high = clamp(high, lo, hi);
#endif
    vec2 step_uv = 1.0 / size;
    vec4 c = textureLod(input_texture, mid * step_uv, 0.0);
    vec4 l = textureLod(input_texture, vec2(low.x, mid.y) * step_uv, 0.0);
    vec4 r = textureLod(input_texture, vec2(high.x, mid.y) * step_uv, 0.0);
    vec4 t = textureLod(input_texture, vec2(mid.x, low.y) * step_uv, 0.0);
    vec4 b = textureLod(input_texture, vec2(mid.x, high.y) * step_uv, 0.0);
    vec4 sum = c * (inner.x * inner.y)
             + (l * outer0.x + r * outer3.x) * inner.y
             + (t * outer0.y + b * outer3.y) * inner.x;
    // Limit negative-lobe overshoot, including alpha on transparent outlines.
    vec4 lower = min(c, min(min(l, r), min(t, b)));
    vec4 upper = max(c, max(max(l, r), max(t, b)));
    frag_color = clamp(sum / (1.0 - k.x * k.y), lower, upper);
}
