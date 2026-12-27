// Copyright 2017-2025 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#include <new>
#include <stdexcept>
#include <catch2/catch_test_macros.hpp>
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/ipc.h"
#include "core/hle/kernel/client_port.h"
#include "core/hle/kernel/errors.h"
#include "core/hle/kernel/event.h"
#include "core/hle/kernel/handle_table.h"
#include "core/hle/kernel/hle_ipc.h"
#include "core/hle/kernel/process.h"
#include "core/hle/kernel/resource_limit.h"
#include "core/hle/kernel/server_session.h"
#include "core/hle/kernel/thread.h"

namespace Kernel {

TEST_CASE("Terminated IPC releases the save barrier after worker completion", "[kernel][savestate]") {
    Core::Timing timing(1, 100);
    timing.SetCurrentTimer(0);
    Core::System system;
    Memory::MemorySystem memory{system};
    KernelSystem kernel(memory, timing, [] {}, MemoryMode::NewProd, 1);
    auto [server, client] = kernel.CreateSessionPair();
    auto thread = std::make_shared<Thread>(kernel, 0);
    thread->thread_id = 42;
    thread->tls_address = Memory::TLS_AREA_VADDR;
    auto context = std::make_shared<HLERequestContext>(kernel, std::move(server), thread);
    Common::ThreadWorker worker(1, "IPC test");
    bool replied = false;
    const auto reply = [&](HLERequestContext&) { replied = true; };
    SECTION("timer already queued") {
        context->RunAsync([](auto&) { return 1000; }, reply, false);
    }
    SECTION("cross-thread wakeup arrives after Stop") {
        context->RunOnThreadWorker(worker, [](auto&) { return 0; }, reply);
        worker.WaitForRequests();
    }
    SECTION("failed worker's queued wakeup arrives after Stop") {
        context->RunOnThreadWorker(worker, [](auto&) -> s64 { throw std::bad_alloc{}; }, reply);
        worker.WaitForRequests();
    }
    bool in_flight = false;
    std::atomic_bool completed{};
    SECTION("client terminated while the worker is still running") {
        in_flight = true;
        context->RunOnThreadWorker(worker, [&](auto& request) {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (!request.IsCancelled() && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::yield();
            }
            completed = request.IsCancelled();
            return 0;
        }, reply);
    }
    REQUIRE(kernel.AreAsyncOperationsPending());
    thread->Stop();
    CHECK_FALSE(kernel.AreAsyncOperationsPending());
    CHECK_FALSE(thread->wakeup_callback);
    CHECK(context->IsCancelled());
    CHECK(completed.load() == in_flight);
    for (int i = 0; i < 3; ++i) {
        auto timer = timing.GetTimer(0);
        timer->AddTicks(timer->GetDowncount());
        timer->Advance();
        timer->SetNextSlice();
    }
    CHECK_FALSE(replied);
    CHECK_FALSE(kernel.AreAsyncOperationsPending());
}

TEST_CASE("IPC workers wake clients and publish only complete results",
          "[kernel][savestate]") {
    Core::Timing timing(1, 100);
    timing.SetCurrentTimer(0);
    Core::System system;
    Memory::MemorySystem memory{system};
    KernelSystem kernel(memory, timing, [] {}, MemoryMode::NewProd, 1);
    auto process = kernel.CreateProcess(kernel.CreateCodeSet("", 0));
    process->resource_limit =
        kernel.ResourceLimit().GetForCategory(ResourceLimitCategory::Application);
    REQUIRE(process->resource_limit->Reserve(ResourceLimitType::Thread, 1));
    MemoryRef code{std::make_shared<BufferMem>(Memory::CITRA_PAGE_SIZE)};
    auto mapping = process->vm_manager.MapBackingMemory(
        Memory::HEAP_VADDR, code, Memory::CITRA_PAGE_SIZE, MemoryState::Private);
    REQUIRE(mapping.Code() == ResultSuccess);
    auto created =
        kernel.CreateThread("IPC client", Memory::HEAP_VADDR, 32, 0, 0, 0, process, false);
    REQUIRE(created.Code() == ResultSuccess);
    auto thread = *created;
    auto [server, client] = kernel.CreateSessionPair();
    auto context = std::make_shared<HLERequestContext>(kernel, std::move(server), thread);
    context->CommandBuffer()[0] = IPC::MakeHeader(0x802, 2, 2);
    int replies = 0;
    const auto reply = [&](HLERequestContext& ctx) {
        ++replies;
        ctx.CommandBuffer()[0] = IPC::MakeHeader(0x802, 1, 0);
        ctx.CommandBuffer()[1] = ResultSuccess.raw;
    };
    auto timer = timing.GetTimer(0);
    timer->Advance();
    const auto next_event = timer->GetNextEventTime();
    Result expected = ResultUnknown;
    SECTION("host-only async task fails") {
        context->RunAsync([](auto&) -> s64 { throw std::runtime_error("failed read"); }, reply,
                          true, false);
        CHECK_FALSE(kernel.AreAsyncMemoryOperationsPending());
    }
    SECTION("file worker fails") {
        Common::ThreadWorker worker(1, "IPC test");
        context->RunOnThreadWorker(worker, [](auto&) -> s64 { throw std::bad_alloc{}; }, reply);
        worker.WaitForRequests();
        CHECK(kernel.AreAsyncMemoryOperationsPending());
        expected = ResultOutOfMemory;
    }
    SECTION("successful task") {
        context->RunAsync([](auto&) { return 0; }, reply);
        expected = ResultSuccess;
    }
    REQUIRE(kernel.AreAsyncOperationsPending());
    // The worker reads the current timer to schedule its wakeup. Wait for the
    // queued event before advancing that timer.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (timer->GetNextEventTime() == next_event && std::chrono::steady_clock::now() < deadline) {
        timer->MoveEvents();
        std::this_thread::yield();
    }
    REQUIRE(timer->GetNextEventTime() != next_event);
    for (int i = 0; i < 3; ++i) {
        timer->SetNextSlice();
        timer->AddTicks(timer->GetDowncount());
        timer->Advance();
    }
    REQUIRE_FALSE(kernel.AreAsyncOperationsPending());
    CHECK_FALSE(kernel.AreAsyncMemoryOperationsPending());
    CHECK(thread->status == ThreadStatus::Ready);
    CHECK_FALSE(thread->wakeup_callback);
    CHECK(replies == (expected == ResultSuccess ? 1 : 0));
    std::array<u32_le, 2> response{};
    memory.ReadBlock(*process, thread->GetCommandBufferAddress(), response.data(), sizeof(response));
    CHECK(response[0] == IPC::MakeHeader(0x802, 1, 0));
    CHECK(response[1] == expected.raw);
}

