// Copyright 2015-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <memory>
#include <new>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#if defined(ANDROID) && !defined(HAVE_LIBRETRO_VFS)
#include <fcntl.h>
#endif
#include <cryptopp/aes.h>
#include <cryptopp/modes.h>
#include <fmt/format.h>
#include <openssl/rand.h>
#include "common/alignment.h"
#include "common/archives.h"
#include "common/common_paths.h"
#include "common/external_content.h"
#include "common/file_derived.h"
#include "common/file_util.h"
#include "common/hacks/hack_manager.h"
#include "common/hash.h"
#include "common/logging/log.h"
#include "common/string_util.h"
#include "common/tar_file.h"
#include "common/zstd_compression.h"
#include "core/core.h"
#include "core/file_sys/certificate.h"
#include "core/file_sys/errors.h"
#include "core/file_sys/ncch_container.h"
#include "core/file_sys/otp.h"
#include "core/file_sys/seed_db.h"
#include "core/file_sys/title_metadata.h"
#include "core/hle/ipc_helpers.h"
#include "core/hle/kernel/client_session.h"
#include "core/hle/kernel/errors.h"
#include "core/hle/kernel/process.h"
#include "core/hle/kernel/server_session.h"
#include "core/hle/kernel/session.h"
#include "core/hle/service/am/am.h"
#include "core/hle/service/am/am_app.h"
#include "core/hle/service/am/am_net.h"
#include "core/hle/service/am/am_sys.h"
#include "core/hle/service/am/am_u.h"
#include "core/hle/service/am/install_transaction.h"
#include "core/hle/service/am/trust_chain.h"
#include "core/hle/service/fs/archive.h"
#include "core/hle/service/fs/fs_user.h"
#include "core/hle/service/system_save.h"
#include "core/hw/aes/key.h"
#include "core/hw/rsa/rsa.h"
#include "core/hw/unique_data.h"
#include "core/loader/loader.h"
#include "core/loader/smdh.h"
#include "core/memory.h"
#include "core/nus_download.h"

SERIALIZE_EXPORT_IMPL(Service::AM::Module)
SERVICE_CONSTRUCT_DESERIALIZE_IMPL(Service::AM::Module)

namespace Service::AM {

constexpr u16 PLATFORM_CTR = 0x0004;
constexpr u16 CATEGORY_SYSTEM = 0x0010;
constexpr u16 CATEGORY_DLP = 0x0001;
constexpr u8 VARIATION_SYSTEM = 0x02;
constexpr u32 TID_HIGH_UPDATE = 0x0004000E;
constexpr u32 TID_HIGH_DLC = 0x0004008C;

constexpr Result ResultInvalidMediaType(ErrorDescription::InvalidEnumValue, ErrorModule::AM,
                                        ErrorSummary::InvalidArgument, ErrorLevel::Usage);

constexpr Result ResultReadNotSupported(ErrorDescription::NotImplemented, ErrorModule::AM,
                                        ErrorSummary::NotSupported, ErrorLevel::Permanent);

/// Imported tickets, TMDs and contents are stored on FAT32 partitions on hardware, so none of
/// them can be larger than the maximum FAT32 file size.
constexpr u64 MAX_IMPORT_FILE_SIZE = 0xFFFFFFFF;

/// Maximum size of the part of a CIA before its contents (header, certificates, ticket and TMD),
/// which is buffered in memory while installing.
constexpr u64 MAX_CIA_PRE_CONTENT_SIZE = 8 * 1024 * 1024;

constexpr u8 OWNERSHIP_DOWNLOADED = 0x01;
constexpr u8 OWNERSHIP_OWNED = 0x02;

struct ContentInfo {
    u16_le index;
    u16_le type;
    u32_le content_id;
    u64_le size;
    u8 ownership;
    INSERT_PADDING_BYTES(0x7);
};

static_assert(sizeof(ContentInfo) == 0x18, "Content info structure size is wrong");

struct TicketInfo {
    u64_le title_id;
    u64_le ticket_id;
    u16_le version;
    u16_le unused;
    u32_le size;
};

static_assert(sizeof(TicketInfo) == 0x18, "Ticket info structure size is wrong");

static bool IsInstallableMediaType(Service::FS::MediaType media_type) {
    return media_type == Service::FS::MediaType::NAND || media_type == Service::FS::MediaType::SDMC;
}

static bool HasOversizedContent(const FileSys::TitleMetadata& tmd) {
    for (std::size_t i = 0; i < tmd.GetContentCount(); i++) {
        if (tmd.GetContentSizeByIndex(i) > MAX_IMPORT_FILE_SIZE) {
            LOG_ERROR(Service_AM, "Content {} of title {:016X} is too large: 0x{:X}", i,
                      tmd.GetTitleID(), tmd.GetContentSizeByIndex(i));
            return true;
        }
    }
    return false;
}

// Sequential local imports may split an encrypted block at a transfer boundary
// after a non-aligned plaintext content. Never carry data across contents.
struct InstallBlockRemainder {
    std::array<u8, CryptoPP::AES::BLOCKSIZE> tail{};
    std::size_t used{};

