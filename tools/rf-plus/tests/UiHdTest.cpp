// Standalone C++20 test. Compile with the project's src directory on the include path.
#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <initializer_list>
#include "video_core/renderer_vulkan/ui_hd.h"

using namespace Vulkan::UiHd;

int main() {
    assert(mode.load() == 0);
    static_assert(Resolve(1) == Adaptive && Resolve(2) == 6 && Resolve(3) == 7);
    for (int i : {-10, -1, 0, 4, 5, 6, 7, 256})
        assert(Resolve(i) == 0);
    constexpr Draw font{1024, 512, 16, 16, true, true, true, false, true, true, true};
    constexpr Draw icon{128, 128, 12, 12, true, true, false, true, true, true, true};
    static_assert(Eligible(font) && Eligible(icon));
    static_assert(Select(0, font) == 0 && Select(2, icon) == 2);
    static_assert(Select(7, icon) == 6 && Select(7, font) == 6);
    for (unsigned scale : {8, 12, 16, 32, 40}) {
        auto glyph = font;
        glyph.width = 512;
        glyph.alpha_only = true;
        glyph.scale_x_eighths = scale;
        glyph.scale_y_eighths = scale;
        assert(Select(7, glyph) == (scale < 12 ? 0 : scale < 16 ? 6 : 7));
        for (unsigned key = 0; key <= 6; ++key) {
            assert(Select(key, glyph) == (scale < 12 ? 0 : key));
        }
        glyph.height = 128;
        assert(Select(7, glyph) == Select(6, glyph));
        glyph.height = 512;
        glyph.original = false;
        assert(Select(7, glyph) == 0);
    }
    static_assert(Select(4, font) == 4 && Select(5, icon) == 5);
    static_assert(Select(Resolve(2), font) == 6 && Select(Resolve(3), icon) == 6);
    auto large_icon = icon;
    large_icon.width = 257;
    assert(Select(4, large_icon) == Adaptive);
    assert(Select(6, large_icon) == Adaptive);
    large_icon.height = 513;
    assert(Select(4, large_icon) == 0);
    for (auto d : {font, icon}) {
        for (auto member : {&Draw::single_plain_texture, &Draw::clamped, &Draw::source_over,
                            &Draw::flat, &Draw::original}) {
            auto copy = d;
            copy.*member = false;
            assert(!Eligible(copy));
            assert(Select(4, copy) == 0);
            assert(Select(6, copy) == 0);
        }
        for (auto axis : {&Draw::scale_x_eighths, &Draw::scale_y_eighths}) {
            auto copy = d;
            copy.*axis = 11;
            assert(!Eligible(copy));
        }
        for (auto axis : {&Draw::width, &Draw::height}) {
            auto copy = d;
            copy.*axis = 7;
            assert(!Eligible(copy));
            copy.*axis = d.alpha_mask ? 1025 : 513;
            assert(!Eligible(copy));
        }
        d.alpha_mask = d.color_with_alpha = false;
        assert(!Eligible(d));
    }

    // One axis at a time, just like the GLSL and direct SPIR-V paths. Rotated
    // or minified sprites can have a footprint larger than one source texel.
    const auto weight = [](float f, float footprint) {
        const float gain = std::clamp(2.25f - 1.25f * footprint, 1.f, 2.f);
        return std::clamp((f - .5f) * gain + .5f, 0.f, 1.f);
    };
    for (float scale : {.5f, 1.f, 1.5f, 2.f, 3.f, 4.f, 5.f, 8.f, 16.f}) {
        const float footprint = 1.f / scale;
        assert(weight(0, footprint) == 0 && weight(.5f, footprint) == .5f &&
               weight(1, footprint) == 1);
        float last = 0;
        for (int i = 0; i <= 4096; ++i) {
            const float f = i / 4096.f;
            const float w = weight(f, footprint);
            assert(last <= w && w <= 1.f);
            assert(w - last <= 2.f / 4096.f + 1e-6f);
            assert(std::abs(w + weight(1.f - f, footprint) - 1.f) < 1e-6f);
            if (scale <= 1.f)
                assert(w == f);
            last = w;
        }
    }
    assert(weight(.25f, .5f) == .09375f);
    assert(weight(.25f, .25f) == .015625f);
    assert(weight(.25f, .2f) == 0.f);
    assert(weight(.25f, 0.f) == weight(.25f, .2f));
    std::puts("UIHD draw filters and 9 scales x 4097 interpolation phases passed");

    // Alpha samples in row order. Along a shared horizontal edge the neighbour
    // must yield the same horizontal weight, independent of its other row.
    const auto edge_weight = [](float f, float t, float a, float b, float c, float d,
                                float gain, float strength) {
        const float bend = (a - b) + (d - c);
        const float edge = std::abs(b - a + bend * t);
        const float turn = std::min(std::abs(bend), 1.f) * 2.6f * t * (1.f - t);
        gain += (gain - 1.f) * (edge * strength - turn);
        return std::clamp((f - .5f) * gain + .5f, 0.f, 1.f);
    };
    for (float strength : {.12f, .45f, .75f}) {
        for (float a : {0.f, .4f, 1.f})
        for (float b : {0.f, .6f, 1.f})
        for (float c : {0.f, .3f, 1.f})
        for (float d : {0.f, .8f, 1.f}) {
            for (int j = 0; j <= 16; ++j) {
                const float t = j / 16.f;
                float last = 0.f;
                for (int i = 0; i <= 64; ++i) {
                    const float f = i / 64.f;
                    const float w = edge_weight(f, t, a, b, c, d, 2.f, strength);
                    assert(w >= last && w <= 1.f && w - last <= 2.75f / 64.f + 1e-6f);
                    assert(std::abs(w + edge_weight(1.f-f, t, b, a, d, c, 2.f, strength) - 1.f)
                           < 1e-6f);
                    assert(edge_weight(f, t, a, b, c, d, 1.f, strength) == f);
                    assert(edge_weight(f, t, a, a, a, a, 2.f, strength) == weight(f, .2f));
                    if (j == 16) {
                        assert(std::abs(w - edge_weight(f, 0.f, c, d, 1.f-a, 1.f-b, 2.f,
                                                        strength)) < 1e-6f);
                    }
                    last = w;
                }
            }
        }
    }
    std::puts("HDUI 3 modes, footprint bounds, mirror symmetry and cell continuity passed");

    // Interpolate the rows first as an independent reference for the shader's
    // bilinear polynomial. The X derivative is constant along each row.
    const auto contour = [](float x, float y, float a, float b, float c, float d, float gain) {
        const float left = std::lerp(a, c, y);
        const float right = std::lerp(b, d, y);
        const float coverage = std::lerp(left, right, x);
        const float zoom = gain - 1.f;
        const float shift = zoom * zoom * (right - left) * (1.6f * (coverage - .5f));
        return std::clamp(.5f + gain * (x - .5f) + shift, 0.f, 1.f);
    };
    for (int mask = 0; mask < 256; ++mask) {
        const auto level = [mask](int i) { return ((mask >> (2 * i)) & 3) / 3.f; };
        const float a = level(0), b = level(1), c = level(2), d = level(3);
        for (float gain : {1.f, 1.25f, 1.625f, 1.9375f, 2.f}) {
            for (int j = 0; j <= 16; ++j) {
                const float y = j / 16.f;
                float last = 0.f;
                for (int i = 0; i <= 64; ++i) {
                    const float x = i / 64.f;
                    const float v = contour(x, y, a, b, c, d, gain);
                    assert(v >= last && v <= 1.f && v - last <= 3.6f / 64.f + 1e-6f);
                    assert(std::abs(v + contour(1.f-x, y, b, a, d, c, gain) - 1.f) < 1e-6f);
                    assert(std::abs(v - contour(x, y, 1.f-a, 1.f-b, 1.f-c, 1.f-d, gain)) < 1e-6f);
                    if (i == 0 || i == 64 || gain == 1.f)
                        assert(v == x);
                    if (j == 16)
                        assert(v == contour(x, 0.f, c, d, b, a, gain));
                    last = v;
                }
            }
        }
    }
    std::puts("HDUI 4: 256 alpha cells, 5 gains, mirrored edges, bounds, shared seams OK");

    // HD glyph pass, at a source texel center. At a local extremum the
    // gradient vanishes, so contour sharpening by itself has no effect.
    const auto smooth = [](float a, float b, float x) {
        const float t = std::clamp((x - a) / (b - a), 0.f, 1.f);
        return t * t * (3.f - 2.f * t);
    };
    const auto glyph = [&](float a, float l, float r, float u, float d, float footprint = .2f,
                           std::array<float, 4> corners = {}) {
        const float gap = std::max(std::min(l, r), std::min(u, d)) - a;
        const float peak = a - std::min(std::max(l, r), std::max(u, d));
        const float valley = std::min((gap - .01f) * 16.f, (a + gap - .40f) * 6.25f);
        const float crossing = std::min(.16f, .5f * a) - peak;
        const float separation = smooth(0.f, 1.f, std::min(valley, crossing * 7.f));
        const float stroke = smooth(0.f, 1.f, std::min((peak - .015f) * 14.f, (a - .35f) * 4.35f));
        const auto [nw, ne, sw, se] = corners;
        const float along = std::max(std::min(nw, se), std::min(ne, sw));
        const float across = std::min(std::max(nw, se), std::max(ne, sw));
        const float diagonal = smooth(.12f, .52f, along - across) *
                               smooth(.03f, .32f, a - across) * smooth(.18f, .52f, a);
        const float change = .44f * std::max(stroke, .85f * diagonal) * (1.f - a) -
                             .78f * separation * (1.f - diagonal) * a;
        const float support = std::min(a, 1.f - a);
        return a + (1.f - smooth(.5f, 1.f, footprint)) * std::clamp(change, -support, support);
    };
    for (int i = 0; i <= 15; ++i) {
        const float a = i / 15.f;
        assert(glyph(a, a, a, a, a) == a);
        assert(glyph(a, 0.f, 1.f, a, a) == a);
        for (int j = 0; j <= 15; ++j) {
            for (int k = 0; k <= 15; ++k) {
                const float l = j / 15.f, r = k / 15.f;
                const float v = glyph(a, l, r, a, a);
                assert(v >= 0.f && v <= 1.f);
                assert(v == glyph(a, a, a, r, l));
                assert(a == glyph(a, l, r, a, a, 1.f));
                if (a == 0.f || a == 1.f || (l <= a && a <= r))
                    assert(v == a);
            }
        }
    }
    const float low = 7.f / 15.f, high = 9.f / 15.f;
    assert(glyph(low, high, high, low, low) < low - .15f);
    assert(glyph(high, low, low, high, high) > high + .08f);
    assert(glyph(.5f, .9f, .9f, .1f, .1f) >= .5f);
    assert(glyph(.2f, 0.f, 0.f, .2f, .2f) == .2f);
    // One A4 step on each side, a weak gap with a strong crossing,
    // and two faint shoulders that must not trigger separation.
    const float middle = 8.f / 15.f;
    assert(glyph(low, middle, middle, low, low) < .20f);
    assert(glyph(middle, low, low, middle, middle) > .68f);
    assert(glyph(low, high, high, .2f, .2f) >= low);
    assert(glyph(.30f, .40f, .40f, .30f, .30f) == .30f);
    // A8 as well as A4. A deeper valley should never get brighter as
    // its shoulders rise. A crossing may be reinforced, never erased.
    for (int i = 0; i <= 255; ++i) {
        const float center = i / 255.f;
        float previous = center;
        for (int j = i; j <= 255; ++j) {
            const float side = j / 255.f;
            const float result = glyph(center, side, side, center, center);
            assert(result <= previous + 1.e-6f && result >= 0.f);
            assert(glyph(center, side, side, 0.f, 0.f) >= center);
            previous = result;
        }
    }
    // Both ends of a diagonal must contribute. A single corner nearby,
    // or the same coverage on both diagonals, must not thicken a stroke.
    const auto slant = [&](float nw, float ne, float sw, float se) {
        return glyph(.5f, .5f, .5f, .5f, .5f, .2f, {nw, ne, sw, se});
    };
    assert(slant(1, 0, 0, 1) > .65f);
    assert(slant(1, 0, 0, 1) == slant(0, 1, 1, 0));
    assert(slant(1, 0, 0, 0) == .5f);
    assert(slant(1, 1, 1, 1) == .5f);
    assert(glyph(.5f, .7f, .7f, .5f, .5f, .2f, {1, 0, 0, 1}) > .5f);
    for (int code = 0; code < 65536; ++code) {
        const auto alpha = [code](int k) { return (code >> (4 * k) & 15) / 15.f; };
        const float nw = alpha(0), ne = alpha(1), sw = alpha(2), se = alpha(3);
        const float a = slant(nw, ne, sw, se);
        assert(a == slant(sw, nw, se, ne) && a == slant(ne, nw, se, sw));
        assert(a >= .5f && a <= 1.f);
    }
    std::puts("HD A4/A8 valleys, ridges, faint crossings and 65536 corner patterns passed");

    // Beta 5 unsharp mask. Check the additional term independently of
    // reconstruction so the existing valley and crossing tests stay useful.
    const auto sharpen = [&](float a, float coverage, float l, float r, float u, float d,
                             float footprint = .2f) {
        const float blurred = .25f * ((l + r) + (u + d));
        const float upper = std::max({a, l, r, u, d});
        const float lower = std::min({a, l, r, u, d});
        const float edge = smooth(.065f, .26f, upper - lower) * smooth(.20f, .42f, upper);
        coverage += edge * std::clamp(1.15f * (coverage - blurred), -.18f, .18f);
        const float support = std::min(a, 1.f - a);
        return a + (1.f - smooth(.5f, 1.f, footprint)) *
                       std::clamp(coverage - a, -support, support);
    };
    assert(sharpen(.5f, .5f, 0, 1, .5f, .5f) == .5f);
    assert(sharpen(.18f, .18f, 0, 0, 0, 0) == .18f);
    assert(sharpen(.6f, .6f, .6f, .6f, .56f, .58f) == .6f);
    assert(sharpen(.6f, .65f, .6f, .6f, .3f, .3f) > .80f);
    assert(sharpen(.4f, .35f, .4f, .4f, .7f, .7f) < .20f);
    for (int i = 0; i <= 255; ++i) {
        const float a = i / 255.f;
        assert(sharpen(a, a, a, a, a, a) == a);
        for (int j = 0; j <= 255; ++j) {
            const float b = j / 255.f;
            const float v = sharpen(a, a, b, b, a, a);
            assert(v >= 0.f && v <= 1.f && std::abs(v - a) <= .180001f);
            assert(v == sharpen(a, a, a, a, b, b));
            assert((v - a) * (a - b) >= 0.f);
            assert(sharpen(a, a, b, b, a, a, 1.f) == a);
            assert(std::abs(sharpen(a, a, b, b, a, a, .75f) - .5f * (v + a)) < 1.e-6f);
            if (i == 0 || i == 255)
                assert(v == a);
        }
    }
    std::puts("HD alpha sharpening: 65536 A8 pairs, bounds, flat fills and zoom passed");
}
