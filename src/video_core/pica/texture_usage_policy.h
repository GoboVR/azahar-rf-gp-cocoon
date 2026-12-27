// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#pragma once

#include "common/common_types.h"
#include "video_core/pica/regs_internal.h"

namespace Pica {

/**
 * Pure-C++ policy computing which hardware-enabled PICA200 texture units (0..2) are actually
 * sampled by the current fragment stage (TEV combiner stages, lighting bump map, or lighting
 * shadow texture).
 *
 * Some titles (e.g. Dragon Quest XI's sky dome) leave `texture0_enable = 1` pointing at VRAM
 * address 0x18000000 (the active color framebuffer) on untextured draws whose TEV stages only
 * use PrimaryColor and Constant. Skipping unreferenced units avoids bogus framebuffer self-blits,
 * spurious render-pass splits, premature DownscaledTargetPolicy invalidations, and false
 * FrameLiveness dependencies.
 */
class TextureUsagePolicy {
public:
    struct Thresholds {
        /// Number of PICA200 sampled texture units (units 0, 1, 2; unit 3 is procedural ProcTex).
        static constexpr u32 NUM_TEXTURE_UNITS = 3;

        /// Bitmask covering all PICA200 sampled texture units (bits 0..2).
        static constexpr u32 ALL_TEXTURE_UNITS_MASK = (1u << NUM_TEXTURE_UNITS) - 1u;
    };

    /// Texture0 through Texture3 are consecutive TEV sources, including procedural texture.
    [[nodiscard]] static u32 TevUnits(const TexturingRegs::TevStageConfig& stage, u32 index) noexcept {
        return (Sources(stage, index) >> static_cast<u32>(Source::Texture0)) & 0xFu;
    }

    /// Returns a 3-bit mask of PICA texture units (bits 0..2) that are both hardware-enabled and
    /// actually referenced by the fragment stage (TEV, bump mapping, or shadow lookup).
    [[nodiscard]] static u32 SampledUnits(const RegsInternal& regs) noexcept {
        using TextureType = TexturingRegs::TextureConfig::TextureType;
        const auto& main_config = regs.texturing.main_config;

        u32 enabled_mask = 0;
        if (main_config.texture0_enable != 0 &&
            regs.texturing.texture0.type.Value() != TextureType::Disabled) {
            enabled_mask |= 1u << 0;
        }
        if (main_config.texture1_enable != 0) {
            enabled_mask |= 1u << 1;
        }
        if (main_config.texture2_enable != 0) {
            enabled_mask |= 1u << 2;
        }
        if (enabled_mask == 0) {
            return 0;
        }

        u32 referenced_mask = 0;
        const auto stages = regs.texturing.GetTevStages();
        for (u32 i = 0; i < stages.size(); ++i) {
            referenced_mask |= TevUnits(stages[i], i);
        }

        if (!regs.lighting.disable) {
            const auto bump_mode = regs.lighting.config0.bump_mode.Value();
            if (bump_mode == LightingRegs::LightingBumpMode::NormalMap ||
                bump_mode == LightingRegs::LightingBumpMode::TangentMap) {
                const u32 sel = regs.lighting.config0.bump_selector.Value();
                if (sel < Thresholds::NUM_TEXTURE_UNITS) {
                    referenced_mask |= 1u << sel;
                }
            }
            if (regs.lighting.config0.enable_shadow != 0) {
                const u32 sel = regs.lighting.config0.shadow_selector.Value();
                if (sel < Thresholds::NUM_TEXTURE_UNITS) {
                    referenced_mask |= 1u << sel;
                }
            }
        }

        return enabled_mask & referenced_mask & Thresholds::ALL_TEXTURE_UNITS_MASK;
    }

    [[nodiscard]] static bool IsUnitSampled(const RegsInternal& regs, u32 unit) noexcept {
        if (unit >= Thresholds::NUM_TEXTURE_UNITS) {
            return false;
        }
        return ((SampledUnits(regs) >> unit) & 1u) != 0;
    }

    /// Returns true when fragment lighting is hardware-enabled AND at least one active TEV
    /// combiner operand actually reads PrimaryFragmentColor or SecondaryFragmentColor.
    /// Draws that leave `lighting.disable == 0` stale from an earlier 3D pass while combining
    /// only PrimaryColor / Texture / Constant have zero lighting effect on PICA200 hardware.
    [[nodiscard]] static bool UsesFragmentLighting(const RegsInternal& regs) noexcept {
        if (regs.lighting.disable) {
            return false;
        }

        const auto stages = regs.texturing.GetTevStages();
        const u32 lighting =
            Bit(Source::PrimaryFragmentColor) | Bit(Source::SecondaryFragmentColor);
        for (u32 i = 0; i < stages.size(); ++i) {
            if ((Sources(stages[i], i) & lighting) != 0) {
                return true;
            }
        }
        return false;
    }

private:
    using Stage = TexturingRegs::TevStageConfig;
    using Source = Stage::Source;
    using Operation = Stage::Operation;

    static constexpr u32 Bit(Source source) noexcept {
        return 1u << static_cast<u32>(source);
    }

    static constexpr u32 OperandCount(Operation op) noexcept {
        switch (op) {
        case Operation::Replace:
            return 1;
        case Operation::Modulate:
        case Operation::Add:
        case Operation::AddSigned:
        case Operation::Subtract:
        case Operation::Dot3_RGB:
        case Operation::Dot3_RGBA:
            return 2;
        default:
            return 3;
        }
    }

    static u32 Sources(const Stage& stage, u32 index) noexcept {
        const auto inputs = [index](u32 count, Source first, Source second, Source third) {
            u32 mask = Bit(first);
            if (count >= 2) {
                mask |= Bit(second);
            }
            // At stage zero Previous selects the third source of the same channel.
            if (count == 3 || (index == 0 && (mask & Bit(Source::Previous)))) {
                mask |= Bit(third);
            }
            return mask;
        };
        const auto color = stage.color_op.Value();
        const auto alpha = stage.alpha_op.Value();
        u32 count = OperandCount(color);
        // A separate alpha dot product uses the first two RGB operands.
        const bool dot = alpha == Operation::Dot3_RGB || alpha == Operation::Dot3_RGBA;
        if (dot && count == 1) {
            count = 2;
        }
        u32 mask = inputs(count, stage.color_source1, stage.color_source2, stage.color_source3);
        if (color != Operation::Dot3_RGBA && !dot) {
            mask |= inputs(OperandCount(alpha), stage.alpha_source1, stage.alpha_source2,
                           stage.alpha_source3);
        }
        return mask;
    }
};

} // namespace Pica