    bool Process(auto& cipher, const u8* input, std::size_t size, bool last,
                 std::vector<u8>& output) {
        const auto remainder = (used + size) % tail.size();
        if (last && remainder) return false;
        output.resize(used + size - remainder);
        std::size_t pos = 0;
        if (used) {
            const auto take = std::min(size, tail.size() - used);
            std::memcpy(tail.data() + used, input, take);
            used += take;
            if (used < tail.size()) return true;
            cipher.ProcessData(output.data(), tail.data(), tail.size());
            pos = tail.size();
            input += take;
            size -= take;
        }
        const auto full = size - remainder;
        if (full) cipher.ProcessData(output.data() + pos, input, full);
        if (remainder) std::memcpy(tail.data(), input + full, remainder);
        used = remainder;
        return true;
    }
};

class CIAFile::DecryptionState {
public:
    std::vector<CryptoPP::CBC_Mode<CryptoPP::AES>::Decryption> content;
    InstallBlockRemainder pending;
};

class CIAFile::VerificationState {
public:
    // Hash of each content as received, after the title key decryption.
    std::vector<CryptoPP::SHA256> content_hash;
    // Logical output, after decoding and before optional on-disk compression.
    std::vector<CryptoPP::SHA256> staged_hash;
};

NCCHCryptoFile::NCCHCryptoFile(const std::string& out_file, bool encrypted_content, bool compress) {
    if (encrypted_content) {
        // A console unique crypto file is used to store the decrypted NCCH file. This is done
        // to prevent Azahar being used as a tool to download easy shareable decrypted contents
        // from the eshop.
        file = HW::UniqueData::OpenUniqueCryptoFile(out_file, "wb",
                                                    HW::UniqueData::UniqueCryptoFileID::NCCH);
    } else {
        file = std::make_unique<FileUtil::IOFile>(out_file, "wb");
    }

    if (compress) {
        std::array<u8, 4> magic = {'N', 'C', 'C', 'H'};
        file = std::make_unique<FileUtil::Z3DSWriteIOFile>(
            std::move(file), magic, FileUtil::Z3DSWriteIOFile::DEFAULT_FRAME_SIZE);
    }

    if (!file->IsOpen()) {
        is_error = true;
    }
}

void NCCHCryptoFile::Write(const u8* buffer, std::size_t length) {
    if (is_error)
        return;

    const auto append = [&](const void* data, std::size_t bytes) {
        if (is_error || !bytes) return;
        if (file->WriteBytes(static_cast<const u8*>(data), bytes) != bytes) {
            is_error = true;
            return;
        }
        if (on_output) on_output(static_cast<const u8*>(data), bytes);
    };
    if (is_not_ncch) {
        append(buffer, length);
        return;
    }

    const int kBlockSize = 0x200; ///< Size of ExeFS blocks (in bytes)

    if (header_size != sizeof(NCCH_Header)) {
        std::size_t to_copy = std::min(length, sizeof(NCCH_Header) - header_size);
        memcpy(reinterpret_cast<u8*>(&ncch_header) + header_size, buffer, to_copy);
        header_size += to_copy;
        buffer += to_copy;
        length -= to_copy;
    }

    if (!header_parsed && header_size == sizeof(NCCH_Header)) {
        if (FileUtil::MakeMagic('N', 'C', 'C', 'H') != ncch_header.magic) {
            // Most likely DS contents, store without additional operations
            is_not_ncch = true;
            append(&ncch_header, sizeof(ncch_header));
            append(buffer, length);
            return;
        }

        if (!ncch_header.no_crypto) {
            if (!decryption_authorized) {
                LOG_ERROR(Service_AM, "Blocked unauthorized encrypted CIA installation.");
                is_encrypted_error = true;
                is_error = true;
                return;
            }
            is_encrypted = true;

            // Find primary and secondary keys
            if (ncch_header.fixed_key) {
                LOG_DEBUG(Service_AM, "Fixed-key crypto");
                primary_key.fill(0);
                secondary_key.fill(0);
            } else {
                using namespace HW::AES;
                InitKeys();
                std::array<u8, 16> key_y_primary{}, key_y_secondary{};

                std::copy(ncch_header.signature, ncch_header.signature + key_y_primary.size(),
                          key_y_primary.begin());

                if (!ncch_header.seed_crypto) {
                    key_y_secondary = key_y_primary;
                } else {
                    auto opt{FileSys::GetSeed(ncch_header.program_id)};
                    if (!opt.has_value()) {
                        LOG_ERROR(Service_AM, "[CryptoCompat1] Seed for program {:016X} not found",
                                  ncch_header.program_id);
                        is_error = true;
                    } else {
                        auto seed{*opt};
                        std::array<u8, 32> input;
                        std::memcpy(input.data(), key_y_primary.data(), key_y_primary.size());
                        std::memcpy(input.data() + key_y_primary.size(), seed.data(), seed.size());
                        CryptoPP::SHA256 sha;
                        std::array<u8, CryptoPP::SHA256::DIGESTSIZE> hash;
                        sha.CalculateDigest(hash.data(), input.data(), input.size());
                        std::memcpy(key_y_secondary.data(), hash.data(), key_y_secondary.size());
                    }
                }

                if (!is_error && !DeriveNCCHKeys(ncch_header.secondary_key_slot, key_y_primary,
                                               key_y_secondary, primary_key, secondary_key)) {
                    LOG_ERROR(Service_AM, "[CryptoCompat1] NCCH key setup failed for {:016X}",
                              ncch_header.program_id);
                    is_error = true;
                }
            }

            // Find CTR for each section
            // Written with reference to
            // https://github.com/d0k3/GodMode9/blob/99af6a73be48fa7872649aaa7456136da0df7938/arm9/source/game/ncch.c#L34-L52
            if (ncch_header.version == 0 || ncch_header.version == 2) {
                LOG_DEBUG(Service_AM, "NCCH version 0/2");
                // In this version, CTR for each section is a magic number prefixed by partition ID
                // (reverse order)
                std::reverse_copy(ncch_header.partition_id, ncch_header.partition_id + 8,
                                  exheader_ctr.begin());
                exefs_ctr = romfs_ctr = exheader_ctr;
                exheader_ctr[8] = 1;
                exefs_ctr[8] = 2;
                romfs_ctr[8] = 3;
            } else if (ncch_header.version == 1) {
                LOG_DEBUG(Service_AM, "NCCH version 1");
                // In this version, CTR for each section is the section offset prefixed by partition
                // ID, as if the entire NCCH image is encrypted using a single CTR stream.
                std::copy(ncch_header.partition_id, ncch_header.partition_id + 8,
                          exheader_ctr.begin());
                exefs_ctr = romfs_ctr = exheader_ctr;
                auto u32ToBEArray = [](u32 value) -> std::array<u8, 4> {
                    return std::array<u8, 4>{
                        static_cast<u8>(value >> 24),
                        static_cast<u8>((value >> 16) & 0xFF),
                        static_cast<u8>((value >> 8) & 0xFF),
                        static_cast<u8>(value & 0xFF),
                    };
                };
                auto offset_exheader = u32ToBEArray(0x200); // exheader offset
                auto offset_exefs = u32ToBEArray(ncch_header.exefs_offset * kBlockSize);
                auto offset_romfs = u32ToBEArray(ncch_header.romfs_offset * kBlockSize);
                std::copy(offset_exheader.begin(), offset_exheader.end(),
                          exheader_ctr.begin() + 12);
                std::copy(offset_exefs.begin(), offset_exefs.end(), exefs_ctr.begin() + 12);
                std::copy(offset_romfs.begin(), offset_romfs.end(), romfs_ctr.begin() + 12);
            } else {
                LOG_ERROR(Service_AM, "Unknown NCCH version {}", ncch_header.version);
                is_error = true;
            }
        } else {
            LOG_DEBUG(Service_AM, "No crypto");
            is_encrypted = false;
        }
        header_parsed = true;

        if (is_error) {
            return;
        }

        if (is_encrypted) {
            if (ncch_header.extended_header_size) {
                regions.push_back(CryptoRegion{.type = CryptoRegion::EXHEADER,
                                               .offset = sizeof(NCCH_Header),
                                               .size = sizeof(ExHeader_Header),
                                               .seek_from = sizeof(NCCH_Header)});
            }
            if (ncch_header.exefs_size) {
                regions.push_back(CryptoRegion{.type = CryptoRegion::EXEFS_HDR,
                                               .offset = ncch_header.exefs_offset * kBlockSize,
                                               .size = sizeof(ExeFs_Header),
                                               .seek_from = ncch_header.exefs_offset * kBlockSize});
            }
            if (ncch_header.romfs_size) {
                regions.push_back(CryptoRegion{.type = CryptoRegion::ROMFS,
                                               .offset = ncch_header.romfs_offset * kBlockSize,
                                               .size = ncch_header.romfs_size * kBlockSize,
                                               .seek_from = ncch_header.romfs_offset * kBlockSize});
            }
        }

        u8 prev_crypto = ncch_header.no_crypto;
        ncch_header.no_crypto.Assign(1);
        append(&ncch_header, sizeof(ncch_header));
        written += sizeof(ncch_header);
        ncch_header.no_crypto.Assign(prev_crypto);
    }

    while (length) {
        auto find_closest_region = [this](size_t offset) -> std::optional<CryptoRegion> {
            CryptoRegion* closest = nullptr;
            for (auto& reg : regions) {
                if (offset >= reg.offset && offset < reg.offset + reg.size) {
                    return reg;
                }
                if (offset < reg.offset) {
                    size_t dist = reg.offset - offset;
                    if ((closest && closest->offset - offset > dist) || !closest) {
                        closest = &reg;
                    }
                }
            }
            // Return the closest one
            if (closest) {
                return *closest;
            } else {
                return std::nullopt;
            }
        };

        const auto reg = find_closest_region(written);
        if (!reg.has_value()) {
            // This file has no encryption
            size_t to_write = length;
            append(buffer, to_write);
            RegisterExheader(written, buffer, to_write);
            written += to_write;
            buffer += to_write;
            length -= to_write;
        } else {
            if (written < reg->offset) {
                // Not inside a crypto region
                size_t to_write = std::min(length, reg->offset - written);
                append(buffer, to_write);
                RegisterExheader(written, buffer, to_write);
                written += to_write;
                buffer += to_write;
                length -= to_write;
            } else {
                size_t to_write = std::min(length, (reg->offset + reg->size) - written);
                if (is_encrypted) {
                    std::vector<u8> temp(to_write);

                    std::array<u8, 16>* key = nullptr;
                    std::array<u8, 16>* ctr = nullptr;

                    if (reg->type == CryptoRegion::EXHEADER) {
                        key = &primary_key;
                        ctr = &exheader_ctr;
                    } else if (reg->type == CryptoRegion::EXEFS_HDR ||
                               reg->type == CryptoRegion::EXEFS_PRI) {
                        key = &primary_key;
                        ctr = &exefs_ctr;
                    } else if (reg->type == CryptoRegion::EXEFS_SEC) {
                        key = &secondary_key;
                        ctr = &exefs_ctr;
                    } else if (reg->type == CryptoRegion::ROMFS) {
                        key = &secondary_key;
                        ctr = &romfs_ctr;
                    }

                    CryptoPP::CTR_Mode<CryptoPP::AES>::Decryption d(key->data(), key->size(),
                                                                    ctr->data());
                    size_t offset = written - reg->seek_from;
                    if (offset != 0) {
                        d.Seek(offset);
                    }
                    d.ProcessData(temp.data(), buffer, to_write);
                    append(temp.data(), to_write);
                    RegisterExheader(written, temp.data(), to_write);

                    if (reg->type == CryptoRegion::EXEFS_HDR) {
                        if (exefs_header_written != sizeof(ExeFs_Header)) {
                            memcpy(reinterpret_cast<u8*>(&exefs_header) + exefs_header_written,
                                   temp.data(), to_write);
                            exefs_header_written += to_write;
                        }
                        if (!exefs_header_processed &&
                            exefs_header_written == sizeof(ExeFs_Header)) {
                            for (int i = 0; i < 8; i++) {
                                if (exefs_header.section[i].size != 0) {
                                    bool is_primary =
                                        memcmp(exefs_header.section[i].name, "icon", 4) == 0 ||
                                        memcmp(exefs_header.section[i].name, "banner", 6) == 0;
                                    regions.push_back(CryptoRegion{
                                        .type = is_primary ? CryptoRegion::EXEFS_PRI
                                                           : CryptoRegion::EXEFS_SEC,
                                        .offset = reg->offset + sizeof(ExeFs_Header) +
                                                  exefs_header.section[i].offset,
                                        .size =
                                            Common::AlignUp(exefs_header.section[i].size, 0x200),
                                        .seek_from = reg->offset});
                                }
                            }
                            exefs_header_processed = true;
                        }
                    }
                } else {
                    append(buffer, to_write);
                    RegisterExheader(written, buffer, to_write);
                }
                written += to_write;
                buffer += to_write;
                length -= to_write;
            }
        }
    }
}

void NCCHCryptoFile::RegisterExheader(std::size_t offset, const u8* data, std::size_t length) {
    constexpr std::size_t start = sizeof(NCCH_Header);
    constexpr std::size_t end = start + sizeof(ExHeader_Header);
    if (offset >= end || offset + length <= start) {
        return;
    }
    if (exheader.empty()) {
        exheader.resize(sizeof(ExHeader_Header));
    }
    const std::size_t from = std::max(offset, start);
    const std::size_t to = std::min(offset + length, end);
    std::memcpy(exheader.data() + (from - start), data + (from - offset), to - from);
}

static bool IsCallerAuthorizedToDecrypt(Kernel::HLERequestContext& ctx) {
    u64 caller_tid = ctx.ClientThread()->owner_process.lock()->codeset->program_id;
    return Common::Hacks::hack_manager.GetHackAllowMode(
               Common::Hacks::HackType::DECRYPTION_AUTHORIZED, caller_tid,
               Common::Hacks::HackAllowMode::DISALLOW) == Common::Hacks::HackAllowMode::ALLOW;
}

void AuthorizeCIAFileDecryption(CIAFile* cia_file, Kernel::HLERequestContext& ctx) {
    if (IsCallerAuthorizedToDecrypt(ctx)) {
        LOG_INFO(Service_AM, "Authorized encrypted CIA installation.");
        cia_file->decryption_authorized = true;
        cia_file->do_signature_checks = true;
    }
}

void CIAFile::AuthorizeDecryptionFromHLE() {
    decryption_authorized = true;
    do_signature_checks = true;
}

CIAFile::CIAFile(Core::System& system_, Service::FS::MediaType media_type, bool from_cdn_)
    : system(system_), from_cdn(from_cdn_), decryption_authorized(false), media_type(media_type),
      decryption_state(std::make_unique<DecryptionState>()),
      verification_state(std::make_unique<VerificationState>()) {
    // If data is being installing from CDN, provide a fake header to the container so that
    // it's not uninitialized.
    if (from_cdn) {
        FileSys::CIAHeader fake_header{
            .header_size = sizeof(FileSys::CIAHeader),
            .type = 0,
            .version = 0,
            .cert_size = 0,
            .tik_size = 0,
            .tmd_size = 0,
            .meta_size = 0,
        };
        container.LoadHeader({reinterpret_cast<u8*>(&fake_header), sizeof(fake_header)});
        install_state = CIAInstallState::HeaderLoaded;
    }
}

CIAFile::~CIAFile() {
    Close();
}

ResultVal<std::size_t> CIAFile::Read(u64 offset, std::size_t length, u8* buffer) const {
    return ResultReadNotSupported;
}

CIAFile::InstallResult CIAFile::WriteTicket() {
    InstallResult res{};
    res.type = InstallResult::Type::TIK;
    auto load_result = container.LoadTicket(data, container.GetTicketOffset());
    if (load_result != Loader::ResultStatus::Success) {
        LOG_ERROR(Service_AM, "Could not read ticket from CIA.");
        // TODO: Correct result code.
        res.result = {ErrCodes::InvalidCIAHeader, ErrorModule::AM, ErrorSummary::InvalidArgument,
                      ErrorLevel::Permanent};
        return res;
    }

    auto& ticket = container.GetTicket();
    if (do_signature_checks || (plus_game && decryption_authorized)) {
        // Personalized tickets are only valid on the console they were issued to.
        if (ticket.GetConsoleID() != 0) {
            if (!ticket.IsPersonal()) {
                res.result = ResultConsoleIDMismatch;
                return res;
            }
            if (ticket.DoTitlekeyFixup() != Loader::ResultStatus::Success) {
                res.result = ResultVerificationFailed;
                return res;
            }
        }
        if (do_signature_checks) {
            res.result = VerifyTicket(ticket);
            if (res.result.IsError()) {
                LOG_ERROR(Service_AM, "Ticket of the CIA does not verify.");
                return res;
            }
        }
    }
    auto ticket_path = GetTicketPath(ticket.GetTitleID(), ticket.GetTicketID());
    if (transaction) {
        ticket_path = transaction->Stage(ticket_path);
        if (ticket_path.empty()) {
            res.result = FileSys::ResultFileNotFound;
            return res;
        }
    }

    // Create ticket folder if it does not exist
    std::string ticket_folder;
    Common::SplitPath(ticket_path, &ticket_folder, nullptr, nullptr);
    FileUtil::CreateFullPath(ticket_folder);

    // Save ticket
    res.install_full_path = ticket_path;
    if (ticket.Save(ticket_path) != Loader::ResultStatus::Success ||
        (transaction && FileUtil::GetSize(ticket_path) != ticket.Serialize().size())) {
        LOG_ERROR(Service_AM, "Failed to install ticket file from CIA.");
        // TODO: Correct result code.
        res.result = FileSys::ResultFileNotFound;
        return res;
    }

    install_state = CIAInstallState::TicketLoaded;
    res.result = ResultSuccess;
    return res;
}

static std::string ManagedFolder(const std::string& root, const FileSys::TitleMetadata& tmd) {
    const bool optional = tmd.GetContentCount() > 1 &&
                          (tmd.GetContentTypeByIndex(1) & FileSys::TMDContentTypeFlag::Optional);
    return optional ? root + "00000000/" : root;
}

// Plan every destination before the first write. Old content is retired only after
// the commit decision, and the title metadata is always the last file published.
static bool PlanInstall(FileSys::CIAContainer& cia, InstallTransaction& batch) {
    const auto& tmd = cia.GetTitleMetadata();
    const auto id = tmd.GetTitleID();
    const auto media = GetTitleMediaType(id);
    const auto metadata = GetTitleMetadataPath(media, id);
    const auto root = GetTitlePath(media, id) + "content/";
    const auto folder = ManagedFolder(root, tmd);
    if (!batch.Plan(GetTicketPath(id, cia.GetTicket().GetTicketID()))) return false;
    std::unordered_set<std::string> retained;
    std::unordered_map<std::string, std::size_t> omitted;
    for (std::size_t i = 0; i < tmd.GetContentCount(); ++i) {
        const auto path = fmt::format("{}{:08x}.app", folder, tmd.GetContentIDByIndex(i));
        if (!retained.insert(path).second) return false;
        if (cia.GetContentSize(i) != 0) {
            if (!batch.Plan(path)) return false;
        } else if (!(tmd.GetContentTypeByIndex(i) & FileSys::TMDContentTypeFlag::Optional)) {
            return false;
        } else if (FileUtil::Exists(path)) {
            omitted.emplace(path, i);
        }
    }
    if (FileUtil::Exists(metadata)) {
        FileSys::TitleMetadata old;
        if (old.Load(metadata) != Loader::ResultStatus::Success || old.GetTitleID() != id)
            return false;
        const auto previous = ManagedFolder(root, old);
        for (std::size_t i = 0; i < old.GetContentCount(); ++i) {
            const auto path = fmt::format("{}{:08x}.app", previous, old.GetContentIDByIndex(i));
            if (!retained.contains(path) && !batch.Plan(path, true)) return false;
            if (const auto found = omitted.find(path); found != omitted.end()) {
                const auto index = found->second;
                if (old.GetContentHashByIndex(i) != tmd.GetContentHashByIndex(index) ||
                    old.GetContentSizeByIndex(i) != tmd.GetContentSizeByIndex(index) ||
                    FileUtil::GetSize(path) != tmd.GetContentSizeByIndex(index))
                    return false;
                omitted.erase(found);
            }
        }
    }
    return omitted.empty() && batch.Plan(metadata);
}

CIAFile::PreparedTitleMetadata CIAFile::PrepareTitleMetadata(Service::FS::MediaType media_type,
                                                             bool is_update,
                                                             std::span<const u8> tmd_data,
                                                             std::size_t offset,
                                                             bool do_signature_checks,
                                                                InstallTransaction* transaction) {
    PreparedTitleMetadata prepared{};
    InstallResult& res = prepared.install_result;
    res.type = InstallResult::Type::TMD;
    auto load_result = prepared.tmd.Load(tmd_data, offset);
    if (load_result != Loader::ResultStatus::Success) {
        LOG_ERROR(Service_AM, "Could not read title metadata.");
        // TODO: Correct result code.
        res.result = {ErrCodes::InvalidCIAHeader, ErrorModule::AM, ErrorSummary::InvalidArgument,
                      ErrorLevel::Permanent};
        return prepared;
    }

    FileSys::TitleMetadata& tmd = prepared.tmd;
    tmd.Print();

    if (do_signature_checks) {
        res.result = VerifyTitleMetadata(tmd);
        if (res.result.IsError()) {
            LOG_ERROR(Service_AM, "Title metadata does not verify.");
            return prepared;
        }
    }

    if (HasOversizedContent(tmd)) {
        // TODO: Correct result code.
        res.result = {ErrCodes::InvalidCIAHeader, ErrorModule::AM, ErrorSummary::InvalidArgument,
                      ErrorLevel::Permanent};
        return prepared;
    }

    // If a TMD already exists for this app (ie 00000000.tmd), the incoming TMD
    // will be the same plus one, (ie 00000001.tmd), both will be kept until
    // the install is finalized and old contents can be discarded.
    prepared.is_update = is_update;
    if (FileUtil::Exists(GetTitleMetadataPath(media_type, tmd.GetTitleID()))) {
        prepared.is_update = true;
    }

    std::string tmd_path =
        GetTitleMetadataPath(media_type, tmd.GetTitleID(), !transaction && prepared.is_update);
    if (transaction) {
        tmd_path = transaction->Stage(tmd_path, true);
        if (tmd_path.empty()) {
            res.result = FileSys::ResultFileNotFound;
            return prepared;
        }
    }

    // Create content/ folder if it doesn't exist
    std::string tmd_folder;
    Common::SplitPath(tmd_path, &tmd_folder, nullptr, nullptr);
    FileUtil::CreateFullPath(tmd_folder);

    // Save TMD so that we can start getting new .app paths
    res.install_full_path = tmd_path;
    if (tmd.Save(tmd_path) != Loader::ResultStatus::Success) {
        LOG_ERROR(Service_AM, "Failed to install title metadata file from CIA.");
        // TODO: Correct result code.
        res.result = FileSys::ResultFileNotFound;
        return prepared;
    }

    if (transaction) {
        FileSys::TitleMetadata check;
        if (check.Load(tmd_path) != Loader::ResultStatus::Success ||
            check.GetTitleID() != tmd.GetTitleID() ||
            check.GetTitleVersion() != tmd.GetTitleVersion() ||
            check.GetContentCount() != tmd.GetContentCount()) {
            res.result = FileSys::ResultFileNotFound;
            return prepared;
        }
        // Compare the saved manifest to the incoming one, including patched
        // titles. Never compare the patched payload to the original release.
        for (std::size_t i = 0; i < tmd.GetContentCount(); ++i) {
            if (check.GetContentIDByIndex(i) != tmd.GetContentIDByIndex(i) ||
                check.GetContentTypeByIndex(i) != tmd.GetContentTypeByIndex(i) ||
                check.GetContentSizeByIndex(i) != tmd.GetContentSizeByIndex(i) ||
                check.GetContentHashByIndex(i) != tmd.GetContentHashByIndex(i)) {
                res.result = FileSys::ResultFileNotFound;
                return prepared;
            }
        }
        // Derive paths from the staged metadata; live metadata still describes the old title.
        const auto target = ManagedFolder(tmd_folder, tmd);
        FileUtil::CreateFullPath(target);
        for (std::size_t i = 0; i < tmd.GetContentCount(); ++i) {
            prepared.content_paths.push_back(
                fmt::format("{}{:08x}.app", target, tmd.GetContentIDByIndex(i)));
        }
    } else {
        PrepareContentPaths(media_type, prepared);
    }
    res.result = ResultSuccess;
    return prepared;
}

CIAFile::PreparedTitleMetadata CIAFile::PrepareAdditionalContent(Service::FS::MediaType media_type,
                                                                 bool is_update,
                                                                 FileSys::TitleMetadata tmd,
                                                                 bool do_signature_checks) {
    PreparedTitleMetadata prepared{};
    prepared.install_result.type = InstallResult::Type::TMD;
    // On hardware, the TMD is checked again when each content is imported, so an installed
    // TMD is checked too when contents are added to it.
    if (do_signature_checks) {
        prepared.install_result.result = VerifyTitleMetadata(tmd);
        if (prepared.install_result.result.IsError()) {
            LOG_ERROR(Service_AM, "Installed title metadata does not verify.");
            return prepared;
        }
    }
    if (HasOversizedContent(tmd)) {
        // TODO: Correct result code.
        prepared.install_result.result = {ErrCodes::InvalidCIAHeader, ErrorModule::AM,
                                          ErrorSummary::InvalidArgument, ErrorLevel::Permanent};
        return prepared;
    }

    prepared.tmd = std::move(tmd);
    prepared.is_update = is_update;
    PrepareContentPaths(media_type, prepared);
    prepared.install_result.result = ResultSuccess;
    return prepared;
}

void CIAFile::PrepareContentPaths(Service::FS::MediaType media_type,
                                  PreparedTitleMetadata& prepared) {
    const FileSys::TitleMetadata& tmd = prepared.tmd;

    // Create any other .app folders which may not exist yet
    std::string app_folder;
    auto main_content_path = GetTitleContentPath(
        media_type, tmd.GetTitleID(), FileSys::TMDContentIndex::Main, prepared.is_update);
    Common::SplitPath(main_content_path, &app_folder, nullptr, nullptr);
    FileUtil::CreateFullPath(app_folder);

    prepared.content_paths.clear();
    for (std::size_t i = 0; i < tmd.GetContentCount(); i++) {
        prepared.content_paths.emplace_back(
            GetTitleContentPath(media_type, tmd.GetTitleID(), i, prepared.is_update));
    }
}

CIAFile::InstallResult CIAFile::WriteTitleMetadata(std::span<const u8> tmd_data,
                                                   std::size_t offset) {
    return ApplyTitleMetadata(
        PrepareTitleMetadata(media_type, is_update, tmd_data, offset,
                             do_signature_checks, transaction));
}

CIAFile::InstallResult CIAFile::ApplyTitleMetadata(PreparedTitleMetadata&& prepared) {
    InstallResult res = prepared.install_result;
    if (res.result.IsError()) {
        return res;
    }

    container.LoadTitleMetadata(prepared.tmd);
    tmd_installed = true;
    res.result = ApplyContentPreparation(std::move(prepared));
    return res;
}

ResultVal<std::size_t> CIAFile::WriteContentData(u64 offset, std::size_t length, const u8* buffer) {
    // Data is not being buffered, so we have to keep track of how much of each <ID>.app
    // has been written since we might get a written buffer which contains multiple .app
    // contents or only part of a larger .app's contents.
    const u64 offset_max = offset + length;
    // Included contents are packed in index order. Avoid rescanning the entire
    // prefix for every remaining entry of a multi-content CIA on each write.
    u64 next = content_written.empty() ? 0 : container.GetContentOffset();
    for (std::size_t i = 0; i < content_written.size(); i++) {
        if (transaction && next >= offset_max) break;
        const u64 start = next;
        const u64 size = container.GetContentSize(i);
        next += size;
        if (content_written[i] < size) {
            const u64 range_min = start + content_written[i];
            const u64 range_max = next;

            // The unwritten range for this content is beyond the buffered data we have
            // or comes before the buffered data we have, so skip this content ID.
            // Content data must arrive in order: if the unwritten range starts before this
            // write, the bytes in between were never received, so skip it as well.
            if (range_min >= offset_max || range_min < offset) {
                continue;
            }

            // Figure out how much of this content ID we have just recieved/can write out
            const u64 available_to_write = std::min(offset_max, range_max) - range_min;

            // Paths are prepared from the incoming TMD before any content is written.
            const FileSys::TitleMetadata& tmd = container.GetTitleMetadata();
            if (i != current_content_index) {
                // A previous content file was being installed, save it first
                if (current_content_install_result.type == InstallResult::Type::APP) {
                    install_results.push_back(current_content_install_result);
                }
                if (transaction) {
                    if (current_content_file && !current_content_file->file->Close()) {
                        return FileSys::ResultFileNotFound;
                    }
                    content_file_paths[i] = transaction->Stage(content_file_paths[i]);
                    if (content_file_paths[i].empty()) {
                        return FileSys::ResultFileNotFound;
                    }
                }
                current_content_index = static_cast<u16>(i);
                const bool compress =
                    transaction ? compress_staged : Settings::values.compress_cia_installs.GetValue();
                current_content_file = std::make_unique<NCCHCryptoFile>(
                    content_file_paths[i], decryption_authorized && !plus_local, compress);
                current_content_file->decryption_authorized = decryption_authorized;
                if (read_back) {
                    current_content_file->on_output = [this, i](const u8* bytes, std::size_t n) {
                        verification_state->staged_hash[i].Update(bytes, n);
                    };
                }

                current_content_install_result.type = InstallResult::Type::APP;
                current_content_install_result.install_full_path = content_file_paths[i];
                current_content_install_result.result = ResultSuccess;
            }
            auto& file = *current_content_file;

            const u8* chunk = buffer + (range_min - offset);
            std::vector<u8> decrypted;
            std::size_t output_size = available_to_write;

            if ((tmd.GetContentTypeByIndex(i) & FileSys::TMDContentTypeFlag::Encrypted) != 0) {
                if (!decryption_authorized) {
                    LOG_ERROR(Service_AM, "Blocked unauthorized encrypted CIA installation.");
                    current_content_install_result.result =
                        Result(ErrorDescription::NotAuthorized, ErrorModule::AM,
                               ErrorSummary::InvalidState, ErrorLevel::Permanent);
                    install_results.push_back(current_content_install_result);
                    return current_content_install_result.result;
                }
                if (i >= decryption_state->content.size()) {
                    LOG_ERROR(Service_AM, "No decryption state for content index {}", i);
                    return Result(ErrCodes::InvalidImportState, ErrorModule::AM,
                                  ErrorSummary::InvalidState, ErrorLevel::Permanent);
                }
                auto& cipher = decryption_state->content[i];
                if (transaction && plus_game) {
                    const bool last = content_written[i] + available_to_write == size;
                    if (!decryption_state->pending.Process(cipher, chunk, available_to_write, last,
                                                           decrypted)) {
                        LOG_ERROR(Service_AM, "[CryptoCompat2] Incomplete encrypted content {}", i);
                        return ResultESInvalidArgument;
                    }
                    output_size = decrypted.size();
                } else {
                    decrypted.resize(available_to_write);
                    cipher.ProcessData(decrypted.data(), chunk, available_to_write);
                }
                chunk = decrypted.data();
            }

            if (output_size && (do_signature_checks || check_content_hash) &&
                i < verification_state->content_hash.size()) {
                verification_state->content_hash[i].Update(chunk, output_size);
            }

            if (output_size) file.Write(chunk, output_size);
            if (file.IsError() || (transaction && !file.file->IsGood())) {
                // This can never happen in real HW
                current_content_install_result.result =
                    Result(ErrCodes::InvalidImportState, ErrorModule::AM,
                           ErrorSummary::InvalidState, ErrorLevel::Permanent);
                install_results.push_back(current_content_install_result);
                return current_content_install_result.result;
            }

            if (transaction && content_written[i] + available_to_write == size) {
                // Tiny non-NCCH payloads may still be entirely in the header scratch buffer.
                if (file.header_size < sizeof(NCCH_Header)) {
                    if (file.file->WriteBytes(&file.ncch_header, file.header_size) != file.header_size)
                        return FileSys::ResultFileNotFound;
                    if (file.on_output) {
                        file.on_output(reinterpret_cast<const u8*>(&file.ncch_header), file.header_size);
                    }
                }
                if (!file.file->Flush() || file.file->GetSize() != size) {
                    return FileSys::ResultFileNotFound;
                }
            }

            // Keep tabs on how much of this content ID has been written so new range_min
            // values can be calculated.
            content_written[i] += available_to_write;
            LOG_DEBUG(Service_AM, "Wrote {} to content {}, total {}", available_to_write, i,
                      content_written[i]);

            // Non-game replacements and recovered lengths require the TMD digest.
            // Ordinary local patches may retain the pre-patch digest.
            if (check_content_hash && !do_signature_checks && content_written[i] == size) {
                std::array<u8, CryptoPP::SHA256::DIGESTSIZE> digest{};
                verification_state->content_hash[i].Final(digest.data());
                if (digest != tmd.GetContentHashByIndex(i)) {
                    verification_failed = true;
                    verification_failure = "content_hash";
                    return ResultVerificationFailed;
                }
            }

            // The am module finishes each content as soon as all of it is written.
            if (do_signature_checks && content_written[i] == size) {
                verification_failure = "content_signature";
                const Result verify_result = VerifyContent(static_cast<u16>(i));
                if (verify_result.IsError()) {
                    current_content_install_result.result = verify_result;
                    install_results.push_back(current_content_install_result);
                    return verify_result;
                }
            }
        }
    }

    return length;
}

ResultVal<std::size_t> CIAFile::Write(u64 offset, std::size_t length, bool flush,
                                      bool update_timestamp, const u8* buffer) {
    written += length;

    // TODO(shinyquagsire23): Can we assume that things will only be written in sequence?
    // Does AM send an error if we write to things out of order?
    // Or does it just ignore offsets and assume a set sequence of incoming data?

    // The data in CIAs is always stored CIA Header > Cert > Ticket > TMD > Content > Meta.
    // The CIA Header describes Cert, Ticket, TMD, total content sizes, and TMD is needed for
    // content sizes so it ends up becoming a problem of keeping track of how much has been
    // written and what we have been able to pick up.

    // Copies the part of this write that lies below limit into our buffer.
    const auto buffer_data = [&](u64 limit) {
        if (offset >= limit) {
            return;
        }
        const u64 end = std::min(offset + static_cast<u64>(length), limit);
        if (data.size() < end) {
            data.resize(end);
        }
        std::memcpy(data.data() + offset, buffer, end - offset);
    };

    if (install_state == CIAInstallState::InstallStarted) {
        buffer_data(FileSys::CIA_HEADER_SIZE);

        // We have enough data to load a CIA header and parse it.
        if (data.size() >= FileSys::CIA_HEADER_SIZE) {
            container.LoadHeader(data);
            container.Print();
            install_state = CIAInstallState::HeaderLoaded;
        }
    }

    // If we don't have a header yet, we can't pull offsets of other sections
    if (install_state == CIAInstallState::InstallStarted) {
        return length;
    }

    // Everything before the contents is kept in memory, and it is never more than a few KiB on a
    // real CIA, so refuse headers that would need a large buffer.
    if (container.GetContentOffset() > MAX_CIA_PRE_CONTENT_SIZE) {
        LOG_ERROR(Service_AM, "CIA content offset 0x{:X} is too large",
                  container.GetContentOffset());
        // TODO: Correct result code.
        return Result(ErrCodes::InvalidCIAHeader, ErrorModule::AM, ErrorSummary::InvalidArgument,
                      ErrorLevel::Permanent);
    }

    // If we have been given data before (or including) .app content, pull it into
    // our buffer, but only pull *up to* the content offset, no further.
    buffer_data(container.GetContentOffset());

    // The end of our TMD is at the beginning of Content data, so ensure we have that much
    // buffered before trying to parse.
    if (data.size() >= container.GetContentOffset() &&
        install_state != CIAInstallState::TMDLoaded) {
        // Only store the certificates when we have to do signature checks, in any other
        // case the certificate would be invalid anyways and nothing would use it.
        if (do_signature_checks) {
            const u64 cert_offset = container.GetCertificateOffset();
            const u64 cert_size = container.GetCertificateSize();
            if (cert_offset > data.size() || cert_size > data.size() - cert_offset) {
                return Result(ErrCodes::InvalidCIAHeader, ErrorModule::AM,
                              ErrorSummary::InvalidArgument, ErrorLevel::Permanent);
            }
            verification_failure = "certificate";
            const Result cert_result =
                ImportCertificates(std::span<const u8>(data).subspan(cert_offset, cert_size));
            if (cert_result.IsError()) {
                return cert_result;
            }
        }
        verification_failure = "ticket";
        InstallResult result = WriteTicket();
        install_results.push_back(result);
        if (result.result.IsError()) {
            return result.result;
        }

        verification_failure = "metadata_signature";
        result = WriteTitleMetadata(data, container.GetTitleMetadataOffset());
        install_results.push_back(result);
        if (result.result.IsError()) {
            return result.result;
        }
    }

    // Content data sizes can only be retrieved from TMD data
    if (install_state != CIAInstallState::TMDLoaded) {
        return length;
    }

    // From this point forward, data will no longer be buffered in data
    auto result = WriteContentData(offset, length, buffer);
    if (result.Failed()) {
        current_content_install_result.type = InstallResult::Type::NONE;
        return result;
    }

    return length;
}

Result CIAFile::ApplyContentPreparation(PreparedTitleMetadata&& prepared) {
    is_update = prepared.is_update;

    const FileSys::TitleMetadata& tmd = container.GetTitleMetadata();
    auto content_count = tmd.GetContentCount();
    content_written.resize(content_count);

    current_content_file.reset();
    current_content_index = -1;
    content_file_paths = std::move(prepared.content_paths);

    if (read_back) verification_state->staged_hash.resize(content_count);
    check_content_hash |= transaction && is_update && !from_cdn && !plus_game;
    if ((transaction || do_signature_checks) &&
        container.GetTicket().GetTitleID() != tmd.GetTitleID()) {
        LOG_ERROR(Service_AM, "Ticket and title metadata are for different titles.");
        return ResultESInvalidArgument;
    }
    if (do_signature_checks || check_content_hash) {
        verification_state->content_hash.clear();
        verification_state->content_hash.resize(content_count);
    }

    if (tmd.HasEncryptedContent(from_cdn ? nullptr : container.GetHeader())) {
        if (!decryption_authorized) {
            LOG_ERROR(Service_AM, "Blocked unauthorized encrypted CIA installation.");
            return {ErrorDescription::NotAuthorized, ErrorModule::AM, ErrorSummary::InvalidState,
                    ErrorLevel::Permanent};
        } else {
            if (auto title_key = container.GetTicket().GetTitleKey()) {
                decryption_state->content.resize(content_count);
                for (std::size_t i = 0; i < content_count; ++i) {
                    auto ctr = tmd.GetContentCTRByIndex(i);
                    decryption_state->content[i].SetKeyWithIV(title_key->data(), title_key->size(),
                                                              ctr.data());
                }
            } else {
                LOG_ERROR(Service_AM, "Could not read title key from ticket for encrypted CIA.");
                // TODO: Correct error code.
                return FileSys::ResultFileNotFound;
            }
        }
    } else {
        LOG_INFO(Service_AM,
                 "Title has no encrypted content, skipping initializing decryption state.");
    }

    install_state = CIAInstallState::TMDLoaded;

    return ResultSuccess;
}

Result CIAFile::ProvideTicket(const FileSys::Ticket& ticket) {
    // There is no need to write the ticket to nand, as that will
    ASSERT_MSG(from_cdn, "This method should only be used when installing from CDN");

    auto load_result = container.LoadTicket(ticket);
    if (load_result != Loader::ResultStatus::Success) {
        LOG_ERROR(Service_AM, "Could not read ticket from CIA.");
        // TODO: Correct result code.
        return {ErrCodes::InvalidCIAHeader, ErrorModule::AM, ErrorSummary::InvalidArgument,
                ErrorLevel::Permanent};
    }

    install_state = CIAInstallState::TicketLoaded;
    return ResultSuccess;
}

Result CIAFile::ApplyAdditionalContent(PreparedTitleMetadata&& prepared) {
    ASSERT_MSG(from_cdn, "This method should only be used when installing from CDN");

    if (install_state != CIAInstallState::TicketLoaded) {
        LOG_ERROR(Service_AM, "Ticket not provided yet");
        // TODO: Correct result code.
        return {ErrCodes::InvalidImportState, ErrorModule::AM, ErrorSummary::InvalidArgument,
                ErrorLevel::Permanent};
    }

    if (prepared.install_result.result.IsError()) {
        return prepared.install_result.result;
    }

    auto load_result = container.LoadTitleMetadata(prepared.tmd);
    if (load_result != Loader::ResultStatus::Success) {
        LOG_ERROR(Service_AM, "Could not read ticket from CIA.");
        // TODO: Correct result code.
        return {ErrCodes::InvalidCIAHeader, ErrorModule::AM, ErrorSummary::InvalidArgument,
                ErrorLevel::Permanent};
    }

    is_additional_content = true;

    return ApplyContentPreparation(std::move(prepared));
}

const FileSys::TitleMetadata& CIAFile::GetTMD() {
    return container.GetTitleMetadata();
}

FileSys::Ticket& CIAFile::GetTicket() {
    return container.GetTicket();
}

ResultVal<std::size_t> CIAFile::WriteContentDataIndexed(u16 content_index, u64 offset,
                                                        std::size_t length, const u8* buffer) {

    ASSERT_MSG(from_cdn, "This method should only be used when installing from CDN");

    const FileSys::TitleMetadata& tmd = container.GetTitleMetadata();

    if (content_index >= tmd.GetContentCount() || content_index >= content_written.size() ||
        content_index >= content_file_paths.size()) {
        LOG_ERROR(Service_AM, "Invalid content index {} for write", content_index);
        return Result(ErrCodes::InvalidImportState, ErrorModule::AM, ErrorSummary::InvalidArgument,
                      ErrorLevel::Permanent);
    }

    u64 remaining_to_write =
        tmd.GetContentSizeByIndex(content_index) - content_written[content_index];

    if (content_index != current_content_index) {
        // A previous content file was being installed, save it first
        if (current_content_install_result.type == InstallResult::Type::APP) {
            install_results.push_back(current_content_install_result);
        }

        current_content_index = content_index;
        current_content_file = std::make_unique<NCCHCryptoFile>(
            content_file_paths[content_index], decryption_authorized,
            Settings::values.compress_cia_installs.GetValue());
        current_content_file->decryption_authorized = decryption_authorized;

        current_content_install_result.type = InstallResult::Type::APP;
        current_content_install_result.install_full_path = content_file_paths[content_index];
        current_content_install_result.result = ResultSuccess;
    }
    auto& file = *current_content_file;

    std::vector<u8> temp(buffer, buffer + std::min(static_cast<u64>(length), remaining_to_write));

    if ((tmd.GetContentTypeByIndex(content_index) & FileSys::TMDContentTypeFlag::Encrypted) != 0) {
        if (!decryption_authorized) {
            LOG_ERROR(Service_AM, "Blocked unauthorized encrypted CIA installation.");
            current_content_install_result.result =
                Result(ErrorDescription::NotAuthorized, ErrorModule::AM, ErrorSummary::InvalidState,
                       ErrorLevel::Permanent);
            install_results.push_back(current_content_install_result);
            return current_content_install_result.result;
        }
        if (content_index >= decryption_state->content.size()) {
            LOG_ERROR(Service_AM, "No decryption state for content index {}", content_index);
            return Result(ErrCodes::InvalidImportState, ErrorModule::AM, ErrorSummary::InvalidState,
                          ErrorLevel::Permanent);
        }
        decryption_state->content[content_index].ProcessData(temp.data(), temp.data(), temp.size());
    }

    if (do_signature_checks && content_index < verification_state->content_hash.size()) {
        verification_state->content_hash[content_index].Update(temp.data(), temp.size());
    }

    file.Write(temp.data(), temp.size());
    if (file.IsError()) {
        if (file.IsEncryptedError()) {
            current_content_install_result.result =
                Result(ErrorDescription::NotAuthorized, ErrorModule::AM, ErrorSummary::InvalidState,
                       ErrorLevel::Permanent);
        } else {
            // This can never happen in real HW
            current_content_install_result.result =
                Result(ErrCodes::InvalidImportState, ErrorModule::AM, ErrorSummary::InvalidState,
                       ErrorLevel::Permanent);
        }
        install_results.push_back(current_content_install_result);
        return current_content_install_result.result;
    }

    content_written[content_index] += temp.size();
    LOG_DEBUG(Service_AM, "Wrote {} to content {}, total {}", temp.size(), content_index,
              content_written[content_index]);

    return temp.size();
}

Result CIAFile::VerifyContent(u16 content_index) {
    const FileSys::TitleMetadata& tmd = container.GetTitleMetadata();
    if (content_index >= content_written.size() ||
        content_index >= verification_state->content_hash.size()) {
        verification_failed = true;
        return ResultESInvalidArgument;
    }
    if (content_written[content_index] != tmd.GetContentSizeByIndex(content_index)) {
        LOG_ERROR(Service_AM, "Content {} has the wrong size", content_index);
        verification_failed = true;
        return ResultESInvalidArgument;
    }
    std::array<u8, CryptoPP::SHA256::DIGESTSIZE> digest;
    verification_state->content_hash[content_index].Final(digest.data());
    if (digest != tmd.GetContentHashByIndex(content_index)) {
        verification_failure = "content_hash";
        LOG_ERROR(Service_AM, "Content {} hash does not match the title metadata", content_index);
        verification_failed = true;
        return ResultVerificationFailed;
    }

    // Skip checks for TWL titles.
    constexpr u64 TwlTitleIdHigh = 0x12;
    if ((tmd.GetTitleID() >> 46) == TwlTitleIdHigh) {
        return ResultSuccess;
    }

    if (current_content_index != content_index || !current_content_file ||
        current_content_file->is_not_ncch || !current_content_file->header_parsed) {
        LOG_ERROR(Service_AM, "Content {} is not an NCCH", content_index);
        verification_failed = true;
        return ResultInvalidNCCH;
    }
    const Result ncch_result =
        VerifyNCCHSignature(current_content_file->ncch_header, current_content_file->exheader);
    if (ncch_result.IsError()) {
        verification_failed = true;
    }
    return ncch_result;
}

u64 CIAFile::GetSize() const {
    return written;
}

bool CIAFile::SetSize(u64 size) const {
    return false;
}

bool CIAFile::Close() {
    if (is_closed)
        return true;
    is_closed = true;

    // Commit last pending install result
    if (current_content_install_result.type != InstallResult::Type::NONE) {
        install_results.push_back(current_content_install_result);
        current_content_install_result.type = InstallResult::Type::NONE;
    }

    bool complete;

    if (is_cancel || verification_failed) {
        complete = false;
    } else {
        complete = from_cdn ? is_done
                            : (install_state >= CIAInstallState::TMDLoaded &&
                               content_written.size() == container.GetTitleMetadata().GetContentCount());
        // A standard algorithm may copy a stateful predicate. Bind byte counts
        // to their actual content indices, even with omitted DLC entries.
        if (!from_cdn && complete) {
            for (std::size_t i = 0; i < content_written.size(); ++i) {
                if (content_written[i] < container.GetContentSize(i)) {
                    complete = false;
                    break;
                }
            }
        }
    }

    if (transaction) {
        // Do not touch any live files. The owner publishes or discards all staged paths.
        const bool closed = current_content_file && current_content_file->file->Close();
        current_content_file.reset();
        return complete && closed;
    }

    // Install aborted
    if (!complete) {
        LOG_ERROR(Service_AM, "CIAFile closed prematurely or cancelled, aborting install...");
        // Without an installed TMD there is nothing to clean up.
        if (!is_additional_content && tmd_installed && IsInstallableMediaType(media_type)) {
            // Only delete the content folder as there may be user save data in the title folder.
            const std::string title_content_path =
                GetTitlePath(media_type, container.GetTitleMetadata().GetTitleID()) + "content/";
            current_content_file.reset();
            FileUtil::DeleteDirRecursively(title_content_path);
        }
        return true;
    }

    // Clean up older content data if we installed newer content on top
    std::string old_tmd_path =
        GetTitleMetadataPath(media_type, container.GetTitleMetadata().GetTitleID(), false);
    std::string new_tmd_path = old_tmd_path;

    for (auto result : install_results) {
        if (result.type == InstallResult::Type::TMD && result.result.IsSuccess()) {
            new_tmd_path = result.install_full_path;
            break;
        }
    }

    if (FileUtil::Exists(new_tmd_path) && old_tmd_path != new_tmd_path) {
        FileSys::TitleMetadata old_tmd;
        FileSys::TitleMetadata new_tmd;

        old_tmd.Load(old_tmd_path);
        new_tmd.Load(new_tmd_path);

        // For each content ID in the old TMD, check if there is a matching ID in the new
        // TMD. If a CIA contains (and wrote to) an identical ID, it should be kept while
        // IDs which only existed for the old TMD should be deleted.
        for (std::size_t old_index = 0; old_index < old_tmd.GetContentCount(); old_index++) {
            bool abort = false;
            for (std::size_t new_index = 0; new_index < new_tmd.GetContentCount(); new_index++) {
                if (old_tmd.GetContentIDByIndex(old_index) ==
                    new_tmd.GetContentIDByIndex(new_index)) {
                    abort = true;
                }
            }
            if (abort) {
                break;
            }
            FileUtil::Delete(GetTitleContentPath(media_type, old_tmd.GetTitleID(), old_index));
        }

        FileUtil::Delete(old_tmd_path);
    }
    return true;
}

void CIAFile::Flush() const {}

TicketFile::TicketFile() {}

TicketFile::~TicketFile() {
    Close();
}

ResultVal<std::size_t> TicketFile::Read(u64 offset, std::size_t length, u8* buffer) const {
    return ResultReadNotSupported;
}

ResultVal<std::size_t> TicketFile::Write(u64 offset, std::size_t length, bool flush,
                                         bool update_timestamp, const u8* buffer) {
    const u64 end = offset + length;
    if (end < offset || end > MAX_IMPORT_FILE_SIZE) {
        return FileSys::ResultWriteBeyondEnd;
    }
    written += length;
    if (data.size() < end) {
        data.resize(end);
    }
    std::memcpy(data.data() + offset, buffer, length);
    return length;
}

u64 TicketFile::GetSize() const {
    return written;
}

bool TicketFile::SetSize(u64 size) const {
    return false;
}

bool TicketFile::Close() {
    return true;
}

void TicketFile::Flush() const {}

ResultVal<std::pair<u64, u64>> TicketFile::Commit(std::span<const u8> ticket_data,
                                                  bool do_signature_checks) {
    FileSys::Ticket ticket;
    if (ticket.Load(ticket_data, 0) == Loader::ResultStatus::Success) {
        // Personalized tickets are only valid on the console they were issued to.
        if (do_signature_checks && ticket.GetConsoleID() != 0 && !ticket.IsPersonal()) {
            return ResultConsoleIDMismatch;
        }
        if (ticket.DoTitlekeyFixup() != Loader::ResultStatus::Success) {
            LOG_ERROR(Service_AM, "Failed to do ticket title key fixup");
            return ResultUnknown;
        }
        if (do_signature_checks) {
            const Result verify_result = VerifyTicket(ticket);
            if (verify_result.IsError()) {
                LOG_ERROR(Service_AM, "Ticket does not verify");
                return verify_result;
            }
        }

        const auto ticket_path = GetTicketPath(ticket.GetTitleID(), ticket.GetTicketID());

        // Save ticket
        if (ticket.Save(ticket_path) != Loader::ResultStatus::Success) {
            LOG_ERROR(Service_AM, "Failed to install ticket provided to TicketFile.");
            return ResultUnknown;
        }
        return std::make_pair(ticket.GetTitleID(), ticket.GetTicketID());
    } else {
        LOG_ERROR(Service_AM, "Invalid ticket provided to TicketFile.");
        return ResultUnknown;
    }
}

TMDFile::~TMDFile() {
    Close();
}

ResultVal<std::size_t> TMDFile::Read(u64 offset, std::size_t length, u8* buffer) const {
    return ResultReadNotSupported;
}

ResultVal<std::size_t> TMDFile::Write(u64 offset, std::size_t length, bool flush,
                                      bool update_timestamp, const u8* buffer) {
    const u64 end = offset + length;
    if (end < offset || end > MAX_IMPORT_FILE_SIZE) {
        return FileSys::ResultWriteBeyondEnd;
    }
    written += length;
    if (data.size() < end) {
        data.resize(end);
    }
    std::memcpy(data.data() + offset, buffer, length);
    return length;
}

u64 TMDFile::GetSize() const {
    return written;
}

bool TMDFile::SetSize(u64 size) const {
    return false;
}

bool TMDFile::Close() {
    return true;
}

void TMDFile::Flush() const {}

ContentFile::~ContentFile() {
    Close();
}

ResultVal<std::size_t> ContentFile::Read(u64 offset, std::size_t length, u8* buffer) const {
    return ResultReadNotSupported;
}

ResultVal<std::size_t> ContentFile::Write(u64 offset, std::size_t length, bool flush,
                                          bool update_timestamp, const u8* buffer) {
    if (importing_title->tmd_import_pending) {
        return Result(ErrCodes::InvalidImportState, ErrorModule::AM, ErrorSummary::InvalidState,
                      ErrorLevel::Permanent);
    }
    auto res = importing_title->cia_file.WriteContentDataIndexed(index, offset, length, buffer);
    if (res.Succeeded()) {
        if (auto context = GetImportContext()) {
            context->current_size += static_cast<u64>(res.Unwrap());
        }
    }
    return res;
}

ImportContentContext* ContentFile::GetImportContext() {
    auto module = am.lock();
    if (!module) {
        return nullptr;
    }
    return module->FindImportContentContext(importing_title->title_id, index);
}

u64 ContentFile::GetSize() const {
    return written;
}

bool ContentFile::SetSize(u64 size) const {
    return false;
}

bool ContentFile::Close() {
    return false;
}

void ContentFile::Flush() const {}

void ContentFile::Cancel(FS::MediaType media_type, u64 title_id) {
    if (!IsInstallableMediaType(media_type)) {
        return;
    }
    auto path = GetTitleContentPath(media_type, title_id, index, true);
    FileUtil::Delete(path);
}

BundleCIAHandler::BundleCIAHandler() = default;

bool BundleCIAHandler::RegisterBundle(const std::string& filename) {
    auto tar = FileUtil::TarArchive(filename);
    auto files = tar.GetFileList();
    if (files.empty()) {
        LOG_ERROR(Service_AM, "Failed to parse bundle file");
        return false;
    }
    for (auto f : files) {
        if (f.name.ends_with(".cia") || f.name.ends_with(".zcia")) {
            auto sub_file = tar.OpenSubFile(f.name);
            if (!sub_file->IsGood()) {
                LOG_ERROR(Service_AM, "Failed to open sub file {}", f.name);
                cia_containers.clear();
                deleted_contents.clear();
                return false;
            }
            if (FileUtil::Z3DSReadIOFile::GetUnderlyingFileMagic(sub_file.get()) != std::nullopt) {
                sub_file = std::make_unique<FileUtil::Z3DSReadIOFile>(std::move(sub_file));
            }
            auto& cia = cia_containers.emplace_back().cia;
            auto res = cia.Load(std::move(sub_file));
            if (res != Loader::ResultStatus::Success) {
                LOG_ERROR(Service_AM, "Failed to parse bundled cia file {}: (error {})", f.name,
                          res);
                cia_containers.clear();
                deleted_contents.clear();
                return false;
            }
            if (cia.GetTitleMetadata().HasEncryptedContent(cia.GetHeader())) {
                LOG_ERROR(Service_AM, "Bundle contains encrypted cia file {}", f.name);
                cia_containers.clear();
                deleted_contents.clear();
                return false;
            }
        }
    }
    return true;
}

std::vector<std::pair<u64, FS::MediaType>> BundleCIAHandler::List() const {
    std::vector<std::pair<u64, FS::MediaType>> ret;
    for (const auto& entry : cia_containers) {
        u64 title_id = entry.cia.GetTitleMetadata().GetTitleID();
        ret.push_back({title_id, Service::AM::GetTitleMediaType(title_id)});
    }
    return ret;
}

// The AM and FS interfaces use the on-console index. TMD records are packed, even
// for titles that skip indices. Most titles take the direct lookup.
static std::optional<std::size_t> ContentPosition(const FileSys::TitleMetadata& tmd, u64 index) {
    if (index < tmd.GetContentCount() && tmd.GetContentIndex(index) == index) {
        return index;
    }
    for (std::size_t pos = 0; pos < tmd.GetContentCount(); ++pos) {
        if (tmd.GetContentIndex(pos) == index) {
            return pos;
        }
    }
    return std::nullopt;
}

const BundleCIAHandler::Entry* BundleCIAHandler::FindEntry(u64 title_id,
                                                           FS::MediaType mediatype) const {
    if (GetTitleMediaType(title_id) != mediatype) {
        return nullptr;
    }
    for (const auto& entry : cia_containers) {
        if (entry.cia.GetTitleMetadata().GetTitleID() == title_id) {
            return &entry;
        }
    }
    return nullptr;
}

bool BundleCIAHandler::HasTitle(u64 title_id, FS::MediaType mediatype, u64 content_index) const {
    return GetTitleMetadata(title_id, mediatype, content_index) != nullptr;
}

bool BundleCIAHandler::IsExternal(u64 title_id, FS::MediaType mediatype) const {
    const auto* entry = FindEntry(title_id, mediatype);
    return entry && entry->external;
}

bool BundleCIAHandler::HasContent(u64 title_id, FS::MediaType mediatype, u64 content_index) {
    const auto* entry = FindEntry(title_id, mediatype);
    if (!entry || deleted_contents.contains({title_id, mediatype, content_index})) {
        return false;
    }
    const auto pos = ContentPosition(entry->cia.GetTitleMetadata(), content_index);
    return pos && entry->cia.GetContentSize(*pos) != 0;
}

bool BundleCIAHandler::DeleteContent(u64 title_id, FS::MediaType mediatype, u64 content_index) {
    if (!HasContent(title_id, mediatype, content_index)) {
        return false;
    }
    deleted_contents.emplace(title_id, mediatype, content_index);
    return true;
}

const FileSys::Ticket* BundleCIAHandler::GetTicket(u64 title_id) const {
    const auto* entry = FindEntry(title_id, GetTitleMediaType(title_id));
    return entry ? &entry->cia.GetTicket() : nullptr;
}

const FileSys::TitleMetadata* BundleCIAHandler::GetTitleMetadata(u64 title_id,
                                                                 FS::MediaType mediatype,
                                                                 u64 content_index) const {
    const auto* entry = FindEntry(title_id, mediatype);
    if (entry && (content_index == std::numeric_limits<u64>::max() ||
                  ContentPosition(entry->cia.GetTitleMetadata(), content_index))) {
        return &entry->cia.GetTitleMetadata();
    }
    return nullptr;
}

std::unique_ptr<FileUtil::IOFileBase> BundleCIAHandler::OpenContentFile(u64 title_id,
                                                                        FS::MediaType mediatype,
                                                                        u64 content_index) const {
    const auto* entry = FindEntry(title_id, mediatype);
    if (entry && !deleted_contents.contains({title_id, mediatype, content_index})) {
        if (const auto pos = ContentPosition(entry->cia.GetTitleMetadata(), content_index)) {
            return entry->cia.GetContentFile(*pos);
        }
    }
    return std::make_unique<FileUtil::NullIOFile>();
}

InstallStatus InstallFromNus(u64 title_id, int version) {
    LOG_DEBUG(Service_AM, "Downloading {:X}", title_id);

    if (GetTitleMediaType(title_id) != Service::FS::MediaType::NAND)
        return InstallStatus::ErrorInvalid;

    std::string path = fmt::format("/ccs/download/{:016X}/tmd", title_id);
    if (version != -1) {
        path += fmt::format(".{}", version);
    }
    auto tmd_response = Core::NUS::Download(path);
    if (!tmd_response) {
        LOG_ERROR(Service_AM, "Failed to download tmd for {:016X}", title_id);
        return InstallStatus::ErrorFileNotFound;
    }
    FileSys::TitleMetadata tmd;
    if (tmd.Load(*tmd_response) != Loader::ResultStatus::Success ||
        tmd.GetTitleID() != title_id || tmd.GetContentCount() == 0)
        return InstallStatus::ErrorInvalid;

    path = fmt::format("/ccs/download/{:016X}/cetk", title_id);
    auto cetk_response = Core::NUS::Download(path);
    if (!cetk_response) {
        LOG_ERROR(Service_AM, "Failed to download cetk for {:016X}", title_id);
        return InstallStatus::ErrorFileNotFound;
    }

    // Check the signed metadata and every payload before writing any system file.
    EnsureDefaultCertificates();
    FileSys::Ticket ticket;
    if (VerifyTitleMetadata(tmd).IsError() ||
        ticket.Load(*cetk_response) != Loader::ResultStatus::Success ||
        ticket.GetTitleID() != title_id || ticket.GetConsoleID() != 0 ||
        VerifyTicket(ticket).IsError()) {
        return InstallStatus::ErrorInvalid;
    }
    const auto title_key = ticket.GetTitleKey();
    std::vector<u8> content;
    const auto content_count = tmd.GetContentCount();
    for (std::size_t i = 0; i < content_count; ++i) {
        const std::string filename = fmt::format("{:08x}", tmd.GetContentIDByIndex(i));
        path = fmt::format("/ccs/download/{:016X}/{}", title_id, filename);
        const auto temp_response = Core::NUS::Download(path);
        if (!temp_response) {
            LOG_ERROR(Service_AM, "Failed to download content for {:016X}", title_id);
            return InstallStatus::ErrorFileNotFound;
        }
        if (temp_response->size() != tmd.GetContentSizeByIndex(i))
            return InstallStatus::ErrorInvalid;
        auto plain = *temp_response;
        if ((tmd.GetContentTypeByIndex(i) & FileSys::TMDContentTypeFlag::Encrypted) != 0) {
            if (!title_key || plain.size() % 16 != 0) return InstallStatus::ErrorEncrypted;
            auto iv = tmd.GetContentCTRByIndex(i);
            CryptoPP::CBC_Mode<CryptoPP::AES>::Decryption dec(
                title_key->data(), title_key->size(), iv.data());
            dec.ProcessData(plain.data(), plain.data(), plain.size());
        }
        std::array<u8, CryptoPP::SHA256::DIGESTSIZE> digest{};
        CryptoPP::SHA256().CalculateDigest(digest.data(), plain.data(), plain.size());
        if (digest != tmd.GetContentHashByIndex(i)) return InstallStatus::ErrorInvalid;
        content.insert(content.end(), temp_response->begin(), temp_response->end());
    }

    FileSys::CIAHeader fake_header{
        .header_size = sizeof(FileSys::CIAHeader),
        .type = 0,
        .version = 0,
        .cert_size = 0,
        .tik_size = static_cast<u32_le>(cetk_response->size()),
        .tmd_size = static_cast<u32_le>(tmd_response->size()),
        .meta_size = 0,
        .content_size = static_cast<u64>(content.size()),
    };
    for (u16 i = 0; i < content_count; ++i) {
        fake_header.SetContentPresent(i);
    }
    std::vector<u8> header_data(sizeof(fake_header));
    std::memcpy(header_data.data(), &fake_header, sizeof(fake_header));

    CIAFile install_file{Core::System::GetInstance(), GetTitleMediaType(title_id)};
    install_file.PreparePlusImport(HW::UniqueData::IsFullConsoleLinked());
    std::size_t current_offset = 0;
    const auto write_to_cia_file_aligned = [&install_file, &current_offset](std::vector<u8>& data) {
        const u64 offset =
            Common::AlignUp(current_offset + data.size(), FileSys::CIA_SECTION_ALIGNMENT);
        data.resize(offset - current_offset, 0);
        const auto result =
            install_file.Write(current_offset, data.size(), true, false, data.data());
        if (result.Failed()) {
            LOG_ERROR(Service_AM, "CIA file installation aborted with error code {:08x}",
                      result.Code().raw);
            return InstallStatus::ErrorAborted;
        }
        current_offset += data.size();
        return InstallStatus::Success;
    };

    auto result = write_to_cia_file_aligned(header_data);
    if (result != InstallStatus::Success) {
        return result;
    }

    result = write_to_cia_file_aligned(*cetk_response);
    if (result != InstallStatus::Success) {
        return result;
    }

    result = write_to_cia_file_aligned(*tmd_response);
    if (result != InstallStatus::Success) {
        return result;
    }

    result = write_to_cia_file_aligned(content);
    if (result != InstallStatus::Success) {
        return result;
    }
    return install_file.Close() ? InstallStatus::Success : InstallStatus::ErrorAborted;
}

// Limit allocations before loading a document selected from an untrusted directory.
static bool ReadInstallInfo(FileUtil::IOFileBase* file, FileSys::CIAContainer& cia,
                            bool compressed, bool& recovered_length) {
    FileSys::CIAHeader header{};
    if (!file || !file->IsOpen() || !file->IsGood() ||
        file->ReadAtBytes(&header, sizeof(header), 0) != sizeof(header) ||
        header.header_size != sizeof(header) || !header.tik_size || !header.tmd_size ||
        static_cast<u64>(header.tik_size) + header.tmd_size + header.cert_size +
                sizeof(header) + 4 * FileSys::CIA_SECTION_ALIGNMENT > MAX_CIA_PRE_CONTENT_SIZE ||
        !file->Seek(0, SEEK_SET) || cia.Load(file) != Loader::ResultStatus::Success) {
        return false;
    }
    const auto& tmd = cia.GetTitleMetadata();
    const u64 size = file->GetSize();
    if (size > (1ULL << 40) || !tmd.GetTitleID() || tmd.GetTitleID() != cia.GetTicket().GetTitleID() ||
        !tmd.GetContentCount() || HasOversizedContent(tmd) ||
        cia.GetContentOffset() > size) {
        return false;
    }
    u64 included = 0;
    for (std::size_t i = 0; i < tmd.GetContentCount(); ++i) {
        included += cia.GetContentSize(i);
    }
    const u64 available = size - cia.GetContentOffset();
    const u64 declared = cia.GetTotalContentSize();
    if (!included || included > available) {
        return false;
    }
    recovered_length = declared != included;
    if (recovered_length) {
        // Some rebuilt base games retain a larger pre-patch length. Only recover
        // a complete, sequential, unencrypted CIA payload ending exactly at EOF.
        // Installation also verifies every TMD digest before committing.
        if (compressed || (tmd.GetTitleID() >> 32) != 0x00040000 || cia.GetMetadataSize() ||
            declared <= included || declared > (1ULL << 40) || included != available ||
            tmd.HasEncryptedContent(nullptr)) {
            return false;
        }
        FileSys::CIAHeader expected{};
        for (std::size_t i = 0; i < tmd.GetContentCount(); ++i) {
            if (!cia.GetContentSize(i) || tmd.GetContentIndex(i) != i) {
                return false;
            }
            expected.SetContentPresent(static_cast<u16>(i));
        }
        if (expected.content_present != cia.GetHeader()->content_present) {
            return false;
        }
    }
    return file->Seek(0, SEEK_SET);
}

// The compressed reader allocates its metadata buffer during construction.
static bool ValidCompressedInput(FileUtil::IOFileBase& file) {
    FileUtil::Z3DSFileHeader header{};
    const auto size = file.GetSize();
    return file.ReadAtBytes(&header, sizeof(header), 0) == sizeof(header) &&
           header.header_size >= sizeof(header) && header.metadata_size <= MAX_CIA_PRE_CONTENT_SIZE &&
           header.header_size + static_cast<u64>(header.metadata_size) < size &&
           header.compressed_size <= size - header.header_size - header.metadata_size;
}

static std::string DescribeInstall(const FileSys::CIAContainer& cia, u64 bytes) {
    const auto tid = cia.GetTitleMetadata().GetTitleID();
    const auto media = GetTitleMediaType(tid);
    const auto metadata = GetTitleMetadataPath(media, tid);
    int installed = -1;
    FileSys::TitleMetadata old;
    if (FileUtil::Exists(metadata)) {
        installed = old.Load(metadata) == Loader::ResultStatus::Success && old.GetTitleID() == tid
                        ? static_cast<int>(old.GetTitleVersion())
                        : -2;
    }
    std::string name;
    if (const auto& smdh = cia.GetSMDH()) {
        using Lang = Loader::SMDH::TitleLanguage;
        for (auto lang : {Lang::SimplifiedChinese, Lang::English, Lang::Japanese,
                          Lang::TraditionalChinese}) {
            name = Common::UTF16BufferToUTF8(smdh->GetShortTitle(lang));
            if (!name.empty()) {
                break;
            }
        }
    }
    // Bind approval to the manifest, included DLC subset and installed metadata.
    // Content verification during the actual copy remains a separate check.
    CryptoPP::SHA256 hash;
    const auto add = [&hash](auto value) {
        hash.Update(reinterpret_cast<const u8*>(&value), sizeof(value));
    };
    const auto manifest = [&](const FileSys::TitleMetadata& metadata, bool incoming) {
        add(static_cast<u64>(metadata.GetContentCount()));
        for (std::size_t i = 0; i < metadata.GetContentCount(); ++i) {
            add(metadata.GetContentIDByIndex(i));
            add(metadata.GetContentTypeByIndex(i));
            add(metadata.GetContentSizeByIndex(i));
            const auto digest = metadata.GetContentHashByIndex(i);
            hash.Update(digest.data(), digest.size());
            if (incoming) add(cia.GetContentSize(i));
        }
    };
    add(cia.GetTicket().GetTicketID());
    add(cia.GetTotalContentSize());
    manifest(cia.GetTitleMetadata(), true);
    if (installed >= 0) manifest(old, false);
    std::array<u8, CryptoPP::SHA256::DIGESTSIZE> digest{};
    hash.Final(digest.data());
    std::string fingerprint;
    fingerprint.reserve(64);
    for (const auto byte : digest) fingerprint += fmt::format("{:02x}", byte);
    return fmt::format("{:016X}|{}|{}|{}|sha256:{}|{}", tid,
                       cia.GetTitleMetadata().GetTitleVersion(), bytes, installed, fingerprint, name);
}

static bool IsLocalGameImport(u64 title_id) {
    const u64 category = title_id >> 32;
    return category == 0x00040000 || category == TID_HIGH_UPDATE || category == TID_HIGH_DLC;
}

// Check the installation, not the publisher's original content. A translated
// CIA may intentionally retain the hashes of its original release.
bool CIAFile::CheckStagedFiles(const FileSys::CIAContainer& expected,
                                const std::function<bool()>& keep_running) {
    const auto& meta = container.GetTitleMetadata();
    const auto& preview = expected.GetTitleMetadata();
    if (!transaction || !read_back || !is_closed || verification_failed || from_cdn ||
        meta.GetTitleID() != preview.GetTitleID() ||
        meta.GetTitleVersion() != preview.GetTitleVersion() ||
        meta.GetContentCount() != preview.GetContentCount() ||
        container.GetTicket().GetTicketID() != expected.GetTicket().GetTicketID()) return false;
    std::vector<u8> buffer(1024 * 1024);
    for (std::size_t i = 0; i < meta.GetContentCount(); ++i) {
        const u64 size = expected.GetContentSize(i);
        if (!keep_running() || size != container.GetContentSize(i) ||
            meta.GetContentIDByIndex(i) != preview.GetContentIDByIndex(i) ||
            meta.GetContentTypeByIndex(i) != preview.GetContentTypeByIndex(i) ||
            meta.GetContentSizeByIndex(i) != preview.GetContentSizeByIndex(i) ||
            meta.GetContentHashByIndex(i) != preview.GetContentHashByIndex(i)) return false;
        if (!size) continue;
        std::unique_ptr<FileUtil::IOFileBase> file =
            std::make_unique<FileUtil::IOFile>(content_file_paths[i], "rb");
        if (!file->IsOpen()) return false;
        if (decryption_authorized && !plus_local) {
            file = HW::UniqueData::OpenUniqueCryptoFile(
                std::move(file), "rb", HW::UniqueData::UniqueCryptoFileID::NCCH);
            if (!file || !file->IsOpen()) return false;
        }
        if (compress_staged) {
            if (!FileUtil::Z3DSReadIOFile::IsZ3DSIOFile(file.get())) return false;
            file = std::make_unique<FileUtil::Z3DSReadIOFile>(std::move(file));
        }
        if (!file->IsOpen() || file->GetSize() != size || !file->Seek(0, SEEK_SET)) return false;
#if defined(ANDROID) && !defined(HAVE_LIBRETRO_VFS)
        // Only raw byte offsets are meaningful for kernel readahead. Leave
        // transformed streams alone. Hints never replace a read or digest check.
        const int fd = (!compress_staged &&
                        (!decryption_authorized || plus_local)) ? file->GetFd() : -1;
        bool prefetch = fd >= 0 && size >= 4 * buffer.size() &&
                        ::posix_fadvise(fd, 0, 0, POSIX_FADV_SEQUENTIAL) == 0;
#endif
        CryptoPP::SHA256 hash;
        for (u64 left = size; left;) {
            const auto n = static_cast<std::size_t>(std::min<u64>(left, buffer.size()));
            if (!keep_running() || file->ReadBytes(buffer.data(), n) != n) return false;
#if defined(ANDROID) && !defined(HAVE_LIBRETRO_VFS)
            if (prefetch && left > n) {
                prefetch = ::posix_fadvise(fd, size - left + n, std::min<u64>(left - n, n),
                                           POSIX_FADV_WILLNEED) == 0;
            }
#endif
            hash.Update(buffer.data(), n);
            left -= n;
        }
        std::array<u8, CryptoPP::SHA256::DIGESTSIZE> written{}, checked{};
        verification_state->staged_hash[i].Final(written.data());
        hash.Final(checked.data());
        if (written != checked || !file->IsGood()) return false;
    }
    return true;
}

static bool ReadLocalCIA(std::unique_ptr<FileUtil::IOFileBase>& file, FileSys::CIAContainer& cia) {
    if (!file->IsOpen()) {
        return false;
    }
    const bool compressed = FileUtil::Z3DSReadIOFile::GetUnderlyingFileMagic(file.get()).has_value();
    if (compressed) {
        if (!ValidCompressedInput(*file)) {
            return false;
        }
        file = std::make_unique<FileUtil::Z3DSReadIOFile>(std::move(file));
    }
    bool recovered_length = false;
    return ReadInstallInfo(file.get(), cia, compressed, recovered_length);
}

bool BundleCIAHandler::RegisterExternal(const std::string& filename, u64 program_id) {
    std::unique_ptr<FileUtil::IOFileBase> file = std::make_unique<FileUtil::IOFile>(filename, "rb");
    FileSys::CIAContainer cia;
    if (!ReadLocalCIA(file, cia)) {
        return false;
    }
    const auto& tmd = cia.GetTitleMetadata();
    const u64 tid = tmd.GetTitleID();
    const auto category = tid >> 32;
    if ((program_id >> 32) != 0x00040000 ||
        (category != TID_HIGH_UPDATE && category != TID_HIGH_DLC) ||
        static_cast<u32>(tid) != static_cast<u32>(program_id)) {
        return false;
    }

    // Resolve one source for the whole title. Never mix installed metadata with
    // a different version's contents or shadow an explicit ROM bundle.
    auto existing = std::find_if(cia_containers.begin(), cia_containers.end(), [tid](const Entry& e) {
        return e.cia.GetTitleMetadata().GetTitleID() == tid;
    });
    if (existing != cia_containers.end()) {
        if (!existing->external ||
            existing->cia.GetTitleMetadata().GetTitleVersion() >= tmd.GetTitleVersion()) {
            return false;
        }
    } else if (FileUtil::Exists(GetTitleMetadataPath(GetTitleMediaType(tid), tid))) {
        return false;
    }

    // Check the candidate before replacing a working version. Partial DLC can
    // omit the first record, whereas an update must supply content zero.
    cia.AttachFile(std::move(file));
    std::size_t pos = 0;
    if (category == TID_HIGH_UPDATE) {
        if (tmd.GetContentIndex(0) != FileSys::TMDContentIndex::Main) {
            return false;
        }
    } else {
        while (pos < tmd.GetContentCount() && !cia.GetContentSize(pos)) {
            ++pos;
        }
    }
    if (pos == tmd.GetContentCount() || cia.GetContentSize(pos) < sizeof(NCCH_Header)) {
        return false;
    }
    auto content = cia.GetContentFile(pos);
    NCCH_Header header{};
    if (!content->IsOpen() || content->ReadAtBytes(&header, sizeof(header), 0) != sizeof(header) ||
        header.magic != FileUtil::MakeMagic('N', 'C', 'C', 'H') ||
        (category == TID_HIGH_UPDATE && header.program_id != program_id && header.program_id != tid)) {
        return false;
    }
    // Subfiles retain byte offsets. Include layout and the actually present
    // records, since partial DLC can share a title version and TMD.
    u64 identity = Common::HashCombine(tid, tmd.GetTitleVersion(), cia.GetContentOffset());
    for (std::size_t i = 0; i < tmd.GetContentCount(); ++i) {
        if (const auto size = cia.GetContentSize(i)) {
            identity = Common::HashCombine(identity, tmd.GetContentIndex(i), size,
                                           Common::ComputeStructHash64(tmd.GetContentHashByIndex(i)));
        }
    }
    const auto role = category == TID_HIGH_UPDATE ? FileUtil::ContentRole::Update
                                                  : FileUtil::ContentRole::Dlc;
    FileUtil::SetExternalContent(role, filename, identity ? identity : 1);
    LOG_INFO(Service_AM, "Mounted external CIA {:016X} v{} ({} records)", tid,
             tmd.GetTitleVersion(), tmd.GetContentCount());
    if (existing == cia_containers.end()) {
        cia_containers.push_back({std::move(cia), true});
    } else {
        existing->cia = std::move(cia);
    }
    return true;
}

std::string InspectCIA(const std::string& path) {
    std::unique_ptr<FileUtil::IOFileBase> file = std::make_unique<FileUtil::IOFile>(path, "rb");
    FileSys::CIAContainer cia;
    if (!ReadLocalCIA(file, cia)) {
        return {};
    }
    return DescribeInstall(cia, file->GetSize());
}

std::unique_ptr<FileUtil::IOFileBase> OpenCIAProgram(FileUtil::IOFile&& source) {
    std::unique_ptr<FileUtil::IOFileBase> file =
        std::make_unique<FileUtil::IOFile>(std::move(source));
    FileSys::CIAContainer cia;
    if (!ReadLocalCIA(file, cia)) {
        return {};
    }
    const auto& tmd = cia.GetTitleMetadata();
    const u64 title = tmd.GetTitleID();
    const u64 size = cia.GetContentSize(0);
    if ((title >> 32) != 0x00040000 || tmd.GetContentIndex(0) != FileSys::TMDContentIndex::Main ||
        size < sizeof(NCCH_Header)) {
        return {};
    }

    // Bind this particular package to the loader. A second file with the same title ID
    // must never redirect reads, and neighbouring manual/DLP data is outside the view.
    auto program = FileSys::OpenCIAContent(std::move(file), cia, 0);
    NCCH_Header header{};
    if (!program || program->ReadAtBytes(&header, sizeof(header), 0) != sizeof(header) ||
        header.magic != FileUtil::MakeMagic('N', 'C', 'C', 'H') || header.program_id != title ||
        !header.is_executable || header.content_unit_size != 0 ||
        !header.exefs_offset || !header.exefs_size ||
        static_cast<u64>(header.exefs_offset) + header.exefs_size > header.content_size ||
        static_cast<u64>(header.content_size) * header.GetContentUnitSize() > size) {
        return {};
    }
    return program;
}

// Android local imports have already passed ReadInstallInfo's bounds checks.
// The outer CIA and its individual NCCH contents can be encrypted independently.
static InstallStatus CheckLocalEncryption(FileUtil::IOFileBase& file,
                                          const FileSys::CIAContainer& cia,
                                          const InstallControl& control, bool& encrypted) {
    if (encrypted) {
        if (!cia.GetTicket().HasCommonKey()) {
            LOG_ERROR(Service_AM, "[CryptoCompat2] Ticket common key unavailable for {:016X}",
                      cia.GetTitleMetadata().GetTitleID());
            return InstallStatus::ErrorEncrypted;
        }
        const auto& tmd = cia.GetTitleMetadata();
        for (std::size_t i = 0; i < tmd.GetContentCount(); ++i) {
            if ((tmd.GetContentTypeByIndex(i) & FileSys::TMDContentTypeFlag::Encrypted) &&
                cia.GetContentSize(i) % CryptoPP::AES::BLOCKSIZE != 0) {
                LOG_ERROR(Service_AM, "[CryptoCompat2] Invalid encrypted content size at {}", i);
                return InstallStatus::ErrorInvalid;
            }
        }
        return InstallStatus::Success;
    }

    // Advance once per present content. Recomputing GetContentOffset(i) would be quadratic.
    u64 offset = cia.GetContentOffset();
    const auto count = cia.GetTitleMetadata().GetContentCount();
    const auto total = file.GetSize();
    auto last = std::chrono::steady_clock::now();
    for (std::size_t i = 0; i < count; ++i) {
        const auto size = cia.GetContentSize(i);
        if (!size) continue;
        if (offset > total || size > total - offset) return InstallStatus::ErrorInvalid;
        const auto now = std::chrono::steady_clock::now();
        if (now - last >= std::chrono::milliseconds{150}) {
            if (!control.progress(0, total)) return InstallStatus::ErrorAborted;
            last = now;
        }
        NCCH_Header header{};
        if (size >= sizeof(header)) {
            if (file.ReadAtBytes(&header, sizeof(header), offset) != sizeof(header)) {
                control.error("source_read");
                return InstallStatus::ErrorAborted;
            }
            if (header.magic == FileUtil::MakeMagic('N', 'C', 'C', 'H') && !header.no_crypto) {
                encrypted = true;
                break;
            }
        }
        offset += size;
    }
    return InstallStatus::Success;
}

// RF standard imports must reject encrypted content before opening a destination.
// Skip missing DLC entries, which do not advance the offset in the archive.
static InstallStatus CheckStandardImport(FileUtil::IOFileBase& file,
                                         const FileSys::CIAContainer& cia) {
    const auto& tmd = cia.GetTitleMetadata();
    if (tmd.HasEncryptedContent(cia.GetHeader())) {
        return InstallStatus::ErrorEncrypted;
    }
    u64 offset = cia.GetContentOffset();
    const auto total = file.GetSize();
    for (std::size_t i = 0; i < tmd.GetContentCount(); ++i) {
        const auto size = cia.GetContentSize(i);
        if (!size) continue;
        NCCH_Header header{};
        if (size < sizeof(header) || offset > total || size > total - offset ||
            file.ReadAtBytes(&header, sizeof(header), offset) != sizeof(header) ||
            header.magic != FileUtil::MakeMagic('N', 'C', 'C', 'H')) {
            return InstallStatus::ErrorInvalid;
        }
        if (!header.no_crypto) {
            return InstallStatus::ErrorEncrypted;
        }
        offset += size;
    }
    return InstallStatus::Success;
}

InstallStatus InstallCIA(const std::string& path,
                         std::function<ProgressCallback>&& update_callback,
                         const InstallControl* control) {
    LOG_INFO(Service_AM, "Installing {}...", path);

    // A staged import may carry a live Android descriptor, which has no filesystem path.
    if (!control && !FileUtil::Exists(path)) {
        LOG_ERROR(Service_AM, "File {} does not exist!", path);
        return InstallStatus::ErrorFileNotFound;
    }

    auto install_single_cia = [&update_callback, control](std::unique_ptr<FileUtil::IOFileBase> in_file,
                                                 const std::string& path) {
        bool is_compressed =
            FileUtil::Z3DSReadIOFile::GetUnderlyingFileMagic(in_file.get()) != std::nullopt;
        if (is_compressed) {
            if (control && !ValidCompressedInput(*in_file)) {
                return InstallStatus::ErrorInvalid;
            }
            in_file = std::make_unique<FileUtil::Z3DSReadIOFile>(std::move(in_file));
        }

        FileSys::CIAContainer container;
        bool recovered_length = false;
        if (control ? ReadInstallInfo(in_file.get(), container, is_compressed, recovered_length)
                    : container.Load(in_file.get()) == Loader::ResultStatus::Success) {
            if (control && control->expected != DescribeInstall(container, in_file->GetSize())) {
                control->error("changed");
                return InstallStatus::ErrorInvalid;
            }
            if (!in_file->Seek(0, SEEK_SET)) {
                return InstallStatus::ErrorInvalid;
            }
            const auto title_id = container.GetTitleMetadata().GetTitleID();
            const bool local_game = control && IsLocalGameImport(title_id);
            bool encrypted = container.GetTitleMetadata().HasEncryptedContent(container.GetHeader());
            if (!control) {
                const auto status = CheckStandardImport(*in_file, container);
                if (status != InstallStatus::Success) return status;
            } else if (local_game) {
                if (!control->progress(0, in_file->GetSize())) return InstallStatus::ErrorAborted;
                const auto status = CheckLocalEncryption(*in_file, container, *control, encrypted);
                if (status != InstallStatus::Success) return status;
            } else if (!encrypted) {
                // Preserve the existing non-local import and signature policy.
                NCCH_Header header{};
                encrypted = in_file->ReadAtBytes(&header, sizeof(header), container.GetContentOffset()) ==
                                sizeof(header) &&
                            header.magic == FileUtil::MakeMagic('N', 'C', 'C', 'H') && !header.no_crypto;
            }
            if (!in_file->Seek(0, SEEK_SET)) {
                if (control) control->error("source_read");
                return InstallStatus::ErrorAborted;
            }
            bool replacing = false;
            InstallTransaction batch;
            Service::AM::CIAFile installFile(
                Core::System::GetInstance(),
                Service::AM::GetTitleMediaType(container.GetTitleMetadata().GetTitleID()));

            if (control) {
                if (!PlanInstall(container, batch)) {
                    control->error(batch.Conflict() ? "conflict" : "invalid");
                    return InstallStatus::ErrorInvalid;
                }
                replacing = batch.ReplacesFiles();
                if (!batch.Begin(control->journal, control->token, local_game && replacing)) {
                    control->error("journal");
                    return InstallStatus::ErrorAborted;
                }
                installFile.StageInstall(batch, local_game, replacing, recovered_length, control->compress);
                if (recovered_length) {
                    LOG_INFO(Service_AM, "Verifying rebuilt CIA with stale content length");
                }
                LOG_INFO(Service_AM, "[Installer2.2] title={:016X} plus={} replacing={} compress={}",
                         title_id, local_game, replacing, control->compress);
            }
            if (encrypted) {
                if (!local_game) EnsureDefaultCertificates();
                installFile.PreparePlusImport(HW::UniqueData::IsFullConsoleLinked());
            }
            // A bounded burst keeps reads and writes on the same SD card sequential.
            // Preserve 1 MiB AM writes, including crypto boundaries and stop polling.
            constexpr std::size_t block_size = 1024 * 1024;
            const auto file_size = in_file->GetSize();
            if (!file_size) {
                if (control) control->error("source_read");
                return InstallStatus::ErrorAborted;
            }
            if (control && !control->progress(0, file_size)) return InstallStatus::ErrorAborted;
            const bool group_io = local_game && !is_compressed && file_size >= 2 * block_size;
            std::size_t capacity = group_io ? std::min<u64>(8, file_size / block_size) * block_size
                                            : std::min<u64>(file_size, block_size);
            std::unique_ptr<u8[]> buffer;
            for (;;) {
                buffer.reset(new (std::nothrow) u8[capacity]);
                if (buffer) break;
                if (capacity <= block_size) {
                    if (control) control->error("memory");
                    return InstallStatus::ErrorAborted;
                }
                capacity = std::max(block_size, capacity / 2 / block_size * block_size);
            }
            using Clock = std::chrono::steady_clock;
            const auto transfer_start = Clock::now();
            auto last = transfer_start;
            Clock::duration reading{}, writing{};
            u64 transferred = 0;
            std::size_t groups = 0;
            auto burst = std::min(capacity, 4 * block_size);
            const auto poll = [&](bool force = false) {
                if (!control) return true;
                const auto now = Clock::now();
                if (!force && now - last < std::chrono::milliseconds{150}) return true;
                last = now;
                return control->progress(transferred, file_size);
            };
            while (transferred < file_size) {
                const auto target = std::min<u64>(burst, file_size - transferred);
                const auto start = Clock::now();
                std::size_t filled = 0;
                while (filled < target) {
                    const auto request = std::min<u64>(block_size, target - filled);
                    const auto count = in_file->ReadBytes(buffer.get() + filled, request);
                    if (!count || count > request) {
                        if (control) control->error("source_read");
                        return InstallStatus::ErrorAborted;
                    }
                    filled += count;
                    if (!group_io) break;
                    if (!poll()) return InstallStatus::ErrorAborted;
                }
                const auto ready = Clock::now();
                reading += ready - start;
                ++groups;
                for (std::size_t pos = 0; pos < filled;) {
                    const auto count = std::min(block_size, filled - pos);
                    const auto result = installFile.Write(transferred, count, true, false,
                                                          buffer.get() + pos);
                    if (result.Failed() || *result != count) {
                        if (control) {
                            control->error(result.Failed() && result.Code() == ResultVerificationFailed
                                               ? installFile.VerificationFailure()
                                               : "stage_write");
                        }
                        return InstallStatus::ErrorAborted;
                    }
                    pos += count;
                    transferred += count;
                    if (update_callback) update_callback(transferred, file_size);
                    if (!poll(transferred == file_size)) return InstallStatus::ErrorAborted;
                }
                writing += Clock::now() - ready;
                if (group_io && filled == burst) {
                    if (ready - start < std::chrono::milliseconds{250}) {
                        burst = std::min(capacity, burst * 2);
                    } else if (ready - start > std::chrono::milliseconds{500}) {
                        burst = std::min(capacity, std::max(2 * block_size, burst / 2));
                    }
                }
            }
            buffer.reset();
            if (!installFile.Close()) {
                if (control) control->error("stage_finish");
                return InstallStatus::ErrorAborted;
            }

            const auto copied = Clock::now();
            InstallStatus install_res = InstallStatus::Success;
            if (local_game && (replacing || recovered_length)) {
                bool stopped = false;
                if (!installFile.CheckStagedFiles(container, [&] {
                        stopped = !poll();
                        return !stopped;
                    })) {
                    if (!stopped) {
                        LOG_ERROR(Service_AM, "[Installer2.2] Staged file check failed for {:016X}", title_id);
                        control->error("write_check");
                    }
                    return InstallStatus::ErrorAborted;
                }
            }
            const auto checked = Clock::now();
            // A recovered length requires a usable main program even on first install.
            bool require_game = (replacing || recovered_length) && (title_id >> 32) == 0x00040000;
            for (auto result : installFile.GetInstallResults()) {
                if (result.type != CIAFile::InstallResult::Type::APP || result.result.IsError()) {
                    continue;
                }

                std::unique_ptr<Loader::AppLoader> loader =
                    Loader::GetLoader(result.install_full_path);
                if (!loader) {
                    if (require_game) return InstallStatus::ErrorInvalid;
                    continue;
                }

                bool executable = false;
                const auto res = loader->IsExecutable(executable);
                if (require_game && res != Loader::ResultStatus::ErrorEncrypted) {
                    if (res != Loader::ResultStatus::Success || !executable)
                        return InstallStatus::ErrorInvalid;
                    require_game = false;
                }
                if (res == Loader::ResultStatus::ErrorEncrypted) {
                    LOG_ERROR(Service_AM, "CIA contains encrypted content: {}", path,
                              result.install_full_path);
                    install_res = InstallStatus::ErrorEncrypted;
                }
            }
            if (require_game && install_res == InstallStatus::Success)
                return InstallStatus::ErrorInvalid;
            if (install_res == InstallStatus::Success && control) {
                if (!poll(true)) return InstallStatus::ErrorAborted;
                const auto syncing = Clock::now();
                auto publishing = syncing;
                if (!batch.Commit([&] {
                        publishing = Clock::now();
                        return control->enter_commit();
                    }, [&] { return poll(); })) {
                    if (const auto* reason = batch.CommitError()) {
                        LOG_ERROR(Service_AM, "[Installer2.2.1] Commit failed title={:016X} step={}",
                                  title_id, reason);
                        control->error(reason);
                    }
                    return InstallStatus::ErrorAborted;
                }
                const auto end = Clock::now();
                const auto ms = [](Clock::duration d) {
                    return std::chrono::duration_cast<std::chrono::milliseconds>(d).count();
                };
                LOG_INFO(Service_AM,
                         "[Installer2.3] title={:016X} replacing={} bytes={} buffer_KiB={} groups={} "
                         "read_ms={} write_ms={} copy_ms={} readback_ms={} inspect_ms={} "
                         "sync_ms={} publish_ms={} transfer_to_commit_ms={}",
                         title_id, replacing, file_size, capacity / 1024, groups, ms(reading),
                         ms(writing), ms(copied - transfer_start), ms(checked - copied),
                         ms(syncing - checked), ms(publishing - syncing), ms(end - publishing),
                         ms(end - transfer_start));
            }
            if (install_res == InstallStatus::Success) {
                LOG_INFO(Service_AM, "Installed {} successfully.", path);
            }
            return install_res;
        }

        LOG_ERROR(Service_AM, "CIA file {} is invalid!", path);
        return InstallStatus::ErrorInvalid;
    };

    if (control) {
        auto source = std::make_unique<FileUtil::IOFile>(path, "rb");
        if (!source->IsOpen()) {
            return InstallStatus::ErrorFailedToOpenFile;
        }
        return install_single_cia(std::move(source), path);
    }
    // Check bcia first
    if (auto tar = FileUtil::TarArchive::OpenTarArchive(path)) {
        auto files = tar->GetFileList();
        if (files.empty()) {
            LOG_ERROR(Service_AM, "Failed to parse BCIA file");
            return InstallStatus::ErrorInvalid;
        }
        for (auto f : files) {
            if (f.name.ends_with(".cia") || f.name.ends_with(".zcia")) {
                auto sub_file = tar->OpenSubFile(f.name);
                if (!sub_file->IsGood()) {
                    LOG_ERROR(Service_AM, "Failed to open sub file {}", f.name);
                    return InstallStatus::ErrorInvalid;
                }
                auto res = install_single_cia(std::move(sub_file), path + ":" + f.name);
                if (res != InstallStatus::Success) {
                    LOG_ERROR(Service_AM, "Aborting BCIA install");
                    return res;
                }
            } else {
                LOG_WARNING(Service_AM, "Skipping unknown file {}", f.name);
            }
        }
        return InstallStatus::Success;
    } else {
        return install_single_cia(std::make_unique<FileUtil::IOFile>(path, "rb"), path);
    }
}

InstallStatus CheckCIAToInstall(const std::string& path, bool& is_compressed, bool& is_bundle) {
    if (!FileUtil::Exists(path)) {
        LOG_ERROR(Service_AM, "File {} does not exist!", path);
        return InstallStatus::ErrorFileNotFound;
    }

    std::unique_ptr<FileUtil::IOFileBase> in_file = std::make_unique<FileUtil::IOFile>(path, "rb");

    if (auto tar = FileUtil::TarArchive::OpenTarArchive(in_file->OpenCopy())) {
        auto files = tar->GetFileList();
        bool has_cia = false;
        for (const auto& f : files) {
            if (f.name.ends_with(".cia") || f.name.ends_with(".zcia")) {
                has_cia = true;
            } else if (f.name != "metadata") {
                // Bundles only contain CIA files, besides the metadata written by the bundler.
                return InstallStatus::ErrorInvalid;
            }
        }
        if (!has_cia) {
            return InstallStatus::ErrorInvalid;
        }
        is_bundle = true;
        is_compressed = false;
        return InstallStatus::ErrorCannotCheckBundle;
    }

    is_compressed = FileUtil::Z3DSReadIOFile::GetUnderlyingFileMagic(in_file.get()) != std::nullopt;
    if (is_compressed) {
        in_file = std::make_unique<FileUtil::Z3DSReadIOFile>(std::move(in_file));
    }

    FileSys::CIAContainer container;
    if (container.Load(in_file.get()) == Loader::ResultStatus::Success) {
        return CheckStandardImport(*in_file, container);
    }

    return InstallStatus::ErrorInvalid;
}

ResultVal<std::pair<TitleInfo, std::unique_ptr<Loader::SMDH>>> GetCIAInfos(
    const std::string& path) {
    if (!FileUtil::Exists(path)) {
        LOG_ERROR(Service_AM, "File {} does not exist!", path);
        return ResultUnknown;
    }

    std::unique_ptr<FileUtil::IOFile> in_file = std::make_unique<FileUtil::IOFile>(path, "rb");
    FileSys::CIAContainer container;
    if (container.Load(in_file.get()) == Loader::ResultStatus::Success) {
        in_file->Seek(0, SEEK_SET);
        const FileSys::TitleMetadata& tmd = container.GetTitleMetadata();

        TitleInfo info{};
        info.tid = tmd.GetTitleID();
        info.version = tmd.GetTitleVersion();
        info.size = tmd.GetCombinedContentSize(container.GetHeader());
        info.type = tmd.GetTitleType();

        const auto& cia_smdh = container.GetSMDH();
        std::unique_ptr<Loader::SMDH> smdh{};
        if (cia_smdh) {
            smdh = std::make_unique<Loader::SMDH>(*cia_smdh);
        }

        return std::pair<TitleInfo, std::unique_ptr<Loader::SMDH>>(info, std::move(smdh));
    }

    return ResultUnknown;
}

u64 GetTitleUpdateId(u64 title_id) {
    // Real services seem to just discard and replace the whole high word.
    return (title_id & 0xFFFFFFFF) | (static_cast<u64>(TID_HIGH_UPDATE) << 32);
}

Service::FS::MediaType GetTitleMediaType(u64 titleId) {
    u16 platform = static_cast<u16>(titleId >> 48);
    u16 category = static_cast<u16>((titleId >> 32) & 0xFFFF);
    u8 variation = static_cast<u8>(titleId & 0xFF);

    if (platform != PLATFORM_CTR)
        return Service::FS::MediaType::NAND;

    if (category & CATEGORY_SYSTEM || category & CATEGORY_DLP || variation & VARIATION_SYSTEM)
        return Service::FS::MediaType::NAND;

    return Service::FS::MediaType::SDMC;
}

std::string GetTicketDirectory() {
    return fmt::format("{}/dbs/ticket.db/", FileUtil::GetUserPath(FileUtil::UserPath::NANDDir));
}

FileSys::Ticket GetTicket(u64 title_id, u64 ticket_id) {
    FileSys::Ticket ticket;
    ticket.Load(title_id, ticket_id);
    if (ticket.LoadResult() == Loader::ResultStatus::Success) {
        return ticket;
    }

    auto am = GetModule(Core::Global<Core::System>());
    if (am) {
        auto& bundle_handler = am->GetBundleCIAHandler();
        auto* bundle_ticket = bundle_handler->GetTicket(title_id);
        if (bundle_ticket) {
            return *bundle_ticket;
        }
    }

    return ticket;
}

std::string GetTicketPath(u64 title_id, u64 ticket_id) {
    return GetTicketDirectory() + fmt::format("{:016X}.{:016X}.tik", title_id, ticket_id);
}

FileSys::TitleMetadata GetTitleMetadata(Service::FS::MediaType media_type, u64 tid, bool update) {
    auto path = GetTitleMetadataPath(media_type, tid, update);
    FileSys::TitleMetadata tmd;
    tmd.Load(path);
    if (tmd.LoadResult() == Loader::ResultStatus::Success) {
        return tmd;
    }

    auto am = GetModule(Core::Global<Core::System>());
    if (am && !update) {
        auto& bundle_handler = am->GetBundleCIAHandler();
        if (bundle_handler->HasTitle(tid, media_type)) {
            return *bundle_handler->GetTitleMetadata(tid, media_type);
        }
    }

    return tmd;
}

std::string GetTitleMetadataPath(Service::FS::MediaType media_type, u64 tid, bool update) {
    if (media_type == Service::FS::MediaType::GameCard) {
        LOG_ERROR(Service_AM, "Invalid request for nonexistent gamecard title metadata!");
        return "";
    }

    if (!IsInstallableMediaType(media_type)) {
        LOG_ERROR(Service_AM, "Invalid media type {}", media_type);
        return "";
    }

    std::string content_path = GetTitlePath(media_type, tid) + "content/";

    // The TMD ID is usually held in the title databases, which we don't implement.
    // For now, just scan for any .tmd files which exist, the smallest will be the
    // base ID and the largest will be the (currently installing) update ID.
    constexpr u32 MAX_TMD_ID = 0xFFFFFFFF;
    u32 base_id = MAX_TMD_ID;
    u32 update_id = 0;
    FileUtil::FSTEntry entries;
    FileUtil::ScanDirectoryTree(content_path, entries);
    for (const FileUtil::FSTEntry& entry : entries.children) {
        std::string filename_filename, filename_extension;
        Common::SplitPath(entry.virtualName, nullptr, &filename_filename, &filename_extension);

        if (filename_extension == ".tmd") {
            const u32 id = static_cast<u32>(std::stoul(filename_filename, nullptr, 16));
            base_id = std::min(base_id, id);
            update_id = std::max(update_id, id);
        }
    }

    // If we didn't find anything, default to 00000000.tmd for it to be created.
    if (base_id == MAX_TMD_ID)
        base_id = 0;

    // Update ID should be one more than the last, if it hasn't been created yet.
    if (base_id == update_id)
        update_id++;

    return content_path + fmt::format("{:08x}.tmd", (update ? update_id : base_id));
}

// Installation walks the packed TMD table. Guest FS and AM requests carry
// logical content indices, which may have gaps in installed DLC.
enum class ContentReference { Position, Index };

static std::string ResolveContentPath(FS::MediaType media_type, u64 tid, std::size_t index,
                                      bool update, ContentReference reference);

bool TitleContentExists(Service::FS::MediaType media_type, u64 tid, std::size_t index,
                        bool update) {
    // External titles have already been checked against installed titles at boot.
    // Avoid rescanning the SDMC directory for every item in a DLC list.
    auto am = GetModule(Core::Global<Core::System>());
    if (am && !update && am->GetBundleCIAHandler()->IsExternal(tid, media_type)) {
        return am->GetBundleCIAHandler()->HasContent(tid, media_type, index);
    }
    if (FileUtil::Exists(ResolveContentPath(media_type, tid, index, update, ContentReference::Index))) {
        return true;
    }

    return am && !update && am->GetBundleCIAHandler()->HasContent(tid, media_type, index);
}

std::unique_ptr<FileUtil::IOFileBase> GetTitleContent(Service::FS::MediaType media_type, u64 tid,
                                                      std::size_t index, bool update) {
    auto am = GetModule(Core::Global<Core::System>());
    if (am && !update && am->GetBundleCIAHandler()->IsExternal(tid, media_type)) {
        return am->GetBundleCIAHandler()->OpenContentFile(tid, media_type, index);
    }
    const auto path = ResolveContentPath(media_type, tid, index, update, ContentReference::Index);
    if (FileUtil::Exists(path)) {
        return std::make_unique<FileUtil::IOFile>(path, "rb");
    }

    if (am && !update) {
        return am->GetBundleCIAHandler()->OpenContentFile(tid, media_type, index);
    }

    return std::make_unique<FileUtil::NullIOFile>();
}

std::string GetTitleContentPath(Service::FS::MediaType media_type, u64 tid, std::size_t index,
                                bool update) {
    return ResolveContentPath(media_type, tid, index, update, ContentReference::Position);
}

static std::string ResolveContentPath(FS::MediaType media_type, u64 tid, std::size_t index,
                                      bool update, ContentReference reference) {
    if (media_type == Service::FS::MediaType::GameCard) {
        // TODO(B3N30): check if TID matches
        auto fs_user =
            Core::System::GetInstance().ServiceManager().GetService<Service::FS::FS_USER>(
                "fs:USER");
        return fs_user->GetRegisteredGamecardPath();
    }

    if (!IsInstallableMediaType(media_type)) {
        LOG_ERROR(Service_AM, "Invalid media type {}", media_type);
        return "";
    }

    std::string content_path = GetTitlePath(media_type, tid) + "content/";

    std::string tmd_path = GetTitleMetadataPath(media_type, tid, update);

    u32 content_id = 0;
    FileSys::TitleMetadata tmd;
    if (tmd.Load(tmd_path) == Loader::ResultStatus::Success) {
        if (reference == ContentReference::Index) {
            const auto pos = ContentPosition(tmd, index);
            if (!pos) {
                return {};
            }
            index = *pos;
        } else if (index >= tmd.GetContentCount()) {
            LOG_ERROR(Service_AM, "Attempted to get path for non-existent content index {:04x}.",
                      index);
            return "";
        }
        content_id = tmd.GetContentIDByIndex(index);

        // TODO(shinyquagsire23): how does DLC actually get this folder on hardware?
        // For now, check if the second (index 1) content has the optional flag set, for most
        // apps this is usually the manual and not set optional, DLC has it set optional.
        // All .apps (including index 0) will be in the 00000000/ folder for DLC.
        if (tmd.GetContentCount() > 1 &&
            tmd.GetContentTypeByIndex(1) & FileSys::TMDContentTypeFlag::Optional) {
            content_path += "00000000/";
        }
    }

    return fmt::format("{}{:08x}.app", content_path, content_id);
}

std::string GetTitlePath(Service::FS::MediaType media_type, u64 tid) {
    // TODO(PabloMK7) TWL titles should be in TWL Nand. Assuming CTR Nand for now.

    u32 high = static_cast<u32>(tid >> 32);
    u32 low = static_cast<u32>(tid & 0xFFFFFFFF);

    if (media_type == Service::FS::MediaType::NAND || media_type == Service::FS::MediaType::SDMC)
        return fmt::format("{}{:08x}/{:08x}/", GetMediaTitlePath(media_type), high, low);

    if (media_type == Service::FS::MediaType::GameCard) {
        // TODO(B3N30): check if TID matches
        auto fs_user =
            Core::System::GetInstance().ServiceManager().GetService<Service::FS::FS_USER>(
                "fs:USER");
        return fs_user->GetRegisteredGamecardPath();
    }

    return "";
}

std::string GetMediaTitlePath(Service::FS::MediaType media_type) {
    if (media_type == Service::FS::MediaType::NAND)
        return fmt::format("{}{}/title/", FileUtil::GetUserPath(FileUtil::UserPath::NANDDir),
                           SYSTEM_ID);

    if (media_type == Service::FS::MediaType::SDMC)
        return fmt::format("{}Nintendo 3DS/{}/{}/title/",
                           FileUtil::GetUserPath(FileUtil::UserPath::SDMCDir), SYSTEM_ID,
                           SDCARD_ID);

    if (media_type == Service::FS::MediaType::GameCard) {
        // TODO(B3N30): check if TID matchess
        auto fs_user =
            Core::System::GetInstance().ServiceManager().GetService<Service::FS::FS_USER>(
                "fs:USER");
        return fs_user->GetRegisteredGamecardPath();
    }

    ASSERT_MSG(false, "Invalid media type {} passed to GetMediaTitlePath", media_type);
    return "";
}

void Module::ScanForTickets() {
    if (Settings::values.deterministic_async_operations) {
        ScanForTicketsImpl();
    } else {
        scan_tickets_future = std::async([this]() {
            std::scoped_lock lock(am_lists_mutex);
            ScanForTicketsImpl();
        });
    }
}

void Module::ScanForTicketsImpl() {
    am_ticket_list.clear();

    LOG_DEBUG(Service_AM, "Starting ticket scan");

    std::string ticket_path = GetTicketDirectory();

    FileUtil::FSTEntry entries;
    FileUtil::ScanDirectoryTree(ticket_path, entries, 0, &stop_scan_flag);
    for (const FileUtil::FSTEntry& ticket : entries.children) {
        if (stop_scan_flag)
            break;
        if (ticket.virtualName.ends_with(".tik")) {
            std::string file_name = ticket.virtualName.substr(0, ticket.virtualName.size() - 4);
            auto pos = file_name.find('.');
            if (pos != file_name.npos) {
                std::string title_id_str = file_name.substr(0, pos);
                std::string ticket_id_str = file_name.substr(pos + 1);
                try {
                    u64 title_id = std::stoull(title_id_str, nullptr, 16);
                    u64 ticket_id = std::stoull(ticket_id_str, nullptr, 16);
                    am_ticket_list.insert(std::make_pair(title_id, ticket_id));
                } catch (...) {
                }
            }
        }
    }

    // A scan must not acquire the last reference to its own module.
    if (bundle_cia_handler && !stop_scan_flag) {
        auto list = bundle_cia_handler->List();
        for (auto& e : list) {
            if (am_ticket_list.find(e.first) == am_ticket_list.end()) {
                auto ticket = bundle_cia_handler->GetTicket(e.first);
                am_ticket_list.insert(std::make_pair(e.first, ticket->GetTicketID()));
            }
        }
    }
    LOG_DEBUG(Service_AM, "Finished ticket scan");
}

void Module::ScanForTitles(Service::FS::MediaType media_type) {
    if (Settings::values.deterministic_async_operations) {
        ScanForTitlesImpl(media_type);
    } else {
        scan_titles_future = std::async([this, media_type]() {
            std::scoped_lock lock(am_lists_mutex);
            ScanForTitlesImpl(media_type);
        });
    }
}

void Module::ScanForTitlesImpl(Service::FS::MediaType media_type) {
    if (static_cast<u32>(media_type) >= am_title_list.size()) {
        LOG_ERROR(Service_AM, "Invalid media type {}", media_type);
        return;
    }

    am_title_list[static_cast<u32>(media_type)].clear();

    LOG_DEBUG(Service_AM, "Starting title scan for media_type={}", static_cast<int>(media_type));

    if (media_type == FS::MediaType::GameCard) {
        const auto& cartridge = system.GetCartridge();
        if (!cartridge.empty()) {
            u64 program_id = 0;
            FileSys::NCCHContainer cartridge_ncch(cartridge);
            Loader::ResultStatus res = cartridge_ncch.ReadProgramId(program_id);
            if (res == Loader::ResultStatus::Success) {
                am_title_list[static_cast<u32>(media_type)].push_back(program_id);
            }
        }
    } else {
        std::string title_path = GetMediaTitlePath(media_type);

        FileUtil::FSTEntry entries;
        FileUtil::ScanDirectoryTree(title_path, entries, 1, &stop_scan_flag);
        for (const FileUtil::FSTEntry& tid_high : entries.children) {
            if (stop_scan_flag) {
                break;
            }
            for (const FileUtil::FSTEntry& tid_low : tid_high.children) {
                if (stop_scan_flag) {
                    break;
                }
                std::string tid_string = tid_high.virtualName + tid_low.virtualName;

                if (tid_string.length() == TITLE_ID_VALID_LENGTH) {
                    const u64 tid = std::stoull(tid_string, nullptr, 16);

                    if (tid & TWL_TITLE_ID_FLAG) {
                        // TODO(PabloMK7) Move to TWL Nand, for now only check that
                        // the contents exists in CTR Nand as this is a SRL file
                        // instead of NCCH.
                        if (FileUtil::Exists(GetTitleContentPath(media_type, tid))) {
                            am_title_list[static_cast<u32>(media_type)].push_back(tid);
                        }
                    } else {
                        FileSys::NCCHContainer container(GetTitleContentPath(media_type, tid));
                        if (container.Load() == Loader::ResultStatus::Success) {
                            am_title_list[static_cast<u32>(media_type)].push_back(tid);
                        }
                    }
                }
            }
        }

        // Stay with the module that started this scan. A global lookup could
        // acquire a different session or drop the last module ref on this worker.
        if (bundle_cia_handler && !stop_scan_flag) {
            auto list = bundle_cia_handler->List();
            for (auto& e : list) {
                if (e.second == media_type &&
                    std::find(am_title_list[static_cast<u32>(media_type)].begin(),
                              am_title_list[static_cast<u32>(media_type)].end(),
                              e.first) == am_title_list[static_cast<u32>(media_type)].end()) {
                    am_title_list[static_cast<u32>(media_type)].push_back(e.first);
                }
            }
        }
    }

    LOG_DEBUG(Service_AM, "Finished title scan for media_type={}", static_cast<int>(media_type));
}

void Module::ScanForAllTitles() {
    if (Settings::values.deterministic_async_operations) {
        ScanForTicketsImpl();
        ScanForTitlesImpl(Service::FS::MediaType::NAND);
        ScanForTitlesImpl(Service::FS::MediaType::SDMC);
        ScanForTitlesImpl(Service::FS::MediaType::GameCard);
    } else {
        scan_all_future = std::async([this]() {
            std::scoped_lock lock(am_lists_mutex);
            ScanForTicketsImpl();
            if (!stop_scan_flag) {
                ScanForTitlesImpl(Service::FS::MediaType::NAND);
            }
            if (!stop_scan_flag) {
                ScanForTitlesImpl(Service::FS::MediaType::SDMC);
            }
            if (!stop_scan_flag) {
                ScanForTitlesImpl(Service::FS::MediaType::GameCard);
            }
        });
    }
}

Module::Interface::Interface(std::shared_ptr<Module> am, const char* name, u32 max_session)
    : ServiceFramework(name, max_session), am(std::move(am)) {}

Module::Interface::~Interface() = default;

void Module::Interface::GetNumPrograms(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    u8 media_type = rp.Pop<u8>();

    LOG_DEBUG(Service_AM, "media_type={}", media_type);

    if (artic_client.get()) {
        struct AsyncData {
            u8 media_type;

            ResultVal<s32> res;
        };
        auto async_data = std::make_shared<AsyncData>();
        async_data->media_type = media_type;

        ctx.RunAsync(
            [this, async_data](Kernel::HLERequestContext& ctx) {
                auto req = artic_client->NewRequest("AM_GetTitleCount");

                req.AddParameterU8(async_data->media_type);

                auto resp = artic_client->Send(req);

                if (!resp.has_value() || !resp->Succeeded()) {
                    async_data->res = Result(-1);
                    return 0;
                }

                auto res = Result(static_cast<u32>(resp->GetMethodResult()));
                if (res.IsError()) {
                    async_data->res = res;
                    return 0;
                }

                auto count = resp->GetResponseS32(0);
                if (!count.has_value()) {
                    async_data->res = Result(-1);
                    return 0;
                }

                async_data->res = *count;
                return 0;
            },
            [async_data](Kernel::HLERequestContext& ctx) {
                IPC::RequestBuilder rb(ctx, 2, 0);

                rb.Push(async_data->res.Code());
                rb.Push<u32>(
                    static_cast<u32>(async_data->res.Succeeded() ? async_data->res.Unwrap() : 0));
            },
            true);
    } else {
        if (media_type >= static_cast<u8>(FS::MediaType::Count)) {
            IPC::RequestBuilder rb = rp.MakeBuilder(2, 0);
            // TODO: Find the right error code
            rb.Push<Result>(ResultInvalidMediaType);
            rb.Push<u32>(0);
            return;
        }

        std::scoped_lock lock(am->am_lists_mutex);
        IPC::RequestBuilder rb = rp.MakeBuilder(2, 0);
        rb.Push(ResultSuccess);
        rb.Push<u32>(static_cast<u32>(am->am_title_list[media_type].size()));
    }
}

void Module::Interface::FindDLCContentInfos(Kernel::HLERequestContext& ctx) {

    IPC::RequestParser rp(ctx);
    auto media_type = static_cast<Service::FS::MediaType>(rp.Pop<u8>());
    u64 title_id = rp.Pop<u64>();
    u32 content_count = rp.Pop<u32>();
    auto& content_requested_in = rp.PopMappedBuffer();

    LOG_DEBUG(Service_AM, "title_id={:016X}", title_id);

    if (artic_client.get()) {
        struct AsyncData {
            u8 media_type;
            u64 title_id;
            std::vector<u16> content_requested;

            Result res{0};
            std::vector<u8> out;
            Kernel::MappedBuffer* content_info_out;
        };
        auto async_data = std::make_shared<AsyncData>();
        async_data->media_type = static_cast<u8>(media_type);
        async_data->title_id = title_id;
        async_data->content_requested.resize(content_count);
        content_requested_in.Read(async_data->content_requested.data(), 0,
                                  content_count * sizeof(u16));
        async_data->content_info_out = &rp.PopMappedBuffer();

        ctx.RunAsync(
            [this, async_data](Kernel::HLERequestContext& ctx) {
                auto req = artic_client->NewRequest("AMAPP_FindDLCContentInfos");

                req.AddParameterU8(async_data->media_type);
                req.AddParameterU64(async_data->title_id);
                req.AddParameterBuffer(async_data->content_requested.data(),
                                       async_data->content_requested.size() * sizeof(u16));

                auto resp = artic_client->Send(req);

                if (!resp.has_value() || !resp->Succeeded()) {
                    async_data->res = Result(-1);
                    return 0;
                }

                auto res = Result(static_cast<u32>(resp->GetMethodResult()));
                if (res.IsError()) {
                    async_data->res = res;
                    return 0;
                }

                auto content_info = resp->GetResponseBuffer(0);
                if (!content_info.has_value()) {
                    async_data->res = Result(-1);
                    return 0;
                }

                async_data->out.resize(content_info->second);
                memcpy(async_data->out.data(), content_info->first, content_info->second);
                return 0;
            },
            [async_data](Kernel::HLERequestContext& ctx) {
                if (async_data->res.IsSuccess()) {
                    async_data->content_info_out->Write(async_data->out.data(), 0,
                                                        async_data->out.size());
                }
                IPC::RequestBuilder rb(ctx, 1, 0);
                rb.Push(async_data->res);
            },
            true);
    } else {

        struct AsyncData {
            Service::FS::MediaType media_type;
            u64 title_id;
            std::set<u16> pending_indices;
            std::vector<u16> content_requested;

            Result res{0};
            std::vector<ContentInfo> out_vec;
            Kernel::MappedBuffer* content_info_out;
        };
        auto async_data = std::make_shared<AsyncData>();
        async_data->media_type = media_type;
        async_data->title_id = title_id;
        async_data->content_requested.resize(content_count);
        content_requested_in.Read(async_data->content_requested.data(), 0,
                                  content_count * sizeof(u16));
        async_data->content_info_out = &rp.PopMappedBuffer();
        async_data->pending_indices = am->GetPendingImportContentIndices(title_id);

        ctx.RunAsync(
            [this, async_data](Kernel::HLERequestContext& ctx) {
                // Validate that only DLC TIDs are passed in
                u32 tid_high = static_cast<u32>(async_data->title_id >> 32);
                if (tid_high != TID_HIGH_DLC) {
                    async_data->res = Result(ErrCodes::InvalidTIDInList, ErrorModule::AM,
                                             ErrorSummary::InvalidArgument, ErrorLevel::Usage);
                    return 0;
                }

                FileSys::TitleMetadata tmd =
                    GetTitleMetadata(async_data->media_type, async_data->title_id);

                // In normal circumstances, if there is no ticket we shouldn't be able to have
                // any contents either. However to keep compatibility with older emulator builds,
                // we give rights anyway if the ticket is not installed.
                bool has_ticket = false;
                FileSys::Ticket ticket;
                std::scoped_lock lock(am->am_lists_mutex);
                auto entries = am->am_ticket_list.find(async_data->title_id);
                if (entries != am->am_ticket_list.end()) {
                    ticket = GetTicket(async_data->title_id, (*entries).second);
                    if (ticket.LoadResult() == Loader::ResultStatus::Success) {
                        has_ticket = true;
                    }
                }

                if (tmd.LoadResult() == Loader::ResultStatus::Success) {
                    // Get info for each content index requested
                    for (std::size_t i = 0; i < async_data->content_requested.size(); i++) {
                        const u16 index = async_data->content_requested[i];
                        const auto pos = ContentPosition(tmd, index);
                        if (!pos) {
                            LOG_ERROR(
                                Service_AM,
                                "Attempted to get info for non-existent content index {:04x}.",
                                index);

                            async_data->res = Result(0xFFFFFFFF);
                            return 0;
                        }

                        ContentInfo content_info = {};
                        content_info.index = index;
                        content_info.type = tmd.GetContentTypeByIndex(*pos);
                        content_info.content_id = tmd.GetContentIDByIndex(*pos);
                        content_info.size = tmd.GetContentSizeByIndex(*pos);
                        content_info.ownership =
                            (!has_ticket || ticket.HasRights(index)) ? OWNERSHIP_OWNED : 0;

                        if (TitleContentExists(async_data->media_type, async_data->title_id,
                                               index)) {
                            const bool pending =
                                async_data->pending_indices.contains(static_cast<u16>(index));
                            if (!pending) {
                                content_info.ownership |= OWNERSHIP_DOWNLOADED;
                            }
                        }

                        async_data->out_vec.push_back(content_info);
                    }
                }

                return 0;
            },
            [async_data](Kernel::HLERequestContext& ctx) {
                IPC::RequestBuilder rb(ctx, 2, 0);
                rb.Push(async_data->res);
                if (async_data->res.IsSuccess()) {
                    async_data->content_info_out->Write(async_data->out_vec.data(), 0,
                                                        async_data->out_vec.size() *
                                                            sizeof(ContentInfo));
                }
            },
            true);
    }
}

void Module::Interface::ListDLCContentInfos(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);

