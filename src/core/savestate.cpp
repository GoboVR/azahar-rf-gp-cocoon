// Copyright 2020-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <sstream>
#include <string_view>
#if defined(ANDROID) && !defined(HAVE_LIBRETRO_VFS)
#include <cerrno>
#include <sys/stat.h>
#include "common/android_utils.h"
#endif
#include <utility>
#include <cryptopp/hex.h>
#include <fmt/ranges.h>
#include <xxhash.h>
#include "common/archives.h"
#include "common/external_content.h"
#include "common/file_util.h"
#include "common/gpu_fault.h"
#include "common/logging/log.h"
#include "common/scm_rev.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "common/swap.h"
#include "common/zstd_compression.h"
#include "core/arm/arm_interface.h"
#include "core/core.h"
#include "core/file_sys/bundled_mods.h"
#include "core/heuristics/savestate_compatibility_policy.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/process.h"
#include "core/hle/kernel/thread.h"
#include "core/loader/boot_code.h"
#include "core/loader/loader.h"
#include "core/memory.h"
#include "core/movie.h"
#include "core/savestate.h"
#include "core/savestate_io.h"
#include "network/network.h"

namespace Core {

#pragma pack(push, 1)
struct AzrfSaveStateMetaV1 {
    std::array<u8, 4> magic{};       ///< {'A', 'Z', 'R', 'F'}
    u16_le meta_version{};           ///< SaveStateCompatibilityPolicy::Thresholds::META_VERSION
    u16_le schema_version{};         ///< SaveStateCompatibilityPolicy::Thresholds::CURRENT_SCHEMA_VERSION
    u32_le hw_flags{};               ///< bit 0: is_new_3ds, bits 8..15: mem_mode, bit 16: ext_code, bit 17: ext_exhdr
    u32_le extra_bss_size{};         ///< Extra .bss bytes allocated beyond the game's own .bss
    u64_le base_code_hash{};         ///< CityHash64 of unpatched cartridge .text + .rodata
    u64_le patched_code_hash{};      ///< CityHash64 of patched boot .text + .rodata
    std::array<char, 64> mod_name{}; ///< Null-terminated active mod summary
    u64_le payload_size{};           ///< Compressed ZSTD payload byte count (0 = absent / legacy)
    u64_le payload_xxh3{};           ///< XXH3-64 hash of compressed ZSTD payload bytes
    std::array<u64_le, 2> external_content{}; ///< Previously reserved. Zero for old states.
};
static_assert(sizeof(AzrfSaveStateMetaV1) == 128, "AzrfSaveStateMetaV1 must be 128 bytes");

struct CSTHeader {
    std::array<u8, 4> filetype{};    /// Unique Identifier to check the file type (always "CST"0x1B)
    u64_le program_id{};             /// ID of the ROM being executed. Also called title_id
    std::array<u8, 20> revision{};   /// Git hash of the revision this savestate was created with
    u64_le time{};                   /// The time when this save state was created
    std::array<u8, 20> build_name{}; /// The build name (Canary/Nightly) with the version number
    u32_le zero{};                   /// Should be zero, just in case.
    std::array<u8, 20> build_version{}; /// Latest build version, used as compatibility.
    u32_le zero_2{};                    /// Should be zero, just in case.

