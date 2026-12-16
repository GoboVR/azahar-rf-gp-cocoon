// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

// Copyright 2020 yuzu Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#include <cstddef>
#include <unordered_map>
#include "common/gpu_fault.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_master_semaphore.h"
#include "video_core/renderer_vulkan/vk_resource_pool.h"
#include "video_core/renderer_vulkan/vk_resource_pool_policy.h"

namespace Vulkan {

ResourcePool::ResourcePool(MasterSemaphore* master_semaphore_, std::size_t grow_step_)
    : master_semaphore{master_semaphore_}, grow_step{grow_step_} {}

std::size_t ResourcePool::CommitResource() {
    const auto ready = ResourcePoolPolicy::FindFree(
        ticks, hint_iterator, master_semaphore->KnownGpuTick(), [this] {
            master_semaphore->Refresh();
            GpuFault::Check();
            return master_semaphore->KnownGpuTick();
        });
    const std::size_t index = ready ? *ready : ManageOverflow();
    ticks[index] = master_semaphore->CurrentTick();
    hint_iterator = (index + 1) % ticks.size();
    return index;
}

std::size_t ResourcePool::ManageOverflow() {
    const std::size_t old_capacity = ticks.size();
    Allocate(old_capacity, old_capacity + grow_step);
    ticks.resize(old_capacity + grow_step);
    return old_capacity;
}

constexpr std::size_t COMMAND_BUFFER_POOL_SIZE = 4;

CommandPool::CommandPool(const Instance& instance, MasterSemaphore* master_semaphore)
    : ResourcePool{master_semaphore, COMMAND_BUFFER_POOL_SIZE}, instance{instance} {
    const vk::CommandPoolCreateInfo pool_create_info = {
        .flags = vk::CommandPoolCreateFlagBits::eTransient |
                 vk::CommandPoolCreateFlagBits::eResetCommandBuffer,
        .queueFamilyIndex = instance.GetGraphicsQueueFamilyIndex(),
    };
    const vk::Device device = instance.GetDevice();
    cmd_pool = device.createCommandPoolUnique(pool_create_info);
    if (instance.HasDebuggingToolAttached()) {
        SetObjectName(device, *cmd_pool, "CommandPool");
    }
}

CommandPool::~CommandPool() = default;

void CommandPool::Allocate(std::size_t begin, std::size_t end) {
    cmd_buffers.resize(end);

    const vk::CommandBufferAllocateInfo buffer_alloc_info = {
        .commandPool = *cmd_pool,
        .level = vk::CommandBufferLevel::ePrimary,
        .commandBufferCount = COMMAND_BUFFER_POOL_SIZE,
    };

    const vk::Device device = instance.GetDevice();
    const auto result =
        device.allocateCommandBuffers(&buffer_alloc_info, cmd_buffers.data() + begin);
    if (result != vk::Result::eSuccess) {
        GpuFault::Driver("command buffer allocation", static_cast<int>(result));
        throw GpuFault::Cancelled{};
    }

    if (instance.HasDebuggingToolAttached()) {
        for (std::size_t i = begin; i < end; ++i) {
            SetObjectName(device, cmd_buffers[i], "CommandPool: Command Buffer {}", i);
        }
    }
}

vk::CommandBuffer CommandPool::Commit() {
    const std::size_t index = CommitResource();
    return cmd_buffers[index];
}

constexpr u32 DESCRIPTOR_SET_BATCH = 64;
constexpr u32 DESCRIPTOR_MULTIPLIER = 4; // Increase capacity of each pool

DescriptorHeap::DescriptorHeap(const Instance& instance, MasterSemaphore* master_semaphore,
                               std::span<const vk::DescriptorSetLayoutBinding> bindings,
                               u32 descriptor_heap_count_)
    : ResourcePool{master_semaphore, DESCRIPTOR_SET_BATCH}, device{instance.GetDevice()},
      descriptor_heap_count{descriptor_heap_count_ * DESCRIPTOR_MULTIPLIER} { // Increase pool size
    // Create descriptor set layout.
    const vk::DescriptorSetLayoutCreateInfo layout_ci = {
        .bindingCount = static_cast<u32>(bindings.size()),
        .pBindings = bindings.data(),
    };
    descriptor_set_layout = device.createDescriptorSetLayoutUnique(layout_ci);
    if (instance.HasDebuggingToolAttached()) {
        SetObjectName(device, *descriptor_set_layout, "DescriptorSetLayout");
    }

    // Build descriptor set pool counts.
    std::unordered_map<vk::DescriptorType, u16> descriptor_type_counts;
    for (const auto& binding : bindings) {
        descriptor_type_counts[binding.descriptorType] += binding.descriptorCount;
    }
    for (const auto& [type, count] : descriptor_type_counts) {
        auto& pool_size = pool_sizes.emplace_back();
        pool_size.descriptorCount = count * descriptor_heap_count;
        pool_size.type = type;
    }

    // Create descriptor pool
    AppendDescriptorPool();
}

DescriptorHeap::~DescriptorHeap() = default;

void DescriptorHeap::Allocate(std::size_t begin, std::size_t end) {
    ASSERT(end - begin == DESCRIPTOR_SET_BATCH);
    descriptor_sets.resize(end);

    std::array<vk::DescriptorSetLayout, DESCRIPTOR_SET_BATCH> layouts;
    layouts.fill(*descriptor_set_layout);

    vk::DescriptorSetAllocateInfo alloc_info = {
        .descriptorSetCount = DESCRIPTOR_SET_BATCH,
        .pSetLayouts = layouts.data(),
    };

    using Allocation = ResourcePoolPolicy::Allocation;
    vk::Result result{};
    const bool allocated = ResourcePoolPolicy::AllocateBatch(pools.size(), [&](std::size_t i) {
        if (i == pools.size()) {
            AppendDescriptorPool();
        }
        alloc_info.descriptorPool = *pools[i];
        result = device.allocateDescriptorSets(&alloc_info, descriptor_sets.data() + begin);
        if (result == vk::Result::eSuccess) {
            return Allocation::Success;
        }
        // Fragmentation can also require switching pools on MoltenVK.
        if (result == vk::Result::eErrorOutOfPoolMemory ||
            result == vk::Result::eErrorFragmentedPool) {
            return Allocation::Exhausted;
        }
        return Allocation::Failed;
    });
    if (!allocated) {
        GpuFault::Driver("descriptor set allocation", static_cast<int>(result));
        throw GpuFault::Cancelled{};
    }
}

vk::DescriptorSet DescriptorHeap::Commit() {
    const std::size_t index = CommitResource();
    return descriptor_sets[index];
}

void DescriptorHeap::AppendDescriptorPool() {
    const vk::DescriptorPoolCreateInfo pool_info = {
        .flags = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet,
        .maxSets = descriptor_heap_count,
        .poolSizeCount = static_cast<u32>(pool_sizes.size()),
        .pPoolSizes = pool_sizes.data(),
    };
    pools.push_back(device.createDescriptorPoolUnique(pool_info));
}

} // namespace Vulkan