    u32 content_count = rp.Pop<u32>();
    auto media_type = static_cast<Service::FS::MediaType>(rp.Pop<u8>());
    u64 title_id = rp.Pop<u64>();
    u32 start_index = rp.Pop<u32>();

    LOG_DEBUG(Service_AM, "title_id={:016X}", title_id);

    if (artic_client.get()) {
        struct AsyncData {
            u8 media_type;
            u64 title_id;
            u32 content_count;
            u32 start_index;

            Result res{0};
            std::vector<u8> out;
            Kernel::MappedBuffer* content_info_out;
        };
        auto async_data = std::make_shared<AsyncData>();
        async_data->media_type = static_cast<u8>(media_type);
        async_data->title_id = title_id;
        async_data->content_count = content_count;
        async_data->start_index = start_index;
        async_data->content_info_out = &rp.PopMappedBuffer();

        ctx.RunAsync(
            [this, async_data](Kernel::HLERequestContext& ctx) {
                auto req = artic_client->NewRequest("AMAPP_ListDLCContentInfos");

                req.AddParameterU32(async_data->content_count);
                req.AddParameterU8(async_data->media_type);
                req.AddParameterU64(async_data->title_id);
                req.AddParameterU32(async_data->start_index);

                auto resp = artic_client->Send(req);

                if (!resp.has_value() || !resp->Succeeded()) {
                    async_data->res = Result(-1);
                    return 0;
                }

                auto res = Result(static_cast<u32>(resp->GetMethodResult()));
                if (res.IsError()) {
                    async_data->res = res;
                    return 0;
                }

                auto content_info = resp->GetResponseBuffer(0);
                if (!content_info.has_value()) {
                    async_data->res = Result(-1);
                    return 0;
                }

                async_data->out.resize(content_info->second);
                memcpy(async_data->out.data(), content_info->first, content_info->second);
                return 0;
            },
            [async_data](Kernel::HLERequestContext& ctx) {
                if (async_data->res.IsSuccess()) {
                    async_data->content_info_out->Write(async_data->out.data(), 0,
                                                        async_data->out.size());
                }
                IPC::RequestBuilder rb(ctx, 2, 0);
                rb.Push(async_data->res);
                rb.Push<u32>(static_cast<u32>(async_data->out.size() / sizeof(ContentInfo)));
            },
            true);
    } else {

        struct AsyncData {
            Service::FS::MediaType media_type;
            u64 title_id;
            std::set<u16> pending_indices;
            u32 content_count;
            u32 start_index;

            Result res{0};
            std::vector<ContentInfo> out_vec;
            Kernel::MappedBuffer* content_info_out;
        };
        auto async_data = std::make_shared<AsyncData>();
        async_data->media_type = media_type;
        async_data->title_id = title_id;
        async_data->content_count = content_count;
        async_data->start_index = start_index;
        async_data->content_info_out = &rp.PopMappedBuffer();
        async_data->pending_indices = am->GetPendingImportContentIndices(title_id);

        ctx.RunAsync(
            [this, async_data](Kernel::HLERequestContext& ctx) {
                // Validate that only DLC TIDs are passed in
                u32 tid_high = static_cast<u32>(async_data->title_id >> 32);
                if (tid_high != TID_HIGH_DLC) {
                    async_data->res = Result(ErrCodes::InvalidTIDInList, ErrorModule::AM,
                                             ErrorSummary::InvalidArgument, ErrorLevel::Usage);
                    return 0;
                }

                FileSys::TitleMetadata tmd =
                    GetTitleMetadata(async_data->media_type, async_data->title_id);

                // In normal circumstances, if there is no ticket we shouldn't be able to have
                // any contents either. However to keep compatibility with older emulator builds,
                // we give rights anyway if the ticket is not installed.
                bool has_ticket = false;
                FileSys::Ticket ticket;
                std::scoped_lock lock(am->am_lists_mutex);
                auto entries = am->am_ticket_list.find(async_data->title_id);
                if (entries != am->am_ticket_list.end()) {
                    ticket = GetTicket(async_data->title_id, (*entries).second);
                    if (ticket.LoadResult() == Loader::ResultStatus::Success) {
                        has_ticket = true;
                    }
                }

                if (tmd.LoadResult() == Loader::ResultStatus::Success) {
                    u32 end_index = std::min(async_data->start_index + async_data->content_count,
                                             static_cast<u32>(tmd.GetContentCount()));
                    for (u32 i = async_data->start_index; i < end_index; i++) {
                        ContentInfo content_info = {};
                        const u16 index = tmd.GetContentIndex(i);
                        content_info.index = index;
                        content_info.type = tmd.GetContentTypeByIndex(i);
                        content_info.content_id = tmd.GetContentIDByIndex(i);
                        content_info.size = tmd.GetContentSizeByIndex(i);
                        content_info.ownership =
                            (!has_ticket || ticket.HasRights(index)) ? OWNERSHIP_OWNED : 0;

                        if (TitleContentExists(async_data->media_type, async_data->title_id, index)) {
                            const bool pending = async_data->pending_indices.contains(index);
                            if (!pending) {
                                content_info.ownership |= OWNERSHIP_DOWNLOADED;
                            }
                        }

                        async_data->out_vec.push_back(content_info);
                    }
                }
                return 0;
            },
            [async_data](Kernel::HLERequestContext& ctx) {
                IPC::RequestBuilder rb(ctx, 2, 0);
                rb.Push(async_data->res);
                rb.Push(static_cast<u32>(async_data->out_vec.size()));
                if (async_data->res.IsSuccess()) {
                    async_data->content_info_out->Write(async_data->out_vec.data(), 0,
                                                        async_data->out_vec.size() *
                                                            sizeof(ContentInfo));
                }
            },
            true);
    }
}

