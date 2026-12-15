// Licensed under GPLv3 or any later version
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

namespace Service::APT::FontOverride {
constexpr std::size_t Capacity = 0x332000;
constexpr std::size_t Header = 0x80;
using Bytes = std::vector<std::uint8_t>;

struct Choice {
    int source{}; // 0 = system, 1 = bundled, 2 = imported
    bool per_title{};
};

enum class Phase { Explicit, MissingNative };

// Defer all font I/O to APT's first request. Only a title-specific setting
// can replace a native archive or opt a Korean title into another font.
struct Session {
    std::uint64_t launch_id{};
    Choice choice{};
    Bytes (*read)(bool){};
    Choice (*resolve_jump)(std::uint64_t){};
    Bytes (*read_profile)(std::uint64_t, int, Choice&){};

    Choice Resolve(std::uint64_t id) const {
        if (!id)
            return !launch_id && !choice.per_title ? choice : Choice{};
        if (id == launch_id)
            return choice;
        return resolve_jump ? resolve_jump(id) : Choice{};
    }

    Bytes Load(Choice requested, Phase phase, bool korean, int& selected) const {
        selected = 0;
        if (!read || (requested.source != 1 && requested.source != 2))
            return {};
        const bool explicit_request = phase == Phase::Explicit;
        if (explicit_request && !requested.per_title)
            return {};
        if (!explicit_request && korean)
            return {};
        if (requested.per_title == explicit_request) {
            selected = requested.source;
            auto data = read(selected == 2);
            if (!data.empty())
                return data;
            selected = 0;
        }
        // A failed explicit import gets a chance to use NAND before falling
        // back to Chinese. Never read the same asset twice.
        if (!explicit_request && requested.source == 2) {
            auto data = read(false);
            if (!data.empty())
                selected = 1;
            return data;
        }
        return {};
    }
};
inline Session session;

// Accept a raw BCFNT or an APT dump (possibly already relocated). Check every
// section and pointer before handing the data to RelocateSharedFont, which
// assumes trusted input. Return a clean APT header and only the declared CFNT.
inline Bytes Prepare(Bytes result) {
    const std::span<const std::uint8_t> input(result);
    if (input.size() < 52 || input.size() > Capacity)
        return {};
    auto magic = [](const auto* p) {
        return !std::memcmp(p, "CFNT", 4) || !std::memcmp(p, "CFNU", 4);
    };
    const bool raw = magic(input.data());
    if (!raw && (input.size() < Header + 52 || !magic(input.data() + Header)))
        return {};
    auto f = input.subspan(raw ? 0 : Header);
    auto h = [&](std::size_t p) -> std::uint32_t { return f[p] | (f[p + 1] << 8); };
    auto w = [&](std::size_t p) -> std::uint32_t { return h(p) | (h(p + 2) << 16); };
    const auto size = w(12), blocks = w(16);
    if (h(4) != 0xfeff || h(6) != 20 || size < 52 || size > f.size() || size > Capacity - Header ||
        blocks < 4 || blocks > 4096 || std::memcmp(f.data() + 20, "FINF", 4) || w(24) != 32)
        return {};

    // Each linked list points to section bodies, not their eight-byte headers.
    const auto base = w(36) - 60u;
    std::uint32_t next_width = w(40), next_map = w(44), count = 0;
    bool widths = false, maps = false;
    std::uint32_t pos = 52;
    for (std::uint32_t n = 1; n < blocks; ++n) {
        if (size - pos < 8)
            return {};
        const auto len = w(pos + 4);
        if (len < 8 || len > size - pos)
            return {};
        const auto* name = f.data() + pos;
        const auto addr = base + pos + 8;
        if (n == 1) {
            if (std::memcmp(name, "TGLP", 4) || len < 32)
                return {};
            const auto bytes = w(pos + 12), sheets = h(pos + 16), format = h(pos + 18);
            const auto cols = h(pos + 20), rows = h(pos + 22);
            const auto width = h(pos + 24), height = h(pos + 26);
            const auto data = w(pos + 28) - base;
            constexpr std::array<unsigned, 14> bits{32, 24, 16, 16, 16, 16, 16,
                                                    8,  8,  8,  8,  4,  4,  8};
            if (!cols || !rows || !sheets || !f[pos + 8] || !f[pos + 9] ||
                cols * (f[pos + 8] + 1u) > width || rows * (f[pos + 9] + 1u) > height ||
                width > 1024 || height > 1024 || format >= bits.size() ||
                bytes < width * height * bits[format] / 8 || !bytes || data < pos + 32 ||
                data >= pos + len || sheets > (pos + len - data) / bytes)
                return {};
            count = std::min<std::uint64_t>(65535, std::uint64_t(cols) * rows * sheets);
            if (h(30) != 65535 && h(30) >= count)
                return {};
        } else if (!std::memcmp(name, "CWDH", 4)) {
            if (len < 16 || !next_width || next_width != addr || h(pos + 8) > h(pos + 10) ||
                h(pos + 10) >= count || (h(pos + 10) - h(pos + 8) + 1) * 3 > len - 16)
                return {};
            next_width = w(pos + 12);
            widths = true;
        } else if (!std::memcmp(name, "CMAP", 4)) {
            if (len < 22 || !next_map || next_map != addr || h(pos + 8) > h(pos + 10))
                return {};
            const auto range = h(pos + 10) - h(pos + 8) + 1;
            const auto q = pos + 20;
            switch (h(pos + 12)) {
            case 0:
                if (h(q) + range > count)
                    return {};
                break;
            case 1:
                if (range * 2 > len - 20)
                    return {};
                for (unsigned i = 0; i < range; ++i)
                    if (h(q + 2 * i) != 65535 && h(q + 2 * i) >= count)
                        return {};
                break;
            case 2:
                if (!h(q) || h(q) * 4 > len - 22)
                    return {};
                for (unsigned i = 0; i < h(q); ++i)
                    if (h(q + 4 + 4 * i) >= count || (i && h(q + 2 + 4 * i) <= h(q - 2 + 4 * i)))
                        return {};
                break;
            default:
                return {};
            }
            next_map = w(pos + 16);
            maps = true;
        } else {
            return {};
        }
        pos += len;
    }
    if (pos != size || !maps || !widths || next_map || next_width)
        return {};
    const auto region = !raw && input[4] >= 1 && input[4] <= 4 ? input[4] : 1;
    // Reuse the JNI read buffer. No second font-sized native allocation.
    result.resize(size + Header);
    if (raw)
        std::memmove(result.data() + Header, result.data(), size);
    std::fill_n(result.begin(), Header, 0);
    result[0] = 2;
    result[4] = region;
    for (unsigned i = 0; i < 4; ++i)
        result[8 + i] = size >> (8 * i);
    result[Header + 3] = 'U';
    return result;
}
} // namespace Service::APT::FontOverride