    AzrfSaveStateMetaV1 azrf_meta{}; /// Azahar RF compatibility metadata (all zeros in legacy files)
    std::array<u8, 40> reserved{};   /// Make heading 256 bytes so it has consistent size
};
static_assert(sizeof(CSTHeader) == 256, "CSTHeader should be 256 bytes");
#pragma pack(pop)

constexpr std::array<u8, 4> header_magic_bytes{{'C', 'S', 'T', 0x1B}};
constexpr std::array<u8, 4> azrf_meta_magic{{
    SaveStateCompatibilityPolicy::Thresholds::META_MAGIC_0,
    SaveStateCompatibilityPolicy::Thresholds::META_MAGIC_1,
    SaveStateCompatibilityPolicy::Thresholds::META_MAGIC_2,
    SaveStateCompatibilityPolicy::Thresholds::META_MAGIC_3,
}};
constexpr u32 AZRF_HW_FLAG_NEW_3DS = 1u << 0;
constexpr u32 AZRF_HW_FLAG_EXT_CODE = 1u << 16;
constexpr u32 AZRF_HW_FLAG_EXT_EXHEADER = 1u << 17;

static std::string FixedNullTerminatedString(const char* data, std::size_t max_len) {
    const std::size_t len = strnlen(data, max_len);
    return std::string(data, len);
}

static void FillAzrfMeta(AzrfSaveStateMetaV1& meta, u64 program_id, u8 memory_mode) {
    meta = {};
    meta.magic = azrf_meta_magic;
    meta.meta_version = SaveStateCompatibilityPolicy::Thresholds::META_VERSION;
    meta.schema_version = SaveStateCompatibilityPolicy::Thresholds::CURRENT_SCHEMA_VERSION;
    u32 flags = 0;
    if (Settings::values.is_new_3ds.GetValue()) {
        flags |= AZRF_HW_FLAG_NEW_3DS;
    }
    flags |= (static_cast<u32>(memory_mode) & 0xFFu) << 8;
    const auto snap = Loader::BootCode::CurrentSnapshot(program_id);
    if (snap.valid) {
        if (snap.has_external_code_patch) {
            flags |= AZRF_HW_FLAG_EXT_CODE;
        }
        if (snap.has_external_exheader) {
            flags |= AZRF_HW_FLAG_EXT_EXHEADER;
        }
        meta.extra_bss_size = snap.extra_bss_size;
        meta.base_code_hash = snap.base_code_hash;
        meta.patched_code_hash = snap.patched_code_hash;
        const std::size_t copy_len =
            std::min(snap.mod_name.size(), SaveStateCompatibilityPolicy::Thresholds::MAX_MOD_NAME_LEN);
        std::memcpy(meta.mod_name.data(), snap.mod_name.data(), copy_len);
    }
    meta.hw_flags = flags;
    const auto ids = FileUtil::GetExternalContentIds();
    std::copy(ids.begin(), ids.end(), meta.external_content.begin());
}

static bool HasAzrfMeta(const CSTHeader& header) {
    return header.azrf_meta.magic == azrf_meta_magic;
}

static bool HasRequiredContent(const CSTHeader& header) {
    const auto& ids = header.azrf_meta.external_content;
    return !HasAzrfMeta(header) || FileUtil::MatchesExternalContent({ids[0], ids[1]});
}

static bool IsLegacyAzaharRfTag(std::string_view tag) {
    // Azahar RF CI release tags have the form "<hex>-rc" (e.g. "c6b535df8-rc"), and local/dev
    // builds have empty or "0" build_version with a 7-9 char hex build_name.
    if (tag.empty() || tag == "0") {
        return true;
    }
    if (tag.size() >= 10 && tag.ends_with("-rc")) {
        const std::string_view prefix = tag.substr(0, tag.size() - 3);
        return std::all_of(prefix.begin(), prefix.end(), [](char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        });
    }
    return false;
}

static u64 SteadyNowMs() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count());
}

static std::string StatePrefix(u64 program_id, u64 movie_id) {
    return movie_id ? fmt::format("{:016X}.movie{:016X}.", program_id, movie_id)
                    : fmt::format("{:016X}.", program_id);
}

static std::string GetSaveStatePath(u64 program_id, u64 movie_id, u32 request) {
    const auto kind = request & ~0xffu;
    const char* suffix = kind == StateBackup ? ".gp-bak" : kind == StatePrevious ? ".gp-prev" : "";
    return fmt::format("{}{}{:02d}.cst{}", FileUtil::GetUserPath(FileUtil::UserPath::StatesDir),
                       StatePrefix(program_id, movie_id), request & 0xffu, suffix);
}

