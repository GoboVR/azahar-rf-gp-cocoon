// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

// Copyright 2019 yuzu Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#include <numeric>
#include <utility>
#include "common/gpu_fault.h"
#include "video_core/perf_lab.h"
#include <algorithm>
#include <limits>
#include "common/alignment.h"
#include "common/assert.h"
#include "common/literals.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_memory_util.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_stream_buffer.h"
#include "video_core/renderer_vulkan/vk_resource_pool_policy.h"

namespace Vulkan {

namespace {

using namespace Common::Literals;

std::string_view BufferTypeName(BufferType type) {
    switch (type) {
    case BufferType::Upload:
        return "Upload";
    case BufferType::Download:
        return "Download";
    case BufferType::Stream:
        return "Stream";
    default:
        return "Invalid";
    }
}

vk::MemoryPropertyFlags MakePropertyFlags(BufferType type) {
    switch (type) {
    case BufferType::Upload:
        return vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent;
    case BufferType::Download:
        return vk::MemoryPropertyFlagBits::eHostVisible |
               vk::MemoryPropertyFlagBits::eHostCoherent | vk::MemoryPropertyFlagBits::eHostCached;
    case BufferType::Stream:
        return vk::MemoryPropertyFlagBits::eDeviceLocal | vk::MemoryPropertyFlagBits::eHostVisible |
               vk::MemoryPropertyFlagBits::eHostCoherent;
    default:
        UNREACHABLE_MSG("Unknown buffer type {}", type);
        return vk::MemoryPropertyFlagBits::eHostVisible;
    }
}

/// Get the preferred host visible memory type.
u32 GetMemoryType(const vk::PhysicalDeviceMemoryProperties& properties, BufferType type, u32 mask = ~0u) {
    vk::MemoryPropertyFlags flags = MakePropertyFlags(type);
    std::optional<u32> preferred_type;

    // Try to find a memory type with all the requested flags
    preferred_type = FindMemoryType(properties, flags, mask);
    if (preferred_type) {
        return *preferred_type;
    }

    // If not found, try removing flags one by one. What the processor reads back goes before
    // coherence: uncached memory reads it a word at a time (the Adreno 610 has cached memory only
    // non-coherent, and a download buffer there was uncached), while non-coherent memory only
    // needs the range invalidated once the GPU has written it (Invalidate).
    constexpr std::array remove_flags = {
        vk::MemoryPropertyFlagBits::eDeviceLocal,
        vk::MemoryPropertyFlagBits::eHostCached,
        vk::MemoryPropertyFlagBits::eHostCoherent,
    };
    constexpr std::array remove_flags_download = {
        vk::MemoryPropertyFlagBits::eDeviceLocal,
        vk::MemoryPropertyFlagBits::eHostCoherent,
        vk::MemoryPropertyFlagBits::eHostCached,
    };

    for (auto remove_flag : type == BufferType::Download ? remove_flags_download : remove_flags) {
        if ((flags & remove_flag) == vk::MemoryPropertyFlags{}) {
            continue;
        }
        flags &= ~remove_flag;
        preferred_type = FindMemoryType(properties, flags, mask);
        if (preferred_type) {
            return *preferred_type;
        }
    }

    // If still not found, try with only eHostVisible flag
    preferred_type = FindMemoryType(properties, vk::MemoryPropertyFlagBits::eHostVisible, mask);
    if (preferred_type) {
        return *preferred_type;
    }

    // If we reach here, we couldn't find any suitable memory type
    GpuFault::Report(GpuFault::Reason::Capacity, "memory type", "No compatible host-visible heap");
    throw GpuFault::Cancelled{};
}

constexpr u64 WATCHES_INITIAL_RESERVE = 0x1000;
constexpr u64 WATCHES_RESERVE_CHUNK = 0x1000;

} // Anonymous namespace

StreamBuffer::StreamBuffer(const Instance& instance_, Scheduler& scheduler_,
                           vk::BufferUsageFlags usage_, u64 size, BufferType type_, u64 minimum)
    : instance{instance_}, scheduler{scheduler_}, device{instance.GetDevice()},
      stream_buffer_size{size}, usage{usage_}, type{type_} {
    ReserveWatches(current_watches, WATCHES_INITIAL_RESERVE);
    ReserveWatches(previous_watches, WATCHES_INITIAL_RESERVE);
    CreateBuffers(size, minimum);
}

// A bind or map failure can occur after allocation. Release partial attempts too.
static void ReleaseBuffer(vk::Device device, vk::Buffer& buffer, vk::DeviceMemory& memory,
                          u8*& mapped) {
    if (mapped) {
        device.unmapMemory(memory);
        mapped = nullptr;
    }
    if (buffer) {
        device.destroyBuffer(buffer);
        buffer = VK_NULL_HANDLE;
    }
    if (memory) {
        device.freeMemory(memory);
        memory = VK_NULL_HANDLE;
    }
}

StreamBuffer::~StreamBuffer() {
    ReleaseBuffer(device, buffer, memory, mapped);
}

u64 StreamBuffer::UsableBytes() const noexcept {
    return !is_coherent && type == BufferType::Stream
               ? Common::AlignDown<u64>(stream_buffer_size, instance.NonCoherentAtomSize())
               : stream_buffer_size;
}

// Called between consumers or after a full flush, never from Invalidate itself.
// The caller still reads its span immediately after invalidating the mapping.
void StreamBuffer::ReleaseReadbacks() {
    auto* link = &prior_download;
    while (*link) {
        if (!(*link)->pending_downloads.empty()) {
            link = &(*link)->prior_download;
        } else {
            auto completed = std::move(*link);
            *link = std::move(completed->prior_download);
        }
    }
}

// Submission watches protect GPU writes. These sorted, atom-padded spans also
// protect CPU consumers that may be several submissions behind the GPU.
u64 StreamBuffer::DownloadOffset(u64 start, u64 bytes, u64 alignment) const {
    u64 candidate = Common::AlignUp<u64>(start, alignment);
    for (const auto& span : pending_downloads) {
        if (candidate + bytes <= span.offset)
            break;
        const u64 end = u64{span.offset} + span.size;
        if (end > candidate)
            candidate = Common::AlignUp<u64>(end, alignment);
    }
    return candidate;
}

void StreamBuffer::ReleaseSpan(u32 at) noexcept {
    const auto it = std::ranges::lower_bound(pending_downloads, at, {}, &DownloadSpan::offset);
    if (it != pending_downloads.end() && it->offset == at)
        pending_downloads.erase(it);
}

bool StreamBuffer::FitsDownload(u32 size) const {
    const auto atom = is_coherent ? u64{1} : instance.NonCoherentAtomSize();
    const auto alignment = std::max<u64>({16, atom, instance.StorageMinAlignment()});
    const auto bytes = Common::AlignUp<u64>(size, atom);
    return DownloadOffset(offset, bytes, alignment) + bytes <= stream_buffer_size;
}

// The GPU still owns its writes. Only drop the CPU reservation. The normal
// submission watches continue to protect the allocation from premature reuse.
void StreamBuffer::AbandonDownload(u32 at, const u8* address) noexcept {
    if (at < stream_buffer_size && mapped + at == address) {
        ReleaseSpan(at);
    } else if (prior_download) {
        prior_download->AbandonDownload(at, address);
        ReleaseReadbacks();
    }
}

void StreamBuffer::GrowTransfer(u32 required, bool rotate) {
    // Only transfer buffers are replaceable: vertex bindings and texel views cache handles.
    // Finish all users of the old handle first. Never release a late readback's CPU span.
    scheduler.Finish();
    GpuFault::Check();
    const u64 target = rotate ? std::max<u64>(required, stream_buffer_size) :
        std::min<u64>(std::numeric_limits<u32>::max(), std::max<u64>(required, stream_buffer_size * 2));
    auto replacement = std::make_unique<StreamBuffer>(instance, scheduler, usage, target, type,
                                                       required);
    LOG_INFO(Render_Vulkan, "[Compat1] {} transfer buffer grew from {} to {} bytes",
             BufferTypeName(type), stream_buffer_size, replacement->stream_buffer_size);
#ifdef GP_PERFLAB
    if (type == BufferType::Upload) {
        LOG_INFO(Render_Vulkan, "[Memory1] grow old={} new={} overlapping={} bytes",
                 memory_size, replacement->memory_size, memory_size + replacement->memory_size);
    }
#endif
    std::swap(buffer, replacement->buffer);
    std::swap(memory, replacement->memory);
    std::swap(mapped, replacement->mapped);
    std::swap(memory_size, replacement->memory_size);
    std::swap(stream_buffer_size, replacement->stream_buffer_size);
    std::swap(is_coherent, replacement->is_coherent);
    if (type == BufferType::Download && !pending_downloads.empty()) {
        replacement->pending_downloads.swap(pending_downloads);
        replacement->prior_download = std::move(prior_download);
        prior_download = std::move(replacement);
    }
    invalidation_mark.reset();
    current_watch_cursor = wait_cursor = wait_bound = offset = mapped_size = 0;
}

bool StreamBuffer::BeginDraw(u64 needed) {
    using Policy = ResourcePoolPolicy;
    const auto fit = Policy::FitDraw(stream_buffer_size, offset, needed);
    if (fit == Policy::DrawFit::Wrap) [[unlikely]] {
        // Do not discard still-live tail watches when wrapping early. Map performs
        // the normal watch swap and waits for the prefix before the first write.
        WaitPendingOperations(stream_buffer_size);
        offset = static_cast<u32>(stream_buffer_size);
    }
    return fit != Policy::DrawFit::TooLarge;
}

std::tuple<u8*, u32, bool> StreamBuffer::Map(u32 size, u64 alignment) {
    if (prior_download) [[unlikely]] {
        ReleaseReadbacks();
    }
    // Host writes and GPU readbacks must not share a non-coherent atom
    // with another in-flight reservation, even on a fallback memory heap.
    const auto padded = [&] { return Common::AlignUp<u64>(size, instance.NonCoherentAtomSize()); };
    u64 bytes = is_coherent ? size : padded();
#ifdef GP_PERFLAB
    const bool growing = bytes > stream_buffer_size;
    const u32 requested = size;
#endif
    if (bytes > stream_buffer_size) [[unlikely]] {
        const u64 required = padded(); // the replacement heap may not be coherent
        if (type == BufferType::Stream || required > std::numeric_limits<u32>::max()) {
            LOG_ERROR(Render_Vulkan, "[Compat1] map requested={} available={}", bytes,
                      stream_buffer_size);
            GpuFault::Report(GpuFault::Reason::Capacity, "stream map", "Oversized reservation");
            throw GpuFault::Cancelled{};
        }
        GrowTransfer(static_cast<u32>(required));
        bytes = is_coherent ? size : required;
    }
    // Depth/stencil downloads also bind the reserved range as a storage buffer.
    if (type == BufferType::Download)
        alignment = std::max<u64>(alignment, instance.StorageMinAlignment());
    if (!is_coherent && alignment) {
        alignment = std::lcm<u64>(alignment, instance.NonCoherentAtomSize());
    }
    u64 aligned = alignment ? Common::AlignUp<u64>(offset, alignment) : offset;
    u64 wrapped = 0;
    if (type == BufferType::Download) {
        aligned = DownloadOffset(offset, bytes, alignment);
        if (aligned + bytes > stream_buffer_size) {
            wrapped = DownloadOffset(0, bytes, alignment);
            if (wrapped + bytes > stream_buffer_size) {
                if (padded() > std::numeric_limits<u32>::max()) {
                    GpuFault::Report(GpuFault::Reason::Capacity, "download", "Oversized reservation");
                    throw GpuFault::Cancelled{};
                }
                GrowTransfer(static_cast<u32>(padded()), true);
                return Map(size, alignment);
            }
            // Do not lose an unwaited tail when a gap forces an early second wrap.
            WaitPendingOperations(stream_buffer_size);
        }
        if (pending_downloads.size() == pending_downloads.capacity())
            pending_downloads.reserve(std::max<std::size_t>(32, pending_downloads.size() * 2));
    }
    size = static_cast<u32>(bytes);
    mapped_size = size;
    offset = static_cast<u32>(std::min(aligned, stream_buffer_size));

    bool invalidate{false};
    if (u64{offset} + size > stream_buffer_size) {
        // The buffer would overflow, save the amount of used watches and reset the state.
        invalidate = true;
        invalidation_mark = current_watch_cursor;
        current_watch_cursor = 0;
        offset = static_cast<u32>(wrapped);

        // Swap watches and reset waiting cursors.
        std::swap(previous_watches, current_watches);
        wait_cursor = 0;
        wait_bound = 0;
    }

    const u64 mapped_upper_bound = u64{offset} + size;
    WaitPendingOperations(mapped_upper_bound);
#ifdef GP_PERFLAB
    if (type == BufferType::Upload) {
        const u64 completed = scheduler.GetMasterSemaphore()->KnownGpuTick();
        auto pending = VideoCore::PerfLab::PendingSpan(current_watches, current_watch_cursor,
                                                       mapped_upper_bound, completed);
        if (const auto count = invalidation_mark.value_or(0)) {
            pending += VideoCore::PerfLab::PendingSpan(previous_watches, count,
                                                       previous_watches[count - 1].upper_bound,
                                                       completed);
        }
        VideoCore::PerfLab::stats.Upload(requested, mapped_upper_bound, stream_buffer_size,
                                         invalidate, growing, pending);
    }
#endif

    return std::make_tuple(mapped + offset, offset, invalidate);
}

void StreamBuffer::Commit(u32 size) {
    const u64 bytes = !is_coherent
                          ? Common::AlignUp<u64>(size, instance.NonCoherentAtomSize())
                          : size;
    if (bytes > mapped_size || bytes + offset > stream_buffer_size) [[unlikely]] {
        GpuFault::Report(GpuFault::Reason::Capacity, "stream commit", "Reservation exceeded");
        throw GpuFault::Cancelled{};
    }
    size = static_cast<u32>(bytes);

    const vk::MappedMemoryRange range = {
        .memory = memory,
        .offset = offset,
        .size = size,
    };

    // (A download's range is invalidated when it is read, after the GPU wrote it: see Invalidate)
    if (!is_coherent && type != BufferType::Download && size != 0) {
        device.flushMappedMemoryRanges(range);
    }

    if (type == BufferType::Download) {
        const auto pos = std::ranges::lower_bound(pending_downloads, offset, {}, &DownloadSpan::offset);
        pending_downloads.insert(pos, DownloadSpan{offset, size});
    }
    offset += size;

    // Between wraps the offsets grow monotonically. All writes in one submission
    // retire together, so keep just its final bound. Map resets the cursor on wrap.
    const u64 tick = scheduler.CurrentTick();
    if (current_watch_cursor && current_watches[current_watch_cursor - 1].tick == tick) {
        current_watches[current_watch_cursor - 1].upper_bound = offset;
        return;
    }

    if (current_watch_cursor + 1 >= current_watches.size()) {
        // Ensure that there are enough watches.
        ReserveWatches(current_watches, WATCHES_RESERVE_CHUNK);
    }
    auto& watch = current_watches[current_watch_cursor++];
    watch.upper_bound = offset;
    watch.tick = tick;
}

void StreamBuffer::Invalidate(u32 at, u32 size, const u8* address) {
    if (at > stream_buffer_size || size > stream_buffer_size - at || mapped + at != address) {
        if (prior_download) {
            prior_download->Invalidate(at, size, address);
            return;
        }
        GpuFault::Report(GpuFault::Reason::Capacity, "readback", "Unknown mapping");
        throw GpuFault::Cancelled{};
    }
    ReleaseSpan(at);
    if (is_coherent || type != BufferType::Download || size == 0) {
        return;
    }
    // Whole atoms only; the stretch may reach past the buffer into the mapped memory's padding
    const u64 atom = std::max<u64>(instance.NonCoherentAtomSize(), 1);
    const u64 first = Common::AlignDown<u64>(at, atom);
    const u64 end = std::min<u64>(Common::AlignUp<u64>(u64{at} + size, atom), memory_size);
    if (end <= first) {
        return;
    }
    device.invalidateMappedMemoryRanges(vk::MappedMemoryRange{
        .memory = memory,
        .offset = first,
        .size = end == memory_size ? VK_WHOLE_SIZE : end - first,
    });
}

void StreamBuffer::CreateBuffers(u64 preferred_size, u64 minimum) {
    const vk::Device device = instance.GetDevice();
    const auto memory_properties = instance.GetPhysicalDevice().getMemoryProperties();
    const u32 preferred_type = GetMemoryType(memory_properties, type);
    const vk::MemoryType mem_type = memory_properties.memoryTypes[preferred_type];
    const u32 preferred_heap = mem_type.heapIndex;
    is_coherent =
        static_cast<bool>(mem_type.propertyFlags & vk::MemoryPropertyFlagBits::eHostCoherent);

    // Substract from the preferred heap size some bytes to avoid getting out of memory.
    const vk::DeviceSize heap_size = memory_properties.memoryHeaps[preferred_heap].size;
    // As per DXVK's example, using `heap_size / 2`
    const vk::DeviceSize allocable_size = heap_size / 2;

    vk::DeviceSize attempt_size = std::min(preferred_size, allocable_size);

    // Retry allocation until we reach minimum 8 KiB allocation size
    const vk::DeviceSize min_buffer_size = minimum ? minimum :
        std::min<vk::DeviceSize>(8_KiB, attempt_size);

    while (attempt_size && attempt_size >= min_buffer_size) {
        try {
            // Create buffer with current attempt size
            buffer = device.createBuffer({
                .size = attempt_size,
                .usage = usage,
            });

            const auto requirements_chain = device.getBufferMemoryRequirements2<
                vk::MemoryRequirements2, vk::MemoryDedicatedRequirements>({.buffer = buffer});

            const auto& requirements = requirements_chain.get<vk::MemoryRequirements2>();
            const auto& dedicated_requirements =
                requirements_chain.get<vk::MemoryDedicatedRequirements>();

            const u32 allowed = requirements.memoryRequirements.memoryTypeBits;
            if (!allowed) {
                device.destroyBuffer(buffer);
                buffer = VK_NULL_HANDLE;
                break;
            }
            u32 selected = preferred_type;
            if (!(allowed & (1u << preferred_type))) {
                try {
                    selected = GetMemoryType(memory_properties, type, allowed);
                } catch (const GpuFault::Cancelled&) {
                    ReleaseBuffer(device, buffer, memory, mapped);
                    throw;
                }
            }
            is_coherent = static_cast<bool>(memory_properties.memoryTypes[selected].propertyFlags &
                                            vk::MemoryPropertyFlagBits::eHostCoherent);
            if (dedicated_requirements.requiresDedicatedAllocation ||
                dedicated_requirements.prefersDedicatedAllocation) {
                vk::StructureChain<vk::MemoryAllocateInfo, vk::MemoryDedicatedAllocateInfo>
                    alloc_chain{};

                auto& alloc_info = alloc_chain.get<vk::MemoryAllocateInfo>();
                alloc_info.allocationSize = requirements.memoryRequirements.size;
                alloc_info.memoryTypeIndex = selected;

                auto& dedicated_alloc_info = alloc_chain.get<vk::MemoryDedicatedAllocateInfo>();
                dedicated_alloc_info.buffer = buffer;

                memory = device.allocateMemory(alloc_chain.get());
            } else {
                memory = device.allocateMemory({
                    .allocationSize = requirements.memoryRequirements.size,
                    .memoryTypeIndex = selected,
                });
            }

            // Allocation succeeded, bind and map
            device.bindBufferMemory(buffer, memory, 0);

            mapped = reinterpret_cast<u8*>(
                device.mapMemory(memory, 0, requirements.memoryRequirements.size));

            stream_buffer_size = static_cast<u64>(attempt_size);
            memory_size = requirements.memoryRequirements.size;

            LOG_INFO(Render_Vulkan, "Created {} buffer with size {} KiB (flags {})",
                     BufferTypeName(type), stream_buffer_size / 1024,
                     vk::to_string(memory_properties.memoryTypes[selected].propertyFlags));

            if (instance.HasDebuggingToolAttached()) {
                SetObjectName(device, buffer, "StreamBuffer({}): {} KiB {}", BufferTypeName(type),
                              stream_buffer_size / 1024, vk::to_string(mem_type.propertyFlags));
                SetObjectName(device, memory, "StreamBufferMemory({}): {} Kib {}",
                              BufferTypeName(type), stream_buffer_size / 1024,
                              vk::to_string(mem_type.propertyFlags));
            }

            return;
        } catch (const vk::SystemError& err) {
            ReleaseBuffer(device, buffer, memory, mapped);
            if (err.code().value() == static_cast<int>(vk::Result::eErrorDeviceLost)) {
                GpuFault::Driver("buffer allocation", err.code().value(), err.what());
                throw GpuFault::Cancelled{};
            }
            LOG_WARNING(Render_Vulkan, "Retrying smaller {} buffer after {} KiB failed: {}",
                        BufferTypeName(type), attempt_size / 1024, err.what());
            if (attempt_size == min_buffer_size) {
                break;
            }
            attempt_size = std::max(min_buffer_size, attempt_size / 2);
        }
    }
    LOG_ERROR(Render_Vulkan, "[Compat1] {} allocation failed preferred={} minimum={}",
              BufferTypeName(type), preferred_size, min_buffer_size);
    GpuFault::Report(GpuFault::Reason::Capacity, "allocation", "No usable stream buffer");
    throw GpuFault::Cancelled{};
}

void StreamBuffer::ReserveWatches(std::vector<Watch>& watches, std::size_t grow_size) {
    watches.resize(watches.size() + grow_size);
}

void StreamBuffer::WaitPendingOperations(u64 requested_upper_bound) {
    if (!invalidation_mark) {
        return;
    }
    // Each later tick on the same scheduler covers every earlier submission.
    u64 required_tick = 0;
    while (requested_upper_bound > wait_bound && wait_cursor < *invalidation_mark) {
        auto& watch = previous_watches[wait_cursor];
        wait_bound = watch.upper_bound;
        required_tick = watch.tick;
        ++wait_cursor;
    }
    if (required_tick && !scheduler.IsFree(required_tick)) {
#ifdef GP_PERFLAB
        const auto start = VideoCore::PerfLab::Clock::now();
#endif
        scheduler.Wait(required_tick);
#ifdef GP_PERFLAB
        if (type == BufferType::Upload) {
            VideoCore::PerfLab::stats.UploadWait(VideoCore::PerfLab::Clock::now() - start);
        }
#endif
    }
}

} // namespace Vulkan