void Module::Interface::DeleteContents(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const auto media_type = static_cast<FS::MediaType>(rp.Pop<u8>());
    const u64 title_id = rp.Pop<u64>();
    const u32 content_count = rp.Pop<u32>();
    auto& content_indices_in = rp.PopMappedBuffer();

    LOG_INFO(Service_AM, "called, media_type={}, title_id=0x{:016x}, content_count={}", media_type,
             title_id, content_count);

    IPC::RequestBuilder rb = rp.MakeBuilder(1, 2);

    if (!IsInstallableMediaType(media_type)) {
        rb.Push(ResultInvalidMediaType);
        rb.PushMappedBuffer(content_indices_in);
        return;
    }

    const u32 tid_high = static_cast<u32>(title_id >> 32);
    if (tid_high != TID_HIGH_DLC) {
        rb.Push(Result(ErrCodes::InvalidTID, ErrorModule::AM, ErrorSummary::InvalidArgument,
                       ErrorLevel::Usage));
        rb.PushMappedBuffer(content_indices_in);
        return;
    }

    const std::size_t max_entries = content_indices_in.GetSize() / sizeof(u16_le);
    if (content_count > max_entries) {
        LOG_ERROR(Service_AM, "content_count={} exceeds buffer capacity={}", content_count,
                  max_entries);
        rb.Push(Result(ErrorDescription::InvalidSize, ErrorModule::AM,
                       ErrorSummary::InvalidArgument, ErrorLevel::Usage));
        rb.PushMappedBuffer(content_indices_in);
        return;
    }

    std::vector<u16_le> content_indices(content_count);
    if (content_count > 0) {
        content_indices_in.Read(content_indices.data(), 0, content_count * sizeof(u16_le));
    }

    FileSys::TitleMetadata tmd = GetTitleMetadata(media_type, title_id);
    if (tmd.LoadResult() != Loader::ResultStatus::Success) {
        LOG_WARNING(Service_AM, "Title metadata not found for media_type={}, title_id=0x{:016x}",
                    media_type, title_id);
        rb.Push(Result(ErrorDescription::NotFound, ErrorModule::AM, ErrorSummary::InvalidState,
                       ErrorLevel::Permanent));
        rb.PushMappedBuffer(content_indices_in);
        return;
    }

    std::string content_dir = GetTitlePath(media_type, title_id) + "content/";
    if (tmd.GetContentCount() > 1 &&
        (tmd.GetContentTypeByIndex(1) & FileSys::TMDContentTypeFlag::Optional)) {
        content_dir += "00000000/";
    }

    // Rollback cannot undo deleted files or the mounted bundle's deletion mask.
    if (content_count && DeferSystemSaveWrite(am->system)) {
        rb.Push(ResultSuccess);
        rb.PushMappedBuffer(content_indices_in);
        return;
    }
    std::scoped_lock lock(am->am_lists_mutex);
    auto& bundle_handler = am->GetBundleCIAHandler();
    const bool external = bundle_handler->IsExternal(title_id, media_type);
    const bool in_bundle = bundle_handler->HasTitle(title_id, media_type);
    const std::size_t tmd_content_count = tmd.GetContentCount();

    Result result = ResultSuccess;
    for (const u16_le raw_index : content_indices) {
        const u16 index = raw_index;
        const auto pos = ContentPosition(tmd, index);
        if (!pos) {
            LOG_WARNING(Service_AM,
                        "Requested deletion of out-of-range content index {:04x} for title "
                        "0x{:016x} (count={})",
                        index, title_id, tmd_content_count);
            continue;
        }

        const u32 content_id = tmd.GetContentIDByIndex(*pos);
        const std::string path = fmt::format("{}{:08x}.app", content_dir, content_id);
        if (!external && FileUtil::Exists(path)) {
            if (!FileUtil::Delete(path)) {
                LOG_ERROR(Service_AM, "Failed to delete DLC content file {}", path);
                result = Result(ErrorDescription::NotFound, ErrorModule::AM,
                                ErrorSummary::InvalidState, ErrorLevel::Permanent);
            } else {
                LOG_INFO(Service_AM, "Deleted DLC content index {:04x} ({})", index, path);
            }
        }

        if (in_bundle) {
            bundle_handler->DeleteContent(title_id, media_type, index);
        }

        auto range = am->import_content_contexts.equal_range(title_id);
        for (auto it = range.first; it != range.second;) {
            if (it->second.index == index) {
                it = am->import_content_contexts.erase(it);
            } else {
                ++it;
            }
        }
    }

    rb.Push(result);
    rb.PushMappedBuffer(content_indices_in);
}

