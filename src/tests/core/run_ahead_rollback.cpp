// Copyright Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

// What a Run-Ahead rollback has to keep or put back

#include <filesystem>
#include <memory>
#include <sstream>
#include <string>
#include <catch2/catch_test_macros.hpp>
#include "common/archives.h"
#include "common/file_util.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/file_sys/romfs_reader.h"
#include "core/hle/kernel/config_mem.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/shared_page.h"
#include "core/hle/service/system_save.h"
#include "core/memory.h"
#include "core/run_ahead_checkpoint_context.h"
#include "core/run_ahead_ram.h"

namespace {

template <typename T>
std::string SaveToString(const T& value) {
    std::ostringstream stream;
    {
        oarchive ar{stream};
        ar << value;
    }
    return stream.str();
}

template <typename T>
void LoadFromString(const std::string& data, T& value) {
    std::istringstream stream{data};
    iarchive ar{stream};
    ar >> value;
}

} // namespace

TEST_CASE("SharedPage is restored in place by a Run-Ahead rollback", "[core][run_ahead]") {
    Core::Timing timing(1, 100);
    SharedPage::Handler page{timing, 1'600'000'000};
    page.Set3DSlider(0.25f);
    const std::string checkpoint = SaveToString(page);
    const u64 time = page.GetSystemTimeSince2000();

    page.Set3DSlider(0.75f);
    LoadFromString(checkpoint, page);
    REQUIRE(page.GetSharedPage().sliderstate_3d == 0.25f);
    REQUIRE(page.GetSystemTimeSince2000() == time);
}

TEST_CASE("Run-Ahead rollback keeps the pages the game has mapped", "[core][run_ahead][kernel]") {
    Core::Timing timing(1, 100);
    Core::System system;
    Memory::MemorySystem memory{system};
    Kernel::KernelSystem kernel(memory, timing, [] {}, Kernel::MemoryMode::NewProd, 1);

    // Page tables survive a rollback and hold pointers to these
    auto* const shared_page = &kernel.GetSharedPageHandler();
    auto* const config_mem = &kernel.GetConfigMemHandler();
    kernel.PrepareForRunAheadRestore();
    REQUIRE(&kernel.GetSharedPageHandler() == shared_page);
    REQUIRE(&kernel.GetConfigMemHandler() == config_mem);
}

TEST_CASE("Run-Ahead defers system saves until canonical execution", "[core][run_ahead]") {
    struct Frame {
        bool predicting = true;
        bool abort_requested = false;

        bool IsRunAheadSpeculating() const {
            return predicting;
        }
        void NoteRunAheadSpeculationAbort() {
            abort_requested = true;
        }
    } frame;

    REQUIRE(Service::DeferSystemSaveWrite(frame));
    REQUIRE(frame.abort_requested);
    // The current IPC may still reach another mutation after requesting a rollback.
    CHECK(Service::DeferSystemSaveWrite(frame));

    frame = {.predicting = false};
    CHECK_FALSE(Service::DeferSystemSaveWrite(frame));
    CHECK_FALSE(frame.abort_requested);
}

TEST_CASE("RomFS handles belong to their checkpoint, not the session", "[core][run_ahead]") {
    struct Reader final : FileSys::RomFSReader {
        std::size_t GetSize() const override { return 0; }
        std::size_t ReadFile(std::size_t, std::size_t, u8*) override { return 0; }
        bool AllowsCachedReads() const override { return true; }
        bool CacheReady(std::size_t, std::size_t) override { return true; }
    };
    using Context = Core::RunAheadCheckpointContext;
    Context context;
    Context::Readers first, second;
    std::weak_ptr<Reader> old;
    {
        Context::Scope capture(context, nullptr, first);
        auto reader = std::make_shared<Reader>();
        old = reader;
        CHECK(context.PreserveRomFSReader(reader) == 1);
        CHECK(context.PreserveRomFSReader(reader) == 1);
    }
    auto current = std::make_shared<Reader>();
    {
        Context::Scope capture(context, nullptr, second);
        CHECK(context.PreserveRomFSReader(current) == 1);
    }
    REQUIRE_FALSE(old.expired());
    first.clear();
    CHECK(old.expired());
    Context::Scope restore(context, nullptr, second);
    CHECK(context.LookupRomFSReader(1) == current);
    CHECK_FALSE(context.LookupRomFSReader(2));
}

TEST_CASE("Run-Ahead does not hand back a closed file", "[core][run_ahead]") {
    const std::string path =
        (std::filesystem::temp_directory_path() / "azahar_run_ahead_closed_file.tmp").string();
    Core::RunAheadCheckpointContext context;

    context.StashDiskFile(1, std::make_unique<FileUtil::IOFile>(path, "wb"));
    REQUIRE(context.TakeDiskFile(1) != nullptr);

    auto closed = std::make_unique<FileUtil::IOFile>(path, "r+b");
    REQUIRE(closed->Close());
    context.StashDiskFile(1, std::move(closed));
    REQUIRE(context.TakeDiskFile(1) == nullptr);

    FileUtil::Delete(path);
}

TEST_CASE("Run-Ahead preserves distinct live handles across a toggle", "[core][run_ahead]") {
    Core::RunAheadCheckpointContext context;
    const auto first_id = context.AllocateDiskFileId();
    context.Reset();
    const auto second_id = context.AllocateDiskFileId();
    REQUIRE(first_id != second_id);

    // Even two handles to the same file must keep their own positions and access modes.
    const auto path = (std::filesystem::temp_directory_path() / "azahar_ra_toggle.tmp").string();
    auto first = std::make_unique<FileUtil::IOFile>(path, "wb");
    auto second = std::make_unique<FileUtil::IOFile>(path, "rb");
    const auto* first_handle = first.get();
    const auto* second_handle = second.get();
    context.StashDiskFile(first_id, std::move(first));
    context.StashDiskFile(second_id, std::move(second));
    CHECK(context.TakeDiskFile(first_id).get() == first_handle);
    CHECK(context.TakeDiskFile(second_id).get() == second_handle);
    FileUtil::Delete(path);
}

TEST_CASE("Run-Ahead callback stores without a host view undo cold pages", "[core][run_ahead]") {
    // Create the table before the host pool so no host view can be allocated.
    auto table = std::make_shared<Memory::PageTable>();
    REQUIRE(table->pointers.HostView() == nullptr);
    Core::System system;
    Memory::MemorySystem memory{system};
    memory.RegisterPageTable(table);
    memory.SetCurrentPageTable(table);
    constexpr VAddr base = Memory::HEAP_VADDR;
    memory.MapMemoryRegion(*table, base, Memory::CITRA_PAGE_SIZE, memory.GetFCRAMRef(0));
    memory.Write32(base, 123);

    Core::RunAheadRamDelta delta;
    const Core::RunAheadRamDelta::Region regions[] = {
        {memory.GetFCRAMPointer(0), Memory::CITRA_PAGE_SIZE, Memory::FCRAM_PADDR, true, false},
    };
    delta.Configure(regions, 1, 0);
    memory.UpdateRunAheadFaultView(delta);
    memory.SetRunAheadRamDelta(&delta);
    delta.BeginSpeculation();
    CHECK(delta.DirtyPageCount() == 0);
    SECTION("ordinary store") {
        memory.Write32(base, 456);
    }
    SECTION("exclusive store") {
        REQUIRE(memory.WriteExclusive32(base, 456, 123));
    }
    CHECK(delta.DirtyPageCount() == 1);
    CHECK(memory.Read32(base) == 456);
    delta.Rollback();
    memory.SetRunAheadRamDelta(nullptr);
    CHECK(memory.Read32(base) == 123);
}