static bool ValidateSaveState(const CSTHeader& header, SaveStateInfo& info, u64 program_id,
                              u64 movie_id, const SaveStateCompatibilityPolicy::RuntimeContext& runtime_ctx) {
    if (header.filetype != header_magic_bytes) {
        LOG_WARNING(Core, "Invalid save state file {}",
                    GetSaveStatePath(program_id, movie_id, info.slot));
        return false;
    }
    info.time = header.time;

    if (header.program_id != program_id) {
        LOG_WARNING(Core, "Save state file isn't for the current game {}",
                    GetSaveStatePath(program_id, movie_id, info.slot));
        return false;
    }
    const std::string revision = fmt::format("{:02x}", fmt::join(header.revision, ""));
    const std::string build_name =
        header.zero == 0 ? FixedNullTerminatedString(
                               reinterpret_cast<const char*>(header.build_name.data()),
                               header.build_name.size())
                         : "";
    const std::string build_version =
        header.zero_2 == 0 ? FixedNullTerminatedString(
                                 reinterpret_cast<const char*>(header.build_version.data()),
                                 header.build_version.size())
                           : "";

    info.build_name = build_name;
    info.build_version = build_version;

    const bool has_meta = HasAzrfMeta(header);
    const std::string meta_mod_name =
        has_meta ? FixedNullTerminatedString(header.azrf_meta.mod_name.data(),
                                             header.azrf_meta.mod_name.size())
                 : std::string{};
    const u32 hw_flags = has_meta ? static_cast<u32>(header.azrf_meta.hw_flags) : 0u;

    SaveStateCompatibilityPolicy::HeaderInput header_input{
        .build_name = build_name,
        .build_version = build_version,
        .has_azrf_meta = has_meta,
        .meta_version = has_meta ? static_cast<u16>(header.azrf_meta.meta_version) : u16{0},
        .schema_version = has_meta ? static_cast<u16>(header.azrf_meta.schema_version) : u16{0},
        .is_new_3ds = (hw_flags & AZRF_HW_FLAG_NEW_3DS) != 0,
        .memory_mode = static_cast<u8>((hw_flags >> 8) & 0xFFu),
        .has_external_code_patch = (hw_flags & AZRF_HW_FLAG_EXT_CODE) != 0,
        .has_external_exheader = (hw_flags & AZRF_HW_FLAG_EXT_EXHEADER) != 0,
        .extra_bss_size = has_meta ? static_cast<u32>(header.azrf_meta.extra_bss_size) : 0u,
        .base_code_hash = has_meta ? static_cast<u64>(header.azrf_meta.base_code_hash) : 0u,
        .patched_code_hash = has_meta ? static_cast<u64>(header.azrf_meta.patched_code_hash) : 0u,
        .mod_name = meta_mod_name,
    };

    const auto eval = SaveStateCompatibilityPolicy::EvaluateHeader(header_input, runtime_ctx);
    info.risk_flags = eval.risk_flags;
    info.warning_summary = eval.summary;

    if (revision == Common::g_scm_rev && !eval.HasRisk()) {
        info.status = SaveStateInfo::ValidationStatus::OK;
    } else if (has_meta) {
        const bool schema_ok =
            (eval.risk_flags & SaveStateCompatibilityPolicy::RiskSchemaMismatch) == 0;
        info.status = schema_ok ? SaveStateInfo::ValidationStatus::RevisionMismatch
                                : SaveStateInfo::ValidationStatus::BuildMismatch;
    } else {
        const std::string_view current_build_version{Common::g_build_version};
        const bool foreign =
            (eval.risk_flags & SaveStateCompatibilityPolicy::RiskForeignBuild) != 0;
        const bool rf_legacy_ok = !foreign && IsLegacyAzaharRfTag(info.build_version);
        const bool build_matches = current_build_version == info.build_version ||
                                   (info.build_version.empty() && current_build_version == "0") ||
                                   rf_legacy_ok;
        info.status = build_matches ? SaveStateInfo::ValidationStatus::RevisionMismatch
                                    : SaveStateInfo::ValidationStatus::BuildMismatch;
    }
    return true;
}

// The menu reserves 1 for an empty slot. Zero is used only by direct requests
// (e.g. quicksave) which take their own snapshot before serialization.
constexpr u64 EmptySlot = 1;

enum class Presence { Missing, Present, Unknown };