void Module::Interface::IsDataTitleInUse(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const auto media_type = static_cast<FS::MediaType>(rp.Pop<u8>());
    const u64 title_id = rp.Pop<u64>();

    LOG_DEBUG(Service_AM, "media_type={}, title_id=0x{:016x}", media_type, title_id);

    IPC::RequestBuilder rb = rp.MakeBuilder(2, 0);

    if (!IsInstallableMediaType(media_type)) {
        rb.Push(ResultInvalidMediaType);
        rb.Push<bool>(false);
        return;
    }

    const u32 tid_high = static_cast<u32>(title_id >> 32);
    if (tid_high != TID_HIGH_DLC && tid_high != 0x0004000D) {
        rb.Push(Result(ErrCodes::InvalidTID, ErrorModule::AM, ErrorSummary::InvalidArgument,
                       ErrorLevel::Usage));
        rb.Push<bool>(false);
        return;
    }

    std::scoped_lock lock(am->am_lists_mutex);
    const bool in_use = am->IsTitleImportPending(title_id);
    rb.Push(ResultSuccess);
    rb.Push<bool>(in_use);
}

void Module::Interface::GetProgramList(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    u32 count = rp.Pop<u32>();
    u8 media_type = rp.Pop<u8>();

    LOG_DEBUG(Service_AM, "media_type={}", media_type);

    if (artic_client.get()) {
        struct AsyncData {
            u32 count;
            u8 media_type;

            Result res{0};
            std::vector<u8> out;
            Kernel::MappedBuffer* title_ids_output;
        };
        auto async_data = std::make_shared<AsyncData>();
        async_data->count = count;
        async_data->media_type = media_type;
        async_data->title_ids_output = &rp.PopMappedBuffer();

        ctx.RunAsync(
            [this, async_data](Kernel::HLERequestContext& ctx) {
                auto req = artic_client->NewRequest("AM_GetTitleList");

                req.AddParameterU32(async_data->count);
                req.AddParameterU8(async_data->media_type);

                auto resp = artic_client->Send(req);

                if (!resp.has_value() || !resp->Succeeded()) {
                    async_data->res = Result(-1);
                    return 0;
                }

                auto res = Result(static_cast<u32>(resp->GetMethodResult()));
                if (res.IsError()) {
                    async_data->res = res;
                    return 0;
                }
                async_data->res = res;

                auto title_ids = resp->GetResponseBuffer(0);
                if (!title_ids.has_value()) {
                    async_data->res = Result(-1);
                    return 0;
                }

                async_data->out.resize(title_ids->second);
                memcpy(async_data->out.data(), title_ids->first, title_ids->second);
                return 0;
            },
            [async_data](Kernel::HLERequestContext& ctx) {
                if (!async_data->res.IsSuccess()) {
                    IPC::RequestBuilder rb(ctx, 2, 0);
                    rb.Push(async_data->res);
                    rb.Push<u32>(0);
                } else {
                    async_data->title_ids_output->Write(async_data->out.data(), 0,
                                                        async_data->out.size());

                    IPC::RequestBuilder rb(ctx, 2, 0);
                    rb.Push(async_data->res);
                    rb.Push<u32>(static_cast<u32>(async_data->out.size() / sizeof(u64)));
                }
            },
            true);

    } else {
        auto& title_ids_output = rp.PopMappedBuffer();

        if (media_type >= static_cast<u8>(FS::MediaType::Count)) {
            IPC::RequestBuilder rb = rp.MakeBuilder(2, 0);
            rb.Push<Result>(
                ResultInvalidMediaType); // TODO(shinyquagsire23): Find the right error code
            rb.Push<u32>(0);
            return;
        }

        std::scoped_lock lock(am->am_lists_mutex);
        u32 media_count = static_cast<u32>(am->am_title_list[media_type].size());
        u32 copied = std::min(media_count, count);

        title_ids_output.Write(am->am_title_list[media_type].data(), 0, copied * sizeof(u64));

        IPC::RequestBuilder rb = rp.MakeBuilder(2, 0);
        rb.Push(ResultSuccess);
        rb.Push(copied);
    }
}

Result GetTitleInfoFromList(Core::System& system, std::span<const u64> title_id_list,
                            Service::FS::MediaType media_type,
                            std::vector<TitleInfo>& title_info_out) {
    title_info_out.reserve(title_id_list.size());
    for (u32 i = 0; i < title_id_list.size(); i++) {
        if (media_type == Service::FS::MediaType::GameCard) {
            auto& cartridge = system.GetCartridge();
            if (cartridge.empty()) {
                LOG_DEBUG(Service_AM, "cartridge not inserted");
                return Result(ErrorDescription::NotFound, ErrorModule::AM,
                              ErrorSummary::InvalidState, ErrorLevel::Permanent);
            }

            FileSys::NCCHContainer ncch_container(cartridge);
            if (ncch_container.Load() != Loader::ResultStatus::Success ||
                !ncch_container.IsNCSD()) {
                LOG_ERROR(Service_AM, "failed to load cartridge card");
                return Result(ErrorDescription::NotFound, ErrorModule::AM,
                              ErrorSummary::InvalidState, ErrorLevel::Permanent);
            }

            // This is what Process9 does for getting the information, from disassembly.
            // It is still unclear what do those values mean, like the title info type.
            if (ncch_container.exheader_header.arm11_system_local_caps.program_id !=
                title_id_list[i]) {
                LOG_DEBUG(Service_AM,
                          "cartridge has different title ID than requested title_id={:016X} != "
                          "cartridge_title_id={:016X}",
                          title_id_list[i],
                          ncch_container.exheader_header.arm11_system_local_caps.program_id);
                return Result(ErrorDescription::NotFound, ErrorModule::AM,
                              ErrorSummary::InvalidState, ErrorLevel::Permanent);
            }

            TitleInfo title_info = {};
            title_info.tid = title_id_list[i];
            title_info.version =
                (*reinterpret_cast<u16_le*>(
                     &ncch_container.exheader_header.codeset_info.flags.remaster_version)
                 << 10) &
                0xFC00;
            title_info.size = 0;
            title_info.type = 0x40;

            LOG_DEBUG(Service_AM, "found title_id={:016X} version={:04X}", title_id_list[i],
                      title_info.version);
            title_info_out.push_back(title_info);
        } else {
            FileSys::TitleMetadata tmd = GetTitleMetadata(media_type, title_id_list[i]);

            TitleInfo title_info = {};
            title_info.tid = title_id_list[i];

            if (tmd.LoadResult() == Loader::ResultStatus::Success) {
                // TODO(shinyquagsire23): This is the total size of all files this process owns,
                // including savefiles and other content. This comes close but is off.
                title_info.size = tmd.GetContentSizeByIndex(FileSys::TMDContentIndex::Main);
                title_info.version = tmd.GetTitleVersion();
                title_info.type = tmd.GetTitleType();
            } else {
                LOG_DEBUG(Service_AM, "not found title_id={:016X}", title_id_list[i]);
                return Result(ErrorDescription::NotFound, ErrorModule::AM,
                              ErrorSummary::InvalidState, ErrorLevel::Permanent);
            }
            LOG_DEBUG(Service_AM, "found title_id={:016X} version={:04X}", title_id_list[i],
                      title_info.version);
            title_info_out.push_back(title_info);
        }
    }

    return ResultSuccess;
}

void Module::Interface::GetProgramInfosImpl(Kernel::HLERequestContext& ctx, bool ignore_platform) {
    IPC::RequestParser rp(ctx);

    auto media_type = static_cast<Service::FS::MediaType>(rp.Pop<u8>());
    u32 title_count = rp.Pop<u32>();

    LOG_DEBUG(Service_AM, "media_type={}, ignore_platform={}", media_type, ignore_platform);

    if (artic_client.get()) {
        struct AsyncData {
            u8 media_type;
            bool ignore_platform;
            std::vector<u64> title_id_list;

            Result res{0};
            std::vector<TitleInfo> out;
            Kernel::MappedBuffer* title_id_list_buffer;
            Kernel::MappedBuffer* title_info_out;
        };
        auto async_data = std::make_shared<AsyncData>();
        async_data->media_type = static_cast<u8>(media_type);
        async_data->ignore_platform = ignore_platform;
        async_data->title_id_list.resize(title_count);
        async_data->title_id_list_buffer = &rp.PopMappedBuffer();
        async_data->title_id_list_buffer->Read(async_data->title_id_list.data(), 0,
                                               title_count * sizeof(u64));
        async_data->title_info_out = &rp.PopMappedBuffer();

        ctx.RunAsync(
            [this, async_data](Kernel::HLERequestContext& ctx) {
                auto req = artic_client->NewRequest("AM_GetTitleInfo");

                req.AddParameterU8(async_data->media_type);
                req.AddParameterBuffer(async_data->title_id_list.data(),
                                       async_data->title_id_list.size() * sizeof(u64));
                req.AddParameterU8(async_data->ignore_platform ? 1 : 0);

                auto resp = artic_client->Send(req);

                if (!resp.has_value() || !resp->Succeeded()) {
                    async_data->res = Result(-1);
                    return 0;
                }

                auto res = Result(static_cast<u32>(resp->GetMethodResult()));
                if (res.IsError()) {
                    async_data->res = res;
                    return 0;
                }
                async_data->res = res;

                auto title_infos = resp->GetResponseBuffer(0);
                if (!title_infos.has_value()) {
                    async_data->res = Result(-1);
                    return 0;
                }

                async_data->out.resize(title_infos->second / sizeof(TitleInfo));
                memcpy(async_data->out.data(), title_infos->first,
                       async_data->out.size() * sizeof(TitleInfo));
                return 0;
            },
            [async_data](Kernel::HLERequestContext& ctx) {
                if (!async_data->res.IsSuccess()) {
                    IPC::RequestBuilder rb(ctx, 1, async_data->ignore_platform ? 0 : 4);
                    rb.Push(async_data->res);
                    if (!async_data->ignore_platform) {
                        rb.PushMappedBuffer(*async_data->title_id_list_buffer);
                        rb.PushMappedBuffer(*async_data->title_info_out);
                    }
                } else {
                    async_data->title_info_out->Write(async_data->out.data(), 0,
                                                      async_data->out.size() * sizeof(TitleInfo));

                    IPC::RequestBuilder rb(ctx, 1, async_data->ignore_platform ? 0 : 4);
                    rb.Push(async_data->res);
                    if (!async_data->ignore_platform) {
                        rb.PushMappedBuffer(*async_data->title_id_list_buffer);
                        rb.PushMappedBuffer(*async_data->title_info_out);
                    }
                }
            },
            true);

    } else {
        struct AsyncData {
            Service::FS::MediaType media_type;
            std::vector<u64> title_id_list;

            Result res{0};
            std::vector<TitleInfo> out;
            Kernel::MappedBuffer* title_id_list_buffer;
            Kernel::MappedBuffer* title_info_out;
        };
        auto async_data = std::make_shared<AsyncData>();
        async_data->media_type = media_type;
        async_data->title_id_list.resize(title_count);
        async_data->title_id_list_buffer = &rp.PopMappedBuffer();
        async_data->title_id_list_buffer->Read(async_data->title_id_list.data(), 0,
                                               title_count * sizeof(u64));
        async_data->title_info_out = &rp.PopMappedBuffer();

        // nim checks if the current importing title already exists during installation.
        // Normally, since the program wouldn't be commited, getting the title info returns
        // not found. However, since GetTitleInfoFromList does not care if the program was
        // commited and only checks for the tmd, it will detect the title and return
        // information while it shouldn't. To prevent this, we check if the importing
        // context is present and not committed. If that's the case, return not found
        for (auto tid : async_data->title_id_list) {
            if (am->IsTitleImportPending(tid)) {
                LOG_DEBUG(Service_AM, "title pending commit title_id={:016X}", tid);
                async_data->res = Result(ErrorDescription::NotFound, ErrorModule::AM,
                                         ErrorSummary::InvalidState, ErrorLevel::Permanent);
            }
        }

        ctx.RunAsync(
            [this, async_data](Kernel::HLERequestContext& ctx) {
                if (async_data->res.IsSuccess()) {
                    async_data->res = GetTitleInfoFromList(am->system, async_data->title_id_list,
                                                           async_data->media_type, async_data->out);
                }
                return 0;
            },
            [async_data](Kernel::HLERequestContext& ctx) {
                if (async_data->res.IsSuccess()) {
                    async_data->title_info_out->Write(async_data->out.data(), 0,
                                                      async_data->out.size() * sizeof(TitleInfo));
                }
                IPC::RequestBuilder rb(ctx, 1, 4);
                rb.Push(async_data->res);
                rb.PushMappedBuffer(*async_data->title_id_list_buffer);
                rb.PushMappedBuffer(*async_data->title_info_out);
            },
            true);
    }
}

void Module::Interface::GetProgramInfos(Kernel::HLERequestContext& ctx) {
    GetProgramInfosImpl(ctx, false);
}

void Module::Interface::GetProgramInfosIgnorePlatform(Kernel::HLERequestContext& ctx) {
    GetProgramInfosImpl(ctx, true);
}

void Module::Interface::DeleteUserProgram(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    auto media_type = rp.PopEnum<FS::MediaType>();
    u64 title_id = rp.Pop<u64>();

    LOG_DEBUG(Service_AM, "title_id={:016X}", title_id);

    IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
    if (!IsInstallableMediaType(media_type)) {
        rb.Push(ResultInvalidMediaType);
        return;
    }
    u16 category = static_cast<u16>((title_id >> 32) & 0xFFFF);
    u8 variation = static_cast<u8>(title_id & 0xFF);
    if (category & CATEGORY_SYSTEM || category & CATEGORY_DLP || variation & VARIATION_SYSTEM) {
        LOG_ERROR(Service_AM, "Trying to uninstall system app");
        rb.Push(Result(ErrCodes::TryingToUninstallSystemApp, ErrorModule::AM,
                       ErrorSummary::InvalidArgument, ErrorLevel::Usage));
        return;
    }
    LOG_INFO(Service_AM, "Deleting title 0x{:016x}", title_id);
    std::string path = GetTitlePath(media_type, title_id);
    if (!FileUtil::Exists(path)) {
        rb.Push(Result(ErrorDescription::NotFound, ErrorModule::AM, ErrorSummary::InvalidState,
                       ErrorLevel::Permanent));
        LOG_ERROR(Service_AM, "Title not found");
        return;
    }
    if (DeferSystemSaveWrite(am->system)) {
        rb.Push(ResultSuccess);
        return;
    }
    bool success = FileUtil::DeleteDirRecursively(path);
    am->ScanForAllTitles();
    rb.Push(ResultSuccess);
    if (!success)
        LOG_ERROR(Service_AM, "FileUtil::DeleteDirRecursively unexpectedly failed");
}

void Module::Interface::GetProductCode(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    FS::MediaType media_type = rp.PopEnum<FS::MediaType>();
    u64 title_id = rp.Pop<u64>();
    auto content_file = GetTitleContent(media_type, title_id, 0);

    LOG_DEBUG(Service_AM, "title_id={:016X}", title_id);

    if (!content_file->IsOpen()) {
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(Result(ErrorDescription::NotFound, ErrorModule::AM, ErrorSummary::InvalidState,
                       ErrorLevel::Permanent));
    } else {
        struct ProductCode {
            u8 code[0x10];
        };

        ProductCode product_code{};

        IPC::RequestBuilder rb = rp.MakeBuilder(5, 0);
        FileSys::NCCHContainer ncch(content_file.get());
        ncch.Load();
        std::memcpy(&product_code.code, &ncch.ncch_header.product_code, 0x10);
        rb.Push(ResultSuccess);
        rb.PushRaw(product_code);
    }
}

void Module::Interface::GetDLCTitleInfos(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);

    auto media_type = static_cast<Service::FS::MediaType>(rp.Pop<u8>());
    u32 title_count = rp.Pop<u32>();

    LOG_DEBUG(Service_AM, "media_type={}", media_type);

    if (artic_client.get()) {
        struct AsyncData {
            u8 media_type;
            std::vector<u64> title_id_list;

            Result res{0};
            std::vector<u8> out;
            Kernel::MappedBuffer* title_id_list_buffer;
            Kernel::MappedBuffer* title_info_out;
        };
        auto async_data = std::make_shared<AsyncData>();
        async_data->media_type = static_cast<u8>(media_type);
        async_data->title_id_list.resize(title_count);
        async_data->title_id_list_buffer = &rp.PopMappedBuffer();
        async_data->title_id_list_buffer->Read(async_data->title_id_list.data(), 0,
                                               title_count * sizeof(u64));
        async_data->title_info_out = &rp.PopMappedBuffer();

        ctx.RunAsync(
            [this, async_data](Kernel::HLERequestContext& ctx) {
                auto req = artic_client->NewRequest("AMAPP_GetDLCTitleInfos");

                req.AddParameterU8(async_data->media_type);
                req.AddParameterBuffer(async_data->title_id_list.data(),
                                       async_data->title_id_list.size() * sizeof(u64));

                auto resp = artic_client->Send(req);

                if (!resp.has_value() || !resp->Succeeded()) {
                    async_data->res = Result(-1);
                    return 0;
                }

                auto res = Result(static_cast<u32>(resp->GetMethodResult()));
                if (res.IsError()) {
                    async_data->res = res;
                    return 0;
                }
                async_data->res = res;

                auto title_infos = resp->GetResponseBuffer(0);
                if (!title_infos.has_value()) {
                    async_data->res = Result(-1);
                    return 0;
                }

                async_data->out.resize(title_infos->second);
                memcpy(async_data->out.data(), title_infos->first, title_infos->second);
                return 0;
            },
            [async_data](Kernel::HLERequestContext& ctx) {
                if (!async_data->res.IsSuccess()) {
                    IPC::RequestBuilder rb(ctx, 1, 4);
                    rb.Push(async_data->res);
                    rb.PushMappedBuffer(*async_data->title_id_list_buffer);
                    rb.PushMappedBuffer(*async_data->title_info_out);
                } else {
                    async_data->title_info_out->Write(async_data->out.data(), 0,
                                                      async_data->out.size());

                    IPC::RequestBuilder rb(ctx, 1, 4);
                    rb.Push(async_data->res);
                    rb.PushMappedBuffer(*async_data->title_id_list_buffer);
                    rb.PushMappedBuffer(*async_data->title_info_out);
                }
            },
            true);
    } else {
        struct AsyncData {
            Service::FS::MediaType media_type;
            std::vector<u64> title_id_list;

            Result res{0};
            std::vector<TitleInfo> out;
            Kernel::MappedBuffer* title_id_list_buffer;
            Kernel::MappedBuffer* title_info_out;
        };
        auto async_data = std::make_shared<AsyncData>();
        async_data->media_type = media_type;
        async_data->title_id_list.resize(title_count);
        async_data->title_id_list_buffer = &rp.PopMappedBuffer();
        async_data->title_id_list_buffer->Read(async_data->title_id_list.data(), 0,
                                               title_count * sizeof(u64));
        async_data->title_info_out = &rp.PopMappedBuffer();

        // Validate that DLC TIDs were passed in
        for (u32 i = 0; i < async_data->title_id_list.size(); i++) {
            u32 tid_high = static_cast<u32>(async_data->title_id_list[i] >> 32);
            if (tid_high != TID_HIGH_DLC) {
                async_data->res = Result(ErrCodes::InvalidTIDInList, ErrorModule::AM,
                                         ErrorSummary::InvalidArgument, ErrorLevel::Usage);
                break;
            }
        }

        // nim checks if the current importing title already exists during installation.
        // Normally, since the program wouldn't be commited, getting the title info returns
        // not found. However, since GetTitleInfoFromList does not care if the program was
        // commited and only checks for the tmd, it will detect the title and return
        // information while it shouldn't. To prevent this, we check if the importing
        // context is present and not committed. If that's the case, return not found
        for (auto tid : async_data->title_id_list) {
            if (am->IsTitleImportPending(tid)) {
                LOG_DEBUG(Service_AM, "title pending commit title_id={:016X}", tid);
                async_data->res = Result(ErrorDescription::NotFound, ErrorModule::AM,
                                         ErrorSummary::InvalidState, ErrorLevel::Permanent);
            }
        }

        ctx.RunAsync(
            [this, async_data](Kernel::HLERequestContext& ctx) {
                if (async_data->res.IsSuccess()) {
                    async_data->res = GetTitleInfoFromList(am->system, async_data->title_id_list,
                                                           async_data->media_type, async_data->out);
                }
                return 0;
            },
            [async_data](Kernel::HLERequestContext& ctx) {
                if (async_data->res.IsSuccess()) {
                    async_data->title_info_out->Write(async_data->out.data(), 0,
                                                      async_data->out.size() * sizeof(TitleInfo));
                }
                IPC::RequestBuilder rb(ctx, 1, 4);
                rb.Push(async_data->res);
                rb.PushMappedBuffer(*async_data->title_id_list_buffer);
                rb.PushMappedBuffer(*async_data->title_info_out);
            },
            true);
    }
}

void Module::Interface::GetPatchTitleInfos(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);

    auto media_type = static_cast<Service::FS::MediaType>(rp.Pop<u8>());
    u32 title_count = rp.Pop<u32>();

    LOG_DEBUG(Service_AM, "media_type={}", media_type);

    if (artic_client.get()) {
        struct AsyncData {
            u8 media_type;
            std::vector<u64> title_id_list;

            Result res{0};
            std::vector<TitleInfo> out;
            Kernel::MappedBuffer* title_id_list_buffer;
            Kernel::MappedBuffer* title_info_out;
        };
        auto async_data = std::make_shared<AsyncData>();
        async_data->media_type = static_cast<u8>(media_type);
        async_data->title_id_list.resize(title_count);
        async_data->title_id_list_buffer = &rp.PopMappedBuffer();
        async_data->title_id_list_buffer->Read(async_data->title_id_list.data(), 0,
                                               title_count * sizeof(u64));
        async_data->title_info_out = &rp.PopMappedBuffer();

        ctx.RunAsync(
            [this, async_data](Kernel::HLERequestContext& ctx) {
                auto req = artic_client->NewRequest("AMAPP_GetPatchTitleInfos");

                req.AddParameterU8(async_data->media_type);
                req.AddParameterBuffer(async_data->title_id_list.data(),
                                       async_data->title_id_list.size() * sizeof(u64));

                auto resp = artic_client->Send(req);

                if (!resp.has_value() || !resp->Succeeded()) {
                    async_data->res = Result(-1);
                    return 0;
                }

                auto res = Result(static_cast<u32>(resp->GetMethodResult()));
                if (res.IsError()) {
                    async_data->res = res;
                    return 0;
                }
                async_data->res = res;

                auto title_infos = resp->GetResponseBuffer(0);
                if (!title_infos.has_value()) {
                    async_data->res = Result(-1);
                    return 0;
                }

                async_data->out.resize(title_infos->second / sizeof(TitleInfo));
                memcpy(async_data->out.data(), title_infos->first,
                       async_data->out.size() * sizeof(TitleInfo));
                return 0;
            },
            [async_data](Kernel::HLERequestContext& ctx) {
                if (!async_data->res.IsSuccess()) {
                    IPC::RequestBuilder rb(ctx, 1, 4);
                    rb.Push(async_data->res);
                    rb.PushMappedBuffer(*async_data->title_id_list_buffer);
                    rb.PushMappedBuffer(*async_data->title_info_out);
                } else {
                    async_data->title_info_out->Write(async_data->out.data(), 0,
                                                      async_data->out.size() * sizeof(TitleInfo));

                    IPC::RequestBuilder rb(ctx, 1, 4);
                    rb.Push(async_data->res);
                    rb.PushMappedBuffer(*async_data->title_id_list_buffer);
                    rb.PushMappedBuffer(*async_data->title_info_out);
                }
            },
            true);
    } else {
        struct AsyncData {
            Service::FS::MediaType media_type;
            std::vector<u64> title_id_list;

            Result res{0};
            std::vector<TitleInfo> out;
            Kernel::MappedBuffer* title_id_list_buffer;
            Kernel::MappedBuffer* title_info_out;
        };
        auto async_data = std::make_shared<AsyncData>();
        async_data->media_type = media_type;
        async_data->title_id_list.resize(title_count);
        async_data->title_id_list_buffer = &rp.PopMappedBuffer();
        async_data->title_id_list_buffer->Read(async_data->title_id_list.data(), 0,
                                               title_count * sizeof(u64));
        async_data->title_info_out = &rp.PopMappedBuffer();

        // Validate that update TIDs were passed in
        for (u32 i = 0; i < async_data->title_id_list.size(); i++) {
            u32 tid_high = static_cast<u32>(async_data->title_id_list[i] >> 32);
            if (tid_high != TID_HIGH_UPDATE) {
                async_data->res = Result(ErrCodes::InvalidTIDInList, ErrorModule::AM,
                                         ErrorSummary::InvalidArgument, ErrorLevel::Usage);
                break;
            }
        }

        // nim checks if the current importing title already exists during installation.
        // Normally, since the program wouldn't be commited, getting the title info returns
        // not found. However, since GetTitleInfoFromList does not care if the program was
        // commited and only checks for the tmd, it will detect the title and return
        // information while it shouldn't. To prevent this, we check if the importing
        // context is present and not committed. If that's the case, return not found
        for (auto tid : async_data->title_id_list) {
            if (am->IsTitleImportPending(tid)) {
                LOG_DEBUG(Service_AM, "title pending commit title_id={:016X}", tid);
                async_data->res = Result(ErrorDescription::NotFound, ErrorModule::AM,
                                         ErrorSummary::InvalidState, ErrorLevel::Permanent);
            }
        }

        ctx.RunAsync(
            [this, async_data](Kernel::HLERequestContext& ctx) {
                if (async_data->res.IsSuccess()) {
                    async_data->res = GetTitleInfoFromList(am->system, async_data->title_id_list,
                                                           async_data->media_type, async_data->out);
                }
                return 0;
            },
            [async_data](Kernel::HLERequestContext& ctx) {
                if (async_data->res.IsSuccess()) {
                    async_data->title_info_out->Write(async_data->out.data(), 0,
                                                      async_data->out.size() * sizeof(TitleInfo));
                }
                IPC::RequestBuilder rb(ctx, 1, 4);
                rb.Push(async_data->res);
                rb.PushMappedBuffer(*async_data->title_id_list_buffer);
                rb.PushMappedBuffer(*async_data->title_info_out);
            },
            true);
    }
}

