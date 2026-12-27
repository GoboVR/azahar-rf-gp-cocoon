// Licensed under GPLv2 or any later version.
// Refer to the license.txt file included.

#include <chrono>
#include <cstring>
#include <filesystem>
#include <sstream>
#include <catch2/catch_test_macros.hpp>
#include <cryptopp/aes.h>
#include <cryptopp/modes.h>
#include "common/alignment.h"
#include "common/archives.h"
#include "common/file_derived.h"
#include "core/file_sys/signature.h"
#include "core/hle/service/am/am.h"

namespace FileSys {

TEST_CASE("Direct CIA loading exposes only the selected base program", "[core][cia]") {
    constexpr u64 title = 0x0004000000123400;
    constexpr u32 signature_block = 0x140;
    const u32_be signature = Rsa2048Sha256;
    CIAHeader header{};
    header.header_size = sizeof(header);
    header.tik_size = signature_block + sizeof(Ticket::Body) + 8;
    header.tmd_size =
        signature_block + sizeof(TitleMetadata::Body) + 2 * sizeof(TitleMetadata::ContentChunk);
    header.content_size = 0x600;
    header.SetContentPresent(0);
    header.SetContentPresent(1);
    Ticket::Body ticket{};
    TitleMetadata::Body tmd{};
    ticket.title_id = title;
    tmd.title_id = title;
    tmd.content_count = 2;
    TitleMetadata::ContentChunk main{}, manual{};
    main.size = 0x400;
    manual.index = 1;
    manual.size = 0x200;
    NCCH_Header ncch{};
    ncch.magic = FileUtil::MakeMagic('N', 'C', 'C', 'H');
    ncch.program_id = title;
    ncch.is_executable.Assign(1);
    ncch.no_crypto.Assign(1);
    ncch.content_size = 2;
    ncch.exefs_offset = 1;
    ncch.exefs_size = 1;

    bool valid = false, compressed = false, truncate = false, addon = false;
    SECTION("plain") {
        valid = true;
    }
    SECTION("ZCIA") {
        valid = compressed = true;
    }
    SECTION("stale length with complete sequential content") {
        header.content_size = 0x800;
        valid = true;
    }
    SECTION("truncated manual") {
        truncate = true;
    }
    SECTION("missing main") {
        header.content_present[0] = 0x40;
    }
    SECTION("update") {
        ticket.title_id = tmd.title_id = 0x0004000e00123400ULL;
        ncch.program_id = 0x0004000e00123400ULL;
        addon = true;
    }
    SECTION("update with mismatched program") {
        ticket.title_id = tmd.title_id = 0x0004000e00123400ULL;
        ncch.program_id = title + 1;
    }
    SECTION("truncated external update") {
        ticket.title_id = tmd.title_id = 0x0004000e00123400ULL;
        truncate = true;
    }
    SECTION("DLC") {
        ticket.title_id = tmd.title_id = 0x0004008c00123400ULL;
        ncch.program_id = 0x0004008c00123400ULL;
        addon = true;
    }
    SECTION("sparse DLC in ZCIA") {
        ticket.title_id = tmd.title_id = 0x0004008c00123400ULL;
        header.content_present.fill(0);
        header.SetContentPresent(0);
        header.SetContentPresent(17);
        manual.index = 17;
        addon = compressed = true;
    }
    SECTION("omitted optional DLC record") {
        ticket.title_id = tmd.title_id = 0x0004008c00123400ULL;
        header.content_present[0] = 0x80;
        header.content_size = 0x400;
        manual.type = TMDContentTypeFlag::Optional;
        addon = true;
    }
    SECTION("mismatched title") {
        ncch.program_id = title + 1;
    }
    SECTION("non executable") {
        ncch.is_executable.Assign(0);
    }
    SECTION("invalid encrypted payload") {
        main.type = TMDContentTypeFlag::Encrypted;
    }
    SECTION("ticket-backed content") {
        main.type = TMDContentTypeFlag::Encrypted;
        valid = true;
    }
    SECTION("ticket-backed ZCIA") {
        main.type = TMDContentTypeFlag::Encrypted;
        valid = compressed = true;
    }
    SECTION("unknown ticket key") {
        main.type = TMDContentTypeFlag::Encrypted;
        ticket.common_key_index = 0xff;
    }
    SECTION("encrypted update") {
        main.type = TMDContentTypeFlag::Encrypted;
        ticket.title_id = tmd.title_id = 0x0004000e00123400ULL;
        addon = true;
    }
    SECTION("oversized program") {
        ncch.content_size = 3;
    }
    SECTION("executable filesystem crosses into the manual") {
        ncch.exefs_size = 2;
    }
    SECTION("inner NCCH encryption is handled by the NCCH loader") {
        ncch.no_crypto.Assign(0);
        valid = true;
    }

    const auto align = [](std::size_t n) { return Common::AlignUp(n, CIA_SECTION_ALIGNMENT); };
    const auto tik = align(sizeof(header));
    const auto meta = align(tik + header.tik_size);
    const auto content = align(meta + header.tmd_size);
    std::vector<u8> data(content + 0x600 - truncate);
    auto put = [&](std::size_t pos, const auto& value) {
        std::memcpy(data.data() + pos, &value, sizeof(value));
    };
    put(0, header);
    put(tik, signature);
    put(tik + signature_block, ticket);
    put(tik + signature_block + sizeof(ticket) + 4, u32_be{8});
    put(meta, signature);
    put(meta + signature_block, tmd);
    put(meta + signature_block + sizeof(tmd), main);
    put(meta + signature_block + sizeof(tmd) + sizeof(main), manual);
    put(content, ncch);
    data[content + 0x3ff] = 42;
    if (!truncate) {
        NCCH_Header manual_header{};
        manual_header.magic = ncch.magic;
        manual_header.content_size = 1;
        manual_header.program_id = title;
        manual_header.no_crypto.Assign(1);
        manual_header.is_data.Assign(1);
        put(content + 0x400, manual_header);
    }

    const bool encrypt = (valid || addon) && main.type == TMDContentTypeFlag::Encrypted;
    std::vector<u8> original;
    if (encrypt) {
        CIAContainer fixture;
        REQUIRE(fixture.Load(data) == Loader::ResultStatus::Success);
        const auto key = fixture.GetTicket().GetTitleKey();
        REQUIRE(key.has_value());
        const auto iv = fixture.GetTitleMetadata().GetContentCTRByIndex(0);
        original.assign(data.begin() + content, data.begin() + content + main.size);
        CryptoPP::CBC_Mode<CryptoPP::AES>::Encryption cipher(key->data(), key->size(), iv.data());
        cipher.ProcessData(data.data() + content, original.data(), original.size());
    }
    const auto path =
        std::filesystem::temp_directory_path() /
        ("gp-cia-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
         (compressed ? ".zcia" : ".CIA"));
    std::unique_ptr<FileUtil::IOFileBase> out =
        std::make_unique<FileUtil::IOFile>(path.string(), "wb");
    if (compressed) {
        out = std::make_unique<FileUtil::Z3DSWriteIOFile>(
            std::move(out), std::array<u8, 4>{'C', 'I', 'A', 0}, 4096);
    }
    REQUIRE(out->WriteBytes(data.data(), data.size()) == data.size());
    REQUIRE(out->Close());
    auto view = Service::AM::OpenCIAProgram(FileUtil::IOFile(path.string(), "rb"));
    REQUIRE(static_cast<bool>(view) == valid);
    if (view) {
        REQUIRE(view->GetSize() == 0x400);
        std::array<u8, 2> last{};
        REQUIRE(view->ReadAtBytes(last.data(), last.size(), 0x3ff) == 1);
        REQUIRE(last[0] == 42);
        if (encrypt) {
            auto copy = view->OpenCopy();
            std::array<u8, 41> bytes{};
            REQUIRE(copy->Seek(253, SEEK_SET));
            REQUIRE(copy->ReadBytes(bytes.data(), bytes.size()) == bytes.size());
            REQUIRE(std::equal(bytes.begin(), bytes.end(), original.begin() + 253));
            REQUIRE(copy->Tell() == 294);
            REQUIRE(view->Tell() == 0);
            std::stringstream state;
            oarchive(state) << copy;
            copy.reset();
            iarchive(state) >> copy;
            std::vector<u8> full(original.size());
            REQUIRE(copy->ReadAtBytes(full.data(), full.size(), 0) == full.size());
            REQUIRE(full == original);
            REQUIRE(copy->ReadAtBytes(bytes.data(), bytes.size(), full.size()) == 0);
        }
        view.reset();
    }
    auto loader = Loader::GetLoader(path.string());
    REQUIRE(static_cast<bool>(loader) == valid);
    if (loader) {
        REQUIRE(loader->GetFileType() == Loader::FileType::CIA);
        u64 id{};
        REQUIRE(loader->ReadProgramId(id) == Loader::ResultStatus::Success);
        REQUIRE(id == title);
        const auto info = Loader::GetLoaderFileInfo(path.string());
        REQUIRE(info.recommended_compressed_extension == "zcia");
        REQUIRE(info.recommended_plain_extension == "cia");
        REQUIRE(info.is_compressed == compressed);
        loader.reset();
    }
    {
        Service::AM::BundleCIAHandler mounted;
        REQUIRE_FALSE(mounted.RegisterExternal(path.string(), title + 1));
        REQUIRE(mounted.RegisterExternal(path.string(), title) == addon);
        if (addon) {
            const u64 tid = tmd.title_id;
            const auto media = Service::AM::GetTitleMediaType(tid);
            REQUIRE(mounted.IsExternal(tid, media));
            REQUIRE_FALSE(mounted.RegisterExternal(path.string(), title));
            REQUIRE(mounted.List().size() == 1);
            REQUIRE(mounted.GetTicket(tid));
            REQUIRE(mounted.GetTicket(tid)->GetTitleID() == tid);
            REQUIRE(mounted.HasContent(tid, media, 0));
            REQUIRE(mounted.OpenContentFile(tid, media, 0)->GetSize() == 0x400);
            const u16 index = manual.index;
            REQUIRE(mounted.HasTitle(tid, media, index));
            REQUIRE(mounted.HasContent(tid, media, index) == header.IsContentPresent(index));
            if (index == 17) {
                REQUIRE_FALSE(mounted.HasTitle(tid, media, 1));
                REQUIRE_FALSE(mounted.HasContent(tid, media, 1));
                auto second = mounted.OpenContentFile(tid, media, index);
                REQUIRE(second->GetSize() == 0x200);
                NCCH_Header read{};
                REQUIRE(second->ReadAtBytes(&read, sizeof(read), 0) == sizeof(read));
                REQUIRE(read.is_data.Value() == 1);
            }
            REQUIRE(mounted.DeleteContent(tid, media, 0));
            REQUIRE_FALSE(mounted.OpenContentFile(tid, media, 0)->IsOpen());
            Service::AM::BundleCIAHandler restarted;
            REQUIRE(restarted.RegisterExternal(path.string(), title));
            REQUIRE(restarted.HasContent(tid, media, 0));
        }
    }
    if (addon && tmd.title_id == 0x0004000e00123400ULL) {
        const auto newest = path.string() + ".new.cia";
        tmd.title_version = 2;
        put(meta + signature_block, tmd);
        {
            FileUtil::IOFile newer(newest, "wb");
            REQUIRE(newer.WriteBytes(data.data(), data.size()) == data.size());
            REQUIRE(newer.Close());
            Service::AM::BundleCIAHandler mounted;
            REQUIRE(mounted.RegisterExternal(path.string(), title));
            REQUIRE(mounted.RegisterExternal(newest, title));
            REQUIRE_FALSE(mounted.RegisterExternal(path.string(), title));
            REQUIRE(mounted.List().size() == 1);
            const auto [tid, media] = mounted.List().front();
            REQUIRE(mounted.GetTitleMetadata(tid, media)->GetTitleVersion() == 2);
        }
        std::filesystem::remove(newest);
    }
    std::filesystem::remove(path);
}

} // namespace FileSys