class StateDirectory {
public:
    Presence Probe(const std::string& path) const {
#if defined(ANDROID) && !defined(HAVE_LIBRETRO_VFS)
        if (raw) {
            if (dir.empty()) {
                return Presence::Unknown;
            }
            const auto name = dir + "/" + std::string(FileUtil::GetFilename(path));
            struct stat st{};
            if (stat(name.c_str(), &st) != 0) {
                return errno == ENOENT ? Presence::Missing : Presence::Unknown;
            }
            return S_ISREG(st.st_mode) ? Presence::Present : Presence::Unknown;
        }
#endif
        return FileUtil::Exists(path) ? Presence::Present : Presence::Missing;
    }

private:
#if defined(ANDROID) && !defined(HAVE_LIBRETRO_VFS)
    // Resolve the Android user directory once, independent of the number of other titles.
    const bool raw = AndroidUtils::CanUseRawFS();
    const std::string dir = raw ? AndroidUtils::TranslateFilePath(
                                      FileUtil::GetUserPath(FileUtil::UserPath::StatesDir))
                                : std::string{};
#endif
};

static u64 StateToken(const CSTHeader& header, u64 size, std::span<const u8> tail) {
    u64 token = size;
    const auto mix = [&](u8 b) { token = (token ^ b) * 1099511628211ULL; };
    for (const auto b : std::span<const u8>{reinterpret_cast<const u8*>(&header), sizeof(header)}) {
        mix(b);
    }
    for (const auto b : tail) {
        mix(b);
    }
    return (token & 0x7fffffffffffffffULL) | 2;
}

// Compare the on-disk header, size and trailing bytes (checksum on current saves).
// This is a change detector, not a substitute for full validation at load time.
static SaveStateInfo InspectSlot(const StateDirectory& directory, u64 program_id, u64 movie_id,
                                 u32 request, const SaveStateCompatibilityPolicy::RuntimeContext& runtime_ctx) {
    SaveStateInfo info{};
    info.slot = request;
    const auto path = GetSaveStatePath(program_id, movie_id, request);
    const auto presence = directory.Probe(path);
    if (presence == Presence::Missing) {
        info.token = EmptySlot;
        return info;
    }
    info.unavailable = true;
    if (presence == Presence::Unknown) {
        return info;
    }
    FileUtil::IOFile file(path, "rb");
    CSTHeader header{};
    std::array<u8, 4> prefix{}, tail{};
    const auto size = file.GetSize();
    if (!file || size <= sizeof(header) + prefix.size() ||
        file.ReadBytes(&header, sizeof(header)) != sizeof(header) ||
        !ValidateSaveState(header, info, program_id, movie_id, runtime_ctx) ||
        file.ReadBytes(prefix.data(), prefix.size()) != prefix.size() ||
        prefix != StateIO::ZstdMagic || !file.Seek(size - tail.size(), SEEK_SET) ||
        file.ReadBytes(tail.data(), tail.size()) != tail.size() || !file.Close()) {
        return info;
    }
    info.token = StateToken(header, size, tail);
    info.unavailable = false;
    return info;
}

static u64 CheckSaveTarget(u64 program_id, u64 movie_id, u32 slot, u64 expected) {
    const auto current = InspectSlot(StateDirectory{}, program_id, movie_id, slot, {});
    if (current.unavailable || current.status == SaveStateInfo::ValidationStatus::BuildMismatch ||
        (expected && expected != current.token)) {
        throw std::runtime_error("SaveFix1:slot_changed");
    }
    return current.token;
}

bool DeleteSaveState(u64 program_id, u64 movie_id, u32 request, u64 expected) {
    if (!program_id || !ValidStateRequest(request, false) || expected <= EmptySlot) {
        return false;
    }
    // Share the publish lock with Commit. A stale card must not remove a newer save.
    std::scoped_lock lock{StateIO::slot_mutex};
    const StateDirectory directory;
    const auto current = InspectSlot(directory, program_id, movie_id, request, {});
    if (current.unavailable || current.token != expected) {
        return false;
    }
    const auto path = GetSaveStatePath(program_id, movie_id, request);
    return FileUtil::Delete(path) && directory.Probe(path) == Presence::Missing;
}

