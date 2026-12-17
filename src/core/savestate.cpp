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
#include "common/archives.h"
#include "common/file_util.h"
#include "common/gpu_fault.h"
#include "common/logging/log.h"
#include "common/scm_rev.h"
#include "common/settings.h"
#include "common/swap.h"
#include "common/zstd_compression.h"
#include "core/core.h"
#include "core/loader/loader.h"
#include "core/movie.h"
#include "core/savestate.h"
#include "core/savestate_io.h"
#include "network/network.h"

namespace Core {

#pragma pack(push, 1)
struct CSTHeader {
    std::array<u8, 4> filetype{};    /// Unique Identifier to check the file type (always "CST"0x1B)
    u64_le program_id{};             /// ID of the ROM being executed. Also called title_id
    std::array<u8, 20> revision{};   /// Git hash of the revision this savestate was created with
    u64_le time{};                   /// The time when this save state was created
    std::array<u8, 20> build_name{}; /// The build name (Canary/Nightly) with the version number
    u32_le zero{};                   /// Should be zero, just in case.
    std::array<u8, 20> build_version{}; /// Latest build version, used as compatibility.
    u32_le zero_2{};                    /// Should be zero, just in case.

    std::array<u8, 168> reserved{}; /// Make heading 256 bytes so it has consistent size
};
static_assert(sizeof(CSTHeader) == 256, "CSTHeader should be 256 bytes");
#pragma pack(pop)

constexpr std::array<u8, 4> header_magic_bytes{{'C', 'S', 'T', 0x1B}};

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
                              u64 movie_id) {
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
    if (revision == Common::g_scm_rev) {
        info.status = SaveStateInfo::ValidationStatus::OK;
    } else {
        const auto field = [](const auto& bytes) {
            return std::string(bytes.begin(), std::find(bytes.begin(), bytes.end(), u8{}));
        };
        info.build_name = header.zero == 0 ? field(header.build_name) : std::string{};
        info.build_version = header.zero_2 == 0 ? field(header.build_version) : std::string{};

        const std::string_view current_build_version{Common::g_build_version};
        // Pre-fix System::SaveState() left header.build_version zeroed (empty), so treat an empty
        // build_version as compatible with untagged dev builds ("0").
        const bool build_matches = current_build_version == info.build_version ||
                                   (info.build_version.empty() && current_build_version == "0");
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
                                 u32 request) {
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
        !ValidateSaveState(header, info, program_id, movie_id) ||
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
    const auto current = InspectSlot(StateDirectory{}, program_id, movie_id, slot);
    if (current.unavailable || current.status == SaveStateInfo::ValidationStatus::BuildMismatch ||
        (expected && expected != current.token)) {
        throw std::runtime_error("SaveFix1:slot_changed");
    }
    return current.token;
}

std::vector<SaveStateInfo> ListSaveStates(u64 program_id, u64 movie_id, bool include_recovery,
                                          bool quick_only) {
    std::vector<SaveStateInfo> result;
    std::scoped_lock lock{StateIO::slot_mutex};
    const StateDirectory directory;
    const auto count = quick_only ? 1u : SaveStateSlotCount + (include_recovery ? 1u : 0u);
    for (const u32 kind : {0u, StateBackup, StatePrevious}) {
        if (kind && !include_recovery) {
            break;
        }
        for (u32 slot = 0; slot < count; ++slot) {
            auto info = InspectSlot(directory, program_id, movie_id, slot | kind);
            if (info.token == EmptySlot || (info.unavailable && (!include_recovery || kind))) {
                continue;
            }
            result.emplace_back(std::move(info));
        }
    }
    return result;
}

static CSTHeader MakeStateHeader(u64 title_id) {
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
    return header;
}

// Compress the stream's view while it is alive. Release the serialized guest before
// verifying a staged file or assembling the frontend's contiguous buffer.
static Common::Compression::CompressedState SerializeState(const System& system, bool for_file) {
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
    return Common::Compression::CompressState(
        {reinterpret_cast<const u8*>(bytes.data()), bytes.size()});
}

void System::SaveState(u32 slot, u64 expected_state) const {
    if (!ValidStateRequest(slot, true)) {
        throw std::runtime_error("Invalid or read-only savestate slot");
    }
    if (app_loader && !app_loader->SupportsSaveStates()) {
        throw std::runtime_error("Savestates are not supported by the current application "
                                 "loader (Artic Base).");
    }

    const u64 movie_id = movie.GetCurrentMovieID();
    const auto path = GetSaveStatePath(title_id, movie_id, slot);
    if (!FileUtil::CreateFullPath(path)) {
        throw std::runtime_error("Could not create path " + path);
    }
    const auto snapshot = CheckSaveTarget(title_id, movie_id, slot, expected_state);

    const auto buffer = SerializeState(*this, true);
    const auto header = MakeStateHeader(title_id);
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
    if (!ValidateSaveState(header, info, title_id, movie_id)) {
        throw std::runtime_error("Invalid savestate");
    }
    if (info.status == SaveStateInfo::ValidationStatus::BuildMismatch) {
        throw StateBuildMismatch(info.build_name);
    }

    StateIO::PayloadInfo payload;
    const auto cached = StateIO::Preflight(file, sizeof(header), &payload);
    if (expected_save_state && expected_save_state != StateToken(header, payload.size, payload.tail)) {
        throw std::runtime_error("SaveFix1:slot_changed");
    }
    LOG_INFO(Core, "[SaveFix1] Slot {} verified, beginning restore", slot);
    const auto t_header = std::chrono::steady_clock::now();
    auto zstd_buf = StateIO::OpenPayload(file, cached);
    zstd_buf.RequireSingleFrame();
    std::istream sstream{&zstd_buf};
    sstream.exceptions(std::ios_base::badbit);

    // Deserialize directly from streaming ZSTD decompression (zero full-state RAM copies)
    iarchive ia{sstream};
    ia&* this;
    // Even a late I/O error on this second pass must not resume a partial guest.
    save_state_status = SaveStateStatus::LOADING;
    if (zstd_buf.sgetc() != std::char_traits<char>::eof()) {
        throw std::runtime_error("Unexpected trailing savestate data");
    }
    save_state_status = SaveStateStatus::NONE;

    const auto t_done = std::chrono::steady_clock::now();
    const auto total_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(t_done - t0).count();
    const auto header_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(t_header - t0).count();
    const auto deser_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(t_done - t_header).count();
    LOG_INFO(Core, "LoadState slot {} finished in {} ms (header {} ms, stream+restore {} ms)", slot,
             total_ms, header_ms, deser_ms);
}

std::vector<u8> System::SaveStateBuffer() const {
    const auto buffer = SerializeState(*this, false);
    const auto header = MakeStateHeader(title_id);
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

    if (header.program_id != title_id) {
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
