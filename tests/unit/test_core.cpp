#include <gtest/gtest.h>

#include "archiver/archive_ops.hpp"
#include "archiver/crypto.hpp"
#include "archiver/tar_codec.hpp"
#include "archiver/types.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace fs = std::filesystem;

namespace {

std::string to_hex(std::span<const std::byte> bytes) {
    std::ostringstream oss;
    oss << std::hex << std::setfill('0');
    for (std::byte b : bytes) {
        oss << std::setw(2) << static_cast<unsigned>(std::to_integer<std::uint8_t>(b));
    }
    return oss.str();
}

std::vector<std::byte> to_bytes(std::string_view s) {
    std::vector<std::byte> out;
    out.reserve(s.size());
    for (char c : s) out.push_back(static_cast<std::byte>(static_cast<unsigned char>(c)));
    return out;
}

void write_file(const fs::path& p, std::string_view content) {
    if (p.has_parent_path()) fs::create_directories(p.parent_path());
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(ofs.is_open());
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
    ASSERT_TRUE(ofs.good());
}

std::string read_file(const fs::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    EXPECT_TRUE(ifs.is_open()) << p;
    return {std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>()};
}

void write_raw_zip_single_entry(
    const fs::path& zip_path,
    std::string_view raw_entry_name,
    std::string_view payload) {
    auto put_u16 = [](std::vector<std::uint8_t>& out, std::uint16_t v) {
        out.push_back(static_cast<std::uint8_t>(v & 0xFFU));
        out.push_back(static_cast<std::uint8_t>((v >> 8U) & 0xFFU));
    };
    auto put_u32 = [](std::vector<std::uint8_t>& out, std::uint32_t v) {
        out.push_back(static_cast<std::uint8_t>(v & 0xFFU));
        out.push_back(static_cast<std::uint8_t>((v >> 8U) & 0xFFU));
        out.push_back(static_cast<std::uint8_t>((v >> 16U) & 0xFFU));
        out.push_back(static_cast<std::uint8_t>((v >> 24U) & 0xFFU));
    };

    const auto crc = archiver::crypto::crc32(to_bytes(payload));
    const auto name_len = static_cast<std::uint16_t>(raw_entry_name.size());
    const auto data_len = static_cast<std::uint32_t>(payload.size());

    std::vector<std::uint8_t> buf;
    put_u32(buf, 0x04034B50U);
    put_u16(buf, 20);
    put_u16(buf, 0x0800U);
    put_u16(buf, 0);
    put_u16(buf, 0);
    put_u16(buf, 0);
    put_u32(buf, crc);
    put_u32(buf, data_len);
    put_u32(buf, data_len);
    put_u16(buf, name_len);
    put_u16(buf, 0);
    buf.insert(buf.end(), raw_entry_name.begin(), raw_entry_name.end());
    buf.insert(buf.end(), payload.begin(), payload.end());

    const auto cd_off = static_cast<std::uint32_t>(buf.size());
    put_u32(buf, 0x02014B50U);
    put_u16(buf, 20);
    put_u16(buf, 20);
    put_u16(buf, 0x0800U);
    put_u16(buf, 0);
    put_u16(buf, 0);
    put_u16(buf, 0);
    put_u32(buf, crc);
    put_u32(buf, data_len);
    put_u32(buf, data_len);
    put_u16(buf, name_len);
    put_u16(buf, 0);
    put_u16(buf, 0);
    put_u16(buf, 0);
    put_u16(buf, 0);
    put_u32(buf, 0);
    put_u32(buf, 0);
    buf.insert(buf.end(), raw_entry_name.begin(), raw_entry_name.end());

    const auto cd_sz = static_cast<std::uint32_t>(buf.size()) - cd_off;
    put_u32(buf, 0x06054B50U);
    put_u16(buf, 0);
    put_u16(buf, 0);
    put_u16(buf, 1);
    put_u16(buf, 1);
    put_u32(buf, cd_sz);
    put_u32(buf, cd_off);
    put_u16(buf, 0);

    std::ofstream ofs(zip_path, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(ofs.is_open());
    ofs.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
    ASSERT_TRUE(ofs.good());
}

class TempWorkspace : public ::testing::Test {
protected:
    void SetUp() override {
        static std::atomic<std::uint64_t> seq{0};
        const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
        root_ = fs::temp_directory_path() /
                ("archiver_cpp_test_" + std::string(info->name()) + "_" +
                 std::to_string(seq.fetch_add(1)));
        std::error_code ec;
        fs::remove_all(root_, ec);
        ASSERT_TRUE(fs::create_directories(root_));
    }
    void TearDown() override {
        std::error_code ec;
        fs::remove_all(root_, ec);
    }
    fs::path root_;
};

// ============================================================================
// 1. Crypto Known-Answer Tests (KATs)
// ============================================================================

TEST(CryptoKatTest, Crc32AndIncremental) {
    const auto b = to_bytes("123456789");
    EXPECT_EQ(archiver::crypto::crc32(b), 0xCBF43926U);
    const std::uint32_t p1 = archiver::crypto::crc32(std::span<const std::byte>(b.data(), 4));
    const std::uint32_t p2 = archiver::crypto::crc32(std::span<const std::byte>(b.data() + 4, 5), p1);
    EXPECT_EQ(p2, 0xCBF43926U);
}

TEST(CryptoKatTest, Sha1HmacPbkdf2AndAes256Fips197) {
    EXPECT_EQ(to_hex(archiver::crypto::sha1(to_bytes("abc"))),
              "a9993e364706816aba3e25717850c26c9cd0d89d");

    std::vector<std::byte> k1(20, std::byte{0x0B});
    EXPECT_EQ(to_hex(archiver::crypto::hmac_sha1(k1, to_bytes("Hi There"))),
              "b617318655057264e28bc0b6fb378c8ef146be00");

    std::array<std::byte, 20> dk{};
    archiver::crypto::pbkdf2_hmac_sha1(to_bytes("password"), to_bytes("salt"), 1, dk);
    EXPECT_EQ(to_hex(dk), "0c60c80f961f0e71f3a9b524af6012062fe037a6");
    archiver::crypto::pbkdf2_hmac_sha1(to_bytes("password"), to_bytes("salt"), 2, dk);
    EXPECT_EQ(to_hex(dk), "ea6c014dc72d6f8ccd1ed92ace1d41f0d8de8957");

    archiver::crypto::Aes256Key key{};
    for (std::size_t i = 0; i < 32; ++i) key[i] = static_cast<std::byte>(i);
    archiver::crypto::AesBlock pt{};
    for (std::size_t i = 0; i < 16; ++i) pt[i] = static_cast<std::byte>(i * 0x11U);
    archiver::crypto::AesBlock ct{};
    archiver::crypto::Aes256Ctr cipher(key);
    cipher.encrypt_block(pt, ct);
    EXPECT_EQ(to_hex(ct), "8ea2b7ca516745bfeafc49904b496089");
}

// ============================================================================
// 2. Multi-Format Round-Trips (ZIP, TAR, TAR.GZ, TAR.BZ2, TAR.ZST, GZ, BZ2, ZST)
// ============================================================================

TEST_F(TempWorkspace, AllArchiveFormatsRoundTrip) {
    const fs::path src = root_ / "src";
    write_file(src / "alpha.txt", "hello archiver C++20");
    write_file(src / "nested" / "beta.bin", std::string(4096, 'Z'));
    write_file(src / archiver::utf8_to_path("中文報告.txt"), "繁體中文測試內容");

    const std::vector<archiver::Format> formats = {
        archiver::Format::Zip,
        archiver::Format::Tar,
        archiver::Format::TarGz,
        archiver::Format::TarBz2,
        archiver::Format::TarZst,
    };

    for (auto fmt : formats) {
        const fs::path arc = root_ / ("bundle." + std::string(archiver::extension(fmt)));
        const std::vector<fs::path> inputs = {src / "alpha.txt", src / "nested",
                                              src / archiver::utf8_to_path("中文報告.txt")};
        archiver::create(arc, inputs, archiver::CreateOptions{fmt, std::nullopt, std::nullopt});

        const auto entries = archiver::list(arc);
        EXPECT_GE(entries.size(), 3U);
        EXPECT_GE(archiver::test(arc), 3U);

        const fs::path out = root_ / ("out_" + std::string(archiver::extension(fmt)));
        archiver::extract(arc, out);
        EXPECT_EQ(read_file(out / "alpha.txt"), "hello archiver C++20");
        EXPECT_EQ(read_file(out / "nested" / "beta.bin"), std::string(4096, 'Z'));
        EXPECT_EQ(read_file(out / archiver::utf8_to_path("中文報告.txt")), "繁體中文測試內容");
    }
}

TEST_F(TempWorkspace, SingleFileFormatsRoundTrip) {
    const fs::path src = root_ / "sample.log";
    write_file(src, "line 1\nline 2\nline 3\n");
    for (auto fmt : {archiver::Format::Gz, archiver::Format::Bz2, archiver::Format::Zst}) {
        const fs::path arc = root_ / ("sample.log." + std::string(archiver::extension(fmt)));
        const std::vector<fs::path> inputs = {src};
        archiver::create(arc, inputs, archiver::CreateOptions{fmt, std::nullopt, std::nullopt});
        EXPECT_EQ(archiver::list(arc).size(), 1U);
        EXPECT_EQ(archiver::test(arc), 1U);
        const fs::path out = root_ / ("out_single_" + std::string(archiver::extension(fmt)));
        archiver::extract(arc, out);
        EXPECT_EQ(read_file(out / "sample.log"), "line 1\nline 2\nline 3\n");
    }
}

TEST_F(TempWorkspace, ZipAddDeleteRenameCommentsAndAes256) {
    const fs::path f1 = root_ / "one.txt";
    const fs::path f2 = root_ / "two.txt";
    write_file(f1, "first payload");
    write_file(f2, "second payload");

    const fs::path z = root_ / "mut.zip";
    const std::vector<fs::path> in1 = {f1};
    const std::vector<fs::path> in2 = {f2};
    archiver::create(z, in1, archiver::CreateOptions{archiver::Format::Zip, 6, std::nullopt});
    archiver::add(z, in2, "docs", archiver::CreateOptions{archiver::Format::Zip, 6, std::nullopt});
    archiver::rename_entry(z, "docs/two.txt", "docs/renamed.txt");
    archiver::set_comment(z, "hello zip comment");
    EXPECT_EQ(archiver::read_comment(z), "hello zip comment");

    const std::vector<std::string> del = {"one.txt"};
    archiver::remove_entries(z, del);
    const auto entries = archiver::list(z);
    ASSERT_EQ(entries.size(), 1U);
    EXPECT_EQ(entries[0].name, "docs/renamed.txt");

    // AES-256 encrypted ZIP
    const fs::path enc = root_ / "secret.zip";
    archiver::create(enc, in1, archiver::CreateOptions{archiver::Format::Zip, 6, "s3cr3t!"});
    try {
        archiver::extract(enc, root_ / "bad", "wrong");
        FAIL() << "Expected password error";
    } catch (const archiver::ArchiverError& e) {
        EXPECT_EQ(e.kind(), archiver::ErrorKind::Password);
    }
    archiver::extract(enc, root_ / "good", "s3cr3t!");
    EXPECT_EQ(read_file(root_ / "good" / "one.txt"), "first payload");
}

TEST_F(TempWorkspace, ZipMetadataPreservesEntryAndCommentAcrossTailBoundaries) {
    const fs::path archive = root_ / "sample.zip";
    const std::string name = "folder/file.txt";
    const std::string payload(96 * 1024, 'K');
    write_raw_zip_single_entry(archive, name, payload);

    for (const std::size_t size : {0U, 1U, 65534U, 65535U, 65536U}) {
        SCOPED_TRACE(size);
        const std::string comment(size, 'c');
        archiver::set_comment(archive, comment);
        if (size == 0) {
            EXPECT_FALSE(archiver::read_comment(archive).has_value());
        } else {
            EXPECT_EQ(archiver::read_comment(archive), comment.substr(0, 65535));
        }
        const auto listed = archiver::list(archive);
        ASSERT_EQ(listed.size(), 1U);
        EXPECT_EQ(listed[0].name, name);
        EXPECT_EQ(listed[0].size, payload.size());
        EXPECT_EQ(listed[0].compressed, payload.size());
        EXPECT_EQ(listed[0].crc32, archiver::crypto::crc32(to_bytes(payload)));
        EXPECT_FALSE(listed[0].is_dir);
        EXPECT_FALSE(listed[0].encrypted);
        EXPECT_EQ(archiver::test(archive), 1U);
    }
}

TEST_F(TempWorkspace, ZipCommentAndListStillValidateCentralRecords) {
    const fs::path archive = root_ / "sample.zip";
    const std::string name = "file.txt";
    const std::string payload = "data";
    write_raw_zip_single_entry(archive, name, payload);
    archiver::set_comment(archive, "sample comment");
    {
        std::fstream stream(archive, std::ios::binary | std::ios::in | std::ios::out);
        ASSERT_TRUE(stream);
        const auto central_offset = 30 + name.size() + payload.size();
        stream.seekp(static_cast<std::streamoff>(central_offset));
        stream.put('\0');
        ASSERT_TRUE(stream);
    }
    const auto expect_format_error = [](const auto& operation) {
        try {
            operation();
            ADD_FAILURE() << "Expected a ZIP format error";
        } catch (const archiver::ArchiverError& error) {
            EXPECT_EQ(error.kind(), archiver::ErrorKind::Format);
        }
    };
    expect_format_error([&] { (void)archiver::list(archive); });
    expect_format_error([&] { (void)archiver::read_comment(archive); });
    expect_format_error([&] { (void)archiver::test(archive); });
}

TEST_F(TempWorkspace, TarPreviewReturnsBoundedPrefixAtAllLimits) {
    std::string payload(150000, '\0');
    for (std::size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<char>('a' + i % 26);
    }
    const fs::path source = root_ / "payload.txt";
    const fs::path empty = root_ / "empty.txt";
    write_file(source, payload);
    write_file(empty, "");
    const std::array inputs{source, empty};
    const fs::path archive = root_ / "sample.tar";
    archiver::create(archive, inputs, archiver::CreateOptions{archiver::Format::Tar});

    for (const std::size_t limit : {std::size_t{0}, std::size_t{1}, std::size_t{65536},
                                   payload.size() - 1, payload.size(), payload.size() + 1,
                                   std::numeric_limits<std::size_t>::max()}) {
        SCOPED_TRACE(limit);
        const auto result = archiver::read_entry(archive, "payload.txt", std::nullopt, limit);
        ASSERT_EQ(result.bytes.size(), std::min(payload.size(), limit));
        EXPECT_TRUE(std::equal(result.bytes.begin(), result.bytes.end(), payload.begin()));
        EXPECT_EQ(result.truncated, limit < payload.size());

        const auto no_data = archiver::read_entry(archive, "empty.txt", std::nullopt, limit);
        EXPECT_TRUE(no_data.bytes.empty());
        EXPECT_FALSE(no_data.truncated);
    }
}

// ============================================================================
// 3. Security: Zip-Slip Defense
// ============================================================================

TEST_F(TempWorkspace, ZipSlipMaliciousPathsBlocked) {
    const std::vector<std::string> evil = {
        "../escape.txt",
        "/etc/passwd",
        "a/../../evil.txt",
        "..\\win_escape.txt",
        "C:/Windows/evil.txt",
    };
    for (std::size_t i = 0; i < evil.size(); ++i) {
        const fs::path z = root_ / ("evil_" + std::to_string(i) + ".zip");
        const fs::path dest = root_ / ("sandbox_" + std::to_string(i)) / "inner";
        fs::create_directories(dest);
        write_raw_zip_single_entry(z, evil[i], "pwned");
        EXPECT_THROW(archiver::extract(z, dest), archiver::ArchiverError) << evil[i];
        EXPECT_FALSE(fs::exists(dest.parent_path() / "escape.txt"));
        EXPECT_FALSE(fs::exists(dest.parent_path() / "evil.txt"));
    }
}

// ============================================================================
// 4. Overwrite, Batch & Convert
// ============================================================================

TEST_F(TempWorkspace, OverwriteSkipAndRenameCompoundExtAndCjk) {
    const fs::path s = root_ / "src";
    write_file(s / archiver::utf8_to_path("報告.txt"), "new-cjk");
    write_file(s / "backup.tar.gz", "new-tgz");
    const fs::path z = root_ / "ov.zip";
    const std::vector<fs::path> ins = {s / archiver::utf8_to_path("報告.txt"), s / "backup.tar.gz"};
    archiver::create(z, ins, archiver::CreateOptions{archiver::Format::Zip});

    const fs::path d = root_ / "dest";
    write_file(d / archiver::utf8_to_path("報告.txt"), "old-cjk");
    write_file(d / "backup.tar.gz", "old-tgz");

    const auto st_skip =
        archiver::extract_with(z, d, std::nullopt, std::nullopt,
                               archiver::ExtractOptions{archiver::Overwrite::Skip});
    EXPECT_EQ(st_skip.skipped, 2U);
    EXPECT_EQ(read_file(d / archiver::utf8_to_path("報告.txt")), "old-cjk");

    const auto st_ren =
        archiver::extract_with(z, d, std::nullopt, std::nullopt,
                               archiver::ExtractOptions{archiver::Overwrite::Rename});
    EXPECT_EQ(st_ren.renamed, 2U);
    EXPECT_EQ(read_file(d / archiver::utf8_to_path("報告 (2).txt")), "new-cjk");
    EXPECT_EQ(read_file(d / "backup (2).tar.gz"), "new-tgz");
}

TEST_F(TempWorkspace, BatchCreateAndExtractFaultIsolation) {
    const fs::path a = root_ / "d1" / "same.txt";
    const fs::path b = root_ / "d2" / "same.txt";
    write_file(a, "A");
    write_file(b, "B");
    const fs::path bout = root_ / "batch";
    const std::vector<fs::path> ins = {a, b};
    const auto created =
        archiver::create_each(ins, bout, archiver::CreateOptions{archiver::Format::Zip});
    ASSERT_EQ(created.size(), 2U);
    EXPECT_TRUE(created[0].ok && created[1].ok);
    EXPECT_NE(created[0].output, created[1].output);

    const fs::path bad = bout / "broken.zip";
    write_file(bad, "not a zip");
    const std::vector<fs::path> arcs = {created[0].output, bad, created[1].output};
    const auto ex = archiver::extract_each_with(arcs, archiver::BatchDest::into_folders(root_ / "ex"));
    ASSERT_EQ(ex.size(), 3U);
    EXPECT_TRUE(ex[0].ok);
    EXPECT_FALSE(ex[1].ok);
    EXPECT_TRUE(ex[2].ok);
}

TEST_F(TempWorkspace, ConvertRoundTripAndGuards) {
    const fs::path f1 = root_ / "a.txt";
    const fs::path f2 = root_ / "b.txt";
    write_file(f1, "alpha");
    write_file(f2, "beta");
    const fs::path z1 = root_ / "one.zip";
    const std::vector<fs::path> ins = {f1, f2};
    archiver::create(z1, ins, archiver::CreateOptions{archiver::Format::Zip});

    const fs::path tgz = root_ / "one.tar.gz";
    archiver::convert(z1, tgz, archiver::CreateOptions{archiver::Format::TarGz});
    const fs::path z2 = root_ / "two.zip";
    archiver::convert(tgz, z2, archiver::CreateOptions{archiver::Format::Zip});
    EXPECT_EQ(archiver::list(z2).size(), 2U);

    // Multi-file to single-file .gz must fail
    EXPECT_THROW(
        archiver::convert(z1, root_ / "bad.gz", archiver::CreateOptions{archiver::Format::Gz}),
        archiver::ArchiverError);
    // Same-file must fail
    EXPECT_THROW(archiver::convert(z1, z1, archiver::CreateOptions{archiver::Format::Zip}),
                 archiver::ArchiverError);
}

}  // namespace