std::vector<SaveStateInfo> ListSaveStates(u64 program_id, u64 movie_id, bool include_recovery,
                                          bool quick_only) {
    std::vector<SaveStateInfo> result;
    const auto runtime_ctx = System::GetInstance().StateRuntimeContext(program_id);
    std::scoped_lock lock{StateIO::slot_mutex};
    const StateDirectory directory;
    const auto count = quick_only ? 1u : SaveStateSlotCount + (include_recovery ? 1u : 0u);
    for (const u32 kind : {0u, StateBackup, StatePrevious}) {
        if (kind && !include_recovery) {
            break;
        }
        for (u32 slot = 0; slot < count; ++slot) {
            auto info = InspectSlot(directory, program_id, movie_id, slot | kind, runtime_ctx);
            if (info.token == EmptySlot || (info.unavailable && (!include_recovery || kind))) {
                continue;
            }
            result.emplace_back(std::move(info));
        }
    }
    return result;
}

static CSTHeader MakeStateHeader(u64 title_id, u8 memory_mode, std::span<const u8> payload) {
    CSTHeader header{};
    header.filetype = header_magic_bytes;
    header.program_id = title_id;
    std::string rev_bytes;
    CryptoPP::StringSource ss(Common::g_scm_rev, true,
                              new CryptoPP::HexDecoder(new CryptoPP::StringSink(rev_bytes)));
    std::memcpy(header.revision.data(), rev_bytes.data(),
                std::min(header.revision.size(), rev_bytes.size()));
    header.time = std::chrono::duration_cast<std::chrono::seconds>(
                      std::chrono::system_clock::now().time_since_epoch())
                      .count();
    const auto set_field = [](auto& field, std::string_view text) {
        // The zero-initialized header reserves the last byte for the terminator.
        std::memcpy(field.data(), text.data(), std::min(field.size() - 1, text.size()));
    };
    set_field(header.build_name, Common::g_build_fullname);
    set_field(header.build_version, Common::g_build_version);
    FillAzrfMeta(header.azrf_meta, title_id, memory_mode);
    header.azrf_meta.payload_size = payload.size();
    header.azrf_meta.payload_xxh3 = XXH3_64bits(payload.data(), payload.size());
    return header;
}

// Compress the stream's view while it is alive. Release the serialized guest before
// verifying a staged file or assembling the frontend's contiguous buffer.
struct SerializeTiming {
    std::size_t raw_size{};
    std::int64_t serialize_ms{};
    std::int64_t compress_ms{};
};

static Common::Compression::CompressedState SerializeState(const System& system, bool for_file,
                                                           SerializeTiming* timing = nullptr) {
    const auto t_start = std::chrono::steady_clock::now();
    std::ostringstream stream{std::ios_base::binary};
    {
        oarchive archive{stream};
        archive & system;
    }
    GpuFault::Check();
    if (!stream.good()) {
        throw std::runtime_error("Incomplete savestate serialization");
    }
    const auto bytes = stream.view();
    if (for_file) {
        StateIO::CheckStateSize(bytes.size());
    }
    const auto t_serialized = std::chrono::steady_clock::now();
    auto compressed = Common::Compression::CompressState(
        {reinterpret_cast<const u8*>(bytes.data()), bytes.size()});
    if (timing) {
        const auto t_compressed = std::chrono::steady_clock::now();
        timing->raw_size = bytes.size();
        timing->serialize_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(t_serialized - t_start).count();
        timing->compress_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(t_compressed - t_serialized)
                .count();
    }
    return compressed;
}

void System::SaveState(u32 slot, u64 expected_state) const {
    if (!ValidStateRequest(slot, true)) {
        throw std::runtime_error("Invalid or read-only savestate slot");
    }
    if (app_loader && !app_loader->SupportsSaveStates()) {
        throw std::runtime_error("Savestates are not supported by the current application "
                                 "loader (Artic Base).");
    }

    const auto t_start = std::chrono::steady_clock::now();
    const u64 movie_id = movie.GetCurrentMovieID();
    const auto path = GetSaveStatePath(title_id, movie_id, slot);
    if (!FileUtil::CreateFullPath(path)) {
        throw std::runtime_error("Could not create path " + path);
    }
    const auto snapshot = CheckSaveTarget(title_id, movie_id, slot, expected_state);

    const auto prepare_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - t_start)
                                .count();
    SerializeTiming serialize_timing;
    const auto buffer = SerializeState(*this, true, &serialize_timing);
    const auto header = MakeStateHeader(title_id, GetCurrentMemoryMode(),
                                        {buffer.data.get(), buffer.size});
    const auto commit_timing =
        StateIO::Commit(path, {reinterpret_cast<const u8*>(&header), sizeof(header)},
                        {buffer.data.get(), buffer.size}, [&] {
                            const auto current = CheckSaveTarget(title_id, movie_id, slot, snapshot);
                            // The stage has been verified. Abort before renaming either file.
                            GpuFault::Check();
                            return current != EmptySlot;
                        });
