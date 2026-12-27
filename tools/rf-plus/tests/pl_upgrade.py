"""Generate the headless PL migration test. Compile as for cache21.cpp, with assertions enabled."""
from pathlib import Path
import sys

tests = Path(__file__).resolve().parent
vk = tests.parents[2] / "src/video_core/renderer_vulkan"
cache = (tests / "cache21.cpp").read_text(encoding="utf-8")
source = (vk / "vk_shader_disk_cache.cpp").read_text(encoding="utf-8")


def part(text, start, stop):
    offset = text.index(start)
    return text[offset:text.index(stop, offset)]


# Use cache21's in-memory filesystem, queued writes and public cache fixture.
# The cache reader, writer, replacement and compaction bodies come from this build.
program = cache[:cache.index("namespace Old {")] + r"""
#include "common/scope_exit.h"
namespace GpuFault {
void QueueWork(Common::ThreadWorker& worker, const char*, std::function<void()> work) {
    worker.QueueWork(std::move(work));
}
}
"""
program += part(cache, "namespace New { struct ShaderDiskCache", "\n};\nShaderDiskCache::CacheEntry")
program += r"""
    enum class CacheFileType { PL_CACHE };
    enum ProgramType { VS, FS, GS };
    struct PLConfigEntry {
        static constexpr u8 EXPECTED_VERSION = 1;
        u64 version = EXPECTED_VERSION;
        struct { u64 shader_ids[3]{}; } pl_info;
    };
    int title_id{};
    CacheFile pl_cache;
    std::set<u64> fragment_shaders{5};
    static std::string GetPLFile(int, bool temp) { return temp ? "tmp" : "pl"; }
    static bool RecreateCache(CacheFile& file, CacheFileType) {
        if (!file.SwitchMode(CacheFile::CacheOpMode::RECREATE)) return false;
        file.Append(CacheEntryType::FILE_INFO, 0, u64{1}, false);
        return true;
    }
    bool CompactPLCache(const std::atomic_bool&, u32, u32);
    void AppendPLConfig(CacheFile&, const PLConfigEntry&, u64);
    u32 checkGuards(std::vector<std::pair<u64, size_t>> pending_configs, int version) {
        bool complete = false;
"""
program += part(source, "    complete = !pending_configs.empty()", "    return true;")
program += r"""
        const bool fs_complete = complete;
        struct Header { int source_hash; } header{version};
        const auto* file_info = &header;
        const auto GetSourceFileCacheVersionHash = [] { return 2; };
"""
program += part(source, "    const bool check_orphans =", "    size_t current_callback_index")
program += r"""
        u32 without_fragment_shader = 0;
        for (u64 id : {5, 7, 5, 7}) {
            PLConfigEntry data;
            data.pl_info.shader_ids[FS] = id;
            const auto* entry = &data;
"""
program += part(source, "            if (check_orphans &&", "            known_graphic_pipelines.emplace")
program += r"""
        }
        return orphans;
    }
};
"""
program += part(source, "ShaderDiskCache::CacheEntry ShaderDiskCache::CacheFile::ReadFirst",
                "std::string ShaderDiskCache::GetVSFile")
program += part(source, "bool ShaderDiskCache::ReplaceCache(", "bool ShaderDiskCache::RecreateCache(")
program += part(source, "bool ShaderDiskCache::CompactPLCache(", "void ShaderDiskCache::AppendVSConfigProgram")
program += part(source, "void ShaderDiskCache::AppendPLConfig(", "} // namespace Vulkan")
program += r"""
} // namespace New

using namespace FileUtil;
using Cache = New::ShaderDiskCache;
using Mode = Cache::CacheFile::CacheOpMode;

enum Case { Mixed, AllMissing, Cancel, ShortWrite, SyncFailure, RenameFailure, RollbackFailure, BadCount };

void run(Case test, bool atomic) {
    Cache cache;
    auto& pl = cache.pl_cache;
    atomic_fs = atomic;
    files.erase("pl.bak");
    files.erase("tmp");
    pl.SetFilePath("pl");
    assert(cache.RecreateCache(pl, Cache::CacheFileType::PL_CACHE));
    for (u64 id = 1; id <= 4; ++id) {
        Cache::PLConfigEntry entry;
        entry.pl_info.shader_ids[Cache::FS] = (id % 2 && test != AllMissing) ? 5 : 7;
        cache.AppendPLConfig(pl, entry, id);
    }
    assert(pl.SwitchMode(Mode::READ));
    const auto original = files.at("pl");
    const std::atomic_bool stop{test == Cancel};
    renames = 0;
    short_write = test == ShortWrite;
    sync_error = test == SyncFailure;
    if (test == RenameFailure) fail_renames.insert(atomic ? 1 : 2);
    if (test == RollbackFailure) fail_renames = {2, 3};
    const u32 missing = test == BadCount ? 1 : test == AllMissing ? 4 : 2;
    const bool ok = cache.CompactPLCache(stop, 5, missing);
    short_write = sync_error = false;
    fail_renames.clear();
    assert(ok == (test == Mixed || test == AllMissing));
    if (!ok) {
        assert(Cache::RecoverCache("tmp", "pl"));
        assert(files.at("pl") == original);
        return;
    }
    assert(pl.SwitchMode(Mode::APPEND));
    cache.AppendPLConfig(pl, Cache::PLConfigEntry{}, 9);
    assert(pl.SwitchMode(Mode::READ));
    assert(pl.GetTotalEntries() == (test == Mixed ? 4 : 2));
    auto curr = pl.ReadFirst();
    if (test == Mixed) {
        for (u64 id : {1, 3}) {
            curr = pl.ReadNext(curr);
            assert(curr.Valid() && curr.Id() == id);
        }
    }
    assert(pl.ReadNext(curr).Id() == 9);
}

int main() {
    Cache cache;
    assert(cache.checkGuards({}, 1) == 0);
    assert(cache.checkGuards({{5, 0}, {6, 1}}, 1) == 0);
    assert(cache.checkGuards({{5, 0}}, 2) == 0);
    assert(cache.checkGuards({{5, 0}}, 1) == 2);
    cache.fragment_shaders.insert(7);
    assert(cache.checkGuards({{5, 0}, {7, 1}}, 1) == 0);
    std::cout << "PASS 5 PL guards for missing, incomplete, matching and older caches\n";
    for (bool atomic : {true, false}) {
        for (auto test : {Mixed, AllMissing, Cancel, ShortWrite, SyncFailure, RenameFailure, BadCount})
            run(test, atomic);
    }
    run(RollbackFailure, false);
    std::cout << "PASS 15 PL compaction cases, preservation, backup recovery and append\n";
}
"""
Path(sys.argv[1]).write_text(program, encoding="utf-8")