void Module::Interface::ListDataTitleTicketInfos(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    u32 ticket_count = rp.Pop<u32>();
    u64 title_id = rp.Pop<u64>();
    u32 start_index = rp.Pop<u32>();

    if (artic_client.get()) {
        struct AsyncData {
            u64 title_id;
            u32 ticket_count;
            u32 start_index;

            Result res{0};
            std::vector<u8> out;
            Kernel::MappedBuffer* ticket_info_out;
        };
        auto async_data = std::make_shared<AsyncData>();
        async_data->title_id = title_id;
        async_data->ticket_count = ticket_count;
        async_data->start_index = start_index;
        async_data->ticket_info_out = &rp.PopMappedBuffer();

        ctx.RunAsync(
            [this, async_data](Kernel::HLERequestContext& ctx) {
                auto req = artic_client->NewRequest("AMAPP_ListDataTitleTicketInfos");

                req.AddParameterU32(async_data->ticket_count);
                req.AddParameterU64(async_data->title_id);
                req.AddParameterU32(async_data->start_index);

                auto resp = artic_client->Send(req);

                if (!resp.has_value() || !resp->Succeeded()) {
                    async_data->res = Result(-1);
                    return 0;
                }

                auto res = Result(static_cast<u32>(resp->GetMethodResult()));
                if (res.IsError()) {
                    async_data->res = res;
                    return 0;
                }

                auto content_info = resp->GetResponseBuffer(0);
                if (!content_info.has_value()) {
                    async_data->res = Result(-1);
                    return 0;
                }

                async_data->out.resize(content_info->second);
                memcpy(async_data->out.data(), content_info->first, content_info->second);
                return 0;
            },
            [async_data](Kernel::HLERequestContext& ctx) {
                if (async_data->res.IsSuccess()) {
                    async_data->ticket_info_out->Write(async_data->out.data(), 0,
                                                       async_data->out.size());
                }
                IPC::RequestBuilder rb(ctx, 2, 0);
                rb.Push(async_data->res);
                rb.Push<u32>(static_cast<u32>(async_data->out.size() / sizeof(TicketInfo)));
            },
            true);
    } else {
        LOG_DEBUG(Service_AM, "(STUBBED) called, ticket_count={}", ticket_count);

        u32 tid_high = static_cast<u32>(title_id >> 32);
        if (tid_high != 0x0004008C && tid_high != 0x0004000D) {
            LOG_ERROR(Service_AM, "Tried to get infos for non-data title title_id={:016X}",
                      title_id);
            IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
            rb.Push(Result(60, ErrorModule::AM, ErrorSummary::InvalidArgument, ErrorLevel::Usage));
        }

        auto& out_buffer = rp.PopMappedBuffer();

        std::scoped_lock lock(am->am_lists_mutex);
        auto range = am->am_ticket_list.equal_range(title_id);
        auto it = range.first;
        std::advance(it, std::min(static_cast<size_t>(start_index),
                                  static_cast<size_t>(std::distance(range.first, range.second))));

        u32 written = 0;
        for (; it != range.second && written < ticket_count; it++) {
            FileSys::Ticket ticket = GetTicket(title_id, it->second);
            if (ticket.LoadResult() != Loader::ResultStatus::Success)
                continue;

            TicketInfo info = {};
            info.title_id = ticket.GetTitleID();
            info.ticket_id = ticket.GetTicketID();
            info.version = ticket.GetVersion();
            info.size = static_cast<u32>(ticket.GetSerializedSize());

            out_buffer.Write(&info, written * sizeof(TicketInfo), sizeof(TicketInfo));
            written++;
        }

        IPC::RequestBuilder rb = rp.MakeBuilder(2, 0);
        rb.Push(ResultSuccess); // No error
        rb.Push(written);
    }
}

void Module::Interface::GetDLCContentInfoCount(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    auto media_type = static_cast<Service::FS::MediaType>(rp.Pop<u8>());
    u64 title_id = rp.Pop<u64>();

    LOG_DEBUG(Service_AM, "title_id={:016X}", title_id);

    if (artic_client.get()) {
        struct AsyncData {
            u8 media_type;
            u64 title_id;

            ResultVal<s32> res;
        };
        auto async_data = std::make_shared<AsyncData>();
        async_data->media_type = static_cast<u8>(media_type);
        async_data->title_id = title_id;

        ctx.RunAsync(
            [this, async_data](Kernel::HLERequestContext& ctx) {
                auto req = artic_client->NewRequest("AMAPP_GetDLCContentInfoCount");

                req.AddParameterU8(async_data->media_type);
                req.AddParameterU64(async_data->title_id);

                auto resp = artic_client->Send(req);

                if (!resp.has_value() || !resp->Succeeded()) {
                    async_data->res = Result(-1);
                    return 0;
                }

                auto res = Result(static_cast<u32>(resp->GetMethodResult()));
                if (res.IsError()) {
                    async_data->res = res;
                    return 0;
                }

                auto count = resp->GetResponseS32(0);
                if (!count.has_value()) {
                    async_data->res = Result(-1);
                    return 0;
                }

                async_data->res = *count;
                return 0;
            },
            [async_data](Kernel::HLERequestContext& ctx) {
                IPC::RequestBuilder rb(ctx, 2, 0);

                rb.Push(async_data->res.Code());
                rb.Push<u32>(
                    static_cast<u32>(async_data->res.Succeeded() ? async_data->res.Unwrap() : 0));
            },
            true);
    } else {

        // Validate that only DLC TIDs are passed in
        u32 tid_high = static_cast<u32>(title_id >> 32);
        if (tid_high != TID_HIGH_DLC) {
            IPC::RequestBuilder rb = rp.MakeBuilder(2, 0);
            rb.Push(Result(ErrCodes::InvalidTID, ErrorModule::AM, ErrorSummary::InvalidArgument,
                           ErrorLevel::Usage));
            rb.Push<u32>(0);
            return;
        }

        IPC::RequestBuilder rb = rp.MakeBuilder(2, 0);
        rb.Push(ResultSuccess); // No error

        FileSys::TitleMetadata tmd = GetTitleMetadata(media_type, title_id);
        if (tmd.LoadResult() == Loader::ResultStatus::Success) {
            rb.Push<u32>(static_cast<u32>(tmd.GetContentCount()));
        } else {
            rb.Push<u32>(1); // Number of content infos plus one
            LOG_WARNING(Service_AM, "missing TMD media_type={}, title_id=0x{:016x}", media_type,
                        title_id);
        }
    }
}

void Module::Interface::DeleteTicket(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    u64 title_id = rp.Pop<u64>();

    LOG_DEBUG(Service_AM, "title_id={:016X}", title_id);

    IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
    std::scoped_lock lock(am->am_lists_mutex);
    auto range = am->am_ticket_list.equal_range(title_id);
    if (range.first == range.second) {
        rb.Push(Result(ErrorDescription::AlreadyDone, ErrorModule::AM, ErrorSummary::Success,
                       ErrorLevel::Success));
        return;
    }
    if (DeferSystemSaveWrite(am->system)) {
        rb.Push(ResultSuccess);
        return;
    }
    bool found = false;
    for (auto it = range.first; it != range.second;) {
        auto path = GetTicketPath(title_id, it->second);

        if (FileUtil::Exists(path)) {
            FileUtil::Delete(path);
            it = am->am_ticket_list.erase(it);
            found = true;
        } else {
            ++it;
        }
    }

    rb.Push(found ? ResultSuccess
                  : Result(ErrorDescription::NotFound, ErrorModule::AM, ErrorSummary::NotFound,
                           ErrorLevel::Permanent));
}

void Module::Interface::GetNumTickets(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);

    LOG_DEBUG(Service_AM, "");

    std::scoped_lock lock(am->am_lists_mutex);
    u32 ticket_count = static_cast<u32>(am->am_ticket_list.size());

    IPC::RequestBuilder rb = rp.MakeBuilder(2, 0);
    rb.Push(ResultSuccess);
    rb.Push(ticket_count);
}

void Module::Interface::GetTicketList(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    u32 ticket_list_count = rp.Pop<u32>();
    u32 ticket_index = rp.Pop<u32>();
    auto& ticket_tids_out = rp.PopMappedBuffer();

    LOG_DEBUG(Service_AM, "ticket_list_count={}, ticket_index={}", ticket_list_count, ticket_index);

    u32 tickets_written = 0;
    std::scoped_lock lock(am->am_lists_mutex);
    auto it = am->am_ticket_list.begin();
    std::advance(it, std::min(static_cast<size_t>(ticket_index), am->am_ticket_list.size()));

    for (; it != am->am_ticket_list.end() && tickets_written < ticket_list_count;
         it++, tickets_written++) {
        ticket_tids_out.Write(&it->first, tickets_written * sizeof(u64), sizeof(u64));
    }

    IPC::RequestBuilder rb = rp.MakeBuilder(2, 2);
    rb.Push(ResultSuccess);
    rb.Push(tickets_written);
    rb.PushMappedBuffer(ticket_tids_out);
}

void Module::Interface::GetDeviceID(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);

    LOG_DEBUG(Service_AM, "");

    const auto& otp = HW::UniqueData::GetOTP();
    if (!otp.Valid()) {
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(Result(ErrorDescription::NotFound, ErrorModule::AM, ErrorSummary::NotFound,
                       ErrorLevel::Permanent));
        return;
    }

    u32 deviceID = otp.GetDeviceID();
    if (am->force_new_device_id || am->force_old_device_id) {
        if (am->force_new_device_id) {
            deviceID |= 0x80000000;
        }
        if (am->force_old_device_id) {
            deviceID &= ~0x80000000;
        }
    } else if (Settings::values.toggle_unique_data_console_type) {
        deviceID ^= 0x80000000;
    }

    IPC::RequestBuilder rb = rp.MakeBuilder(3, 0);
    rb.Push(ResultSuccess);
    rb.Push(0);
    rb.Push(deviceID);
}

void Module::Interface::GetNumImportTitleContextsImpl(IPC::RequestParser& rp,
                                                      FS::MediaType media_type,
                                                      bool include_installing,
                                                      bool include_finalizing) {

    IPC::RequestBuilder rb = rp.MakeBuilder(2, 0);
    rb.Push(ResultSuccess);

    u32 count = 0;
    for (auto it = am->import_title_contexts.begin(); it != am->import_title_contexts.end(); it++) {
        if ((include_installing &&
             (it->second.state == ImportTitleContextState::WAITING_FOR_IMPORT ||
              it->second.state == ImportTitleContextState::RESUMABLE)) ||
            (include_finalizing &&
             it->second.state == ImportTitleContextState::WAITING_FOR_COMMIT)) {
            count++;
        }
    }

    rb.Push<u32>(count);
}

void Module::Interface::GetImportTitleContextListImpl(IPC::RequestParser& rp,
                                                      FS::MediaType media_type, u32 list_count,
                                                      bool include_installing,
                                                      bool include_finalizing) {

    auto out_buf = rp.PopMappedBuffer();
    u32 written = 0;

    for (auto& key_value : am->import_content_contexts) {
        if ((include_installing &&
             (key_value.second.state == ImportTitleContextState::WAITING_FOR_IMPORT ||
              key_value.second.state == ImportTitleContextState::RESUMABLE)) ||
            (include_finalizing &&
             key_value.second.state == ImportTitleContextState::WAITING_FOR_COMMIT)) {

            out_buf.Write(&key_value.first, written * sizeof(u64), sizeof(u64));
            written++;
            if (written >= list_count)
                break;
        }
    }

    IPC::RequestBuilder rb = rp.MakeBuilder(2, 0);
    rb.Push(ResultSuccess);
    rb.Push(written);
}

void Module::Interface::GetNumImportTitleContexts(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);

    const FS::MediaType media_type = static_cast<Service::FS::MediaType>(rp.Pop<u8>());

    GetNumImportTitleContextsImpl(rp, media_type, true, true);

    LOG_WARNING(Service_AM, "(STUBBED) media_type={}", media_type);
}

void Module::Interface::GetImportTitleContextList(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);

    const u32 list_count = rp.Pop<u32>();
    [[maybe_unused]] const FS::MediaType media_type =
        static_cast<Service::FS::MediaType>(rp.Pop<u8>());

    GetImportTitleContextListImpl(rp, media_type, list_count, true, true);

    LOG_WARNING(Service_AM, "(STUBBED) media_type={}", media_type);
}

void Module::Interface::GetImportTitleContexts(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);

    const u32 list_count = rp.Pop<u32>();
    [[maybe_unused]] const FS::MediaType media_type =
        static_cast<Service::FS::MediaType>(rp.Pop<u8>());

    auto in_buf = rp.PopMappedBuffer();
    auto out_buf = rp.PopMappedBuffer();

    IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
    LOG_WARNING(Service_AM, "(STUBBED) media_type={} list_count={}", media_type, list_count);

    u32 written = 0;
    for (u32 i = 0; i < list_count; i++) {
        u64 title_id;
        in_buf.Read(&title_id, 0, sizeof(title_id));

        LOG_WARNING(Service_AM, "title_id={:016X}", title_id);

        auto it = am->import_title_contexts.find(title_id);
        if (it == am->import_title_contexts.end()) {
            rb.Push(Result(ErrorDescription::NotFound, ErrorModule::AM, ErrorSummary::InvalidState,
                           ErrorLevel::Permanent));
            return;
        } else {
            out_buf.Write(&it->second, written * sizeof(ImportTitleContext),
                          sizeof(ImportTitleContext));
            written++;
        }
    }

    rb.Push(ResultSuccess);
}

void Module::Interface::DeleteImportTitleContext(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const FS::MediaType media_type = static_cast<Service::FS::MediaType>(rp.Pop<u8>());
    const u64 title_id = rp.Pop<u64>();

    LOG_WARNING(Service_AM, "(STUBBED) media_type={} title_id={:016X}", media_type, title_id);

    IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
    auto range = am->import_title_contexts.equal_range(title_id);
    if (range.first == range.second) {
        rb.Push(Result(ErrorDescription::NotFound, ErrorModule::AM, ErrorSummary::InvalidState,
                       ErrorLevel::Permanent));
        return;
    }

    am->import_title_contexts.erase(title_id);
    rb.Push(ResultSuccess);
}

void Module::Interface::GetNumImportContentContextsImpl(IPC::RequestParser& rp, u64 title_id,
                                                        FS::MediaType media_type) {

    IPC::RequestBuilder rb = rp.MakeBuilder(2, 0);
    rb.Push(ResultSuccess);
    auto range = am->import_content_contexts.equal_range(title_id);
    rb.Push(static_cast<u32>(std::distance(range.first, range.second)));
}

void Module::Interface::GetImportContentContextListImpl(IPC::RequestParser& rp, u32 list_count,
                                                        u64 title_id, FS::MediaType media_type) {
    auto out_buf = rp.PopMappedBuffer();

    auto range = am->import_content_contexts.equal_range(title_id);

    IPC::RequestBuilder rb = rp.MakeBuilder(2, 0);
    rb.Push(ResultSuccess);

    u32 written = 0;
    for (auto it = range.first; it != range.second && written < list_count; it++, written++) {
        out_buf.Write(&it->second.index, written * sizeof(u16), sizeof(u16));
    }

    rb.Push(written);
}

void Module::Interface::GetImportContentContextsImpl(IPC::RequestParser& rp, u32 list_count,
                                                     u64 title_id, FS::MediaType media_type) {
    auto in_buf = rp.PopMappedBuffer();
    auto out_buf = rp.PopMappedBuffer();

    IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
    auto range = am->import_content_contexts.equal_range(title_id);

    for (u32 i = 0; i < list_count; i++) {
        u16 index;
        in_buf.Read(&index, i * sizeof(u16), sizeof(u16));

        LOG_WARNING(Service_AM, "index={}", index);

        auto it = range.first;
        for (; it != range.second; it++)
            if (it->second.index == index)
                break;

        if (it == range.second) {
            rb.Push(Result(ErrorDescription::NotFound, ErrorModule::AM, ErrorSummary::InvalidState,
                           ErrorLevel::Permanent));
            return;
        }

        out_buf.Write(&it->second, i * sizeof(ImportContentContext), sizeof(ImportContentContext));
    }

    rb.Push(ResultSuccess);
}

void Module::Interface::GetNumImportContentContexts(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const FS::MediaType media_type = static_cast<Service::FS::MediaType>(rp.Pop<u8>());
    const u64 title_id = rp.Pop<u64>();

    GetNumImportContentContextsImpl(rp, title_id, media_type);

    LOG_WARNING(Service_AM, "(STUBBED) media_type={} title_id={:016X}", media_type, title_id);
}

void Module::Interface::GetImportContentContextList(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const u32 list_count = rp.Pop<u32>();
    const FS::MediaType media_type = static_cast<Service::FS::MediaType>(rp.Pop<u8>());
    const u64 title_id = rp.Pop<u64>();

    GetImportContentContextListImpl(rp, list_count, title_id, media_type);

    LOG_WARNING(Service_AM, "(STUBBED) media_type={} title_id={:016X}", media_type, title_id);
}

void Module::Interface::GetImportContentContexts(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const u32 list_count = rp.Pop<u32>();
    const FS::MediaType media_type = static_cast<Service::FS::MediaType>(rp.Pop<u8>());
    const u64 title_id = rp.Pop<u64>();

    LOG_WARNING(Service_AM, "(STUBBED) media_type={} title_id={:016X}", media_type, title_id);

    GetImportContentContextsImpl(rp, list_count, title_id, media_type);
}

void Module::Interface::NeedsCleanup(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const auto media_type = rp.Pop<u8>();

    LOG_DEBUG(Service_AM, "(STUBBED) media_type=0x{:02x}", media_type);

    bool needs_cleanup = false;
    for (auto& import_ctx : am->import_title_contexts) {
        if (import_ctx.second.state == ImportTitleContextState::RESUMABLE ||
            import_ctx.second.state == ImportTitleContextState::WAITING_FOR_IMPORT) {
            needs_cleanup = true;
            break;
        }
    }

    if (!needs_cleanup) {
        for (auto& import_ctx : am->import_content_contexts) {
            if (import_ctx.second.state == ImportTitleContextState::RESUMABLE ||
                import_ctx.second.state == ImportTitleContextState::WAITING_FOR_IMPORT) {
                needs_cleanup = true;
            }
        }
    }

    IPC::RequestBuilder rb = rp.MakeBuilder(2, 0);
    rb.Push(ResultSuccess);
    rb.Push<bool>(needs_cleanup);
}

// Starting an import creates host-backed handles. Finishing or cancelling one
// can close files, delete uncommitted content or start a worker that writes it.
static bool DeferImport(Core::System& system, IPC::RequestParser& rp) {
    if (!DeferSystemSaveWrite(system)) {
        return false;
    }
    auto rb = rp.MakeBuilder(1, 0);
    rb.Push(ResultSuccess);
    return true;
}

void Module::Interface::DoCleanup(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const auto media_type = rp.Pop<u8>();
    if (DeferImport(am->system, rp)) {
        return;
    }

    LOG_DEBUG(Service_AM, "(STUBBED) called, media_type={:#02x}", media_type);

    for (auto it = am->import_content_contexts.begin(); it != am->import_content_contexts.end();) {
        if (it->second.state == ImportTitleContextState::RESUMABLE ||
            it->second.state == ImportTitleContextState::WAITING_FOR_IMPORT ||
            it->second.state == ImportTitleContextState::NEEDS_CLEANUP) {
            it = am->import_content_contexts.erase(it);
        } else {
            it++;
        }
    }

    for (auto it = am->import_title_contexts.begin(); it != am->import_title_contexts.end();) {
        if (it->second.state == ImportTitleContextState::RESUMABLE ||
            it->second.state == ImportTitleContextState::WAITING_FOR_IMPORT ||
            it->second.state == ImportTitleContextState::NEEDS_CLEANUP) {
            if (am->importing_title) {
                if (am->importing_title->title_id == it->second.title_id &&
                    am->importing_title->media_type ==
                        static_cast<Service::FS::MediaType>(media_type)) {
                    am->importing_title.reset();
                }
            }
            it = am->import_title_contexts.erase(it);
        } else {
            it++;
        }
    }

    IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
    rb.Push(ResultSuccess);
}

void Module::Interface::QueryAvailableTitleDatabase(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    u8 media_type = rp.Pop<u8>();

    IPC::RequestBuilder rb = rp.MakeBuilder(2, 0);
    rb.Push(ResultSuccess); // No error
    rb.Push(true);

    LOG_WARNING(Service_AM, "(STUBBED) media_type={}", media_type);
}

void Module::Interface::GetPersonalizedTicketInfoList(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);

    struct AsyncData {
        u32 ticket_count;

        std::vector<TicketInfo> out;
        Kernel::MappedBuffer* out_buffer;
    };
    std::shared_ptr<AsyncData> async_data = std::make_shared<AsyncData>();
    async_data->ticket_count = rp.Pop<u32>();
    async_data->out_buffer = &rp.PopMappedBuffer();

    LOG_DEBUG(Service_AM, "called, ticket_count={}", async_data->ticket_count);

    // TODO(PabloMK7): Properly figure out how to detect personalized tickets.

    ctx.RunAsync(
        [this, async_data](Kernel::HLERequestContext& ctx) {
            u32 written = 0;
            std::scoped_lock lock(am->am_lists_mutex);
            for (auto it = am->am_ticket_list.begin();
                 it != am->am_ticket_list.end() && written < async_data->ticket_count; it++) {
                u64 title_id = it->first;
                u32 tid_high = static_cast<u32>(title_id << 32);
                if ((tid_high & 0x00048010) == 0x00040010 || (tid_high & 0x00048001) == 0x00048001)
                    continue;

                FileSys::Ticket ticket = GetTicket(title_id, it->second);
                if (ticket.LoadResult() != Loader::ResultStatus::Success || !ticket.IsPersonal())
                    continue;

                TicketInfo info = {};
                info.title_id = ticket.GetTitleID();
                info.ticket_id = ticket.GetTicketID();
                info.version = ticket.GetVersion();
                info.size = static_cast<u32>(ticket.GetSerializedSize());

                async_data->out.push_back(info);
                written++;
            }
            return 0;
        },
        [async_data](Kernel::HLERequestContext& ctx) {
            u32 written = 0;
            for (auto& info : async_data->out) {
                async_data->out_buffer->Write(&info, written * sizeof(TicketInfo),
                                              sizeof(TicketInfo));
                written++;
            }

            IPC::RequestBuilder rb(ctx, 2, 0);
            rb.Push(ResultSuccess); // No error
            rb.Push(written);
        },
        true);
}

void Module::Interface::GetNumImportTitleContextsFiltered(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);

    const FS::MediaType media_type = static_cast<Service::FS::MediaType>(rp.Pop<u8>());
    const u8 filter = rp.Pop<u8>();

    GetNumImportTitleContextsImpl(rp, media_type, (filter & (1 << 0)) != 0,
                                  (filter & (1 << 1)) != 0);

    LOG_WARNING(Service_AM, "(STUBBED) called, media_type={}, filter={}", media_type, filter);
}

void Module::Interface::GetImportTitleContextListFiltered(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);

    const u32 list_count = rp.Pop<u32>();
    [[maybe_unused]] const FS::MediaType media_type =
        static_cast<Service::FS::MediaType>(rp.Pop<u8>());
    const u8 filter = rp.Pop<u8>();

    GetImportTitleContextListImpl(rp, media_type, list_count, (filter & (1 << 0)) != 0,
                                  (filter & (1 << 1)) != 0);

    LOG_WARNING(Service_AM, "(STUBBED) called, media_type={}, filter={}", media_type, filter);
}

void Module::Interface::CheckContentRights(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    u64 tid = rp.Pop<u64>();
    u16 content_index = rp.Pop<u16>();

    bool has_ticket = false;
    FileSys::Ticket ticket;
    std::scoped_lock lock(am->am_lists_mutex);
    auto entries = am->am_ticket_list.find(tid);
    if (entries != am->am_ticket_list.end()) {
        ticket = GetTicket(tid, (*entries).second);
        if (ticket.LoadResult() == Loader::ResultStatus::Success) {
            has_ticket = true;
        }
    }

    bool has_rights = (!has_ticket || ticket.HasRights(content_index));

    IPC::RequestBuilder rb = rp.MakeBuilder(2, 0);
    rb.Push(ResultSuccess); // No error
    rb.Push(has_rights);

    LOG_DEBUG(Service_AM, "tid={:016x}, content_index={}", tid, content_index);
}

void Module::Interface::CheckContentRightsIgnorePlatform(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    u64 tid = rp.Pop<u64>();
    u16 content_index = rp.Pop<u16>();

    bool has_ticket = false;
    FileSys::Ticket ticket;
    std::scoped_lock lock(am->am_lists_mutex);
    auto entries = am->am_ticket_list.find(tid);
    if (entries != am->am_ticket_list.end()) {
        ticket = GetTicket(tid, (*entries).second);
        if (ticket.LoadResult() == Loader::ResultStatus::Success) {
            has_ticket = true;
        }
    }

    bool has_rights = (!has_ticket || ticket.HasRights(content_index));

    IPC::RequestBuilder rb = rp.MakeBuilder(2, 0);
    rb.Push(ResultSuccess); // No error
    rb.Push(has_rights);

    LOG_DEBUG(Service_AM, "tid={:016x}, content_index={}", tid, content_index);
}

/// Wraps all File operations to allow adding an offset to them.
class AMFileWrapper : public FileSys::FileBackend {
public:
    AMFileWrapper(std::shared_ptr<Service::FS::File> file, std::size_t offset, std::size_t size)
        : file(std::move(file)), file_offset(offset), file_size(size) {}

    ResultVal<std::size_t> Read(u64 offset, std::size_t length, u8* buffer) const override {
        return file->backend->Read(offset + file_offset, length, buffer);
    }

    ResultVal<std::size_t> Write(u64 offset, std::size_t length, bool flush, bool update_timestamp,
                                 const u8* buffer) override {
        return file->backend->Write(offset + file_offset, length, flush, update_timestamp, buffer);
    }

    u64 GetSize() const override {
        return file_size;
    }
    bool SetSize(u64 size) const override {
        return false;
    }
    bool Close() override {
        return false;
    }
    void Flush() const override {}

private:
    std::shared_ptr<Service::FS::File> file;
    std::size_t file_offset;
    std::size_t file_size;
};

ResultVal<std::unique_ptr<AMFileWrapper>> GetCiaFileFromSession(
    std::shared_ptr<Kernel::ClientSession> file_session) {
    // Step up the chain from ClientSession->ServerSession and then
    // cast to File. For AM on 3DS, invalid handles actually hang the system.

    if (file_session->parent == nullptr) {
        LOG_WARNING(Service_AM, "Invalid file handle!");
        return Kernel::ResultInvalidHandle;
    }

    std::shared_ptr<Kernel::ServerSession> server =
        Kernel::SharedFrom(file_session->parent->server);
    if (server == nullptr) {
        LOG_WARNING(Service_AM, "File handle ServerSession disconnected!");
        return Kernel::ResultSessionClosed;
    }

    if (server->hle_handler != nullptr) {
        auto file = std::dynamic_pointer_cast<Service::FS::File>(server->hle_handler);

        // TODO(shinyquagsire23): This requires RTTI, use service calls directly instead?
        if (file != nullptr) {
            // Grab the session file offset in case we were given a subfile opened with
            // File::OpenSubFile
            std::size_t offset = file->GetSessionFileOffset(server);
            std::size_t size = file->GetSessionFileSize(server);
            return std::make_unique<AMFileWrapper>(file, offset, size);
        }

        LOG_ERROR(Service_AM, "Failed to cast handle to FSFile!");
        return Kernel::ResultInvalidHandle;
    }

    // Probably the best bet if someone is LLEing the fs service is to just have them LLE AM
    // while they're at it, so not implemented.
    LOG_ERROR(Service_AM, "Given file handle does not have an HLE handler!");
    return Kernel::ResultNotImplemented;
}

template <typename T>
ResultVal<T*> GetFileBackendFromSession(std::shared_ptr<Kernel::ClientSession> file_session) {
    // Step up the chain from ClientSession->ServerSession and then
    // cast to file backend. For AM on 3DS, invalid handles actually hang the system.

    if (file_session->parent == nullptr) {
        LOG_WARNING(Service_AM, "Invalid file handle!");
        return Kernel::ResultInvalidHandle;
    }

    std::shared_ptr<Kernel::ServerSession> server =
        Kernel::SharedFrom(file_session->parent->server);
    if (server == nullptr) {
        LOG_WARNING(Service_AM, "File handle ServerSession disconnected!");
        return Kernel::ResultSessionClosed;
    }

    if (server->hle_handler != nullptr) {
        auto file = std::dynamic_pointer_cast<Service::FS::File>(server->hle_handler);

        // TODO(shinyquagsire23): This requires RTTI, use service calls directly instead?
        if (file != nullptr) {
            // Grab the session file offset in case we were given a subfile opened with
            // File::OpenSubFile
            auto backing_file = dynamic_cast<T*>(file->backend.get());

            if (!backing_file) {
                LOG_ERROR(Service_AM, "Failed to cast to file backend!");
                return Kernel::ResultInvalidHandle;
            }

            return backing_file;
        }

        LOG_ERROR(Service_AM, "Failed to cast handle to FSFile!");
        return Kernel::ResultInvalidHandle;
    }

    // Probably the best bet if someone is LLEing the fs service is to just have them LLE AM
    // while they're at it, so not implemented.
    LOG_ERROR(Service_AM, "Given file handle does not have an HLE handler!");
    return Kernel::ResultNotImplemented;
}