#if defined(ANDROID) && !defined(HAVE_LIBRETRO_VFS)
    // Match InspectSlot without opening the state again. Backups retain the same token.
    if (buffer.size >= 4) {
        const std::span<const u8> data{buffer.data.get(), buffer.size};
        AndroidUtils::OnStateSaved(title_id, StateToken(header, sizeof(header) + data.size(),
                                                         data.last(4)));
    }
#endif
    const auto total_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - t_start)
                              .count();
    const auto commit_ms =
        commit_timing.write_ms + commit_timing.verify_ms + commit_timing.publish_ms;
    LOG_INFO(Core,
             "SaveState slot {} finished in {} ms (serialize {} ms, compress {} ms, commit {} ms; "
             "uncompressed {} bytes, compressed {} bytes; prepare {} ms, write {} ms, "
             "verify {} ms, publish {} ms)",
             slot, total_ms, serialize_timing.serialize_ms, serialize_timing.compress_ms,
             commit_ms, serialize_timing.raw_size, buffer.size, prepare_ms,
             commit_timing.write_ms, commit_timing.verify_ms, commit_timing.publish_ms);
}

void System::LoadState(u32 slot) {
    if (!ValidStateRequest(slot, false)) {
        throw std::runtime_error("Invalid savestate slot");
    }
    if (app_loader && !app_loader->SupportsSaveStates()) {
        throw std::runtime_error("Savestates are not supported by the current application "
                                 "loader (Artic Base)");
    }
    auto room_member = Network::GetRoomMember().lock();
    if (room_member && room_member->IsConnected()) {
        throw std::runtime_error("Unable to load while connected to multiplayer");
    }

    const auto t0 = std::chrono::steady_clock::now();
    const u64 movie_id = movie.GetCurrentMovieID();
    const auto path = GetSaveStatePath(title_id, movie_id, slot);
    if (Settings::values.audio_emulation.GetValue() != Settings::AudioEmulation::HLE) {
        throw std::runtime_error("Savestates require HLE audio");
    }
    FileUtil::IOFile file(path, "rb");
    if (!file) {
        throw std::runtime_error("Could not open file at " + path);
    }

    // load header
    CSTHeader header;
    if (file.ReadBytes(&header, sizeof(header)) != sizeof(header)) {
        throw std::runtime_error("Could not read from file at " + path);
    }

    // validate header
    SaveStateInfo info;
    info.slot = slot;
    if (!ValidateSaveState(header, info, title_id, movie_id, StateRuntimeContext(title_id))) {
        throw std::runtime_error("Invalid savestate");
    }
    if (info.status == SaveStateInfo::ValidationStatus::BuildMismatch) {
        throw StateBuildMismatch(info.build_name);
    }
    if (!HasRequiredContent(header)) {
        throw std::runtime_error("Savestate requires the original external update or DLC");
    }

    const auto t_header = std::chrono::steady_clock::now();
    StateIO::PayloadInfo payload;
    const bool verify = HasAzrfMeta(header) && header.azrf_meta.payload_size != 0;
    std::unique_ptr<XXH3_state_t, decltype(&XXH3_freeState)> hash{
        verify ? XXH3_createState() : nullptr, XXH3_freeState};
    if (verify) {
        if (!hash) {
            throw std::runtime_error("Could not allocate payload verifier");
        }
        if (file.GetSize() - sizeof(header) != header.azrf_meta.payload_size) {
            throw std::runtime_error("Corrupted or truncated savestate payload");
        }
        XXH3_64bits_reset(hash.get());
    }
    const auto check_chunk = [&](const u8* data, std::size_t size, bool last) {
        if (!hash) {
            return;
        }
        XXH3_64bits_update(hash.get(), data, size);
        if (last && XXH3_64bits_digest(hash.get()) != header.azrf_meta.payload_xxh3) {
            throw std::runtime_error("Corrupted savestate payload (checksum mismatch)");
        }
    };
    const auto cached = StateIO::Preflight(file, sizeof(header), &payload, check_chunk);
    if (expected_save_state && expected_save_state != StateToken(header, payload.size, payload.tail)) {
        throw std::runtime_error("SaveFix1:slot_changed");
    }
    restore_revision_matches = info.status == SaveStateInfo::ValidationStatus::OK;
    restore_phase = "prefix";
    LOG_INFO(Core, "[SaveFix1] Slot {} verified, beginning restore", slot);
    const auto t_preflight = std::chrono::steady_clock::now();
    auto zstd_buf = StateIO::OpenPayload(file, cached);
    zstd_buf.RequireSingleFrame();
    std::istream sstream{&zstd_buf};
    sstream.exceptions(std::ios_base::badbit);

    last_boot_code_restore_report = {};
    // Deserialize directly from streaming ZSTD decompression (zero full-state RAM copies)
    iarchive ia{sstream};
    ia&* this;
    // Even a late I/O error on this second pass must not resume a partial guest.
    save_state_status = SaveStateStatus::LOADING;
    restore_phase = "trailer";
    if (zstd_buf.sgetc() != std::char_traits<char>::eof()) {
        throw std::runtime_error("Unexpected trailing savestate data");
    }
    save_state_status = SaveStateStatus::NONE;
    // Sanity-check restored active application threads' PC/SP against mapped guest virtual memory.
    bool unmapped_thread_context = false;
    if (kernel && memory) {
        const u32 num_cores = GetNumCores();
        for (u32 core_id = 0; core_id < num_cores && !unmapped_thread_context; ++core_id) {
            const auto& tm = kernel->GetThreadManager(core_id);
            const Kernel::Thread* current_thread = tm.GetCurrentThread();
            for (const auto& thread : tm.GetThreadList()) {
                if (!thread || thread->status == Kernel::ThreadStatus::Dead ||
                    thread->status == Kernel::ThreadStatus::Dormant) {
                    continue;
                }
                const auto proc = thread->owner_process.lock();
                if (!proc || !proc->codeset || proc->codeset->program_id != title_id) {
                    continue;
                }
                const bool is_current = (thread.get() == current_thread);
                const bool use_live_cpu =
                    is_current && core_id < cpu_cores.size() && cpu_cores[core_id] != nullptr;
                const VAddr pc =
                    (use_live_cpu ? cpu_cores[core_id]->GetPC() : thread->context.cpu_registers[15]) &
                    ~1u;
                const VAddr sp = use_live_cpu ? cpu_cores[core_id]->GetReg(13)
                                              : thread->context.cpu_registers[13];
                // On ARM32 full-descending stacks, a newly created or empty-stack thread may have
                // SP equal to the exclusive top-of-stack boundary (so SP-4 is mapped while SP is
                // one byte past the page end). Accept either SP or SP-4 as mapped.
                const bool sp_valid =
                    sp == 0 || memory->IsValidVirtualAddress(*proc, sp) ||
                    (sp >= 4 && memory->IsValidVirtualAddress(*proc, sp - 4));
                if (pc == 0 || !memory->IsValidVirtualAddress(*proc, pc) || !sp_valid) {
                    LOG_WARNING(Core,
                                "Save state slot {} thread '{}' has unmapped context (PC=0x{:08X}, "
                                "SP=0x{:08X})",
                                slot, thread->name, pc, sp);
                    unmapped_thread_context = true;
                    break;
                }
            }
        }
    }

    const auto outcome = SaveStateCompatibilityPolicy::EvaluateLoadOutcome({
        .header_risk_flags = info.risk_flags,
        .has_azrf_meta = HasAzrfMeta(header),
        .trailing_uncompressed_bytes = 0,
        .boot_code_refused = last_boot_code_restore_report.refused,
        .boot_code_refusal_reason = last_boot_code_restore_report.refusal_reason,
        .boot_code_rewritten_bytes = last_boot_code_restore_report.code_rewritten_bytes,
        .boot_code_data_bytes = last_boot_code_restore_report.data_rewritten_bytes,
        .boot_code_mapped_bss_bytes = last_boot_code_restore_report.mapped_bss_bytes,
        .unmapped_thread_context = unmapped_thread_context,
    });

    std::string combined_summary = info.warning_summary;
    if (!outcome.notice.empty()) {
        if (!combined_summary.empty()) {
            combined_summary += "; ";
        }
        combined_summary += outcome.notice;
        LOG_WARNING(Core, "Save state slot {} load-time integrity warning: {}", slot,
                    outcome.notice);
        if (!last_boot_code_restore_report.refused) {
            FileSys::BundledMods::AddNotice(
                fmt::format("Save state slot {} warning: {}. If the game crashes, restart from an "
                            "in-game save.",
                            slot, outcome.notice));
        }
    }
    savestate_compat_policy.RecordLoadedSlot(slot, outcome.combined_risk_flags,
                                             outcome.legacy_code_rewritten, SteadyNowMs(),
                                             std::move(combined_summary));

    const auto t_done = std::chrono::steady_clock::now();
    const auto total_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(t_done - t0).count();
    const auto open_header_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(t_header - t0).count();
    const auto preflight_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(t_preflight - t_header).count();
    const auto prepare_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(t_preflight - t0).count();
    const auto deser_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(t_done - t_preflight).count();
    LOG_INFO(Core, "[SaveFix1] Slot {} preparation: open+header {} ms, preflight {} ms", slot,
             open_header_ms, preflight_ms);
    // CrashContext matches the entire historical line, where "header" includes preflight.
    LOG_INFO(Core, "LoadState slot {} finished in {} ms (header {} ms, stream+restore {} ms)", slot,
             total_ms, prepare_ms, deser_ms);
}

