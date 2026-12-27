// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include "common/gpu_fault.h"
#include "common/logging/log.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_preset.h"

// (After Vulkan's headers as the renderer has them)
#include <vk_mem_alloc.h>

#define LIBRA_RUNTIME_VULKAN
#include "video_core/renderer_vulkan/librashader/librashader_ld.h"

namespace Vulkan {

struct ShaderPresetRunner::Library {
    libra_instance_t api;
};

namespace {

constexpr vk::Format OUTPUT_FORMAT = vk::Format::eR8G8B8A8Unorm;

/// The text of a librashader error, which is freed
std::string ErrorText(const libra_instance_t& api, libra_error_t error) {
    if (!error) {
        return {};
    }
    char* text = nullptr;
    api.error_write(error, &text);
    std::string out = text ? text : "no description";
    if (text) {
        api.error_free_string(&text);
    }
    api.error_free(&error);
    return out;
}

} // Anonymous namespace

ShaderPresetRunner::ShaderPresetRunner(const Instance& instance_, Scheduler& scheduler_,
                                       vk::Format source_format_)
    : instance{instance_}, scheduler{scheduler_}, source_format{source_format_} {
    // The screen's picture is drawn whole, and read by the preset's first pass
    const vk::AttachmentDescription attachment{
        .format = source_format,
        .samples = vk::SampleCountFlagBits::e1,
        .loadOp = vk::AttachmentLoadOp::eDontCare,
        .storeOp = vk::AttachmentStoreOp::eStore,
        .stencilLoadOp = vk::AttachmentLoadOp::eDontCare,
        .stencilStoreOp = vk::AttachmentStoreOp::eDontCare,
        .initialLayout = vk::ImageLayout::eUndefined,
        .finalLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
    };
    const vk::AttachmentReference reference{0, vk::ImageLayout::eColorAttachmentOptimal};
    const vk::SubpassDescription subpass{
        .pipelineBindPoint = vk::PipelineBindPoint::eGraphics,
        .colorAttachmentCount = 1,
        .pColorAttachments = &reference,
    };
    const std::array dependencies{
        // After the preset read the picture before
        vk::SubpassDependency{
            .srcSubpass = VK_SUBPASS_EXTERNAL,
            .dstSubpass = 0,
            .srcStageMask = vk::PipelineStageFlagBits::eFragmentShader |
                            vk::PipelineStageFlagBits::eTransfer,
            .dstStageMask = vk::PipelineStageFlagBits::eColorAttachmentOutput,
            .dstAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
        },
        // Before the preset reads it
        vk::SubpassDependency{
            .srcSubpass = 0,
            .dstSubpass = VK_SUBPASS_EXTERNAL,
            .srcStageMask = vk::PipelineStageFlagBits::eColorAttachmentOutput,
            .dstStageMask = vk::PipelineStageFlagBits::eFragmentShader,
            .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
            .dstAccessMask = vk::AccessFlagBits::eShaderRead,
        },
    };
    source_pass = instance.GetDevice().createRenderPass(vk::RenderPassCreateInfo{
        .attachmentCount = 1,
        .pAttachments = &attachment,
        .subpassCount = 1,
        .pSubpasses = &subpass,
        .dependencyCount = static_cast<u32>(dependencies.size()),
        .pDependencies = dependencies.data(),
    });
}

ShaderPresetRunner::~ShaderPresetRunner() {
    // (The renderer is through with the GPU by now)
    Free();
    instance.GetDevice().destroyRenderPass(source_pass);
}

void ShaderPresetRunner::Load(const std::string& path) {
    if (path == loaded_path && (path.empty() || Active())) {
        return;
    }
    loaded_path = path;
    // What is on its way to the GPU may still run the chains before
    scheduler.Finish();
    Free();
    if (path.empty()) {
        return;
    }
    // An asynchronously failed pass must still produce a sampleable picture for this frame.
    const auto physical = instance.GetPhysicalDevice();
    if (!(physical.getFormatProperties(source_format).optimalTilingFeatures &
          vk::FormatFeatureFlagBits::eBlitSrc) ||
        !(physical.getFormatProperties(OUTPUT_FORMAT).optimalTilingFeatures &
          vk::FormatFeatureFlagBits::eBlitDst)) {
        LOG_WARNING(Render_Vulkan, "Shader preset: screen blit unavailable");
        return;
    }
    if (!library) {
        auto loaded = std::make_unique<Library>();
        loaded->api = librashader_load_instance();
        if (!loaded->api.instance_loaded) {
            LOG_ERROR(Render_Vulkan, "Shader presets: librashader.so could not be loaded");
            return;
        }
        library = std::move(loaded);
        LOG_INFO(Render_Vulkan, "Shader presets: librashader loaded, API version {}",
                 library->api.instance_api_version());
    }
    const libra_instance_t& api = library->api;

    // The preset is used up by making a chain: one for each screen
    std::array<libra_shader_preset_t, 2> presets{};
    for (auto& preset : presets) {
        const libra_error_t error = api.preset_create(path.c_str(), &preset);
        if (error) {
            LOG_ERROR(Render_Vulkan, "Shader preset {} could not be read: {}", path,
                      ErrorText(api, error));
            for (auto& made : presets) {
                if (made) {
                    api.preset_free(&made);
                }
            }
            return;
        }
    }
    const libra_device_vk_t device{
        .physical_device = instance.GetPhysicalDevice(),
        .instance = instance.GetInstance(),
        .device = instance.GetDevice(),
        .queue = instance.GetGraphicsQueue(),
        .entry = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr,
    };
    filter_chain_vk_opt_t options{};
    options.version = LIBRASHADER_CURRENT_VERSION;
    // (Frames whose work may still be on the GPU while the next ones are recorded)
    options.frames_in_flight = 6;
    options.use_dynamic_rendering = false;
    options.disable_cache = true;

    // The chains' first work is recorded into a command buffer of their own, which is run to
    // the end before they are used
    std::array<libra_error_t, 2> errors{};
    scheduler.Record([this, &api, &presets, &errors, device, options](vk::CommandBuffer cmdbuf) {
        for (std::size_t i = 0; i < presets.size(); i++) {
            libra_vk_filter_chain_t chain{};
            errors[i] = api.vk_filter_chain_create_deferred(&presets[i], device, cmdbuf, &options,
                                                            &chain);
            chains[i] = errors[i] ? nullptr : chain;
        }
    });
    scheduler.Finish();
    for (const libra_error_t error : errors) {
        if (error) {
            LOG_ERROR(Render_Vulkan, "Shader preset {} could not be made: {}", path,
                      ErrorText(api, error));
        }
    }
    if (!chains[0] || !chains[1]) {
        Free();
        return;
    }
    active = true;
    LOG_INFO(Render_Vulkan, "Shader preset {} loaded", path);
}

bool ShaderPresetRunner::BeginFrame(u64 vblank) {
    if (!Active()) {
        // The worker can fail after the view has been bound. Drain only on that failure.
        if (chains[0]) {
            scheduler.Finish();
            Free();
        }
        return false;
    }
    if (last_vblank != vblank) {
        if (last_vblank) {
            ++frame_count;
        }
        rendered = {};
        last_vblank = vblank;
    }
    return true;
}

ShaderPresetRunner::Target ShaderPresetRunner::Source(u32 screen, u32 width, u32 height) {
    Image& source = sources[screen];
    if (!Ensure(source, width, height, true)) {
        active = false;
        return {};
    }
    return Target{source_pass, source.framebuffer};
}

ShaderPresetRunner::Output ShaderPresetRunner::Run(u32 screen, u32 width, u32 height, bool portrait) {
    if (!Active() || width == 0 || height == 0) {
        return {};
    }
    const Image& source = sources[screen];
    Image& output = outputs[screen];
    if (!Ensure(output, width, height, false)) {
        active = false;
        return {};
    }

    frame_vk_opt_t options{};
    options.version = LIBRASHADER_CURRENT_VERSION;
    options.frame_direction = 1;
    options.total_subframes = 1;
    options.current_subframe = 1;
    options.frames_per_second = 60.0f;
    options.frametime_delta = 17;

    const libra_image_vk_t input{
        .handle = source.image,
        .format = static_cast<VkFormat>(source_format),
        .width = source.width,
        .height = source.height,
    };
    const libra_image_vk_t target{
        .handle = output.image,
        .format = static_cast<VkFormat>(OUTPUT_FORMAT),
        .width = width,
        .height = height,
    };
    // (The handle is kept as a plain pointer, librashader's own type is one too)
    auto* const chain = reinterpret_cast<libra_vk_filter_chain_t*>(&chains[screen]);
    scheduler.Record([this, api = &library->api, chain, input, target, frame = frame_count,
                      options](vk::CommandBuffer cmdbuf) {
        const vk::ImageSubresourceRange range{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
        const vk::ImageMemoryBarrier before{
            .srcAccessMask = vk::AccessFlagBits::eShaderRead,
            .dstAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = target.handle,
            .subresourceRange = range,
        };
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eFragmentShader,
                               vk::PipelineStageFlagBits::eColorAttachmentOutput, {}, {}, {},
                               before);
        if (Active()) {
            if (auto error = api->vk_filter_chain_frame(chain, cmdbuf, frame, input, target, nullptr,
                                                        nullptr, &options)) {
                active = false;
                LOG_ERROR(Render_Vulkan, "Shader preset: using original image: {}",
                          ErrorText(*api, error));
            }
        }
        // This view may already be in a descriptor. Complete it in the same command buffer,
        // including work queued before the recording thread reported the failure.
        const bool fallback = !Active();
        if (fallback) {
            auto read = before;
            read.image = input.handle;
            read.srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite |
                                 vk::AccessFlagBits::eShaderRead;
            read.dstAccessMask = vk::AccessFlagBits::eTransferRead;
            read.oldLayout = vk::ImageLayout::eShaderReadOnlyOptimal;
            read.newLayout = vk::ImageLayout::eTransferSrcOptimal;
            auto write = before;
            write.srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite;
            write.dstAccessMask = vk::AccessFlagBits::eTransferWrite;
            write.oldLayout = vk::ImageLayout::eColorAttachmentOptimal;
            write.newLayout = vk::ImageLayout::eTransferDstOptimal;
            cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eAllGraphics,
                                   vk::PipelineStageFlagBits::eTransfer, {}, {}, {},
                                   std::array{read, write});
            constexpr vk::ImageSubresourceLayers layer{vk::ImageAspectFlagBits::eColor, 0, 0, 1};
            const auto bounds = [](const libra_image_vk_t& image) {
                return std::array{vk::Offset3D{}, vk::Offset3D{static_cast<s32>(image.width),
                                                               static_cast<s32>(image.height), 1}};
            };
            const vk::ImageBlit region{layer, bounds(input), layer, bounds(target)};
            cmdbuf.blitImage(input.handle, read.newLayout, target.handle, write.newLayout, region,
                             vk::Filter::eNearest);
        }
        // Read by the screens' drawing, as the game's own images are
        const vk::ImageMemoryBarrier after{
            .srcAccessMask = fallback ? vk::AccessFlagBits::eTransferWrite
                                      : vk::AccessFlagBits::eColorAttachmentWrite,
            .dstAccessMask = vk::AccessFlagBits::eShaderRead,
            .oldLayout = fallback ? vk::ImageLayout::eTransferDstOptimal
                                  : vk::ImageLayout::eColorAttachmentOptimal,
            .newLayout = vk::ImageLayout::eGeneral,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = target.handle,
            .subresourceRange = range,
        };
        cmdbuf.pipelineBarrier(fallback ? vk::PipelineStageFlagBits::eTransfer
                                        : vk::PipelineStageFlagBits::eColorAttachmentOutput,
                               vk::PipelineStageFlagBits::eFragmentShader, {}, {}, {}, after);
    });
    rendered[screen] = {output.view, width, height, portrait};
    return rendered[screen];
}