void Module::Interface::BeginImportProgram(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    auto media_type = static_cast<Service::FS::MediaType>(rp.Pop<u8>());
    if (DeferImport(am->system, rp)) {
        return;
    }

    if (!IsInstallableMediaType(media_type)) {
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(ResultInvalidMediaType);
        return;
    }

    if (am->cia_installing) {
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(Result(ErrCodes::InvalidImportState, ErrorModule::AM, ErrorSummary::InvalidState,
                       ErrorLevel::Permanent));
        return;
    }

    // Create our CIAFile handle for the app to write to, and while the app writes
    // Citra will store contents out to sdmc/nand
    const FileSys::Path cia_path = {};
    auto file = std::make_shared<Service::FS::File>(
        am->system.Kernel(), std::make_unique<CIAFile>(am->system, media_type), cia_path);

    am->cia_installing = true;

    IPC::RequestBuilder rb = rp.MakeBuilder(1, 2);
    rb.Push(ResultSuccess); // No error
    rb.PushCopyObjects(file->Connect());

    LOG_WARNING(Service_AM, "(STUBBED) media_type={}", media_type);
}

void Module::Interface::BeginImportProgramTemporarily(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    if (DeferImport(am->system, rp)) {
        return;
    }

    if (am->cia_installing) {
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(Result(ErrCodes::InvalidImportState, ErrorModule::AM, ErrorSummary::InvalidState,
                       ErrorLevel::Permanent));
        return;
    }

    // Note: This function should register the title in the temp_i.db database, but we can get away
    // with not doing that because we traverse the file system to detect installed titles.
    // Create our CIAFile handle for the app to write to, and while the app writes Citra will store
    // contents out to sdmc/nand
    const FileSys::Path cia_path = {};
    std::shared_ptr<Service::FS::File> file;
    {
        auto cia_file = std::make_unique<CIAFile>(am->system, FS::MediaType::NAND);

        AuthorizeCIAFileDecryption(cia_file.get(), ctx);

        file =
            std::make_shared<Service::FS::File>(am->system.Kernel(), std::move(cia_file), cia_path);
    }
    am->cia_installing = true;

    IPC::RequestBuilder rb = rp.MakeBuilder(1, 2);
    rb.Push(ResultSuccess); // No error
    rb.PushCopyObjects(file->Connect());

    LOG_WARNING(Service_AM, "(STUBBED)");
}

void Module::Interface::CancelImportProgram(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const auto cia = rp.PopObject<Kernel::ClientSession>();
    if (DeferImport(am->system, rp)) {
        return;
    }

    LOG_DEBUG(Service_AM, "");

    auto cia_file = GetFileBackendFromSession<CIAFile>(cia);
    if (cia_file.Succeeded()) {
        cia_file.Unwrap()->Cancel();
    }

    am->cia_installing = false;
    IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
    rb.Push(ResultSuccess);
}

void Module::Interface::EndImportProgram(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const auto cia = rp.PopObject<Kernel::ClientSession>();
    if (DeferImport(am->system, rp)) {
        return;
    }

    LOG_DEBUG(Service_AM, "");

    auto cia_file = GetFileBackendFromSession<CIAFile>(cia);
    if (cia_file.Succeeded()) {
        cia_file.Unwrap()->Close();
    }

    am->ScanForAllTitles();

    am->cia_installing = false;
    IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
    rb.Push(ResultSuccess);
}

void Module::Interface::EndImportProgramWithoutCommit(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const auto cia = rp.PopObject<Kernel::ClientSession>();
    if (DeferImport(am->system, rp)) {
        return;
    }

    auto cia_file = GetFileBackendFromSession<CIAFile>(cia);
    if (cia_file.Succeeded()) {
        cia_file.Unwrap()->Close();
    }

    // Note: This function is basically a no-op for us since we don't use title.db or ticket.db
    // files to keep track of installed titles.
    am->ScanForAllTitles();

    am->cia_installing = false;
    IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
    rb.Push(ResultSuccess);

    LOG_WARNING(Service_AM, "(STUBBED)");
}

void Module::Interface::CommitImportPrograms(Kernel::HLERequestContext& ctx) {
    CommitImportTitlesImpl(ctx, false, false);
}

void Module::Interface::GetProgramInfoFromCia(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    [[maybe_unused]] const auto media_type = static_cast<FS::MediaType>(rp.Pop<u8>());
    auto cia = rp.PopObject<Kernel::ClientSession>();

    LOG_DEBUG(Service_AM, "");

    auto file_res = GetCiaFileFromSession(cia);
    if (!file_res.Succeeded()) {
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(file_res.Code());
        return;
    }

    FileSys::CIAContainer container;
    if (container.Load(*file_res.Unwrap()) != Loader::ResultStatus::Success) {
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(Result(ErrCodes::InvalidCIAHeader, ErrorModule::AM, ErrorSummary::InvalidArgument,
                       ErrorLevel::Permanent));
        return;
    }

    const FileSys::TitleMetadata& tmd = container.GetTitleMetadata();
    TitleInfo title_info = {};
    container.Print();

    // TODO(shinyquagsire23): Sizes allegedly depend on the mediatype, and will double
    // on some mediatypes. Since this is more of a required install size we'll report
    // what Citra needs, but it would be good to be more accurate here.
    title_info.tid = tmd.GetTitleID();
    title_info.size = tmd.GetContentSizeByIndex(FileSys::TMDContentIndex::Main);
    title_info.version = tmd.GetTitleVersion();
    title_info.type = tmd.GetTitleType();

    IPC::RequestBuilder rb = rp.MakeBuilder(7, 0);
    rb.Push(ResultSuccess);
    rb.PushRaw<TitleInfo>(title_info);
}

void Module::Interface::GetSystemMenuDataFromCia(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    auto cia = rp.PopObject<Kernel::ClientSession>();
    auto& output_buffer = rp.PopMappedBuffer();

    LOG_DEBUG(Service_AM, "");

    auto file_res = GetCiaFileFromSession(cia);
    if (!file_res.Succeeded()) {
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 2);
        rb.Push(file_res.Code());
        rb.PushMappedBuffer(output_buffer);
        return;
    }

    std::size_t output_buffer_size = std::min(output_buffer.GetSize(), sizeof(Loader::SMDH));

    auto file = std::move(file_res.Unwrap());
    FileSys::CIAContainer container;
    if (container.Load(*file) != Loader::ResultStatus::Success) {
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 2);
        rb.Push(Result(ErrCodes::InvalidCIAHeader, ErrorModule::AM, ErrorSummary::InvalidArgument,
                       ErrorLevel::Permanent));
        rb.PushMappedBuffer(output_buffer);
        return;
    }
    std::vector<u8> temp(output_buffer_size);

    //  Read from the Meta offset + 0x400 for the 0x36C0-large SMDH
    auto read_result = file->Read(container.GetMetadataOffset() + FileSys::CIA_METADATA_SIZE,
                                  temp.size(), temp.data());
    if (read_result.Failed() || *read_result != temp.size()) {
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 2);
        rb.Push(Result(ErrCodes::InvalidCIAHeader, ErrorModule::AM, ErrorSummary::InvalidArgument,
                       ErrorLevel::Permanent));
        rb.PushMappedBuffer(output_buffer);
        return;
    }

    output_buffer.Write(temp.data(), 0, temp.size());

    IPC::RequestBuilder rb = rp.MakeBuilder(1, 2);
    rb.Push(ResultSuccess);
    rb.PushMappedBuffer(output_buffer);
}

void Module::Interface::GetDependencyListFromCia(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    auto cia = rp.PopObject<Kernel::ClientSession>();

    LOG_DEBUG(Service_AM, "");

    auto file_res = GetCiaFileFromSession(cia);
    if (!file_res.Succeeded()) {
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(file_res.Code());
        return;
    }

    FileSys::CIAContainer container;
    if (container.Load(*file_res.Unwrap()) != Loader::ResultStatus::Success) {
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(Result(ErrCodes::InvalidCIAHeader, ErrorModule::AM, ErrorSummary::InvalidArgument,
                       ErrorLevel::Permanent));
        return;
    }

    std::vector<u8> buffer(FileSys::CIA_DEPENDENCY_SIZE);
    std::memcpy(buffer.data(), container.GetDependencies().data(), buffer.size());

    IPC::RequestBuilder rb = rp.MakeBuilder(1, 2);
    rb.Push(ResultSuccess);
    rb.PushStaticBuffer(std::move(buffer), 0);
}

void Module::Interface::GetTransferSizeFromCia(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    auto cia = rp.PopObject<Kernel::ClientSession>();

    LOG_DEBUG(Service_AM, "");

    auto file_res = GetCiaFileFromSession(cia);
    if (!file_res.Succeeded()) {
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(file_res.Code());
        return;
    }

    FileSys::CIAContainer container;
    if (container.Load(*file_res.Unwrap()) != Loader::ResultStatus::Success) {
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(Result(ErrCodes::InvalidCIAHeader, ErrorModule::AM, ErrorSummary::InvalidArgument,
                       ErrorLevel::Permanent));
        return;
    }

    IPC::RequestBuilder rb = rp.MakeBuilder(3, 0);
    rb.Push(ResultSuccess);
    rb.Push(container.GetMetadataOffset());
}

void Module::Interface::GetCoreVersionFromCia(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    auto cia = rp.PopObject<Kernel::ClientSession>();

    LOG_DEBUG(Service_AM, "");

    auto file_res = GetCiaFileFromSession(cia);
    if (!file_res.Succeeded()) {
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(file_res.Code());
        return;
    }

    FileSys::CIAContainer container;
    if (container.Load(*file_res.Unwrap()) != Loader::ResultStatus::Success) {
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(Result(ErrCodes::InvalidCIAHeader, ErrorModule::AM, ErrorSummary::InvalidArgument,
                       ErrorLevel::Permanent));
        return;
    }

    IPC::RequestBuilder rb = rp.MakeBuilder(2, 0);
    rb.Push(ResultSuccess);
    rb.Push(container.GetCoreVersion());
}

void Module::Interface::GetRequiredSizeFromCia(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    [[maybe_unused]] const auto media_type = static_cast<FS::MediaType>(rp.Pop<u8>());
    auto cia = rp.PopObject<Kernel::ClientSession>();

    LOG_DEBUG(Service_AM, "");

    auto file_res = GetCiaFileFromSession(cia);
    if (!file_res.Succeeded()) {
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(file_res.Code());
        return;
    }

    FileSys::CIAContainer container;
    if (container.Load(*file_res.Unwrap()) != Loader::ResultStatus::Success) {
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(Result(ErrCodes::InvalidCIAHeader, ErrorModule::AM, ErrorSummary::InvalidArgument,
                       ErrorLevel::Permanent));
        return;
    }

    // TODO(shinyquagsire23): Sizes allegedly depend on the mediatype, and will double
    // on some mediatypes. Since this is more of a required install size we'll report
    // what Citra needs, but it would be good to be more accurate here.
    IPC::RequestBuilder rb = rp.MakeBuilder(3, 0);
    rb.Push(ResultSuccess);
    rb.Push(container.GetTitleMetadata().GetContentSizeByIndex(FileSys::TMDContentIndex::Main));
}

void Module::Interface::CommitImportProgramsAndUpdateFirmwareAuto(Kernel::HLERequestContext& ctx) {
    CommitImportTitlesImpl(ctx, true, false);
}

void Module::Interface::CommitImportTitlesImpl(Kernel::HLERequestContext& ctx,
                                               bool is_update_firm_auto, bool is_titles) {
    IPC::RequestParser rp(ctx);
    const auto media_type = static_cast<FS::MediaType>(rp.Pop<u8>());
    [[maybe_unused]] u32 count = rp.Pop<u32>();
    bool cleanup = rp.Pop<bool>();

    LOG_WARNING(Service_AM, "(STUBBED) update_firm_auto={} is_titles={} cleanup={}",
                is_update_firm_auto, is_titles, cleanup);

    auto& title_id_buf = rp.PopMappedBuffer();

    if (media_type >= FS::MediaType::Count) {
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(ResultInvalidMediaType);
        return;
    }

    std::vector<u64> title_ids(title_id_buf.GetSize() / sizeof(u64));
    title_id_buf.Read(title_ids.data(), 0, title_ids.size() * sizeof(u64));

    for (auto& key_value : am->import_content_contexts) {
        if (std::find(title_ids.begin(), title_ids.end(), key_value.first) != title_ids.end() &&
            key_value.second.state == ImportTitleContextState::WAITING_FOR_COMMIT) {
            key_value.second.state = ImportTitleContextState::NEEDS_CLEANUP;
        }
    }

    for (auto tid : title_ids) {
        auto it = am->import_title_contexts.find(tid);
        if (it != am->import_title_contexts.end() &&
            it->second.state == ImportTitleContextState::WAITING_FOR_COMMIT) {
            it->second.state = ImportTitleContextState::NEEDS_CLEANUP;
        }
    }

    if (cleanup) {
        for (auto it = am->import_content_contexts.begin();
             it != am->import_content_contexts.end();) {
            if (it->second.state == ImportTitleContextState::RESUMABLE ||
                it->second.state == ImportTitleContextState::WAITING_FOR_IMPORT ||
                it->second.state == ImportTitleContextState::NEEDS_CLEANUP) {
                it = am->import_content_contexts.erase(it);
            } else {
                it++;
            }
        }

        for (auto it = am->import_title_contexts.begin(); it != am->import_title_contexts.end();) {
            if (it->second.state == ImportTitleContextState::RESUMABLE ||
                it->second.state == ImportTitleContextState::WAITING_FOR_IMPORT ||
                it->second.state == ImportTitleContextState::NEEDS_CLEANUP) {
                it = am->import_title_contexts.erase(it);
            } else {
                it++;
            }
        }
    }

    am->ScanForTitles(media_type);

    IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
    rb.Push(ResultSuccess);
}

Result UninstallProgram(const FS::MediaType media_type, const u64 title_id) {
    if (!IsInstallableMediaType(media_type)) {
        return ResultInvalidMediaType;
    }
    // Use the content folder so we don't delete the user's save data.
    const auto path = GetTitlePath(media_type, title_id) + "content/";
    if (!FileUtil::Exists(path)) {
        return {ErrorDescription::NotFound, ErrorModule::AM, ErrorSummary::InvalidState,
                ErrorLevel::Permanent};
    }
    if (!FileUtil::DeleteDirRecursively(path)) {
        // TODO: Determine the right error code for this.
        return {ErrorDescription::NotFound, ErrorModule::AM, ErrorSummary::InvalidState,
                ErrorLevel::Permanent};
    }
    return ResultSuccess;
}

void Module::Interface::DeleteProgram(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const auto media_type = rp.PopEnum<FS::MediaType>();
    const auto title_id = rp.Pop<u64>();

    LOG_INFO(Service_AM, "called, title={:016x}", title_id);

    IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
    if (DeferSystemSaveWrite(am->system)) {
        rb.Push(ResultSuccess);
        return;
    }
    const auto result = UninstallProgram(media_type, title_id);
    am->ScanForAllTitles();
    rb.Push(result);
}

void Module::Interface::GetSystemUpdaterMutex(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);

    LOG_DEBUG(Service_AM, "");

    IPC::RequestBuilder rb = rp.MakeBuilder(1, 2);
    rb.Push(ResultSuccess);
    rb.PushCopyObjects(am->system_updater_mutex);
}

void Module::Interface::GetMetaSizeFromCia(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    auto cia = rp.PopObject<Kernel::ClientSession>();

    LOG_DEBUG(Service_AM, "");

    auto file_res = GetCiaFileFromSession(cia);
    if (!file_res.Succeeded()) {
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(file_res.Code());
        return;
    }

    FileSys::CIAContainer container;
    if (container.Load(*file_res.Unwrap()) != Loader::ResultStatus::Success) {

        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(Result(ErrCodes::InvalidCIAHeader, ErrorModule::AM, ErrorSummary::InvalidArgument,
                       ErrorLevel::Permanent));
        return;
    }

    IPC::RequestBuilder rb = rp.MakeBuilder(2, 0);
    rb.Push(ResultSuccess);
    rb.Push(container.GetMetadataSize());
}

void Module::Interface::GetMetaDataFromCia(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);

    u32 output_size = rp.Pop<u32>();
    auto cia = rp.PopObject<Kernel::ClientSession>();
    auto& output_buffer = rp.PopMappedBuffer();

    LOG_DEBUG(Service_AM, "");

    auto file_res = GetCiaFileFromSession(cia);
    if (!file_res.Succeeded()) {
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 2);
        rb.Push(file_res.Code());
        rb.PushMappedBuffer(output_buffer);
        return;
    }
    // Don't write beyond the actual static buffer size.
    output_size = std::min(static_cast<u32>(output_buffer.GetSize()), output_size);

    auto file = std::move(file_res.Unwrap());
    FileSys::CIAContainer container;
    if (container.Load(*file) != Loader::ResultStatus::Success) {
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 2);
        rb.Push(Result(ErrCodes::InvalidCIAHeader, ErrorModule::AM, ErrorSummary::InvalidArgument,
                       ErrorLevel::Permanent));
        rb.PushMappedBuffer(output_buffer);
        return;
    }

    //  Read from the Meta offset for the specified size
    std::vector<u8> temp(output_size);
    auto read_result = file->Read(container.GetMetadataOffset(), output_size, temp.data());
    if (read_result.Failed() || *read_result != output_size) {
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(Result(ErrCodes::InvalidCIAHeader, ErrorModule::AM, ErrorSummary::InvalidArgument,
                       ErrorLevel::Permanent));
        return;
    }

    output_buffer.Write(temp.data(), 0, output_size);
    IPC::RequestBuilder rb = rp.MakeBuilder(1, 2);
    rb.Push(ResultSuccess);
    rb.PushMappedBuffer(output_buffer);
}

void Module::Interface::BeginImportTicket(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    if (DeferImport(am->system, rp)) {
        return;
    }

    LOG_DEBUG(Service_AM, "");

    // Create our TicketFile handle for the app to write to
    auto file = std::make_shared<Service::FS::File>(
        am->system.Kernel(), std::make_unique<TicketFile>(), FileSys::Path{});

    IPC::RequestBuilder rb = rp.MakeBuilder(1, 2);
    rb.Push(ResultSuccess); // No error
    rb.PushCopyObjects(file->Connect());
}

void Module::Interface::EndImportTicket(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const auto ticket = rp.PopObject<Kernel::ClientSession>();
    if (DeferImport(am->system, rp)) {
        return;
    }

    auto ticket_file = GetFileBackendFromSession<TicketFile>(ticket);
    if (ticket_file.Succeeded()) {
        struct AsyncData {
            std::vector<u8> ticket_data;
            bool do_signature_checks;

            Result res{0};
        };
        std::shared_ptr<AsyncData> async_data = std::make_shared<AsyncData>();
        // The ticket file can still be written to or closed while the ticket is being
        // installed, so work on a copy of its data.
        async_data->ticket_data = ticket_file.Unwrap()->GetData();
        async_data->do_signature_checks = IsCallerAuthorizedToDecrypt(ctx);

        ctx.RunAsync(
            [this, async_data](Kernel::HLERequestContext& ctx) {
                auto commit_result =
                    TicketFile::Commit(async_data->ticket_data, async_data->do_signature_checks);
                if (commit_result.Failed()) {
                    async_data->res = commit_result.Code();
                    return 0;
                }
                const auto [title_id, ticket_id] = commit_result.Unwrap();

                std::scoped_lock lock(am->am_lists_mutex);
                am->am_ticket_list.insert(std::make_pair(title_id, ticket_id));

                LOG_DEBUG(Service_AM, "EndImportTicket: title_id={:016X} ticket_id={:016X}",
                          title_id, ticket_id);
                return 0;
            },
            [async_data](Kernel::HLERequestContext& ctx) {
                IPC::RequestBuilder rb(ctx, 1, 0);
                rb.Push(async_data->res);
            },
            true);
    } else {
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(ticket_file.Code());
    }
}

void Module::Interface::BeginImportTitle(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const auto media_type = static_cast<FS::MediaType>(rp.Pop<u8>());
    const u64 title_id = rp.Pop<u64>();
    [[maybe_unused]] const u8 database = rp.Pop<u8>();
    if (DeferImport(am->system, rp)) {
        return;
    }

    LOG_DEBUG(Service_AM, "title_id={:016X} media_type={:016X}", title_id, media_type);

    IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);

    if (!IsInstallableMediaType(media_type)) {
        rb.Push(ResultInvalidMediaType);
        return;
    }

    am->importing_title =
        std::make_shared<CurrentImportingTitle>(Core::System::GetInstance(), title_id, media_type);

    std::scoped_lock lock(am->am_lists_mutex);
    const bool do_signature_checks = IsCallerAuthorizedToDecrypt(ctx);
    std::optional<FileSys::Ticket> ticket;
    Result check_result = ResultUnknown;
    const auto range = am->am_ticket_list.equal_range(title_id);
    for (auto it = range.first; it != range.second && !ticket; it++) {
        FileSys::Ticket candidate;
        if (candidate.Load(title_id, it->second) != Loader::ResultStatus::Success) {
            continue;
        }
        if (do_signature_checks) {
            // On hardware, the ticket is checked again whenever it is used. A title can
            // have several tickets (for example, one installed earlier from a CIA), so
            // here we iterate all tickets and use the one that verifies.
            check_result = VerifyTicket(candidate);
            if (check_result.IsError()) {
                LOG_WARNING(Service_AM, "Installed ticket {:016X} of {:016X} does not verify",
                            it->second, title_id);
                continue;
            }
        }
        ticket = std::move(candidate);
    }
    if (!ticket) {
        // No valid ticket is installed
        rb.Push(do_signature_checks ? check_result : ResultUnknown);
        return;
    }

    Result res = am->importing_title->cia_file.ProvideTicket(*ticket);
    if (res.IsError()) {
        // Failed to load ticket
        rb.Push(res);
        return;
    }

    AuthorizeCIAFileDecryption(&am->importing_title->cia_file, ctx);

    rb.Push(ResultSuccess);
}

void Module::Interface::StopImportTitle(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);

    if (!am->importing_title) {
        // Not importing a title
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(ResultUnknown);
        return;
    }

    auto it = am->import_title_contexts.find(am->importing_title->title_id);
    if (it != am->import_title_contexts.end()) {
        it->second.state = ImportTitleContextState::RESUMABLE;
    }

    IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
    rb.Push(ResultSuccess);

    LOG_WARNING(Service_AM, "(STUBBED)");
}

void Module::Interface::ResumeImportTitle(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);

    const auto media_type = static_cast<FS::MediaType>(rp.Pop<u8>());
    const u64 title_id = rp.Pop<u64>();

    if (!am->importing_title || am->importing_title->title_id != title_id ||
        am->importing_title->media_type != media_type) {
        // Not importing a title
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(ResultUnknown);
        return;
    }

    auto it = am->import_title_contexts.find(am->importing_title->title_id);
    if (it == am->import_title_contexts.end() ||
        it->second.state != ImportTitleContextState::RESUMABLE) {
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(ResultUnknown);
        return;
    }

    it->second.state = ImportTitleContextState::WAITING_FOR_IMPORT;

    IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
    rb.Push(ResultSuccess);

    LOG_WARNING(Service_AM, "(STUBBED) title_id={:016X}", title_id);
}

void Module::Interface::CancelImportTitle(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    if (DeferImport(am->system, rp)) {
        return;
    }

    if (!am->importing_title) {
        // Not importing a title
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(ResultUnknown);
        return;
    }

    auto it = am->import_title_contexts.find(am->importing_title->title_id);
    if (it != am->import_title_contexts.end()) {
        it->second.state = ImportTitleContextState::DELETING;
    }

    am->importing_title.reset();

    IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
    rb.Push(ResultSuccess);
}

void Module::Interface::EndImportTitle(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    if (DeferImport(am->system, rp)) {
        return;
    }

    LOG_DEBUG(Service_AM, "");

    if (!am->importing_title) {
        // Not importing a title
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(ResultUnknown);
        return;
    }

    auto it = am->import_title_contexts.find(am->importing_title->title_id);
    if (it != am->import_title_contexts.end()) {
        it->second.state = ImportTitleContextState::WAITING_FOR_COMMIT;
    }

    am->importing_title->cia_file.SetDone();
    am->importing_title.reset();

    IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
    rb.Push(ResultSuccess);
}

void Module::Interface::CommitImportTitles(Kernel::HLERequestContext& ctx) {
    CommitImportTitlesImpl(ctx, false, true);
}

void Module::Interface::BeginImportTmd(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);

    LOG_DEBUG(Service_AM, "");

    if (!am->importing_title) {
        // Not importing a title
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(ResultUnknown);
        return;
    }

    // Create our TMD handle for the app to write to
    auto file = std::make_shared<Service::FS::File>(
        am->system.Kernel(), std::make_unique<TMDFile>(am->importing_title), FileSys::Path{});

    IPC::RequestBuilder rb = rp.MakeBuilder(1, 2);
    rb.Push(ResultSuccess); // No error
    rb.PushCopyObjects(file->Connect());
}

void Module::Interface::EndImportTmd(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const bool create_context = rp.Pop<bool>();
    const auto tmd = rp.PopObject<Kernel::ClientSession>();
    if (DeferImport(am->system, rp)) {
        return;
    }

    LOG_DEBUG(Service_AM, "");

    if (!am->importing_title) {
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(Result(ErrCodes::InvalidImportState, ErrorModule::AM, ErrorSummary::InvalidState,
                       ErrorLevel::Permanent));
        return;
    }

    auto tmd_file = GetFileBackendFromSession<TMDFile>(tmd);
    if (tmd_file.Succeeded()) {
        if (tmd_file.Unwrap()->GetImportingTitle() != am->importing_title ||
            am->importing_title->tmd_import_pending) {
            IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
            rb.Push(Result(ErrCodes::InvalidImportState, ErrorModule::AM,
                           ErrorSummary::InvalidState, ErrorLevel::Permanent));
            return;
        }

        struct AsyncData {
            std::shared_ptr<CurrentImportingTitle> importing_title;
            Service::FS::MediaType media_type;
            bool is_update;
            std::vector<u8> tmd_data;
            [[maybe_unused]] bool create_context;
            bool do_signature_checks;

            CIAFile::PreparedTitleMetadata prepared;
        };
        std::shared_ptr<AsyncData> async_data = std::make_shared<AsyncData>();
        async_data->importing_title = am->importing_title;
        async_data->media_type = am->importing_title->media_type;
        async_data->is_update = am->importing_title->cia_file.IsUpdate();
        async_data->tmd_data = tmd_file.Unwrap()->GetData();
        async_data->create_context = create_context;
        async_data->do_signature_checks = am->importing_title->cia_file.SignatureChecksEnabed();

        // Saving the TMD and preparing the content folders is done asynchronously, as it
        // involves host file system operations. The importing title is only modified in the
        // result function, which runs on the emulation thread. Until then, other requests
        // that depend on the TMD are rejected.
        async_data->importing_title->tmd_import_pending = true;
        ctx.RunAsync(
            [async_data](Kernel::HLERequestContext& ctx) {
                async_data->prepared = CIAFile::PrepareTitleMetadata(
                    async_data->media_type, async_data->is_update, async_data->tmd_data, 0,
                    async_data->do_signature_checks);
                return 0;
            },
            [this, async_data](Kernel::HLERequestContext& ctx) {
                const auto& importing_title = async_data->importing_title;
                importing_title->tmd_import_pending = false;

                IPC::RequestBuilder rb(ctx, 1, 0);

                // The import may have been cancelled or replaced in the meantime.
                if (am->importing_title != importing_title) {
                    rb.Push(Result(ErrCodes::InvalidImportState, ErrorModule::AM,
                                   ErrorSummary::InvalidState, ErrorLevel::Permanent));
                    return;
                }

                const Result res =
                    importing_title->cia_file.ApplyTitleMetadata(std::move(async_data->prepared))
                        .result;
                rb.Push(res);

                if (res.IsSuccess()) {
                    importing_title->tmd_provided = true;
                    const FileSys::TitleMetadata& tmd_info = importing_title->cia_file.GetTMD();

                    ImportTitleContext& context = am->import_title_contexts[tmd_info.GetTitleID()];
                    context.title_id = tmd_info.GetTitleID();
                    context.version = tmd_info.GetTitleVersion();
                    context.type = 0;
                    context.state = ImportTitleContextState::WAITING_FOR_IMPORT;
                    context.size = 0;
                    for (size_t i = 0; i < tmd_info.GetContentCount(); i++) {
                        if (tmd_info.GetContentOptional(i)) {
                            continue;
                        }
                        ImportContentContext content_context{};
                        content_context.content_id = tmd_info.GetContentIDByIndex(i);
                        content_context.index = static_cast<u16>(i);
                        content_context.state = ImportTitleContextState::WAITING_FOR_IMPORT;
                        content_context.size = tmd_info.GetContentSizeByIndex(i);
                        content_context.current_size = 0;
                        am->import_content_contexts.insert(
                            std::make_pair(context.title_id, content_context));

                        context.size += content_context.size;
                    }
                }
            },
            true);

    } else {
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(tmd_file.Code());
        return;
    }
}

void Module::Interface::CreateImportContentContexts(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const u32 content_count = rp.Pop<u32>();
    auto content_buf = rp.PopMappedBuffer();

    LOG_DEBUG(Service_AM, "");

    if (!am->importing_title) {
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(Result(ErrCodes::InvalidImportState, ErrorModule::AM, ErrorSummary::InvalidState,
                       ErrorLevel::Permanent));
        return;
    }

    if (static_cast<std::size_t>(content_count) * sizeof(u16) > content_buf.GetSize()) {
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(Result(ErrorDescription::InvalidSize, ErrorModule::AM,
                       ErrorSummary::InvalidArgument, ErrorLevel::Usage));
        return;
    }

    struct AsyncData {
        std::vector<u16> content_indices;
        std::shared_ptr<CurrentImportingTitle> importing_title;
        Service::FS::MediaType media_type;
        u64 title_id;
        bool is_update;
        bool load_tmd;
        bool do_signature_checks;

        std::optional<CIAFile::PreparedTitleMetadata> prepared;
        Result res{0};
    };
    std::shared_ptr<AsyncData> async_data = std::make_shared<AsyncData>();
    async_data->content_indices.resize(content_count);
    content_buf.Read(async_data->content_indices.data(), 0,
                     async_data->content_indices.size() * sizeof(u16));

    if (am->importing_title->tmd_import_pending) {
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(Result(ErrCodes::InvalidImportState, ErrorModule::AM, ErrorSummary::InvalidState,
                       ErrorLevel::Permanent));
        return;
    }

    async_data->importing_title = am->importing_title;
    async_data->media_type = am->importing_title->media_type;
    async_data->title_id = am->importing_title->title_id;
    async_data->is_update = am->importing_title->cia_file.IsUpdate();
    async_data->load_tmd = !am->importing_title->tmd_provided;
    async_data->do_signature_checks = am->importing_title->cia_file.SignatureChecksEnabed();
    if (async_data->load_tmd) {
        async_data->importing_title->tmd_import_pending = true;
    }

    ctx.RunAsync(
        [async_data](Kernel::HLERequestContext& ctx) {
            if (async_data->load_tmd) {
                std::string tmd_path =
                    GetTitleMetadataPath(async_data->media_type, async_data->title_id);
                FileSys::TitleMetadata tmd;
                if (tmd.Load(tmd_path) != Loader::ResultStatus::Success) {
                    LOG_ERROR(Service_AM, "Couldn't load TMD for title_id={:016X}, mediatype={}",
                              async_data->title_id, async_data->media_type);

                    async_data->res =
                        Result(0xFFFFFFFF); // TODO(PabloMK7): Find the right error code
                    return 0;
                }
                async_data->prepared = CIAFile::PrepareAdditionalContent(
                    async_data->media_type, async_data->is_update, std::move(tmd),
                    async_data->do_signature_checks);
            }
            return 0;
        },
        [this, async_data](Kernel::HLERequestContext& ctx) {
            if (async_data->load_tmd) {
                async_data->importing_title->tmd_import_pending = false;
            }

            IPC::RequestBuilder rb(ctx, 1, 0);
            if (async_data->res.IsError()) {
                rb.Push(async_data->res);
                return;
            }

            // The import may have been cancelled or replaced in the meantime.
            const auto& importing_title = async_data->importing_title;
            if (am->importing_title != importing_title) {
                rb.Push(Result(ErrCodes::InvalidImportState, ErrorModule::AM,
                               ErrorSummary::InvalidState, ErrorLevel::Permanent));
                return;
            }

            if (async_data->prepared && !importing_title->tmd_provided) {
                const Result res = importing_title->cia_file.ApplyAdditionalContent(
                    std::move(*async_data->prepared));
                if (res.IsError()) {
                    rb.Push(res);
                    return;
                }
                importing_title->tmd_provided = true;
            }
            const FileSys::TitleMetadata& tmd = importing_title->cia_file.GetTMD();
            for (size_t i = 0; i < async_data->content_indices.size(); i++) {
                u16 index = async_data->content_indices[i];
                if (index >= tmd.GetContentCount()) {
                    LOG_ERROR(Service_AM,
                              "Tried to create context for invalid index title_id={:016x} index={}",
                              importing_title->title_id, index);
                    rb.Push(Result(0xFFFFFFFF)); // TODO(PabloMK7): Find the right error code
                    return;
                }
                ImportContentContext content_context{};
                content_context.content_id = tmd.GetContentIDByIndex(index);
                content_context.index = static_cast<u16>(index);
                content_context.state = ImportTitleContextState::WAITING_FOR_IMPORT;
                content_context.size = tmd.GetContentSizeByIndex(index);
                content_context.current_size = 0;
                am->import_content_contexts.insert(
                    std::make_pair(importing_title->title_id, content_context));
            }
            rb.Push(ResultSuccess);
        },
        true);
}