std::vector<u8> System::SaveStateBuffer() const {
    const auto buffer = SerializeState(*this, false);
    const auto header = MakeStateHeader(title_id, GetCurrentMemoryMode(),
                                        {buffer.data.get(), buffer.size});
    const auto* first = reinterpret_cast<const u8*>(&header);
    std::vector<u8> result;
    result.reserve(sizeof(header) + buffer.size);
    result.insert(result.end(), first, first + sizeof(header));
    result.insert(result.end(), buffer.data.get(), buffer.data.get() + buffer.size);
    return result;
}

bool System::LoadStateBuffer(std::vector<u8> buffer) {
    CSTHeader header;

    if (buffer.size() < sizeof(header)) {
        LOG_ERROR(Core, "Save state too small");
        return false;
    }

    std::memcpy(&header, buffer.data(), sizeof(header));

    if (header.filetype != header_magic_bytes) {
        LOG_ERROR(Core, "Invalid save state");
        return false;
    }

    if (header.program_id != title_id || !HasRequiredContent(header)) {
        LOG_ERROR(Core, "Save state isn't for the current game");
        return false;
    }
    std::string revision = fmt::format("{:02x}", fmt::join(header.revision, ""));
    if (revision != Common::g_scm_rev) {
        LOG_ERROR(Core,
                  "Save state file created from a different revision (core: {}, savestate: {})",
                  Common::g_scm_rev, revision);
        return false;
    }

    const std::span<const u8> compressed{buffer.data() + sizeof(CSTHeader),
                                         buffer.size() - sizeof(CSTHeader)};
    if (HasAzrfMeta(header) && header.azrf_meta.payload_size != 0 &&
        (header.azrf_meta.payload_size != compressed.size() ||
         header.azrf_meta.payload_xxh3 != XXH3_64bits(compressed.data(), compressed.size()))) {
        LOG_ERROR(Core, "Savestate checksum mismatch");
        return false;
    }
    if (compressed.size() < StateIO::ZstdMagic.size() ||
        !std::equal(StateIO::ZstdMagic.begin(), StateIO::ZstdMagic.end(), compressed.begin())) {
        LOG_ERROR(Core, "Corrupted or truncated save state payload");
        return false;
    }
    Common::Compression::ZstdIStreamBuf zstd_buf{compressed};
    std::istream sstream{&zstd_buf};
    sstream.exceptions(std::ios_base::badbit);

    // Deserialize
    iarchive ia{sstream};
    ia&* this;
    // Drain end-of-frame trailer so ZSTD always verifies the content checksum and frame completion.
    zstd_buf.sgetc();

    return true;
}

} // namespace Core