TEST_CASE("Restore starts a new performance interval", "[core][savestate]") {
    using namespace std::chrono_literals;
    auto stats = std::make_unique<Core::PerfStats>(0);
    stats->GetAndResetStats(100s);
    for (auto time : {40s, 120s}) {
        stats->GetAndResetStats(time);
        CHECK(stats->GetLastStats().emulation_speed == 0);
        CHECK(stats->GetAndResetStats().emulation_speed == 0);
        stats->BeginSystemFrame();
        stats->EndSystemFrame(time + 16ms);
        CHECK(stats->GetAndResetStats().emulation_speed > 0);
        CHECK(stats->GetAndResetStats().emulation_speed == 0);
    }
}

static std::shared_ptr<Object> MakeObject(Kernel::KernelSystem& kernel) {
    return kernel.CreateEvent(ResetType::OneShot);
}

TEST_CASE("HLERequestContext::PopulateFromIncomingCommandBuffer", "[core][kernel]") {
    Core::Timing timing(1, 100);
    Core::System system;
    Memory::MemorySystem memory{system};
    Kernel::KernelSystem kernel(memory, timing, [] {}, Kernel::MemoryMode::NewProd, 1);
    auto [server, client] = kernel.CreateSessionPair();
    HLERequestContext context(kernel, std::move(server), nullptr);

    auto process = kernel.CreateProcess(kernel.CreateCodeSet("", 0));

    SECTION("works with empty cmdbuf") {
        const u32_le input[]{
            IPC::MakeHeader(0x1234, 0, 0),
        };

        context.PopulateFromIncomingCommandBuffer(input, process);

        REQUIRE(context.CommandBuffer()[0] == 0x12340000);
    }

    SECTION("translates regular params") {
        const u32_le input[]{
            IPC::MakeHeader(0, 3, 0),
            0x12345678,
            0x21122112,
            0xAABBCCDD,
        };

        context.PopulateFromIncomingCommandBuffer(input, process);

        auto* output = context.CommandBuffer();
        REQUIRE(output[1] == 0x12345678);
        REQUIRE(output[2] == 0x21122112);
        REQUIRE(output[3] == 0xAABBCCDD);
    }

    SECTION("translates move handles") {
        auto a = MakeObject(kernel);
        Handle a_handle;
        process->handle_table.Create(std::addressof(a_handle), a);
        const u32_le input[]{
            IPC::MakeHeader(0, 0, 2),
            IPC::MoveHandleDesc(1),
            a_handle,
        };

        context.PopulateFromIncomingCommandBuffer(input, process);

        auto* output = context.CommandBuffer();
        REQUIRE(context.GetIncomingHandle(output[2]) == a);
        REQUIRE(process->handle_table.GetGeneric(a_handle) == nullptr);
    }

    SECTION("translates copy handles") {
        auto a = MakeObject(kernel);
        Handle a_handle;
        process->handle_table.Create(std::addressof(a_handle), a);
        const u32_le input[]{
            IPC::MakeHeader(0, 0, 2),
            IPC::CopyHandleDesc(1),
            a_handle,
        };

        context.PopulateFromIncomingCommandBuffer(input, process);

        auto* output = context.CommandBuffer();
        REQUIRE(context.GetIncomingHandle(output[2]) == a);
        REQUIRE(process->handle_table.GetGeneric(a_handle) == a);
    }

    SECTION("translates multi-handle descriptors") {
        auto a = MakeObject(kernel);
        auto b = MakeObject(kernel);
        auto c = MakeObject(kernel);
        Handle a_handle, b_handle, c_handle;
        process->handle_table.Create(std::addressof(a_handle), a);
        process->handle_table.Create(std::addressof(b_handle), b);
        process->handle_table.Create(std::addressof(c_handle), c);
        const u32_le input[]{
            IPC::MakeHeader(0, 0, 5),
            IPC::MoveHandleDesc(2),
            a_handle,
            b_handle,
            IPC::MoveHandleDesc(1),
            c_handle,
        };

        context.PopulateFromIncomingCommandBuffer(input, process);

        auto* output = context.CommandBuffer();
        REQUIRE(context.GetIncomingHandle(output[2]) == a);
        REQUIRE(context.GetIncomingHandle(output[3]) == b);
        REQUIRE(context.GetIncomingHandle(output[5]) == c);
    }

    SECTION("translates null handles") {
        const u32_le input[]{
            IPC::MakeHeader(0, 0, 2),
            IPC::MoveHandleDesc(1),
            0,
        };

        auto result = context.PopulateFromIncomingCommandBuffer(input, process);

        REQUIRE(result == ResultSuccess);
        auto* output = context.CommandBuffer();
        REQUIRE(context.GetIncomingHandle(output[2]) == nullptr);
    }

    SECTION("translates CallingPid descriptors") {
        const u32_le input[]{
            IPC::MakeHeader(0, 0, 2),
            IPC::CallingPidDesc(),
            0x98989898,
        };

        context.PopulateFromIncomingCommandBuffer(input, process);

        REQUIRE(context.CommandBuffer()[2] == process->process_id);
    }

    SECTION("translates StaticBuffer descriptors") {
        auto mem = std::make_shared<BufferMem>(Memory::CITRA_PAGE_SIZE);
        MemoryRef buffer{mem};
        std::fill(buffer.GetPtr(), buffer.GetPtr() + buffer.GetSize(), 0xAB);

        VAddr target_address = 0x10000000;
        auto result = process->vm_manager.MapBackingMemory(
            target_address, buffer, static_cast<u32>(buffer.GetSize()), MemoryState::Private);
        REQUIRE(result.Code() == ResultSuccess);

        const u32_le input[]{
            IPC::MakeHeader(0, 0, 2),
            IPC::StaticBufferDesc(buffer.GetSize(), 0),
            target_address,
        };

        context.PopulateFromIncomingCommandBuffer(input, process);

        CHECK(context.GetStaticBuffer(0) == mem->Vector());

        REQUIRE(process->vm_manager.UnmapRange(
                    target_address, static_cast<u32>(buffer.GetSize())) == ResultSuccess);
    }

    SECTION("translates MappedBuffer descriptors") {
        auto mem = std::make_shared<BufferMem>(Memory::CITRA_PAGE_SIZE);
        MemoryRef buffer{mem};
        std::fill(buffer.GetPtr(), buffer.GetPtr() + buffer.GetSize(), 0xCD);

        VAddr target_address = 0x10000000;
        auto result = process->vm_manager.MapBackingMemory(
            target_address, buffer, static_cast<u32>(buffer.GetSize()), MemoryState::Private);
        REQUIRE(result.Code() == ResultSuccess);

        const u32_le input[]{
            IPC::MakeHeader(0, 0, 2),
            IPC::MappedBufferDesc(buffer.GetSize(), IPC::R),
            target_address,
        };

        context.PopulateFromIncomingCommandBuffer(input, process);

        std::vector<u8> other_buffer(buffer.GetSize());
        context.GetMappedBuffer(0).Read(other_buffer.data(), 0, buffer.GetSize());

        CHECK(other_buffer == mem->Vector());

        REQUIRE(process->vm_manager.UnmapRange(
                    target_address, static_cast<u32>(buffer.GetSize())) == ResultSuccess);
    }

    SECTION("translates mixed params") {
        auto mem_static = std::make_shared<BufferMem>(Memory::CITRA_PAGE_SIZE);
        MemoryRef buffer_static{mem_static};
        std::fill(buffer_static.GetPtr(), buffer_static.GetPtr() + buffer_static.GetSize(), 0xCE);

        auto mem_mapped = std::make_shared<BufferMem>(Memory::CITRA_PAGE_SIZE);
        MemoryRef buffer_mapped{mem_mapped};
        std::fill(buffer_mapped.GetPtr(), buffer_mapped.GetPtr() + buffer_mapped.GetSize(), 0xDF);

        VAddr target_address_static = 0x10000000;
        auto result = process->vm_manager.MapBackingMemory(
            target_address_static, buffer_static, static_cast<u32>(buffer_static.GetSize()),
            MemoryState::Private);
        REQUIRE(result.Code() == ResultSuccess);

        VAddr target_address_mapped = 0x20000000;
        result = process->vm_manager.MapBackingMemory(target_address_mapped, buffer_mapped,
                                                      static_cast<u32>(buffer_mapped.GetSize()),
                                                      MemoryState::Private);
        REQUIRE(result.Code() == ResultSuccess);

        auto a = MakeObject(kernel);
        Handle a_handle;
        process->handle_table.Create(std::addressof(a_handle), a);
        const u32_le input[]{
            IPC::MakeHeader(0, 2, 8),
            0x12345678,
            0xABCDEF00,
            IPC::MoveHandleDesc(1),
            a_handle,
            IPC::CallingPidDesc(),
            0,
            IPC::StaticBufferDesc(buffer_static.GetSize(), 0),
            target_address_static,
            IPC::MappedBufferDesc(buffer_mapped.GetSize(), IPC::R),
            target_address_mapped,
        };

        context.PopulateFromIncomingCommandBuffer(input, process);

        auto* output = context.CommandBuffer();
        CHECK(output[1] == 0x12345678);
        CHECK(output[2] == 0xABCDEF00);
        CHECK(context.GetIncomingHandle(output[4]) == a);
        CHECK(output[6] == process->process_id);
        CHECK(context.GetStaticBuffer(0) == mem_static->Vector());
        std::vector<u8> other_buffer(buffer_mapped.GetSize());
        context.GetMappedBuffer(0).Read(other_buffer.data(), 0, buffer_mapped.GetSize());
        CHECK(other_buffer == mem_mapped->Vector());

        REQUIRE(process->vm_manager.UnmapRange(target_address_static,
                                               static_cast<u32>(buffer_static.GetSize())) ==
                ResultSuccess);
        REQUIRE(process->vm_manager.UnmapRange(target_address_mapped,
                                               static_cast<u32>(buffer_mapped.GetSize())) ==
                ResultSuccess);
    }
}

