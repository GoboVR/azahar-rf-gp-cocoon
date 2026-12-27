// Standalone C++20 test. Compile with the project's src directory on the include path.
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <initializer_list>
#include "video_core/renderer_vulkan/ui_hd.h"

using namespace Vulkan::UiHd;

int main() {
    assert(!mode.load().Active());
    using Policy = VideoCore::EnhancementPolicy;
    static_assert(Policy::Resolve({.sampling = 5}, true).mode.sprite == Sprite::Auto);
    constexpr Draw font{1024, 512, 16, 16, true, true, true, false, true, true, true};
    constexpr Draw icon{128, 128, 12, 12, true, true, false, true, true, true, true};
    static_assert(!Eligible(font) && !Eligible(icon));
    static_assert(Eligible(font, true) && Eligible(icon, true));
    static_assert(Select(0, font, true) == 0 && Select(2, icon, true) == 2);
    for (unsigned scale : {8, 12, 16, 32, 40}) {
        auto glyph = font;
        glyph.width = 512;
        glyph.alpha_only = true;
        glyph.scale_x_eighths = scale;
        glyph.scale_y_eighths = scale;
        assert(Select(7, glyph) == (scale < 12 ? 0 : Adaptive));
        for (unsigned key = 0; key < 6; ++key) {
            assert(Select(key, glyph) == (scale < 12 ? 0 : key));
        }
        glyph.height = 128;
        assert(Select(7, glyph) == Select(2, glyph));
        glyph.height = 512;
        glyph.original = false;
        assert(Select(7, glyph) == 0);
    }
    static_assert(Select(4, font, true) == 4 && Select(5, icon, true) == 5);
    static_assert(Select(6, font, true) == 6 && Select(6, icon, true) == 6);
    auto large_icon = icon;
    large_icon.width = 257;
    assert(Select(4, large_icon, true) == Adaptive);
    assert(Select(6, large_icon, true) == Adaptive);
    large_icon.height = 1025;
    assert(Select(4, large_icon, true) == 0);
    for (auto d : {font, icon}) {
        for (auto member : {&Draw::single_plain_texture, &Draw::clamped, &Draw::source_over,
                            &Draw::flat, &Draw::original}) {
            auto copy = d;
            copy.*member = false;
            assert(!Eligible(copy));
            assert(Eligible(copy, true) == (member == &Draw::clamped));
            assert(Select(6, copy, true) == (member == &Draw::clamped ? Adaptive : 0));
        }
        for (auto axis : {&Draw::scale_x_eighths, &Draw::scale_y_eighths}) {
            auto copy = d;
            copy.*axis = 11;
            assert(!Eligible(copy, true));
        }
        for (auto axis : {&Draw::width, &Draw::height}) {
            auto copy = d;
            copy.*axis = 7;
            assert(!Eligible(copy, true));
            copy.*axis = 1025;
            assert(!Eligible(copy, true));
        }
        d.alpha_mask = d.color_with_alpha = false;
        assert(!Eligible(d, true));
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
}
