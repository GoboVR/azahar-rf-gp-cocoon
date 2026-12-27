// Copyright 2014 Citra Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#pragma once

#include <algorithm>
#include "common/common_types.h"

namespace VideoCore {

// Byte range through the last byte of a texture copy, excluding a final gap.
// Width, gap and size are in bytes. Hardware ignores sub-16-byte tails.
constexpr u32 TextureCopyExtent(u32 size, u32 row, u32 gap) {
    const u32 payload = size & ~15u;
    if (!gap || !payload)
        return payload;
    if (!row)
        return 0;
    const u64 extent = payload + u64{(payload - 1) / row} * gap;
    return extent <= 0xffffffffULL ? static_cast<u32>(extent) : 0;
}

// 8x8 Z-Order coordinate from 2D coordinates
static constexpr u32 MortonInterleave(u32 x, u32 y) {
    constexpr u32 xlut[] = {0x00, 0x01, 0x04, 0x05, 0x10, 0x11, 0x14, 0x15};
    constexpr u32 ylut[] = {0x00, 0x02, 0x08, 0x0a, 0x20, 0x22, 0x28, 0x2a};
    return xlut[x % 8] + ylut[y % 8];
}

/**
 * Calculates the offset of the position of the pixel in Morton order
 */
static constexpr u32 GetMortonOffset(u32 x, u32 y, u32 bytes_per_pixel) {
    // Images are split into 8x8 tiles. Each tile is composed of four 4x4 subtiles each
    // of which is composed of four 2x2 subtiles each of which is composed of four texels.
    // Each structure is embedded into the next-bigger one in a diagonal pattern, e.g.
    // texels are laid out in a 2x2 subtile like this:
    // 2 3
    // 0 1
    //
    // The full 8x8 tile has the texels arranged like this:
    //
    // 42 43 46 47 58 59 62 63
    // 40 41 44 45 56 57 60 61
    // 34 35 38 39 50 51 54 55
    // 32 33 36 37 48 49 52 53
    // 10 11 14 15 26 27 30 31
    // 08 09 12 13 24 25 28 29
    // 02 03 06 07 18 19 22 23
    // 00 01 04 05 16 17 20 21
    //
    // This pattern is what's called Z-order curve, or Morton order.

    const unsigned int block_height = 8;
    const unsigned int coarse_x = x & ~7;

    u32 i = VideoCore::MortonInterleave(x, y);

    const unsigned int offset = coarse_x * block_height;

    return (i + offset) * bytes_per_pixel;
}

struct TransferOutput {
    PAddr addr;
    u32 width;
    u32 height;
    u32 size;   // Payload bytes.
    u32 extent; // Through the last byte touched, including gaps.
    bool partial_tiles;
};

constexpr u64 DisplayExtent(u32 width, u32 height, u32 stride, u32 bpp, bool tiled) {
    if (!width || !height)
        return 0;
    if (!tiled)
        return (u64{height - 1} * stride + width) * bpp;
    // Morton offsets increase in each axis inside a tile. With a narrow stride
    // the end of the last complete tile row can exceed the final partial row.
    const auto end = [=](u32 y) {
        return u64{y & ~7u} * stride * bpp + GetMortonOffset(width - 1, y, bpp) + bpp;
    };
    const u32 last = height - 1;
    const u32 row = last & ~7u;
    return row ? std::max(end(last), end(row - 1)) : end(last);
}

// Hardware skews a flipped, cropped transfer by the original line padding, even when
// downsampling. The address shift uses the unscaled dimensions, the payload does not.
constexpr TransferOutput DisplayOutput(PAddr base, u32 input_width, u32 width, u32 height,
                                       u32 bpp, bool skew, bool half_x, bool half_y, bool tiled) {
    if (skew && height != 0)
        base += (input_width - width) * (height - 1) * bpp;
    width >>= half_x;
    height >>= half_y;
    const bool partial = tiled && ((width | height) & 7u) != 0;
    const u64 size = u64{width} * height * bpp;
    const u64 extent = partial ? DisplayExtent(width, height, width, bpp, true) : size;
    if (extent > 0xffffffffULL || size > 0xffffffffULL)
        return {};
    return {base, width, height, static_cast<u32>(size), static_cast<u32>(extent), partial};
}

} // namespace VideoCore