TEST_CASE("HLERequestContext::WriteToOutgoingCommandBuffer", "[core][kernel]") {
    Core::Timing timing(1, 100);
    Core::System system;
    Memory::MemorySystem memory{system};
    Kernel::KernelSystem kernel(memory, timing, [] {}, Kernel::MemoryMode::NewProd, 1);
    auto [server, client] = kernel.CreateSessionPair();
    HLERequestContext context(kernel, std::move(server), nullptr);

    auto process = kernel.CreateProcess(kernel.CreateCodeSet("", 0));
    auto* input = context.CommandBuffer();
    u32_le output[IPC::COMMAND_BUFFER_LENGTH];

    SECTION("works with empty cmdbuf") {
        input[0] = IPC::MakeHeader(0x1234, 0, 0);

        context.WriteToOutgoingCommandBuffer(output, *process);

        REQUIRE(output[0] == 0x12340000);
    }

    SECTION("translates regular params") {
        input[0] = IPC::MakeHeader(0, 3, 0);
        input[1] = 0x12345678;
        input[2] = 0x21122112;
        input[3] = 0xAABBCCDD;

        context.WriteToOutgoingCommandBuffer(output, *process);

        REQUIRE(output[1] == 0x12345678);
        REQUIRE(output[2] == 0x21122112);
        REQUIRE(output[3] == 0xAABBCCDD);
    }

    SECTION("translates move/copy handles") {
        auto a = MakeObject(kernel);
        auto b = MakeObject(kernel);
        input[0] = IPC::MakeHeader(0, 0, 4);
        input[1] = IPC::MoveHandleDesc(1);
        input[2] = context.AddOutgoingHandle(a);
        input[3] = IPC::CopyHandleDesc(1);
        input[4] = context.AddOutgoingHandle(b);

        context.WriteToOutgoingCommandBuffer(output, *process);

        REQUIRE(process->handle_table.GetGeneric(output[2]) == a);
        REQUIRE(process->handle_table.GetGeneric(output[4]) == b);
    }

    SECTION("translates null handles") {
        input[0] = IPC::MakeHeader(0, 0, 2);
        input[1] = IPC::MoveHandleDesc(1);
        input[2] = context.AddOutgoingHandle(nullptr);

        auto result = context.WriteToOutgoingCommandBuffer(output, *process);

        REQUIRE(result == ResultSuccess);
        REQUIRE(output[2] == 0);
    }

    SECTION("translates multi-handle descriptors") {
        auto a = MakeObject(kernel);
        auto b = MakeObject(kernel);
        auto c = MakeObject(kernel);
        input[0] = IPC::MakeHeader(0, 0, 5);
        input[1] = IPC::MoveHandleDesc(2);
        input[2] = context.AddOutgoingHandle(a);
        input[3] = context.AddOutgoingHandle(b);
        input[4] = IPC::CopyHandleDesc(1);
        input[5] = context.AddOutgoingHandle(c);

        context.WriteToOutgoingCommandBuffer(output, *process);

        REQUIRE(process->handle_table.GetGeneric(output[2]) == a);
        REQUIRE(process->handle_table.GetGeneric(output[3]) == b);
        REQUIRE(process->handle_table.GetGeneric(output[5]) == c);
    }

    SECTION("translates StaticBuffer descriptors") {
        std::vector<u8> input_buffer(Memory::CITRA_PAGE_SIZE);
        std::fill(input_buffer.begin(), input_buffer.end(), 0xAB);

        context.AddStaticBuffer(0, input_buffer);

        auto output_mem = std::make_shared<BufferMem>(Memory::CITRA_PAGE_SIZE);
        MemoryRef output_buffer{output_mem};

        VAddr target_address = 0x10000000;
        auto result = process->vm_manager.MapBackingMemory(
            target_address, output_buffer, static_cast<u32>(output_buffer.GetSize()),
            MemoryState::Private);
        REQUIRE(result.Code() == ResultSuccess);

        input[0] = IPC::MakeHeader(0, 0, 2);
        input[1] = IPC::StaticBufferDesc(input_buffer.size(), 0);
        input[2] = target_address;

        // An entire command buffer plus enough space for one static buffer descriptor and its
        // target address
        std::array<u32_le, IPC::COMMAND_BUFFER_LENGTH + 2> output_cmdbuff;
        // Set up the output StaticBuffer
        output_cmdbuff[IPC::COMMAND_BUFFER_LENGTH] =
            IPC::StaticBufferDesc(output_buffer.GetSize(), 0);
        output_cmdbuff[IPC::COMMAND_BUFFER_LENGTH + 1] = target_address;

        context.WriteToOutgoingCommandBuffer(output_cmdbuff.data(), *process);

        CHECK(output_mem->Vector() == input_buffer);
        REQUIRE(process->vm_manager.UnmapRange(
                    target_address, static_cast<u32>(output_buffer.GetSize())) == ResultSuccess);
    }

    SECTION("translates StaticBuffer descriptors") {
        std::vector<u8> input_buffer(Memory::CITRA_PAGE_SIZE);
        std::fill(input_buffer.begin(), input_buffer.end(), 0xAB);

        auto output_mem = std::make_shared<BufferMem>(Memory::CITRA_PAGE_SIZE);
        MemoryRef output_buffer{output_mem};

        VAddr target_address = 0x10000000;
        auto result = process->vm_manager.MapBackingMemory(
            target_address, output_buffer, static_cast<u32>(output_buffer.GetSize()),
            MemoryState::Private);
        REQUIRE(result.Code() == ResultSuccess);

        const u32_le input_cmdbuff[]{
            IPC::MakeHeader(0, 0, 2),
            IPC::MappedBufferDesc(output_buffer.GetSize(), IPC::W),
            target_address,
        };

        context.PopulateFromIncomingCommandBuffer(input_cmdbuff, process);

        context.GetMappedBuffer(0).Write(input_buffer.data(), 0, input_buffer.size());

        input[0] = IPC::MakeHeader(0, 0, 2);
        input[1] = IPC::MappedBufferDesc(output_buffer.GetSize(), IPC::W);
        input[2] = 0;

        context.WriteToOutgoingCommandBuffer(output, *process);

        CHECK(output[1] == IPC::MappedBufferDesc(output_buffer.GetSize(), IPC::W));
        CHECK(output[2] == target_address);
        CHECK(output_mem->Vector() == input_buffer);
        REQUIRE(process->vm_manager.UnmapRange(
                    target_address, static_cast<u32>(output_buffer.GetSize())) == ResultSuccess);
    }
}

} // namespace Kernel