void ShaderPresetRunner::Free() {
    active = false;
    rendered = {};
    last_vblank.reset();
    frame_count = 0;
    if (library) {
        for (void*& chain : chains) {
            if (chain) {
                auto handle = static_cast<libra_vk_filter_chain_t>(chain);
                library->api.vk_filter_chain_free(&handle);
                chain = nullptr;
            }
        }
    }
    for (Image& image : sources) {
        Destroy(image);
    }
    for (Image& image : outputs) {
        Destroy(image);
    }
}

bool ShaderPresetRunner::Ensure(Image& image, u32 width, u32 height, bool source) {
    if (image.image && image.width == width && image.height == height) {
        return true;
    }
    if (width > instance.MaxImageDimension2D() || height > instance.MaxImageDimension2D()) {
        LOG_WARNING(Render_Vulkan, "Shader preset: image {}x{} exceeds device limit", width, height);
        return false;
    }
    if (image.image) {
        // (Only when the screens are shown at another size)
        scheduler.Finish();
        Destroy(image);
    }
    const auto format = source ? source_format : OUTPUT_FORMAT;
    const VkImageUsageFlags transfer =
        source ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    const VkImageCreateInfo image_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = static_cast<VkFormat>(format),
        .extent = {width, height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | transfer,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    const VmaAllocationCreateInfo alloc_info = {
        .flags = VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT,
        .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
    };
    VkImage raw{};
    const VkResult result = vmaCreateImage(instance.GetAllocator(), &image_info, &alloc_info,
                                           &raw, &image.allocation, nullptr);
    if (result != VK_SUCCESS) {
        if (result == VK_ERROR_DEVICE_LOST) {
            GpuFault::FailDriver("shader preset image", static_cast<int>(result));
        }
        LOG_WARNING(Render_Vulkan, "Shader preset: image {}x{} unavailable: {}", width, height,
                    static_cast<int>(result));
        return false;
    }
    image.image = raw;
    const vk::Device device = instance.GetDevice();
    try {
        image.view = device.createImageView(vk::ImageViewCreateInfo{
            .image = image.image,
            .viewType = vk::ImageViewType::e2D,
            .format = format,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        });
        if (source) {
            image.framebuffer = device.createFramebuffer(vk::FramebufferCreateInfo{
                .renderPass = source_pass,
                .attachmentCount = 1,
                .pAttachments = &image.view,
                .width = width,
                .height = height,
                .layers = 1,
            });
        }
    } catch (const vk::SystemError& error) {
        Destroy(image);
        if (error.code().value() == VK_ERROR_DEVICE_LOST) {
            throw;
        }
        LOG_WARNING(Render_Vulkan, "Shader preset: target {}x{} unavailable: {}", width, height,
                    error.what());
        return false;
    }
    image.width = width;
    image.height = height;
    return true;
}

void ShaderPresetRunner::Destroy(Image& image) {
    if (!image.image) {
        return;
    }
    const vk::Device device = instance.GetDevice();
    if (image.framebuffer) {
        device.destroyFramebuffer(image.framebuffer);
    }
    device.destroyImageView(image.view);
    vmaDestroyImage(instance.GetAllocator(), static_cast<VkImage>(image.image), image.allocation);
    image = {};
}

} // namespace Vulkan