void Module::Interface::BeginImportContent(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);

    const u16 content_index = rp.Pop<u16>();

    LOG_DEBUG(Service_AM, "content_index={}", static_cast<u32>(content_index));

    if (!am->importing_title) {
        // Not importing a title
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(ResultUnknown);
        return;
    }

    auto range = am->import_content_contexts.equal_range(am->importing_title->title_id);
    auto it = range.first;
    for (; it != range.second; it++)
        if (it->second.index == content_index)
            break;

    if (it == range.second) {
        // Index not found
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(ResultUnknown);
        return;
    }

    // Create our TMD handle for the app to write to
    auto file = std::make_shared<Service::FS::File>(
        am->system.Kernel(), std::make_unique<ContentFile>(am, am->importing_title, content_index),
        FileSys::Path{});

    IPC::RequestBuilder rb = rp.MakeBuilder(1, 2);
    rb.Push(ResultSuccess); // No error
    rb.PushCopyObjects(file->Connect());
}

void Module::Interface::ResumeImportContent(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);

    const u16 content_index = rp.Pop<u16>();

    LOG_DEBUG(Service_AM, "content_index={}", static_cast<u32>(content_index));

    if (!am->importing_title) {
        // Not importing a title
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(ResultUnknown);
        return;
    }

    auto range = am->import_content_contexts.equal_range(am->importing_title->title_id);
    auto it = range.first;
    for (; it != range.second; it++)
        if (it->second.index == content_index)
            break;

    if (it == range.second || it->second.state != ImportTitleContextState::RESUMABLE) {
        // Index not found
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(ResultUnknown);
        return;
    }

    it->second.state = ImportTitleContextState::WAITING_FOR_IMPORT;

    auto content_file = std::make_unique<ContentFile>(am, am->importing_title, content_index);
    content_file->SetWritten(it->second.current_size);

    // Create our TMD handle for the app to write to
    auto file = std::make_shared<Service::FS::File>(am->system.Kernel(), std::move(content_file),
                                                    FileSys::Path{});

    IPC::RequestBuilder rb = rp.MakeBuilder(3, 2);
    rb.Push(ResultSuccess); // No error
    rb.Push<u64>(it->second.current_size);
    rb.PushCopyObjects(file->Connect());
}

void Module::Interface::StopImportContent(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const auto content = rp.PopObject<Kernel::ClientSession>();
    IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);

    LOG_DEBUG(Service_AM, "");

    if (!am->importing_title) {
        // Not importing a title
        rb.Push(ResultUnknown);
        return;
    }

    auto content_file = GetFileBackendFromSession<ContentFile>(content);
    if (content_file.Failed()) {
        rb.Push(content_file.Code());
        return;
    }

    if (auto context = content_file.Unwrap()->GetImportContext()) {
        context->state = ImportTitleContextState::RESUMABLE;
    }

    rb.Push(ResultSuccess);
}

void Module::Interface::CancelImportContent(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const auto content = rp.PopObject<Kernel::ClientSession>();
    IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);

    LOG_DEBUG(Service_AM, "");

    if (!am->importing_title) {
        // Not importing a title
        rb.Push(ResultUnknown);
        return;
    }

    auto content_file = GetFileBackendFromSession<ContentFile>(content);
    if (content_file.Failed()) {
        rb.Push(content_file.Code());
        return;
    }

    if (DeferSystemSaveWrite(am->system)) {
        rb.Push(ResultSuccess);
        return;
    }
    if (auto context = content_file.Unwrap()->GetImportContext()) {
        context->state = ImportTitleContextState::DELETING;
    }
    content_file.Unwrap()->Cancel(am->importing_title->media_type, am->importing_title->title_id);

    rb.Push(ResultSuccess);
}

void Module::Interface::EndImportContent(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const auto content = rp.PopObject<Kernel::ClientSession>();
    IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);

    LOG_DEBUG(Service_AM, "");

    if (!am->importing_title) {
        // Not importing a title
        rb.Push(ResultUnknown);
        return;
    }

    auto content_file = GetFileBackendFromSession<ContentFile>(content);
    if (content_file.Failed()) {
        rb.Push(content_file.Code());
        return;
    }

    if (DeferSystemSaveWrite(am->system)) {
        rb.Push(ResultSuccess);
        return;
    }
    auto& cia_file = am->importing_title->cia_file;
    if (cia_file.SignatureChecksEnabed()) {
        const Result verify_result = cia_file.VerifyContent(content_file.Unwrap()->GetIndex());
        if (verify_result.IsError()) {
            if (auto context = content_file.Unwrap()->GetImportContext()) {
                context->state = ImportTitleContextState::DELETING;
            }
            content_file.Unwrap()->Cancel(am->importing_title->media_type,
                                          am->importing_title->title_id);
            rb.Push(verify_result);
            return;
        }
    }

    if (auto context = content_file.Unwrap()->GetImportContext()) {
        context->state = ImportTitleContextState::WAITING_FOR_COMMIT;
    }

    rb.Push(ResultSuccess);
}

void Module::Interface::GetNumCurrentImportContentContexts(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);

    if (!am->importing_title) {
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(Result(ErrCodes::InvalidImportState, ErrorModule::AM, ErrorSummary::InvalidState,
                       ErrorLevel::Permanent));
        return;
    }

    GetNumImportContentContextsImpl(rp, am->importing_title->title_id,
                                    am->importing_title->media_type);

    LOG_WARNING(Service_AM, "(STUBBED) title_id={:016X}", am->importing_title->title_id);
}

void Module::Interface::GetCurrentImportContentContextList(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);

    if (!am->importing_title) {
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(Result(ErrCodes::InvalidImportState, ErrorModule::AM, ErrorSummary::InvalidState,
                       ErrorLevel::Permanent));
        return;
    }

    const u32 list_count = rp.Pop<u32>();

    GetImportContentContextListImpl(rp, list_count, am->importing_title->title_id,
                                    am->importing_title->media_type);

    LOG_WARNING(Service_AM, "(STUBBED) title_id={:016X}", am->importing_title->title_id);
}

void Module::Interface::GetCurrentImportContentContexts(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);

    if (!am->importing_title) {
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(Result(ErrCodes::InvalidImportState, ErrorModule::AM, ErrorSummary::InvalidState,
                       ErrorLevel::Permanent));
        return;
    }

    const u32 list_count = rp.Pop<u32>();

    LOG_WARNING(Service_AM, "(STUBBED) title_id={:016X}", am->importing_title->title_id);

    GetImportContentContextsImpl(rp, list_count, am->importing_title->title_id,
                                 am->importing_title->media_type);
}

void Module::Interface::Sign(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    size_t signature_size = rp.Pop<u32>();
    size_t certificate_size = rp.Pop<u32>();
    u64 title_id = rp.Pop<u64>();
    size_t data_size = rp.Pop<u32>();

    auto& data_buf = rp.PopMappedBuffer();
    auto& signature_buf = rp.PopMappedBuffer();
    auto& certificate_buf = rp.PopMappedBuffer();

    LOG_DEBUG(Service_AM, "title_id={:016X}", title_id);

    std::vector<u8> data(data_size);
    data_buf.Read(data.data(), 0, data_size);

    FileSys::Certificate& ct_cert = HW::UniqueData::GetCTCert();
    if (!ct_cert.IsValid()) {
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(Result(ErrorDescription::NotFound, ErrorModule::AM, ErrorSummary::NotFound,
                       ErrorLevel::Permanent));
        return;
    }

    FileSys::Certificate ap_cert;
    std::string new_issuer_str =
        fmt::format("{}-{}", reinterpret_cast<const char*>(ct_cert.GetIssuer().data()),
                    reinterpret_cast<const char*>(ct_cert.GetName().data()));
    std::string new_name_str = fmt::format("AP{:016x}", title_id);

    std::array<u8, 0x40> new_issuer = {0};
    std::array<u8, 0x40> new_name = {0};
    memcpy(new_issuer.data(), new_issuer_str.data(), new_issuer_str.size());
    memcpy(new_name.data(), new_name_str.data(), new_name_str.size());

    ap_cert.BuildECC(ct_cert, new_issuer, new_name, 0);

    HW::ECC::Signature signature = ap_cert.Sign(data);
    std::vector<u8> certificate = ap_cert.Serialize();

    signature_buf.Write(signature.rs.data(), 0, std::min(signature_size, signature.rs.size()));
    certificate_buf.Write(certificate.data(), 0, std::min(certificate_size, certificate.size()));

    IPC::RequestBuilder rb = rp.MakeBuilder(2, 0);
    rb.Push(ResultSuccess);
    rb.Push(0);
}

template <class Archive>
void Module::serialize(Archive& ar, const unsigned int) {
    // None of the serialized fields below touch am_title_list or am_ticket_list, so do not
    // lock am_lists_mutex here (background title scans after LoadState would stall the emu thread).
    DEBUG_SERIALIZATION_POINT;
    ar & cia_installing;
    ar & force_old_device_id;
    ar & force_new_device_id;
    ar & system_updater_mutex;
}
SERIALIZE_IMPL(Module)

void Module::Interface::GetDeviceCert(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    [[maybe_unused]] u32 size = rp.Pop<u32>();
    auto buffer = rp.PopMappedBuffer();

    LOG_DEBUG(Service_AM, "");

    const auto& ct_cert = HW::UniqueData::GetCTCert();
    if (!ct_cert.IsValid()) {
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(Result(ErrorDescription::NotFound, ErrorModule::AM, ErrorSummary::NotFound,
                       ErrorLevel::Permanent));
        return;
    }

    auto ct_cert_bin = ct_cert.Serialize();

    buffer.Write(ct_cert_bin.data(), 0, std::min(ct_cert_bin.size(), buffer.GetSize()));
    IPC::RequestBuilder rb = rp.MakeBuilder(2, 2);
    rb.Push(ResultSuccess);
    rb.Push(0);
    rb.PushMappedBuffer(buffer);
}

void Module::Interface::ImportCertificates(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    std::array<u32, 4> sizes;
    for (auto& size : sizes) {
        size = rp.Pop<u32>();
    }
    std::vector<u8> data;
    std::array<Kernel::MappedBuffer*, 4> buffers;
    for (std::size_t i = 0; i < buffers.size(); i++) {
        buffers[i] = &rp.PopMappedBuffer();
        const std::size_t size = std::min<std::size_t>(sizes[i], buffers[i]->GetSize());
        const std::size_t start = data.size();
        data.resize(start + size);
        buffers[i]->Read(data.data() + start, 0, size);
    }

    LOG_DEBUG(Service_AM, "sizes={:#x} {:#x} {:#x} {:#x}", sizes[0], sizes[1], sizes[2], sizes[3]);

    IPC::RequestBuilder rb = rp.MakeBuilder(1, 8);
    rb.Push(DeferSystemSaveWrite(am->system) ? ResultSuccess : Service::AM::ImportCertificates(data));
    for (auto* buffer : buffers) {
        rb.PushMappedBuffer(*buffer);
    }
}

void Module::Interface::ImportCertificate(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const u32 size = rp.Pop<u32>();
    auto& buffer = rp.PopMappedBuffer();
    std::vector<u8> data(std::min<std::size_t>(size, buffer.GetSize()));
    buffer.Read(data.data(), 0, data.size());

    LOG_DEBUG(Service_AM, "size={:#x}", size);

    IPC::RequestBuilder rb = rp.MakeBuilder(1, 2);
    rb.Push(DeferSystemSaveWrite(am->system) ? ResultSuccess : Service::AM::ImportCertificates(data));
    rb.PushMappedBuffer(buffer);
}

void Module::Interface::CommitImportTitlesAndUpdateFirmwareAuto(Kernel::HLERequestContext& ctx) {
    CommitImportTitlesImpl(ctx, true, true);
}

void Module::Interface::DeleteTicketId(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    u64 title_id = rp.Pop<u64>();
    u64 ticket_id = rp.Pop<u64>();

    LOG_DEBUG(Service_AM, "title_id={:016X} ticket_id={}", title_id, ticket_id);

    IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
    std::scoped_lock lock(am->am_lists_mutex);
    auto range = am->am_ticket_list.equal_range(title_id);
    auto it = range.first;
    for (; it != range.second; it++) {
        if (it->second == ticket_id) {
            break;
        }
    }
    if (it == range.second) {
        rb.Push(Result(ErrorDescription::AlreadyDone, ErrorModule::AM, ErrorSummary::Success,
                       ErrorLevel::Success));
        return;
    }

    auto path = GetTicketPath(title_id, ticket_id);
    bool found = false;
    if (FileUtil::Exists(path)) {
        if (DeferSystemSaveWrite(am->system)) {
            rb.Push(ResultSuccess);
            return;
        }
        FileUtil::Delete(path);
        am->am_ticket_list.erase(it);
        found = true;
    }

    rb.Push(found ? ResultSuccess
                  : Result(ErrorDescription::NotFound, ErrorModule::AM, ErrorSummary::NotFound,
                           ErrorLevel::Permanent));
}

void Module::Interface::GetNumTicketIds(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    u64 title_id = rp.Pop<u64>();

    LOG_DEBUG(Service_AM, "title_id={:016X}", title_id);

    std::scoped_lock lock(am->am_lists_mutex);
    auto range = am->am_ticket_list.equal_range(title_id);
    u32 count = static_cast<u32>(std::distance(range.first, range.second));

    IPC::RequestBuilder rb = rp.MakeBuilder(2, 0);
    rb.Push(ResultSuccess);
    rb.Push(count);
}

void Module::Interface::GetTicketIdList(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const u32 list_count = rp.Pop<u32>();
    const u64 title_id = rp.Pop<u64>();
    [[maybe_unused]] const bool unk = rp.Pop<bool>();

    LOG_DEBUG(Service_AM, "title_id={:016X}", title_id);

    auto out_buf = rp.PopMappedBuffer();

    u32 index = 0;
    std::scoped_lock lock(am->am_lists_mutex);
    for (auto [it, rangeEnd] = am->am_ticket_list.equal_range(title_id);
         it != rangeEnd && index < list_count; index++, it++) {
        u64 ticket_id = it->second;
        out_buf.Write(&ticket_id, index * sizeof(u64), sizeof(u64));
    }

    IPC::RequestBuilder rb = rp.MakeBuilder(2, 0);
    rb.Push(ResultSuccess);
    rb.Push(index);
}

void Module::Interface::GetNumTicketsOfProgram(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    u64 title_id = rp.Pop<u64>();

    LOG_DEBUG(Service_AM, "title_id={:016X}", title_id);

    std::scoped_lock lock(am->am_lists_mutex);
    auto range = am->am_ticket_list.equal_range(title_id);
    u32 count = static_cast<u32>(std::distance(range.first, range.second));

    IPC::RequestBuilder rb = rp.MakeBuilder(2, 0);
    rb.Push(ResultSuccess);
    rb.Push(count);
}

void Module::Interface::ListTicketInfos(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    u32 ticket_count = rp.Pop<u32>();
    u64 title_id = rp.Pop<u64>();
    u32 skip = rp.Pop<u32>();
    auto& out_buffer = rp.PopMappedBuffer();

    LOG_DEBUG(Service_AM, "(STUBBED) called, ticket_count={}", ticket_count);

    std::scoped_lock lock(am->am_lists_mutex);
    auto range = am->am_ticket_list.equal_range(title_id);
    auto it = range.first;
    std::advance(it, std::min(static_cast<size_t>(skip),
                              static_cast<size_t>(std::distance(range.first, range.second))));

    u32 written = 0;
    for (; it != range.second && written < ticket_count; it++) {
        FileSys::Ticket ticket = GetTicket(title_id, it->second);
        if (ticket.LoadResult() != Loader::ResultStatus::Success)
            continue;

        TicketInfo info = {};
        info.title_id = ticket.GetTitleID();
        info.ticket_id = ticket.GetTicketID();
        info.version = ticket.GetVersion();
        info.size = static_cast<u32>(ticket.GetSerializedSize());

        out_buffer.Write(&info, written * sizeof(TicketInfo), sizeof(TicketInfo));
        written++;
    }

    IPC::RequestBuilder rb = rp.MakeBuilder(2, 0);
    rb.Push(ResultSuccess); // No error
    rb.Push(written);
}

void Module::Interface::GetNumCurrentContentInfos(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);

    LOG_DEBUG(Service_AM, "");

    if (!am->importing_title) {
        // Not importing a title
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(ResultUnknown);
        return;
    }

    IPC::RequestBuilder rb = rp.MakeBuilder(2, 0);
    rb.Push(ResultSuccess); // No error
    rb.Push(static_cast<u32>(am->importing_title->cia_file.GetTMD().GetContentCount()));
}

void Module::Interface::FindCurrentContentInfos(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);

    LOG_DEBUG(Service_AM, "");

    if (!am->importing_title) {
        // Not importing a title
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(ResultUnknown);
        return;
    }

    struct AsyncData {
        Service::FS::MediaType media_type;
        u64 title_id;
        std::set<u16> pending_indices;

        std::vector<ContentInfo> out_vec;
        Kernel::MappedBuffer* content_info_out;
        Result res{0};
    };
    auto async_data = std::make_shared<AsyncData>();
    const u32 content_count = rp.Pop<u32>();

    auto& content_requested_in = rp.PopMappedBuffer();
    std::vector<u16_le> content_requested(content_count);
    content_requested_in.Read(content_requested.data(), 0, content_count * sizeof(u16));
    async_data->content_info_out = &rp.PopMappedBuffer();

    async_data->media_type = am->importing_title->media_type;
    async_data->title_id = am->importing_title->title_id;
    async_data->pending_indices = am->GetPendingImportContentIndices(async_data->title_id);

    const FileSys::TitleMetadata& tmd = am->importing_title->cia_file.GetTMD();
    FileSys::Ticket& ticket = am->importing_title->cia_file.GetTicket();
    // Get info for each content index requested
    for (const u16 index : content_requested) {
        if (index >= tmd.GetContentCount()) {
            LOG_ERROR(Service_AM, "Attempted to get info for non-existent content index {:04x}.",
                      index);

            async_data->res = Result(0xFFFFFFFF);
            break;
        }

        ContentInfo content_info = {};
        content_info.index = index;
        content_info.type = tmd.GetContentTypeByIndex(index);
        content_info.content_id = tmd.GetContentIDByIndex(index);
        content_info.size = tmd.GetContentSizeByIndex(index);
        content_info.ownership = ticket.HasRights(index) ? OWNERSHIP_OWNED : 0;
        async_data->out_vec.push_back(content_info);
    }

    ctx.RunAsync(
        [async_data](Kernel::HLERequestContext& ctx) {
            if (async_data->res.IsError()) {
                return 0;
            }
            for (auto& content_info : async_data->out_vec) {
                const u16 index = content_info.index;
                if (FileUtil::Exists(
                        GetTitleContentPath(async_data->media_type, async_data->title_id, index)) &&
                    !async_data->pending_indices.contains(index)) {
                    content_info.ownership |= OWNERSHIP_DOWNLOADED;
                }
            }
            return 0;
        },
        [async_data](Kernel::HLERequestContext& ctx) {
            IPC::RequestBuilder rb(ctx, 1, 0);
            rb.Push(async_data->res);
            if (async_data->res.IsSuccess()) {
                async_data->content_info_out->Write(async_data->out_vec.data(), 0,
                                                    async_data->out_vec.size() *
                                                        sizeof(ContentInfo));
            }
        },
        true);
}

void Module::Interface::ListCurrentContentInfos(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);

    LOG_DEBUG(Service_AM, "");

    if (!am->importing_title) {
        // Not importing a title
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(ResultUnknown);
        return;
    }

    struct AsyncData {
        Service::FS::MediaType media_type;
        u64 title_id;
        std::set<u16> pending_indices;

        std::vector<ContentInfo> out_vec;
        Kernel::MappedBuffer* content_info_out;
        Result res{0};
    };
    auto async_data = std::make_shared<AsyncData>();
    const u32 content_count = rp.Pop<u32>();
    const u32 start_index = rp.Pop<u32>();

    async_data->content_info_out = &rp.PopMappedBuffer();

    async_data->media_type = am->importing_title->media_type;
    async_data->title_id = am->importing_title->title_id;
    async_data->pending_indices = am->GetPendingImportContentIndices(async_data->title_id);

    const FileSys::TitleMetadata& tmd = am->importing_title->cia_file.GetTMD();
    FileSys::Ticket& ticket = am->importing_title->cia_file.GetTicket();
    u32 end_index = std::min(start_index + content_count, static_cast<u32>(tmd.GetContentCount()));
    for (u32 i = start_index; i < end_index; i++) {
        ContentInfo content_info = {};
        content_info.index = static_cast<u16>(i);
        content_info.type = tmd.GetContentTypeByIndex(i);
        content_info.content_id = tmd.GetContentIDByIndex(i);
        content_info.size = tmd.GetContentSizeByIndex(i);
        content_info.ownership = ticket.HasRights(static_cast<u16>(i)) ? OWNERSHIP_OWNED : 0;
        async_data->out_vec.push_back(content_info);
    }

    ctx.RunAsync(
        [async_data](Kernel::HLERequestContext& ctx) {
            for (auto& content_info : async_data->out_vec) {
                const u16 index = content_info.index;
                if (FileUtil::Exists(
                        GetTitleContentPath(async_data->media_type, async_data->title_id, index)) &&
                    !async_data->pending_indices.contains(index)) {
                    content_info.ownership |= OWNERSHIP_DOWNLOADED;
                }
            }
            return 0;
        },
        [async_data](Kernel::HLERequestContext& ctx) {
            IPC::RequestBuilder rb(ctx, 2, 0);
            rb.Push(async_data->res);
            rb.Push(static_cast<u32>(async_data->out_vec.size()));
            if (async_data->res.IsSuccess()) {
                async_data->content_info_out->Write(async_data->out_vec.data(), 0,
                                                    async_data->out_vec.size() *
                                                        sizeof(ContentInfo));
            }
        },
        true);
}

void Module::Interface::CalculateContextRequiredSize(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);

    LOG_DEBUG(Service_AM, "");

    auto media_type = static_cast<Service::FS::MediaType>(rp.Pop<u8>());
    u64 title_id = rp.Pop<u64>();
    u32 content_count = rp.Pop<u32>();
    auto& content_requested_in = rp.PopMappedBuffer();

    std::vector<u16_le> content_requested(content_count);
    content_requested_in.Read(content_requested.data(), 0, content_count * sizeof(u16));

    std::string tmd_path = GetTitleMetadataPath(media_type, title_id);
    FileSys::TitleMetadata tmd;
    if (tmd.Load(tmd_path) != Loader::ResultStatus::Success) {
        LOG_ERROR(Service_AM, "Couldn't load TMD for title_id={:016X}, mediatype={}", title_id,
                  media_type);

        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push<u32>(-1); // TODO(PabloMK7): Find the right error code
        return;
    }
    u64 size_out = 0;
    // Get info for each content index requested
    for (std::size_t i = 0; i < content_count; i++) {
        if (content_requested[i] >= tmd.GetContentCount()) {
            LOG_ERROR(Service_AM, "Attempted to get info for non-existent content index {:04x}.",
                      content_requested[i]);

            IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
            rb.Push<u32>(-1); // TODO(PabloMK7): Find the right error code
            return;
        }
        if (!tmd.GetContentOptional(content_requested[i])) {
            LOG_ERROR(Service_AM, "Attempted to get info for non-optional content index {:04x}.",
                      content_requested[i]);

            IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
            rb.Push<u32>(-1); // TODO(PabloMK7): Find the right error code
            return;
        }

        size_out += tmd.GetContentSizeByIndex(content_requested[i]);
    }

    IPC::RequestBuilder rb = rp.MakeBuilder(3, 0);
    rb.Push(ResultSuccess);
    rb.Push<u64>(size_out);
}

void Module::Interface::UpdateImportContentContexts(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const u32 content_count = rp.Pop<u32>();
    auto content_buf = rp.PopMappedBuffer();

    std::vector<u16> content_indices(content_count);
    content_buf.Read(content_indices.data(), 0,
                     std::min(content_indices.size() * sizeof(u16), content_buf.GetSize()));

    IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
    rb.Push(ResultSuccess);

    LOG_WARNING(Service_AM, "(STUBBED)");
}

void Module::Interface::ExportTicketWrapped(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);

    const u32 ticket_buf_size = rp.Pop<u32>();
    const u32 keyiv_buf_size = rp.Pop<u32>();

    const u64 title_id = rp.Pop<u64>();
    const u64 ticket_id = rp.Pop<u64>();

    auto ticket_buf = rp.PopMappedBuffer();
    auto keyiv_buf = rp.PopMappedBuffer();

    LOG_DEBUG(Service_AM, "title_id={:016X} ticket_id={:016X}", title_id, ticket_id);

    u32 tid_high = static_cast<u32>(title_id >> 32);
    if ((tid_high & 0x00048001) == 0x00048001 || tid_high == 0x00040001 || (tid_high & 0x10) != 0) {
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(Result(ErrCodes::InvalidTIDInList, ErrorModule::AM, ErrorSummary::InvalidArgument,
                       ErrorLevel::Usage));
        return;
    }

    std::scoped_lock lock(am->am_lists_mutex);
    auto range = am->am_ticket_list.equal_range(title_id);
    auto it = range.first;
    for (; it != range.second; it++)
        if (it->second == ticket_id)
            break;
    if (it == range.second) {
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(Result(ErrorDescription::NotFound, ErrorModule::AM, ErrorSummary::InvalidState,
                       ErrorLevel::Permanent));
        return;
    }

    FileSys::Ticket ticket = GetTicket(title_id, ticket_id);
    if (ticket.LoadResult() != Loader::ResultStatus::Success) {
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(Result(ErrorDescription::NotFound, ErrorModule::AM, ErrorSummary::InvalidState,
                       ErrorLevel::Permanent));
        return;
    }

    const std::vector<u8> serialized_ticket = ticket.Serialize();
    std::vector<u8> ticket_data(Common::AlignUp(serialized_ticket.size(), 0x10));
    memcpy(ticket_data.data(), serialized_ticket.data(), serialized_ticket.size());

    std::vector<u8> key(0x10);
    std::vector<u8> iv(0x10);

    RAND_bytes(key.data(), static_cast<int>(key.size()));
    RAND_bytes(iv.data(), static_cast<int>(iv.size()));

    CryptoPP::CBC_Mode<CryptoPP::AES>::Encryption e(key.data(), key.size(), iv.data());
    e.ProcessData(ticket_data.data(), ticket_data.data(), ticket_data.size());

    const auto& wrap_key = HW::RSA::GetTicketWrapSlot();
    u32 padding_len = static_cast<u32>(
        ((CryptoPP::Integer(wrap_key.GetModulus().data(), wrap_key.GetModulus().size()).BitCount() +
          7) /
         8) -
        (key.size() + iv.size()) - 3);

    std::vector<u8> m;
    m.reserve(3 + padding_len + (key.size() + iv.size()));
    m.push_back(0x00);
    m.push_back(0x01);
    for (u32 i = 0; i < padding_len; i++)
        m.push_back(0xFF);
    m.push_back(0x00);
    m.insert(m.end(), key.begin(), key.end());
    m.insert(m.end(), iv.begin(), iv.end());

    auto rsa_out = wrap_key.ModularExponentiation(m, static_cast<int>(m.size()));

    ticket_buf.Write(ticket_data.data(), 0,
                     std::min(static_cast<size_t>(ticket_buf_size), ticket_data.size()));
    keyiv_buf.Write(rsa_out.data(), 0,
                    std::min(static_cast<size_t>(keyiv_buf_size), rsa_out.size()));

    IPC::RequestBuilder rb = rp.MakeBuilder(3, 0);
    rb.Push(ResultSuccess);
    rb.Push(static_cast<u32>(ticket_data.size()));
    rb.Push(static_cast<u32>(rsa_out.size()));
}

ImportContentContext* Module::FindImportContentContext(u64 title_id, u16 index) {
    auto range = import_content_contexts.equal_range(title_id);
    for (auto it = range.first; it != range.second; it++) {
        if (it->second.index == index) {
            return &it->second;
        }
    }
    return nullptr;
}

static bool IsImportPending(ImportTitleContextState state) {
    return state == ImportTitleContextState::WAITING_FOR_IMPORT ||
           state == ImportTitleContextState::WAITING_FOR_COMMIT ||
           state == ImportTitleContextState::RESUMABLE;
}

std::set<u16> Module::GetPendingImportContentIndices(u64 title_id) const {
    std::set<u16> indices;
    auto range = import_content_contexts.equal_range(title_id);
    for (auto it = range.first; it != range.second; it++) {
        if (IsImportPending(it->second.state)) {
            indices.insert(it->second.index);
        }
    }
    return indices;
}

bool Module::IsTitleImportPending(u64 title_id) const {
    auto it = import_title_contexts.find(title_id);
    return it != import_title_contexts.end() && IsImportPending(it->second.state);
}

Module::Module(Core::System& _system) : system(_system) {
    FileUtil::CreateFullPath(GetTicketDirectory());
    EnsureDefaultCertificates();
    bundle_cia_handler = std::make_unique<BundleCIAHandler>();
    system_updater_mutex = system.Kernel().CreateMutex(false, "AM::SystemUpdaterMutex");
}

Module::Module(Core::System& _system, Service::DeserializeTag) : system(_system) {}

Module::~Module() {
    stop_scan_flag = true;
    // Drop the last async futures before the lists, mutex and bundle they use.
    // A deferred task has not started and can simply be discarded.
    scan_tickets_future = {};
    scan_titles_future = {};
    scan_all_future = {};
}

void Module::CopyTitleCachesFrom(Module& other) {
    std::scoped_lock lock{am_lists_mutex, other.am_lists_mutex};
    am_title_list = other.am_title_list;
    am_ticket_list = other.am_ticket_list;
    if (other.bundle_cia_handler) {
        bundle_cia_handler = std::move(other.bundle_cia_handler);
    }
}

std::shared_ptr<Module> GetModule(Core::System& system) {
    if (!system.IsPoweredOn()) {
        return nullptr;
    }

    auto am = system.ServiceManager().GetService<Service::AM::Module::Interface>("am:u");
    if (!am)
        return nullptr;
    return am->GetModule();
}

void InstallInterfaces(Core::System& system) {
    auto& service_manager = system.ServiceManager();
    auto am = std::make_shared<Module>(system);
    std::make_shared<AM_APP>(am)->InstallAsService(service_manager);
    std::make_shared<AM_NET>(am)->InstallAsService(service_manager);
    std::make_shared<AM_SYS>(am)->InstallAsService(service_manager);
    std::make_shared<AM_U>(am)->InstallAsService(service_manager);
}

} // namespace Service::AM
