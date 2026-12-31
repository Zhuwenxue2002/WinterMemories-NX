// Phase 1 unit + real-asset tests: RpgmvCrypto / RpgmvDecryptStream / RpgmvVfs / MvImageDecoder /
// MvImageDecodeWorker (+ a QuickJS-ng link smoke test so the third-party `qjs` target is exercised).
#include "audio/AudioDecoder.hpp"
#include "vfs/MvImageDecodeWorker.hpp"
#include "vfs/MvImageDecoder.hpp"
#include "vfs/RpgmvCrypto.hpp"
#include "vfs/RpgmvVfs.hpp"

#include "quickjs.h"

#include <png.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#define TEST_CHECK(expr)                                                                 \
    do {                                                                                 \
        if (!(expr)) {                                                                   \
            std::fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #expr);       \
            std::abort();                                                                \
        }                                                                                \
    } while (0)

#define TEST_CHECK_MSG(expr, msg)                                                        \
    do {                                                                                 \
        if (!(expr)) {                                                                   \
            std::fprintf(stderr, "[FAIL] %s:%d: %s (%s)\n", __FILE__, __LINE__, #expr,   \
                         std::string(msg).c_str());                                      \
            std::abort();                                                                \
        }                                                                                \
    } while (0)

namespace fs = std::filesystem;
using namespace winter;
using namespace winter::vfs;

namespace {

constexpr std::string_view kSampleKeyHex = "a0cc4b4cc30797cd42bec7f8f9c15650";

std::vector<std::uint8_t> random_bytes(std::size_t n, std::uint32_t seed) {
    std::mt19937 rng(seed);
    std::vector<std::uint8_t> v(n);
    for (auto& b : v) b = static_cast<std::uint8_t>(rng() & 0xFFu);
    return v;
}

RpgmvKey test_key() {
    RpgmvKey k{};
    TEST_CHECK(parse_encryption_key_hex(kSampleKeyHex, k));
    return k;
}

void write_file(const fs::path& p, std::string_view data) {
    fs::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(data.data(), static_cast<std::streamsize>(data.size()));
    TEST_CHECK(f.good());
}

void write_file(const fs::path& p, const std::vector<std::uint8_t>& data) {
    write_file(p, std::string_view(reinterpret_cast<const char*>(data.data()), data.size()));
}

struct TempDir {
    fs::path path;
    TempDir() {
        std::random_device rd;
        path = fs::temp_directory_path() /
               ("winter_mv_vfs_" + std::to_string(rd()) + "_" + std::to_string(rd()));
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

// ---- custom PNG writer (exercises every libpng color type / depth on the decode side) ----
struct PngSpec {
    int width = 0;
    int height = 0;
    int color_type = PNG_COLOR_TYPE_RGBA;
    int bit_depth = 8;
    bool interlace = false;
    std::vector<png_color> palette;
    std::vector<png_byte> trns_alpha;        // palette tRNS
    bool gray_trns = false;
    png_color_16 trns_color{};               // gray/RGB tRNS
    std::vector<std::vector<png_byte>> rows; // packed raw rows as libpng expects
};

void png_vec_write(png_structp png, png_bytep src, png_size_t len) {
    auto* out = static_cast<std::vector<std::uint8_t>*>(png_get_io_ptr(png));
    out->insert(out->end(), src, src + len);
}
void png_vec_flush(png_structp) {}

std::vector<std::uint8_t> write_png(PngSpec& s) {
    std::vector<std::uint8_t> out;
    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    TEST_CHECK(png != nullptr);
    png_infop info = png_create_info_struct(png);
    TEST_CHECK(info != nullptr);
    std::vector<png_bytep> ptrs;
    for (auto& r : s.rows) ptrs.push_back(r.data());
    if (setjmp(png_jmpbuf(png)) != 0) {
        std::fprintf(stderr, "[FAIL] libpng write failed\n");
        std::abort();
    }
    png_set_write_fn(png, &out, &png_vec_write, &png_vec_flush);
    png_set_IHDR(png, info, static_cast<png_uint_32>(s.width), static_cast<png_uint_32>(s.height), s.bit_depth,
                 s.color_type, s.interlace ? PNG_INTERLACE_ADAM7 : PNG_INTERLACE_NONE,
                 PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    if (!s.palette.empty()) png_set_PLTE(png, info, s.palette.data(), static_cast<int>(s.palette.size()));
    if (!s.trns_alpha.empty()) {
        png_set_tRNS(png, info, s.trns_alpha.data(), static_cast<int>(s.trns_alpha.size()), nullptr);
    } else if (s.gray_trns) {
        png_set_tRNS(png, info, nullptr, 0, &s.trns_color);
    }
    png_write_info(png, info);
    png_write_image(png, ptrs.data());
    png_write_end(png, nullptr);
    png_destroy_write_struct(&png, &info);
    return out;
}

RgbaImage make_gradient(int w, int h, bool with_alpha) {
    RgbaImage img;
    img.width = w;
    img.height = h;
    img.rgba.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * static_cast<std::size_t>(w) +
                                   static_cast<std::size_t>(x)) * 4u;
            img.rgba[i + 0] = static_cast<std::uint8_t>((x * 255) / std::max(1, w - 1));
            img.rgba[i + 1] = static_cast<std::uint8_t>((y * 255) / std::max(1, h - 1));
            img.rgba[i + 2] = static_cast<std::uint8_t>(((x + y) * 7) & 0xFF);
            img.rgba[i + 3] = with_alpha ? static_cast<std::uint8_t>((x * 13 + y * 3) & 0xFF) : 0xFFu;
        }
    }
    return img;
}

const std::uint8_t* px(const RgbaImage& img, int x, int y) {
    return img.rgba.data() + (static_cast<std::size_t>(y) * static_cast<std::size_t>(img.width) +
                              static_cast<std::size_t>(x)) * 4u;
}

RgbaImage with_alpha_bleed(const RgbaImage& img) {
    RgbaImage out = img;
    if (out.width > 0 && out.height > 0 && !out.rgba.empty()) {
        bleed_zero_alpha_rgb(out.rgba.data(), static_cast<std::uint32_t>(out.width),
                             static_cast<std::uint32_t>(out.height));
    }
    return out;
}

bool ends_with(std::string_view s, std::string_view suf) {
    return s.size() >= suf.size() && s.substr(s.size() - suf.size()) == suf;
}

bool has_non_ascii(std::string_view s) {
    for (char c : s) {
        if (static_cast<unsigned char>(c) >= 0x80u) return true;
    }
    return false;
}

// ------------------------------------------------------------------------------------------
void test_key_parsing() {
    RpgmvKey k{};
    TEST_CHECK(parse_encryption_key_hex(kSampleKeyHex, k));
    TEST_CHECK(k.valid);
    TEST_CHECK(k.bytes[0] == 0xA0u && k.bytes[1] == 0xCCu && k.bytes[15] == 0x50u);
    TEST_CHECK(k.to_hex() == kSampleKeyHex);
    RpgmvKey upper{};
    TEST_CHECK(parse_encryption_key_hex("A0CC4B4CC30797CD42BEC7F8F9C15650", upper));
    TEST_CHECK(upper == k);
    TEST_CHECK(!parse_encryption_key_hex("a0cc4b4cc30797cd42bec7f8f9c1565", k)); // 31 digits
    TEST_CHECK(!k.valid);
    TEST_CHECK(!parse_encryption_key_hex("a0cc4b4cc30797cd42bec7f8f9c15650ff", k));
    TEST_CHECK(!parse_encryption_key_hex("a0cc4b4cc30797cd42bec7f8f9c156zz", k));
    TEST_CHECK(!parse_encryption_key_hex("", k));

    std::string err;
    TEST_CHECK(parse_system_json_key(
        R"({"gameTitle":"x","encryptionKey":"a0cc4b4cc30797cd42bec7f8f9c15650"})", k, err));
    TEST_CHECK(k.to_hex() == kSampleKeyHex);
    TEST_CHECK(parse_system_json_key(
        "\xEF\xBB\xBF{\"encryptionKey\":\"00112233445566778899aabbccddeeff\"}", k, err));
    TEST_CHECK(k.bytes[15] == 0xFFu);
    TEST_CHECK(!parse_system_json_key(R"({"gameTitle":"x"})", k, err));
    TEST_CHECK(!err.empty());
    TEST_CHECK(!parse_system_json_key(R"({"encryptionKey":123})", k, err));
    TEST_CHECK(!parse_system_json_key(R"({"encryptionKey":"abc"})", k, err));
    TEST_CHECK(!parse_system_json_key("{not json", k, err));
    TEST_CHECK(!parse_system_json_key("[1,2]", k, err));
    std::printf("[TEST] key parsing OK\n");
}

void test_xor_roundtrip_and_header_guards() {
    const RpgmvKey key = test_key();
    for (std::size_t n : {0u, 1u, 15u, 16u, 17u, 31u, 32u, 1000u, 65537u}) {
        const auto plain = random_bytes(n, static_cast<std::uint32_t>(n * 7u + 1u));
        std::vector<std::uint8_t> enc;
        std::vector<std::uint8_t> dec;
        std::string err;
        TEST_CHECK(encrypt_rpgmv(plain, key, enc, err));
        TEST_CHECK(enc.size() == plain.size() + kRpgmvHeaderSize);
        TEST_CHECK(has_rpgmv_header(enc));
        TEST_CHECK(std::equal(kRpgmvHeader.begin(), kRpgmvHeader.end(), enc.begin()));
        // Only the first 16 payload bytes are XOR'ed; the rest is plain.
        for (std::size_t i = 0; i < n; ++i) {
            const std::uint8_t expect =
                (i < 16u) ? static_cast<std::uint8_t>(plain[i] ^ key.bytes[i]) : plain[i];
            TEST_CHECK(enc[kRpgmvHeaderSize + i] == expect);
        }
        TEST_CHECK(decrypt_rpgmv(enc, key, dec, err));
        TEST_CHECK(dec == plain);
    }
    std::string err;
    std::vector<std::uint8_t> out;
    // Truncated header (< 16 bytes) is rejected.
    std::vector<std::uint8_t> trunc(kRpgmvHeader.begin(), kRpgmvHeader.begin() + 10);
    TEST_CHECK(!decrypt_rpgmv(trunc, key, out, err));
    TEST_CHECK(err.find("truncated") != std::string::npos);
    // Corrupted header byte is rejected.
    std::vector<std::uint8_t> bad;
    TEST_CHECK(encrypt_rpgmv(random_bytes(64, 3u), key, bad, err));
    bad[9] = 0x02u; // version byte
    TEST_CHECK(!has_rpgmv_header(bad));
    TEST_CHECK(!decrypt_rpgmv(bad, key, out, err));
    TEST_CHECK(err.find("mismatch") != std::string::npos);
    // Plain PNG (no header) is rejected.
    const std::vector<std::uint8_t> pngsig = {0x89u, 'P', 'N', 'G', 0x0Du, 0x0Au, 0x1Au, 0x0Au,
                                              0, 0, 0, 13, 'I', 'H', 'D', 'R', 0, 0};
    TEST_CHECK(!decrypt_rpgmv(pngsig, key, out, err));
    // Invalid key is rejected.
    TEST_CHECK(!decrypt_rpgmv(bad, RpgmvKey{}, out, err));
    TEST_CHECK(!encrypt_rpgmv(pngsig, RpgmvKey{}, out, err));

    TEST_CHECK(is_rpgmv_encrypted_path("img/pictures/a.rpgmvp"));
    TEST_CHECK(is_rpgmv_encrypted_path("AUDIO/BGM/X.RPGMVO"));
    TEST_CHECK(is_rpgmv_encrypted_path("movies/a.rpgmvm"));
    TEST_CHECK(!is_rpgmv_encrypted_path("img/pictures/a.png"));
    TEST_CHECK(!is_rpgmv_encrypted_path("rpgmvp"));
    std::printf("[TEST] XOR round-trip + header guards OK\n");
}

void check_stream_equals(audio::IByteStream& s, const std::vector<std::uint8_t>& plain, std::uint32_t seed) {
    TEST_CHECK(s.size() == static_cast<std::int64_t>(plain.size()));
    TEST_CHECK(s.tell() == 0);
    // Sequential full read in odd-sized chunks.
    std::vector<std::uint8_t> all;
    std::vector<std::uint8_t> chunk(7);
    for (;;) {
        const std::size_t got = s.read(chunk.data(), chunk.size());
        if (got == 0u) break;
        all.insert(all.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(got));
    }
    TEST_CHECK(all == plain);
    TEST_CHECK(s.tell() == static_cast<std::int64_t>(plain.size()));
    TEST_CHECK(s.read(chunk.data(), chunk.size()) == 0u);

    // Random seek/tell/read across the 16-byte XOR boundary.
    std::mt19937 rng(seed);
    const std::int64_t n = static_cast<std::int64_t>(plain.size());
    std::vector<std::uint8_t> buf(64);
    for (int iter = 0; iter < 2000; ++iter) {
        const int whence_pick = static_cast<int>(rng() % 3u);
        std::int64_t target =
            (n == 0) ? 0 : static_cast<std::int64_t>(rng() % static_cast<std::uint32_t>(n + 1));
        if (iter % 5 == 0) {
            target = std::min<std::int64_t>(n, static_cast<std::int64_t>(rng() % 40u)); // near head
        }
        bool ok = false;
        if (whence_pick == 0) {
            ok = s.seek(target, SEEK_SET);
        } else if (whence_pick == 1) {
            ok = s.seek(target - s.tell(), SEEK_CUR);
        } else {
            ok = s.seek(target - n, SEEK_END);
        }
        TEST_CHECK(ok);
        TEST_CHECK(s.tell() == target);
        const std::size_t want = rng() % buf.size();
        const std::size_t got = s.read(buf.data(), want);
        const std::size_t expect = static_cast<std::size_t>(
            std::min<std::int64_t>(static_cast<std::int64_t>(want), n - target));
        TEST_CHECK(got == expect);
        TEST_CHECK(got == 0u || std::memcmp(buf.data(), plain.data() + target, got) == 0);
        TEST_CHECK(s.tell() == target + static_cast<std::int64_t>(got));
    }
    // Out-of-range seeks fail and leave the position untouched.
    TEST_CHECK(s.seek(3 < n ? 3 : 0, SEEK_SET));
    const std::int64_t before = s.tell();
    TEST_CHECK(!s.seek(-1, SEEK_SET));
    TEST_CHECK(!s.seek(n + 1, SEEK_SET));
    TEST_CHECK(!s.seek(1, SEEK_END));
    TEST_CHECK(!s.seek(-(before + 1), SEEK_CUR));
    TEST_CHECK(!s.seek(0, 42));
    TEST_CHECK(s.tell() == before);
    TEST_CHECK(s.seek(0, SEEK_END) && s.tell() == n);
}

void test_decrypt_stream() {
    const RpgmvKey key = test_key();
    for (std::size_t n : {0u, 5u, 16u, 17u, 100u, 5000u}) {
        const auto plain = random_bytes(n, static_cast<std::uint32_t>(n + 11u));
        std::vector<std::uint8_t> enc;
        std::string err;
        TEST_CHECK(encrypt_rpgmv(plain, key, enc, err));
        auto s = RpgmvDecryptStream::open(make_memory_stream(enc), key, err);
        TEST_CHECK_MSG(s != nullptr, err);
        check_stream_equals(*s, plain, static_cast<std::uint32_t>(n * 3u + 1u));
    }
    std::string err;
    TEST_CHECK(RpgmvDecryptStream::open(nullptr, key, err) == nullptr);
    TEST_CHECK(
        RpgmvDecryptStream::open(make_memory_stream(std::vector<std::uint8_t>(10, 0u)), key, err) ==
        nullptr);
    TEST_CHECK(err.find("truncated") != std::string::npos);
    auto foreign = random_bytes(64, 5u);
    TEST_CHECK(RpgmvDecryptStream::open(make_memory_stream(foreign), key, err) == nullptr);
    TEST_CHECK(err.find("mismatch") != std::string::npos);
    std::vector<std::uint8_t> enc;
    TEST_CHECK(encrypt_rpgmv(random_bytes(64, 6u), key, enc, err));
    TEST_CHECK(RpgmvDecryptStream::open(make_memory_stream(enc), RpgmvKey{}, err) == nullptr);

    // A stream whose underlying source was pre-advanced is rewound by open().
    auto src = make_memory_stream(enc);
    std::uint8_t tmp[8];
    TEST_CHECK(src->read(tmp, sizeof(tmp)) == sizeof(tmp));
    auto s2 = RpgmvDecryptStream::open(std::move(src), key, err);
    TEST_CHECK(s2 != nullptr && s2->tell() == 0 && s2->size() == 64);

    // Plain memory stream obeys the same contract.
    const auto plain = random_bytes(333, 9u);
    auto ms = make_memory_stream(plain);
    check_stream_equals(*ms, plain, 77u);
    std::printf("[TEST] RpgmvDecryptStream random seek/tell across 16-byte boundary OK\n");
}

void test_path_normalization() {
    TEST_CHECK(RpgmvVfs::url_decode("Tutorial%2012.png") == "Tutorial 12.png");
    TEST_CHECK(RpgmvVfs::url_decode("%E5%86%AC%E6%97%A5") == "\xE5\x86\xAC\xE6\x97\xA5"); // 冬日
    TEST_CHECK(RpgmvVfs::url_decode("Fish_%E4%B8%89%E5%88%BA%E9%B1%BC.png") ==
               "Fish_\xE4\xB8\x89\xE5\x88\xBA\xE9\xB1\xBC.png"); // Fish_三刺鱼.png
    TEST_CHECK(RpgmvVfs::url_decode("100%") == "100%");
    TEST_CHECK(RpgmvVfs::url_decode("a%zzb") == "a%zzb");
    TEST_CHECK(RpgmvVfs::url_decode("a%4") == "a%4");
    TEST_CHECK(RpgmvVfs::url_decode("a+b") == "a+b");

    // Raw UTF-8 nested paths (Nupu_AnimeSetter), %XX UTF-8 filenames, and %2F encoded nested slashes.
    TEST_CHECK(RpgmvVfs::normalize_path("img/pictures/22/E_\xE7\xBB\x93\xE8\xA1\xA3_Horizon1.png") ==
               "img/pictures/22/e_\xE7\xBB\x93\xE8\xA1\xA3_horizon1.png");
    TEST_CHECK(RpgmvVfs::normalize_path("img/pictures/22%2FE_%E7%BB%93%E8%A1%A3_Horizon1.png") ==
               "img/pictures/22/e_\xE7\xBB\x93\xE8\xA1\xA3_horizon1.png");
    TEST_CHECK(RpgmvVfs::normalize_path("img/pictures/87/Fish_%E4%B8%89%E5%88%BA%E9%B1%BC.png") ==
               "img/pictures/87/fish_\xE4\xB8\x89\xE5\x88\xBA\xE9\xB1\xBC.png");
    TEST_CHECK(RpgmvVfs::normalize_path("\\IMG\\\\Pictures\\.\\A.PNG") == "img/pictures/a.png");
    TEST_CHECK(RpgmvVfs::normalize_path("/./data//System.json") == "data/system.json");
    TEST_CHECK(RpgmvVfs::normalize_path("img/pictures/../../../data/Actors.json") == "data/actors.json");
    TEST_CHECK(RpgmvVfs::normalize_path("img/a.png?ver=3&x=%20") == "img/a.png");
    TEST_CHECK(RpgmvVfs::normalize_path("audio/se/%E5%86%AC.OGG") == "audio/se/\xE5\x86\xAC.ogg");
    TEST_CHECK(RpgmvVfs::normalize_path("") == "");
    TEST_CHECK(RpgmvVfs::normalize_path("./") == "");
    TEST_CHECK(RpgmvVfs::normalize_path("img/") == "img");

    TEST_CHECK(RpgmvVfs::relative_path_lexical("romfs:/data/img/a.png", "romfs:/data") == "img/a.png");
    TEST_CHECK(RpgmvVfs::relative_path_lexical("romfs:/data/img/a.png", "romfs:/data/") == "img/a.png");
    TEST_CHECK(RpgmvVfs::relative_path_lexical("romfs:/img/a.png", "romfs:/") == "img/a.png");
    TEST_CHECK(RpgmvVfs::relative_path_lexical("romfs:/img/a.png", "romfs:") == "img/a.png");
    TEST_CHECK(RpgmvVfs::relative_path_lexical(
                   "sdmc:/switch/WinterMemories/data//audio/bgm/x.rpgmvo",
                   "sdmc:/switch/WinterMemories/data") == "audio/bgm/x.rpgmvo");
    TEST_CHECK(RpgmvVfs::relative_path_lexical(
                   "sdmc:\\switch\\WinterMemories\\data\\a",
                   "sdmc:/switch/WinterMemories/data") == "a");
    TEST_CHECK(RpgmvVfs::relative_path_lexical("romfs:/database/x", "romfs:/data").empty());
    TEST_CHECK(RpgmvVfs::relative_path_lexical("romfs:/data", "romfs:/data").empty());
    TEST_CHECK(RpgmvVfs::relative_path_lexical("sdmc:/data/x", "romfs:/data").empty());
    TEST_CHECK(RpgmvVfs::relative_path_lexical("/home/u/\xE6\xA0\xB7\xE6\x9C\xAC/www/img/x.png",
                                               "/home/u/\xE6\xA0\xB7\xE6\x9C\xAC/www") == "img/x.png");

    // Clean extension candidates (no legacy hardcoded cross-stem aliases).
    const auto c1 = RpgmvVfs::extension_candidates("img/pictures/a.png");
    TEST_CHECK(c1.size() == 2u && c1[0] == "img/pictures/a.png" && c1[1] == "img/pictures/a.rpgmvp");
    const auto c2 = RpgmvVfs::extension_candidates("audio/bgm/x.m4a");
    TEST_CHECK(c2.size() == 3u && c2[1] == "audio/bgm/x.rpgmvo" && c2[2] == "audio/bgm/x.ogg");
    const auto c3 = RpgmvVfs::extension_candidates("audio/se/a.rpgmvo");
    TEST_CHECK(c3.size() == 2u && c3[1] == "audio/se/a.ogg");
    const auto c4 = RpgmvVfs::extension_candidates("data/system.json");
    TEST_CHECK(c4.size() == 1u);
    const auto c5 = RpgmvVfs::extension_candidates("img.d/noext");
    TEST_CHECK(c5.size() == 1u);
    std::printf("[TEST] URL decode + raw UTF-8 nested + lexical romfs:/ sdmc:/ normalization OK\n");
}

void test_synthetic_vfs() {
    const RpgmvKey key = test_key();
    TempDir tmp;
    const fs::path www = tmp.path / "Game" / "www";
    write_file(www / "data" / "System.json",
               std::string(R"({"gameTitle":"t","encryptionKey":")") + std::string(kSampleKeyHex) + "\"}");
    write_file(www / "data" / "Actors.json",
               std::string("[null,{\"id\":1,\"name\":\"\xE5\xBC\x9F\xE5\xBC\x9F\"}]")); // 弟弟
    const RgbaImage img = make_gradient(37, 21, true);
    std::vector<std::uint8_t> png;
    std::string err;
    TEST_CHECK(encode_png_bytes(img, png, err));
    std::vector<std::uint8_t> enc;
    TEST_CHECK(encrypt_rpgmv(png, key, enc, err));
    write_file(www / "img" / "pictures" / "22" / "E_\xE7\xBB\x93\xE8\xA1\xA3_Horizon1.rpgmvp", enc);
    write_file(www / "img" / "pictures" / "87" / "Fish_\xE4\xB8\x89\xE5\x88\xBA\xE9\xB1\xBC.rpgmvp", enc);
    write_file(www / "img" / "system" / "Window.png", png);
    const auto blob = random_bytes(4096, 21u);
    std::vector<std::uint8_t> blob_enc;
    TEST_CHECK(encrypt_rpgmv(blob, key, blob_enc, err));
    write_file(www / "audio" / "se" / "Cursor1.rpgmvo", blob_enc);
    write_file(www / "fonts" / "gamefont.css", std::string("@font-face{}"));

    RpgmvVfs vfs;
    // Mount through the parent (has www/ child) -> resolves into www.
    TEST_CHECK_MSG(vfs.mount((tmp.path / "Game").string(), err), err);
    TEST_CHECK(vfs.mounted());
    TEST_CHECK(vfs.has_key() && vfs.key() == key);
    TEST_CHECK(vfs.indexed_file_count() == 7u);
    TEST_CHECK(RpgmvVfs::relative_path_lexical(vfs.root(), (tmp.path / "Game").string()) == "www");

    // Raw UTF-8 nested path (Nupu_AnimeSetter) AND %XX / %2F percent-encoded lookup.
    TEST_CHECK(vfs.exists("img/pictures/22/E_\xE7\xBB\x93\xE8\xA1\xA3_Horizon1.png"));
    TEST_CHECK(vfs.exists("img/pictures/22%2FE_%E7%BB%93%E8%A1%A3_Horizon1.png"));
    TEST_CHECK(vfs.exists("IMG/Pictures/87/Fish_%E4%B8%89%E5%88%BA%E9%B1%BC.png"));
    TEST_CHECK(vfs.resolve("img/pictures/87/Fish_%E4%B8%89%E5%88%BA%E9%B1%BC.png") ==
               std::optional<std::string>(
                   "img/pictures/87/fish_\xE4\xB8\x89\xE5\x88\xBA\xE9\xB1\xBC.rpgmvp"));
    TEST_CHECK(vfs.file_size("img/pictures/22/E_\xE7\xBB\x93\xE8\xA1\xA3_Horizon1.png") ==
               std::optional<std::uint64_t>(png.size()));
    std::vector<std::uint8_t> got;
    TEST_CHECK(vfs.read_file("img/pictures/87/Fish_%E4%B8%89%E5%88%BA%E9%B1%BC.png", got, err));
    TEST_CHECK(got == png);
    TEST_CHECK(vfs.read_raw("img/pictures/22/E_\xE7\xBB\x93\xE8\xA1\xA3_Horizon1.rpgmvp", got, err));
    TEST_CHECK(got == enc);
    // Reverse fallback (.rpgmvp request -> plain .png entry).
    TEST_CHECK(vfs.read_file("img/system/Window.rpgmvp", got, err));
    TEST_CHECK(got == png);
    RgbaImage dec;
    TEST_CHECK_MSG(
        load_image_from_vfs(vfs, "img/pictures/22/E_\xE7\xBB\x93\xE8\xA1\xA3_Horizon1.png", dec, err),
        err);
    TEST_CHECK(dec.width == 37 && dec.height == 21 && dec.rgba == with_alpha_bleed(img).rgba);

    // Audio lookups: extension-less / .ogg / .m4a all hit the encrypted .rpgmvo.
    for (const char* p : {"audio/se/Cursor1", "audio/se/Cursor1.ogg", "audio/se/cursor1.m4a",
                          "audio/se/Cursor1.rpgmvo"}) {
        auto s = vfs.open_audio_stream(p, err);
        TEST_CHECK_MSG(s != nullptr, std::string(p) + ": " + err);
        check_stream_equals(*s, blob, 5u);
    }
    TEST_CHECK(vfs.open_audio_stream("audio/se/Missing", err) == nullptr);
    TEST_CHECK(!err.empty());
    auto st = vfs.open_stream("audio/se/Cursor1.ogg", err);
    TEST_CHECK(st != nullptr);
    check_stream_equals(*st, blob, 6u);

    std::string text;
    TEST_CHECK(vfs.read_text("data/actors.json", text, err));
    TEST_CHECK(text.find("\xE5\xBC\x9F\xE5\xBC\x9F") != std::string::npos);
    TEST_CHECK(!vfs.read_file("data/Nope.json", got, err));
    TEST_CHECK(err.find("not found") != std::string::npos);
    TEST_CHECK(!vfs.exists("data/Nope.json"));
    TEST_CHECK(!vfs.file_size("data/Nope.json").has_value());
    TEST_CHECK(vfs.host_path("fonts/GameFont.css").has_value());

    auto listed = vfs.list_entries_with_prefix("IMG/");
    TEST_CHECK(listed.size() == 3u);
    std::size_t visited = 0u;
    vfs.for_each_entry([&](const std::string&, std::uint64_t) { ++visited; });
    TEST_CHECK(visited == 7u);

    // Memory overlay: highest priority, plaintext, wins over every extension candidate.
    const std::vector<std::uint8_t> skin = {'S', 'K', 'I', 'N'};
    vfs.set_memory_overlay("img/pictures/87/Fish_\xE4\xB8\x89\xE5\x88\xBA\xE9\xB1\xBC.png", skin);
    TEST_CHECK(vfs.overlay_count() == 1u);
    TEST_CHECK(vfs.read_file("img/pictures/87/Fish_%E4%B8%89%E5%88%BA%E9%B1%BC.rpgmvp", got, err) &&
               got == skin);
    TEST_CHECK(vfs.file_size("img/pictures/87/fish_\xE4\xB8\x89\xE5\x88\xBA\xE9\xB1\xBC.png") ==
               std::optional<std::uint64_t>(4u));
    auto os = vfs.open_stream("img/pictures/87/FISH_%E4%B8%89%E5%88%BA%E9%B1%BC.PNG", err);
    TEST_CHECK(os != nullptr);
    check_stream_equals(*os, skin, 8u);
    vfs.set_memory_overlay("data/NewFile.json", {'{', '}'});
    TEST_CHECK(vfs.exists("data/newfile.json"));
    TEST_CHECK(vfs.list_entries_with_prefix("data").size() == 3u);
    TEST_CHECK(vfs.clear_memory_overlay("img/pictures/87/fish_%E4%B8%89%E5%88%BA%E9%B1%BC.png"));
    TEST_CHECK(!vfs.clear_memory_overlay("img/pictures/87/fish_%E4%B8%89%E5%88%BA%E9%B1%BC.png"));
    TEST_CHECK(vfs.read_file("img/pictures/87/Fish_\xE4\xB8\x89\xE5\x88\xBA\xE9\xB1\xBC.png", got, err) &&
               got == png);
    vfs.clear_memory_overlay();
    TEST_CHECK(vfs.overlay_count() == 0u && !vfs.exists("data/newfile.json"));

    // Encrypted reads without a key fail cleanly.
    RpgmvVfs nokey;
    write_file(tmp.path / "nokey" / "data" / "System.json", std::string(R"({"gameTitle":"x"})"));
    write_file(tmp.path / "nokey" / "img" / "a.rpgmvp", enc);
    TEST_CHECK(nokey.mount((tmp.path / "nokey").string(), err));
    TEST_CHECK(!nokey.has_key());
    TEST_CHECK(!nokey.read_file("img/a.png", got, err));
    TEST_CHECK(nokey.open_stream("img/a.png", err) == nullptr);
    nokey.set_key(key);
    TEST_CHECK(nokey.read_file("img/a.png", got, err) && got == png);

    // Corrupted encrypted file is rejected with a clear error.
    auto broken = enc;
    broken[0] = 'X';
    write_file(tmp.path / "nokey" / "img" / "b.rpgmvp", broken);
    TEST_CHECK(nokey.mount((tmp.path / "nokey").string(), err));
    TEST_CHECK(!nokey.has_key()); // mount() resets any previously injected key
    TEST_CHECK(!nokey.read_file("img/b.png", got, err));
    TEST_CHECK(err.find("no valid encryption key") != std::string::npos);
    nokey.set_key(key);
    TEST_CHECK(!nokey.read_file("img/b.png", got, err));
    TEST_CHECK(err.find("mismatch") != std::string::npos);
    TEST_CHECK(nokey.open_stream("img/b.png", err) == nullptr);
    TEST_CHECK(err.find("mismatch") != std::string::npos);

    // Mount failures.
    RpgmvVfs bad;
    TEST_CHECK(!bad.mount((tmp.path / "does_not_exist").string(), err));
    TEST_CHECK(!bad.mounted());
    TEST_CHECK(!bad.mount("", err));
    fs::create_directories(tmp.path / "empty");
    TEST_CHECK(!bad.mount((tmp.path / "empty").string(), err));
    TEST_CHECK(err.find("System.json") != std::string::npos);
    vfs.clear();
    TEST_CHECK(!vfs.mounted() && vfs.indexed_file_count() == 0u && !vfs.has_key());
    std::printf("[TEST] synthetic RpgmvVfs (fallback/case/UTF-8/URL/overlay/stream/errors) OK\n");
}

void test_binary_vfs_index_and_data_preload() {
    TempDir tmp;
    fs::create_directories(tmp.path / "data");
    fs::create_directories(tmp.path / "img" / "pictures" / "22");
    fs::create_directories(tmp.path / "JS");

    const std::string key_hex = "0123456789abcdef0123456789abcdef";
    const std::string sys_json =
        R"({"hasEncryptedImages":true,"hasEncryptedAudio":true,"encryptionKey":")" + key_hex + R"("})";
    const std::string map1_json = R"({"displayName":"TestMap1","width":17,"height":13})";
    const std::string actors_json = R"([null,{"id":1,"name":"TestHero"}])";
    write_file(tmp.path / "data" / "System.json", sys_json);
    write_file(tmp.path / "data" / "Map001.json", map1_json);
    write_file(tmp.path / "data" / "Actors.json", actors_json);
    const std::string js_src = "var ok = true;";
    write_file(tmp.path / "JS" / "Main.js", js_src);

    // Encrypted .rpgmvp asset with nested UTF-8 filename to test SVFS1 UTF-8 key + sized fast-read.
    RpgmvKey k{};
    std::string err;
    TEST_CHECK(parse_encryption_key_hex(key_hex, k));
    RgbaImage sample_img = make_gradient(12, 8, true);
    std::vector<std::uint8_t> png_bytes;
    TEST_CHECK(encode_png_bytes(sample_img, png_bytes, err));
    std::vector<std::uint8_t> enc_bytes;
    TEST_CHECK(encrypt_rpgmv(png_bytes, k, enc_bytes, err));
    write_file(tmp.path / "img" / "pictures" / "22" / "E_\xE7\xBB\x93\xE8\xA1\xA3_Horizon1.rpgmvp",
               enc_bytes);

    // 1. Mount without index -> directory walk fallback (`used_binary_index() == false`).
    RpgmvVfs vfs_walk;
    TEST_CHECK_MSG(vfs_walk.mount(tmp.path.string(), err), err);
    TEST_CHECK(!vfs_walk.used_binary_index());
    const std::size_t expected_count = vfs_walk.indexed_file_count();
    const std::uint64_t expected_bytes = vfs_walk.indexed_total_bytes();
    TEST_CHECK(expected_count == 5u);

    // 2. Build offline SVFS1 binary index via `scripts/build-vfs-index.py`.
    const fs::path script_path = fs::path(WINTER_SOURCE_DIR) / "scripts" / "build-vfs-index.py";
    const std::string cmd =
        "python3 \"" + script_path.string() + "\" \"" + tmp.path.string() + "\" >/dev/null";
    const int rc = std::system(cmd.c_str());
    TEST_CHECK(rc == 0);
    TEST_CHECK(fs::is_regular_file(tmp.path / "winter_vfs.idx"));

    // 3. Re-mount with binary index -> zero directory walk (`used_binary_index() == true`).
    RpgmvVfs vfs_bin;
    TEST_CHECK_MSG(vfs_bin.mount(tmp.path.string(), err), err);
    TEST_CHECK(vfs_bin.used_binary_index());
    TEST_CHECK(vfs_bin.indexed_file_count() == expected_count);
    TEST_CHECK(vfs_bin.indexed_total_bytes() == expected_bytes);
    TEST_CHECK(!vfs_bin.exists("winter_vfs.idx"));

    // Verify encrypted UTF-8 nested asset reads & decrypts via raw_size fast-read path.
    RgbaImage decoded{};
    TEST_CHECK_MSG(load_image_from_vfs(
                       vfs_bin, "img/pictures/22/E_\xE7\xBB\x93\xE8\xA1\xA3_Horizon1.png", decoded,
                       err),
                   err);
    TEST_CHECK(decoded.width == 12 && decoded.height == 8 &&
               decoded.rgba == with_alpha_bleed(sample_img).rgba);
    TEST_CHECK(decoded.has_non_empty_bounds);

    // 4. Preload data/*.json into RAM cache and prove zero disk I/O after preload + overlay precedence.
    const std::size_t preloaded = vfs_bin.preload_data_files();
    TEST_CHECK(preloaded == 3u);
    TEST_CHECK(vfs_bin.preloaded_data_file_count() == 3u);
    TEST_CHECK(vfs_bin.preloaded_data_bytes() ==
               sys_json.size() + map1_json.size() + actors_json.size());

    std::error_code rm_ec;
    fs::remove(tmp.path / "data" / "Map001.json", rm_ec);
    std::string cached_map;
    TEST_CHECK_MSG(vfs_bin.read_text("data/Map001.json", cached_map, err), err);
    TEST_CHECK(cached_map == map1_json);

    const std::string ov = R"({"displayName":"Overlay"})";
    vfs_bin.set_memory_overlay("data/Map001.json", std::vector<std::uint8_t>(ov.begin(), ov.end()));
    std::string ov_map;
    TEST_CHECK_MSG(vfs_bin.read_text("data/Map001.json", ov_map, err), err);
    TEST_CHECK(ov_map == ov);

    // 5. Corrupt winter_vfs.idx falls back safely to directory walk.
    write_file(tmp.path / "winter_vfs.idx", std::vector<std::uint8_t>{0xDE, 0xAD, 0xBE, 0xEF});
    RpgmvVfs vfs_corrupt;
    TEST_CHECK_MSG(vfs_corrupt.mount(tmp.path.string(), err), err);
    TEST_CHECK(!vfs_corrupt.used_binary_index());
    TEST_CHECK(!vfs_corrupt.exists("winter_vfs.idx"));

    std::printf("[TEST] SVFS1 binary VFS index (winter_vfs.idx) + sized fast-read + preload_data_files OK\n");
}

void test_override_directory() {
    auto make_solid = [](int w, int h, std::uint8_t r, std::uint8_t g, std::uint8_t b,
                         std::uint8_t a) {
        RgbaImage img;
        img.width = w;
        img.height = h;
        img.rgba.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u);
        for (std::size_t i = 0u; i < img.rgba.size(); i += 4u) {
            img.rgba[i + 0u] = r;
            img.rgba[i + 1u] = g;
            img.rgba[i + 2u] = b;
            img.rgba[i + 3u] = a;
        }
        return img;
    };

    const RpgmvKey key = test_key();
    const std::string sys_json =
        std::string(R"({"hasEncryptedImages":true,"hasEncryptedAudio":true,"encryptionKey":")") +
        std::string(kSampleKeyHex) + R"("})";
    const std::string base_map_json = R"({"displayName":"BaseMap"})";
    const std::string override_map_json = R"({"displayName":"OverrideMap","patched":true})";

    std::string err;
    const RgbaImage red_img = make_solid(4, 4, 220u, 20u, 20u, 255u);
    const RgbaImage blue_img = make_solid(4, 4, 20u, 40u, 230u, 255u);
    const RgbaImage green_img = make_solid(6, 4, 20u, 210u, 30u, 255u);
    std::vector<std::uint8_t> red_png, blue_png, green_png;
    std::vector<std::uint8_t> red_enc, blue_enc, green_enc;
    TEST_CHECK(encode_png_bytes(red_img, red_png, err));
    TEST_CHECK(encode_png_bytes(blue_img, blue_png, err));
    TEST_CHECK(encode_png_bytes(green_img, green_png, err));
    TEST_CHECK(encrypt_rpgmv(red_png, key, red_enc, err));
    TEST_CHECK(encrypt_rpgmv(blue_png, key, blue_enc, err));
    TEST_CHECK(encrypt_rpgmv(green_png, key, green_enc, err));

    TempDir tmp;

    // 1. Unmounted / missing / empty override directory safely returns 0.
    {
        RpgmvVfs unmounted;
        TEST_CHECK(unmounted.apply_override_directory((tmp.path / "missing").string()) == 0u);
        TEST_CHECK(unmounted.override_directory_file_count() == 0u);
    }

    // 2. Sibling auto-detection when mounting `.../clean_v104` alongside `.../switch_overrides`.
    const fs::path base_dir = tmp.path / "clean_v104";
    const fs::path ov_dir = tmp.path / "switch_overrides";
    const fs::path empty_ov = tmp.path / "empty_overrides";
    fs::create_directories(empty_ov);

    write_file(base_dir / "data" / "System.json", sys_json);
    write_file(base_dir / "data" / "Map001.json", base_map_json);
    write_file(base_dir / "img" / "pictures" / "Tutorial_01.rpgmvp", red_enc);
    write_file(base_dir / "img" / "pictures" / "PlainOverride.rpgmvp", red_enc);
    write_file(base_dir / "img" / "system" / "Window.png", red_png);
    write_file(base_dir / "img" / "pictures" / "Untouched.rpgmvp", blue_enc);

    write_file(ov_dir / "img" / "pictures" / "Tutorial_01.rpgmvp", green_enc);
    write_file(ov_dir / "img" / "pictures" / "PlainOverride.png", green_png);
    write_file(ov_dir / "img" / "system" / "Window.rpgmvp", green_enc);
    write_file(ov_dir / "data" / "Map001.json", override_map_json);
    write_file(ov_dir / "img" / "pictures" / "BrandNew.png", green_png);

    RpgmvVfs vfs;
    TEST_CHECK_MSG(vfs.mount(base_dir.string(), err), err);
    TEST_CHECK(vfs.override_directory_file_count() == 5u);
    TEST_CHECK(vfs.indexed_file_count() == 7u);

    const std::uint64_t expected_total =
        static_cast<std::uint64_t>(sys_json.size()) +
        static_cast<std::uint64_t>(override_map_json.size()) +
        static_cast<std::uint64_t>(green_enc.size()) + // Tutorial_01.rpgmvp
        static_cast<std::uint64_t>(green_png.size()) + // PlainOverride.png
        static_cast<std::uint64_t>(green_enc.size()) + // Window.rpgmvp
        static_cast<std::uint64_t>(blue_enc.size()) +  // Untouched.rpgmvp
        static_cast<std::uint64_t>(green_png.size());  // BrandNew.png
    TEST_CHECK(vfs.indexed_total_bytes() == expected_total);
    std::uint64_t walked_total = 0u;
    vfs.for_each_entry([&](const std::string&, std::uint64_t sz) { walked_total += sz; });
    TEST_CHECK(walked_total == expected_total);

    // 2a. Encrypted .rpgmvp overriding base .rpgmvp.
    {
        const auto hp = vfs.host_path("img/pictures/Tutorial_01.png");
        TEST_CHECK(hp.has_value() && hp->find("switch_overrides") != std::string::npos);
        TEST_CHECK(vfs.file_size("img/pictures/Tutorial_01.png") ==
                   std::optional<std::uint64_t>(green_png.size()));
        RgbaImage got{};
        TEST_CHECK_MSG(load_image_from_vfs(vfs, "img/pictures/Tutorial_01.png", got, err), err);
        TEST_CHECK(got.width == 6 && got.height == 4 && got.rgba == green_img.rgba);
    }

    // 2b. Plaintext .png overriding base .rpgmvp (both .png and .rpgmvp queries hit override).
    {
        TEST_CHECK(vfs.resolve("img/pictures/PlainOverride.rpgmvp") ==
                   std::optional<std::string>("img/pictures/plainoverride.png"));
        const auto hp_enc = vfs.host_path("img/pictures/PlainOverride.rpgmvp");
        const auto hp_png = vfs.host_path("img/pictures/PlainOverride.png");
        TEST_CHECK(hp_enc.has_value() && hp_png.has_value() && *hp_enc == *hp_png);
        TEST_CHECK(hp_enc->find("switch_overrides") != std::string::npos);
        std::vector<std::uint8_t> got;
        TEST_CHECK_MSG(vfs.read_file("img/pictures/PlainOverride.rpgmvp", got, err), err);
        TEST_CHECK(got == green_png);
        auto stream = vfs.open_stream("img/pictures/PlainOverride.rpgmvp", err);
        TEST_CHECK(stream != nullptr);
        std::vector<std::uint8_t> streamed(green_png.size());
        TEST_CHECK(stream->read(streamed.data(), streamed.size()) == streamed.size());
        TEST_CHECK(streamed == green_png);
    }

    // 2c. Encrypted .rpgmvp overriding base plaintext .png.
    {
        TEST_CHECK(vfs.resolve("img/system/Window.png") ==
                   std::optional<std::string>("img/system/window.rpgmvp"));
        const auto hp_png = vfs.host_path("img/system/Window.png");
        TEST_CHECK(hp_png.has_value() && hp_png->find("switch_overrides") != std::string::npos);
        RgbaImage got{};
        TEST_CHECK_MSG(load_image_from_vfs(vfs, "img/system/Window.png", got, err), err);
        TEST_CHECK(got.width == 6 && got.height == 4 && got.rgba == green_img.rgba);
    }

    // 2d. Un-overridden file still resolves to clean_v104; brand-new file resolves to switch_overrides.
    {
        const auto hp_base = vfs.host_path("img/pictures/Untouched.png");
        TEST_CHECK(hp_base.has_value() && hp_base->find("clean_v104") != std::string::npos);
        RgbaImage got_base{};
        TEST_CHECK_MSG(load_image_from_vfs(vfs, "img/pictures/Untouched.png", got_base, err), err);
        TEST_CHECK(got_base.width == 4 && got_base.height == 4 && got_base.rgba == blue_img.rgba);

        const auto hp_new = vfs.host_path("img/pictures/BrandNew.png");
        TEST_CHECK(hp_new.has_value() && hp_new->find("switch_overrides") != std::string::npos);
        RgbaImage got_new{};
        TEST_CHECK_MSG(load_image_from_vfs(vfs, "img/pictures/BrandNew.png", got_new, err), err);
        TEST_CHECK(got_new.width == 6 && got_new.height == 4 && got_new.rgba == green_img.rgba);
    }

    // 2e. Overridden data/*.json is visible both directly and after preload_data_files().
    {
        std::string map_text;
        TEST_CHECK_MSG(vfs.read_text("data/Map001.json", map_text, err), err);
        TEST_CHECK(map_text == override_map_json);
        TEST_CHECK(vfs.preload_data_files() == 2u);
        TEST_CHECK_MSG(vfs.read_text("data/Map001.json", map_text, err), err);
        TEST_CHECK(map_text == override_map_json);
    }

    // 2f. Missing/empty/idempotent re-apply and clear() behavior.
    TEST_CHECK(vfs.apply_override_directory((tmp.path / "does_not_exist").string()) == 0u);
    TEST_CHECK(vfs.apply_override_directory(empty_ov.string()) == 0u);
    TEST_CHECK(vfs.apply_override_directory(ov_dir.string()) == 5u);
    TEST_CHECK(vfs.override_directory_file_count() == 5u);
    TEST_CHECK(vfs.indexed_total_bytes() == expected_total);

    vfs.clear();
    TEST_CHECK(vfs.override_directory_file_count() == 0u);

    // 3. Explicit apply_override_directory() on a non-clean_v104 SVFS1 mount AFTER preload_data_files().
    const fs::path custom_base = tmp.path / "custom_game";
    write_file(custom_base / "data" / "System.json", sys_json);
    write_file(custom_base / "data" / "Map001.json", base_map_json);
    write_file(custom_base / "img" / "pictures" / "Tutorial_01.rpgmvp", red_enc);

    const fs::path script_path = fs::path(WINTER_SOURCE_DIR) / "scripts" / "build-vfs-index.py";
    const std::string cmd =
        "python3 \"" + script_path.string() + "\" \"" + custom_base.string() + "\" >/dev/null";
    TEST_CHECK(std::system(cmd.c_str()) == 0);

    RpgmvVfs vfs_explicit;
    TEST_CHECK_MSG(vfs_explicit.mount(custom_base.string(), err), err);
    TEST_CHECK(vfs_explicit.used_binary_index());
    TEST_CHECK(vfs_explicit.override_directory_file_count() == 0u);
    TEST_CHECK(vfs_explicit.preload_data_files() == 2u);

    std::string map_before;
    TEST_CHECK_MSG(vfs_explicit.read_text("data/Map001.json", map_before, err), err);
    TEST_CHECK(map_before == base_map_json);

    TEST_CHECK(vfs_explicit.apply_override_directory(ov_dir.string()) == 5u);
    TEST_CHECK(vfs_explicit.override_directory_file_count() == 5u);

    std::string map_after;
    TEST_CHECK_MSG(vfs_explicit.read_text("data/Map001.json", map_after, err), err);
    TEST_CHECK(map_after == override_map_json);
    TEST_CHECK(vfs_explicit.preloaded_data_bytes() == sys_json.size() + override_map_json.size());

    RgbaImage tut_after{};
    TEST_CHECK_MSG(load_image_from_vfs(vfs_explicit, "img/pictures/Tutorial_01.png", tut_after, err),
                   err);
    TEST_CHECK(tut_after.width == 6 && tut_after.height == 4 && tut_after.rgba == green_img.rgba);

    std::printf("[TEST] RpgmvVfs switch_overrides directory layer (auto/explicit/counterpart/cache) OK\n");
}

void test_png_color_types() {
    std::string err;
    RgbaImage out;
    // 1. Palette + tRNS (4x2).
    {
        PngSpec s;
        s.width = 4;
        s.height = 2;
        s.color_type = PNG_COLOR_TYPE_PALETTE;
        s.bit_depth = 8;
        s.palette = {{255, 0, 0}, {0, 255, 0}, {0, 0, 255}, {10, 20, 30}};
        s.trns_alpha = {0, 128};
        s.rows = {{0, 1, 2, 3}, {3, 2, 1, 0}};
        const auto bytes = write_png(s);
        TEST_CHECK_MSG(decode_image_rgba(bytes, out, err), err);
        TEST_CHECK(out.width == 4 && out.height == 2 && out.rgba.size() == 32u);
        // (0,0) has alpha==0 and receives 8-neighbor alpha-weighted bleed from (1,0),(0,1),(1,1):
        // sum_a=638 -> R=(2550+319)/638=4, G=(37740+319)/638=59, B=(72675+319)/638=114, A=0.
        TEST_CHECK(px(out, 0, 0)[0] == 4 && px(out, 0, 0)[1] == 59 && px(out, 0, 0)[2] == 114 &&
                   px(out, 0, 0)[3] == 0);
        TEST_CHECK(px(out, 1, 0)[1] == 255 && px(out, 1, 0)[3] == 128);
        TEST_CHECK(px(out, 2, 0)[2] == 255 && px(out, 2, 0)[3] == 255);
        TEST_CHECK(px(out, 0, 1)[0] == 10 && px(out, 0, 1)[1] == 20 && px(out, 0, 1)[2] == 30 &&
                   px(out, 0, 1)[3] == 255);
    }
    // 2. Palette 4-bit without tRNS.
    {
        PngSpec s;
        s.width = 3;
        s.height = 1;
        s.color_type = PNG_COLOR_TYPE_PALETTE;
        s.bit_depth = 4;
        s.palette = {{1, 2, 3}, {4, 5, 6}, {7, 8, 9}};
        s.rows = {{0x01, 0x20}};
        const auto bytes = write_png(s);
        TEST_CHECK_MSG(decode_image_rgba(bytes, out, err), err);
        TEST_CHECK(out.width == 3 && px(out, 0, 0)[0] == 1 && px(out, 1, 0)[1] == 5 &&
                   px(out, 2, 0)[2] == 9 && px(out, 2, 0)[3] == 255);
    }
    // 3. Gray 1-bit.
    {
        PngSpec s;
        s.width = 8;
        s.height = 1;
        s.color_type = PNG_COLOR_TYPE_GRAY;
        s.bit_depth = 1;
        s.rows = {{0xA5}};
        const auto bytes = write_png(s);
        TEST_CHECK_MSG(decode_image_rgba(bytes, out, err), err);
        TEST_CHECK(px(out, 0, 0)[0] == 255 && px(out, 1, 0)[0] == 0 && px(out, 7, 0)[2] == 255);
        TEST_CHECK(px(out, 1, 0)[3] == 255);
    }
    // 4. Gray 16-bit + tRNS color key.
    {
        PngSpec s;
        s.width = 2;
        s.height = 1;
        s.color_type = PNG_COLOR_TYPE_GRAY;
        s.bit_depth = 16;
        s.gray_trns = true;
        s.trns_color.gray = 0x0000;
        s.rows = {{0x00, 0x00, 0xFF, 0xFF}};
        const auto bytes = write_png(s);
        TEST_CHECK_MSG(decode_image_rgba(bytes, out, err), err);
        TEST_CHECK(px(out, 0, 0)[3] == 0 && px(out, 1, 0)[0] == 255 && px(out, 1, 0)[3] == 255);
    }
    // 5. Gray + alpha 8-bit.
    {
        PngSpec s;
        s.width = 1;
        s.height = 1;
        s.color_type = PNG_COLOR_TYPE_GRAY_ALPHA;
        s.bit_depth = 8;
        s.rows = {{77, 33}};
        const auto bytes = write_png(s);
        TEST_CHECK_MSG(decode_image_rgba(bytes, out, err), err);
        TEST_CHECK(px(out, 0, 0)[0] == 77 && px(out, 0, 0)[1] == 77 && px(out, 0, 0)[2] == 77 &&
                   px(out, 0, 0)[3] == 33);
    }
    // 6. RGB 8-bit and RGBA 16-bit + Adam7 interlace.
    {
        PngSpec s;
        s.width = 2;
        s.height = 1;
        s.color_type = PNG_COLOR_TYPE_RGB;
        s.bit_depth = 8;
        s.rows = {{1, 2, 3, 4, 5, 6}};
        const auto bytes = write_png(s);
        TEST_CHECK_MSG(decode_image_rgba(bytes, out, err), err);
        TEST_CHECK(px(out, 1, 0)[0] == 4 && px(out, 1, 0)[2] == 6 && px(out, 1, 0)[3] == 255);
    }
    {
        PngSpec s;
        s.width = 9;
        s.height = 9;
        s.color_type = PNG_COLOR_TYPE_RGB_ALPHA;
        s.bit_depth = 16;
        s.interlace = true;
        for (int y = 0; y < 9; ++y) {
            std::vector<png_byte> row;
            for (int x = 0; x < 9; ++x) {
                const std::uint16_t r = static_cast<std::uint16_t>(x * 0x1F00 + 0x00FF);
                const std::uint16_t g = static_cast<std::uint16_t>(y * 0x1F00);
                const std::uint16_t b = 0x8000;
                const std::uint16_t a = static_cast<std::uint16_t>(0xFFFF - x * 0x1000);
                for (std::uint16_t v : {r, g, b, a}) {
                    row.push_back(static_cast<png_byte>(v >> 8));
                    row.push_back(static_cast<png_byte>(v & 0xFF));
                }
            }
            s.rows.push_back(row);
        }
        const auto bytes = write_png(s);
        int pw = 0;
        int ph = 0;
        TEST_CHECK(probe_image_dimensions(bytes, pw, ph) && pw == 9 && ph == 9);
        TEST_CHECK_MSG(decode_image_rgba(bytes, out, err), err);
        TEST_CHECK(out.width == 9 && out.height == 9);
        TEST_CHECK(px(out, 3, 5)[0] == 0x5D && px(out, 3, 5)[1] == 0x9B &&
                   px(out, 3, 5)[2] == 0x80 && px(out, 3, 5)[3] == 0xCF);
    }
    // Truncated / garbage inputs.
    {
        const RgbaImage g = make_gradient(16, 16, true);
        std::vector<std::uint8_t> bytes;
        TEST_CHECK(encode_png_bytes(g, bytes, err));
        bytes.resize(bytes.size() / 2u);
        TEST_CHECK(!decode_image_rgba(bytes, out, err));
        TEST_CHECK(out.empty());
        const std::vector<std::uint8_t> junk = {1, 2, 3, 4, 5};
        TEST_CHECK(!decode_image_rgba(junk, out, err));
        TEST_CHECK(sniff_image_format(junk) == ImageFormat::Unknown);
        int w = 0;
        int h = 0;
        TEST_CHECK(!probe_image_dimensions(junk, w, h));
    }
    std::printf("[TEST] PNG palette/tRNS/gray/16-bit/interlace decode OK\n");
}

void test_base64_and_data_urls() {
    const std::pair<const char*, const char*> vectors[] = {
        {"", ""}, {"f", "Zg=="}, {"fo", "Zm8="}, {"foo", "Zm9v"},
        {"foob", "Zm9vYg=="}, {"fooba", "Zm9vYmE="}, {"foobar", "Zm9vYmFy"},
    };
    for (const auto& [plain, enc] : vectors) {
        const std::string_view p(plain);
        const std::vector<std::uint8_t> bytes(p.begin(), p.end());
        TEST_CHECK(base64_encode(bytes) == enc);
        std::vector<std::uint8_t> back;
        TEST_CHECK(base64_decode(enc, back));
        TEST_CHECK(back == bytes);
    }
    std::vector<std::uint8_t> out;
    TEST_CHECK(base64_decode("Zm9v\r\nYmFy", out) && out.size() == 6u);
    TEST_CHECK(base64_decode("Zm8", out) && out.size() == 2u);
    TEST_CHECK(!base64_decode("Zm9v!", out));
    TEST_CHECK(!base64_decode("Z", out));
    TEST_CHECK(!base64_decode("Zg==Zg==", out));
    TEST_CHECK(!base64_decode("Zg===", out));
    const auto rnd = random_bytes(1000, 99u);
    TEST_CHECK(base64_decode(base64_encode(rnd), out) && out == rnd);

    std::string err;
    // PNG data URL: lossless round-trip on all alpha>0 pixels + exact A4d alpha==0 bleed.
    const RgbaImage g = make_gradient(64, 40, true);
    std::string url;
    TEST_CHECK(encode_png_data_url(g, url, err));
    TEST_CHECK(url.rfind("data:image/png;base64,", 0) == 0);
    RgbaImage back;
    TEST_CHECK_MSG(decode_data_url(url, back, err), err);
    TEST_CHECK(back.width == 64 && back.height == 40 && back.rgba == with_alpha_bleed(g).rgba);

    // JPEG data URL (sai_Scenefile thumbnail path): lossy but close; alpha flattened on black.
    RgbaImage opaque = make_gradient(96, 64, false);
    TEST_CHECK(encode_jpeg_data_url(opaque, 92, url, err));
    TEST_CHECK(url.rfind("data:image/jpeg;base64,", 0) == 0);
    std::string mime;
    std::vector<std::uint8_t> raw;
    TEST_CHECK(decode_data_url_bytes(url, mime, raw, err) && mime == "image/jpeg");
    TEST_CHECK(raw.size() > 4u && raw[0] == 0xFFu && raw[1] == 0xD8u);
    int pw = 0;
    int ph = 0;
    TEST_CHECK(probe_image_dimensions(raw, pw, ph) && pw == 96 && ph == 64);
    TEST_CHECK_MSG(decode_data_url(url, back, err), err);
    TEST_CHECK(back.width == 96 && back.height == 64);
    double total = 0.0;
    for (std::size_t i = 0; i < back.rgba.size(); ++i) {
        if (i % 4u == 3u) {
            TEST_CHECK(back.rgba[i] == 255u);
            continue;
        }
        total += std::abs(static_cast<int>(back.rgba[i]) - static_cast<int>(opaque.rgba[i]));
    }
    TEST_CHECK(total / (96.0 * 64.0 * 3.0) < 6.0);
    RgbaImage clear;
    clear.width = 16;
    clear.height = 16;
    clear.rgba.assign(16u * 16u * 4u, 0u);
    for (std::size_t i = 0; i < clear.rgba.size(); i += 4u) clear.rgba[i] = 255u;
    TEST_CHECK(encode_jpeg_data_url(clear, 90, url, err));
    TEST_CHECK(decode_data_url(url, back, err));
    TEST_CHECK(px(back, 8, 8)[0] < 8u && px(back, 8, 8)[3] == 255u);

    std::string png_url;
    TEST_CHECK(encode_png_data_url(g, png_url, err));
    std::string upper =
        "DATA:IMAGE/PNG;BASE64," + png_url.substr(std::string("data:image/png;base64,").size());
    TEST_CHECK(decode_data_url(upper, back, err) && back.width == 64);
    TEST_CHECK(!decode_data_url("data:image/gif;base64,R0lGOD", back, err));
    TEST_CHECK(!decode_data_url("data:image/png,rawtext", back, err));
    TEST_CHECK(!decode_data_url("data:image/png;base64", back, err));
    TEST_CHECK(!decode_data_url("http://x/y.png", back, err));
    TEST_CHECK(!decode_data_url("data:image/png;base64,@@@@", back, err));

    RgbaImage malformed;
    malformed.width = 4;
    malformed.height = 4;
    malformed.rgba.resize(10u);
    std::vector<std::uint8_t> enc;
    TEST_CHECK(!encode_png_bytes(malformed, enc, err));
    TEST_CHECK(!encode_jpeg_bytes(malformed, 90, enc, err));
    TEST_CHECK(!encode_png_bytes(RgbaImage{}, enc, err));
    std::printf("[TEST] Base64 + PNG/JPEG DataURL round-trip OK\n");
}

void test_decode_worker_synthetic() {
    const RpgmvKey key = test_key();
    TempDir tmp;
    const fs::path www = tmp.path / "www";
    write_file(www / "data" / "System.json",
               std::string(R"({"encryptionKey":")") + std::string(kSampleKeyHex) + "\"}");

    // 6 images x 128x64 RGBA = 32 KiB each -> budget 96 KiB forces LRU eviction.
    std::string err;
    for (int i = 0; i < 6; ++i) {
        RgbaImage img = make_gradient(128, 64, (i % 2) == 0);
        std::vector<std::uint8_t> png, enc;
        TEST_CHECK(encode_png_bytes(img, png, err));
        TEST_CHECK(encrypt_rpgmv(png, key, enc, err));
        write_file(www / "img" / "pictures" / ("f" + std::to_string(i) + ".rpgmvp"), enc);
    }

    RpgmvVfs vfs;
    TEST_CHECK_MSG(vfs.mount(www.string(), err), err);

    MvImageDecodeWorker worker;
    TEST_CHECK(worker.start_with_budget(&vfs, 96u * 1024u, 32u));
    TEST_CHECK(worker.is_running());

    // Pre-insert f0 via put_cached -> enqueue_async must return immediate cache hit.
    {
        auto f0 = std::make_shared<RgbaImage>();
        TEST_CHECK_MSG(load_image_from_vfs(vfs, "img/pictures/f0.png", *f0, err), err);
        worker.put_cached("img/pictures/f0.png", f0);
        TEST_CHECK(worker.try_get_cached("IMG/Pictures/F0.PNG") != nullptr);
        std::shared_ptr<const RgbaImage> hit;
        TEST_CHECK(worker.enqueue_async(100u, "img/pictures/f0.png", hit));
        TEST_CHECK(hit != nullptr && hit->width == 128 && hit->height == 64);
    }

    // Queue f1..f5 + duplicate f1/f2 + one missing image.
    std::vector<std::uint64_t> pending_ok;
    for (int i = 1; i <= 5; ++i) {
        std::shared_ptr<const RgbaImage> hit;
        const std::string u = "img/pictures/f" + std::to_string(i) + ".png";
        if (!worker.enqueue_async(static_cast<std::uint64_t>(i), u, hit)) {
            pending_ok.push_back(static_cast<std::uint64_t>(i));
        }
    }
    worker.enqueue_prefetch("img/pictures/f1.png");
    {
        std::shared_ptr<const RgbaImage> hit;
        if (!worker.enqueue_async(999u, "img/pictures/does_not_exist.png", hit)) {
            // expected async error completion
        }
    }

    std::size_t got_ok = 0u;
    bool got_missing_err = false;
    std::vector<MvImageDecodeWorker::CompletedDecode> batch;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while ((got_ok < pending_ok.size() || !got_missing_err) &&
           std::chrono::steady_clock::now() < deadline) {
        worker.drain_completed(batch);
        for (const auto& item : batch) {
            if (item.request_id == 999u) {
                TEST_CHECK(!item.ok && !item.image && !item.error.empty());
                got_missing_err = true;
            } else {
                TEST_CHECK_MSG(item.ok && item.image && item.image->width == 128 &&
                                   item.image->height == 64,
                               item.normalized_url);
                ++got_ok;
            }
        }
        if (got_ok < pending_ok.size() || !got_missing_err) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    TEST_CHECK(got_ok == pending_ok.size());
    TEST_CHECK(got_missing_err);
    TEST_CHECK(worker.cache_bytes() <= worker.cache_budget_bytes());
    TEST_CHECK(worker.cached_count() <= 3u); // 96 KiB / 32 KiB
    TEST_CHECK(worker.dedup_hit_count() >= 2u);

    // Deterministic join before vfs leaves scope.
    worker.shutdown();
    TEST_CHECK(!worker.is_running());
    TEST_CHECK(worker.cache_bytes() == 0u);

    // Priority preemption & O(1) lazy promotion test:
    // Queue 24 large prefetches + promote_me at the tail, then issue enqueue_async for both
    // a brand-new urgent URL and promote_me -> both must preempt the prefetch backlog AND
    // promote_me must decode strictly once (zero duplicate decode on lazy tombstone).
    {
        TempDir ptmp;
        const fs::path pwww = ptmp.path / "www";
        write_file(pwww / "data" / "System.json",
                   std::string(R"({"encryptionKey":")") + std::string(kSampleKeyHex) + "\"}");

        constexpr int kBacklog = 24;
        RgbaImage big = make_gradient(512, 512, true);
        std::vector<std::uint8_t> png, enc;
        TEST_CHECK(encode_png_bytes(big, png, err));
        TEST_CHECK(encrypt_rpgmv(png, key, enc, err));
        for (int i = 0; i < kBacklog; ++i) {
            write_file(pwww / "img" / "pictures" / ("bg_" + std::to_string(i) + ".rpgmvp"), enc);
        }
        write_file(pwww / "img" / "pictures" / "promote_me.rpgmvp", enc);
        write_file(pwww / "img" / "pictures" / "urgent_new.rpgmvp", enc);

        RpgmvVfs pvfs;
        TEST_CHECK_MSG(pvfs.mount(pwww.string(), err), err);

        MvImageDecodeWorker pworker;
        TEST_CHECK(pworker.start_with_budget(&pvfs, 64u * 1024u * 1024u, 64u));

        for (int i = 0; i < kBacklog; ++i) {
            pworker.enqueue_prefetch("img/pictures/bg_" + std::to_string(i) + ".png");
        }
        pworker.enqueue_prefetch("img/pictures/promote_me.png");

        std::shared_ptr<const RgbaImage> hit1, hit2;
        const bool imm1 = pworker.enqueue_async(1001u, "img/pictures/urgent_new.png", hit1);
        const bool imm2 = pworker.enqueue_async(1002u, "img/pictures/promote_me.png", hit2);
        // Duplicate prefetch of an urgent URL must be ignored
        pworker.enqueue_prefetch("img/pictures/urgent_new.png");
        pworker.enqueue_prefetch("img/pictures/promote_me.png");

        bool got1 = imm1;
        bool got2 = imm2;
        std::vector<MvImageDecodeWorker::CompletedDecode> pbatch;
        const auto pdeadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while ((!got1 || !got2) && std::chrono::steady_clock::now() < pdeadline) {
            pworker.drain_completed(pbatch);
            for (const auto& item : pbatch) {
                TEST_CHECK(item.ok && item.image && item.image->width == 512 && item.image->height == 512);
                if (item.request_id == 1001u) got1 = true;
                if (item.request_id == 1002u) got2 = true;
            }
            if (!got1 || !got2) {
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            }
        }
        TEST_CHECK(got1 && got2);
        const std::uint64_t decoded_at_urgent_done = pworker.completed_decode_count();
        TEST_CHECK_MSG(decoded_at_urgent_done < static_cast<std::uint64_t>(kBacklog),
                       "Urgent enqueue_async + promoted prefetch must preempt the prefetch backlog");

        // Let remaining prefetches finish draining and verify ZERO duplicate decode of promote_me.
        const std::uint64_t kTotalUnique = static_cast<std::uint64_t>(kBacklog + 2);
        const auto ddeadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while ((pworker.pending_count() > 0u || pworker.completed_decode_count() < kTotalUnique) &&
               std::chrono::steady_clock::now() < ddeadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        TEST_CHECK_MSG(pworker.pending_count() == 0u, "All prefetches should drain cleanly");
        TEST_CHECK_MSG(pworker.completed_decode_count() == kTotalUnique,
                       "Promoted prefetch must decode strictly once (zero duplicate decode)");
        pworker.shutdown();
    }

    std::printf("[TEST] MvImageDecodeWorker synthetic concurrency/LRU/priority/promotion/error/join OK\n");
}

void test_quickjs_link_smoke() {
    JSRuntime* rt = JS_NewRuntime();
    TEST_CHECK(rt != nullptr);
    JSContext* ctx = JS_NewContext(rt);
    TEST_CHECK(ctx != nullptr);
    const char* src =
        "var a=[3,1,2].sort().map(function(x){return x*2}).join(',');"
        "a+'|'+/(\\u51ac)\\u65e5/.exec('\\u51ac\\u65e5')[1]+'|'+JSON.stringify({k:1.5})+'|'+eval('6*7')";
    JSValue v = JS_Eval(ctx, src, std::strlen(src), "<smoke>", JS_EVAL_TYPE_GLOBAL);
    TEST_CHECK(!JS_IsException(v));
    const char* s = JS_ToCString(ctx, v);
    TEST_CHECK(s != nullptr);
    TEST_CHECK(std::string(s) == "2,4,6|\xE5\x86\xAC|{\"k\":1.5}|42");
    JS_FreeCString(ctx, s);
    JS_FreeValue(ctx, v);
    JS_FreeContext(ctx);
    JS_FreeRuntime(rt);
    std::printf("[TEST] QuickJS-ng (qjs) link + eval smoke OK\n");
}

void test_bleed_zero_alpha_rgb() {
    // 1. Edge guards: null / 0 dims / 1x1 must be safe no-ops.
    bleed_zero_alpha_rgb(nullptr, 4u, 4u);
    std::uint8_t single[4] = {255u, 255u, 255u, 0u};
    bleed_zero_alpha_rgb(single, 0u, 1u);
    bleed_zero_alpha_rgb(single, 1u, 0u);
    bleed_zero_alpha_rgb(single, 1u, 1u);
    TEST_CHECK(single[0] == 255u && single[3] == 0u);

    // 2. Fast-skip completely opaque & completely transparent images (zero modification).
    {
        std::vector<std::uint8_t> opaque(4u * 4u * 4u);
        for (std::size_t i = 0u; i < opaque.size(); i += 4u) {
            opaque[i + 0u] = 12u; opaque[i + 1u] = 34u; opaque[i + 2u] = 56u; opaque[i + 3u] = 255u;
        }
        const auto copy = opaque;
        bleed_zero_alpha_rgb(opaque.data(), 4u, 4u);
        TEST_CHECK(opaque == copy);

        std::vector<std::uint8_t> clear(4u * 4u * 4u);
        for (std::size_t i = 0u; i < clear.size(); i += 4u) {
            clear[i + 0u] = 255u; clear[i + 1u] = 255u; clear[i + 2u] = 255u; clear[i + 3u] = 0u;
        }
        const auto clear_copy = clear;
        bleed_zero_alpha_rgb(clear.data(), 4u, 4u);
        TEST_CHECK(clear == clear_copy);
    }

    // 3. 5x5 pure-white transparent background around a dark center pixel (2,2):
    //    - 8-neighbors of (2,2) bleed to (20,40,80) with alpha strictly preserved as 0
    //    - 2-px-away outer ring stays (255,255,255,0) (strictly 1-pass & order-independent in-place)
    //    - center (2,2) remains untouched (20,40,80,255)
    {
        RgbaImage img{};
        img.width = 5;
        img.height = 5;
        img.rgba.resize(5u * 5u * 4u);
        for (std::size_t i = 0u; i < img.rgba.size(); i += 4u) {
            img.rgba[i + 0u] = 255u; img.rgba[i + 1u] = 255u;
            img.rgba[i + 2u] = 255u; img.rgba[i + 3u] = 0u;
        }
        const std::size_t c = (2u * 5u + 2u) * 4u;
        img.rgba[c + 0u] = 20u; img.rgba[c + 1u] = 40u;
        img.rgba[c + 2u] = 80u; img.rgba[c + 3u] = 255u;

        bleed_zero_alpha_rgb(img.rgba.data(), 5u, 5u);
        for (int y = 0; y < 5; ++y) {
            for (int x = 0; x < 5; ++x) {
                const std::uint8_t* p = px(img, x, y);
                if (x == 2 && y == 2) {
                    TEST_CHECK(p[0] == 20u && p[1] == 40u && p[2] == 80u && p[3] == 255u);
                } else if (std::abs(x - 2) <= 1 && std::abs(y - 2) <= 1) {
                    TEST_CHECK(p[0] == 20u && p[1] == 40u && p[2] == 80u && p[3] == 0u);
                } else {
                    TEST_CHECK(p[0] == 255u && p[1] == 255u && p[2] == 255u && p[3] == 0u);
                }
            }
        }
    }

    // 4. Alpha-weighted 8-neighbor average + 1x3 / 3x1 narrow strips + decode_image_rgba integration.
    {
        RgbaImage strip{};
        strip.width = 3;
        strip.height = 1;
        strip.rgba = {
            200u, 0u,   0u, 100u, // x=0: weight 100
            255u, 255u, 255u, 0u, // x=1: target (alpha==0)
            0u,   200u, 0u, 200u, // x=2: weight 200
        };
        std::vector<std::uint8_t> png_bytes;
        std::string err;
        TEST_CHECK(encode_png_bytes(strip, png_bytes, err));
        RgbaImage decoded{};
        TEST_CHECK_MSG(decode_image_rgba(png_bytes, decoded, err), err);
        TEST_CHECK(decoded.width == 3 && decoded.height == 1);
        // Alpha>0 pixels strictly untouched
        TEST_CHECK(px(decoded, 0, 0)[0] == 200u && px(decoded, 0, 0)[3] == 100u);
        TEST_CHECK(px(decoded, 2, 0)[1] == 200u && px(decoded, 2, 0)[3] == 200u);
        // Center alpha==0 pixel gets exact alpha-weighted RGB:
        // R = (200*100 + 150) / 300 = 67, G = (200*200 + 150) / 300 = 133, B = 0, A = 0.
        TEST_CHECK(px(decoded, 1, 0)[0] == 67u && px(decoded, 1, 0)[1] == 133u &&
                   px(decoded, 1, 0)[2] == 0u && px(decoded, 1, 0)[3] == 0u);
        TEST_CHECK(decoded.has_non_empty_bounds && decoded.non_empty_bounds.x == 0 &&
                   decoded.non_empty_bounds.w == 3);
    }

    // 5. Border & corner pixels (1x3 vertical strip and corner alpha==0 adjacent to opaque art).
    {
        std::vector<std::uint8_t> col = {
            255u, 255u, 255u, 0u,
            30u,  60u,  90u,  255u,
            255u, 255u, 255u, 0u,
        };
        bleed_zero_alpha_rgb(col.data(), 1u, 3u);
        TEST_CHECK(col[0] == 30u && col[1] == 60u && col[2] == 90u && col[3] == 0u);
        TEST_CHECK(col[4] == 30u && col[5] == 60u && col[6] == 90u && col[7] == 255u);
        TEST_CHECK(col[8] == 30u && col[9] == 60u && col[10] == 90u && col[11] == 0u);
    }
    std::printf("[TEST] A4d bleed_zero_alpha_rgb (1-pass 8-neighbor weighted, fast-skip, PNG integration) OK\n");
}

// ------------------------------------------------------------------------------------------
fs::path find_sample_dir() {
    if (const char* env = std::getenv("WINTER_SAMPLE_DIR")) {
        if (*env) return fs::path(env);
    }
    return fs::path(WINTER_SOURCE_DIR) / "\xE6\xA0\xB7\xE6\x9C\xAC" / "clean_v104"; // 样本/clean_v104
}

void test_real_assets() {
    const fs::path sample = find_sample_dir();
    std::error_code ec;
    if (!fs::is_regular_file(sample / "data" / "System.json", ec)) {
        std::printf("[TEST] real-asset pass SKIPPED (no sample at %s)\n", sample.string().c_str());
        return;
    }

    // ---- 1. Directory-walk mount of read-only clean_v104 ----
    const auto t_walk0 = std::chrono::steady_clock::now();
    RpgmvVfs vfs;
    std::string err;
    TEST_CHECK_MSG(vfs.mount(sample.string(), err), err);
    const auto t_walk1 = std::chrono::steady_clock::now();
    const auto walk_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(t_walk1 - t_walk0).count();
    TEST_CHECK(vfs.has_key());
    TEST_CHECK(vfs.key().to_hex() == kSampleKeyHex);
    TEST_CHECK(!vfs.used_binary_index());
    if (vfs.override_directory_file_count() == 0u) {
        TEST_CHECK(vfs.indexed_file_count() == 69604u);
        TEST_CHECK(vfs.indexed_total_bytes() == 1985952808ULL);
    } else {
        TEST_CHECK(vfs.indexed_file_count() >= 69604u);
        std::uint64_t sum_bytes = 0u;
        vfs.for_each_entry([&](const std::string&, std::uint64_t sz) { sum_bytes += sz; });
        TEST_CHECK(vfs.indexed_total_bytes() == sum_bytes);
    }

    // ---- 2. SVFS1 binary index build & zero-walk mount on all 69,604 files (zero writes to clean_v104) ----
    {
        TempDir idx_tmp;
        const fs::path sym_root = idx_tmp.path / "svfs_root";
        fs::create_directories(sym_root);
        for (const auto& entry : fs::directory_iterator(sample)) {
            fs::create_symlink(entry.path(), sym_root / entry.path().filename());
        }
        const fs::path idx_out = sym_root / "winter_vfs.idx";
        const fs::path script_path = fs::path(WINTER_SOURCE_DIR) / "scripts" / "build-vfs-index.py";
        const auto tb0 = std::chrono::steady_clock::now();
        const std::string cmd = "python3 \"" + script_path.string() + "\" \"" + sample.string() +
                                "\" --out \"" + idx_out.string() + "\" >/dev/null";
        TEST_CHECK(std::system(cmd.c_str()) == 0);
        const auto tb1 = std::chrono::steady_clock::now();
        TEST_CHECK(fs::is_regular_file(idx_out));
        const auto idx_file_bytes = fs::file_size(idx_out);

        RpgmvVfs vfs_idx;
        const auto tm0 = std::chrono::steady_clock::now();
        TEST_CHECK_MSG(vfs_idx.mount(sym_root.string(), err), err);
        const auto tm1 = std::chrono::steady_clock::now();
        TEST_CHECK(vfs_idx.used_binary_index());
        TEST_CHECK(vfs_idx.has_key() && vfs_idx.key().to_hex() == kSampleKeyHex);
        TEST_CHECK(vfs_idx.indexed_file_count() == 69604u);
        TEST_CHECK(vfs_idx.indexed_total_bytes() == 1985952808ULL);
        TEST_CHECK(!vfs_idx.exists("winter_vfs.idx"));

        // Verify preload_data_files() on the SVFS1-mounted VFS.
        const auto tp0 = std::chrono::steady_clock::now();
        const std::size_t n_json = vfs_idx.preload_data_files();
        const auto tp1 = std::chrono::steady_clock::now();
        TEST_CHECK(n_json == 183u);
        TEST_CHECK(vfs_idx.preloaded_data_file_count() == 183u);
        TEST_CHECK(vfs_idx.preloaded_data_bytes() > 80ULL * 1024ULL * 1024ULL);

        std::string map16_text;
        TEST_CHECK_MSG(vfs_idx.read_text("data/Map016.json", map16_text, err), err);
        TEST_CHECK(map16_text.size() > 100000u);

        const auto build_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(tb1 - tb0).count();
        const auto mount_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(tm1 - tm0).count();
        const auto preload_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(tp1 - tp0).count();
        std::printf("[TEST] SVFS1 69,604-file index (%.2f MiB): build=%lld ms, SVFS1 mount=%lld ms "
                    "(vs dir-walk=%lld ms), preload_data_files=%zu (%.2f MiB) in %lld ms OK\n",
                    static_cast<double>(idx_file_bytes) / (1024.0 * 1024.0),
                    static_cast<long long>(build_ms), static_cast<long long>(mount_ms),
                    static_cast<long long>(walk_ms), n_json,
                    static_cast<double>(vfs_idx.preloaded_data_bytes()) / (1024.0 * 1024.0),
                    static_cast<long long>(preload_ms));
    }

    // ---- 3. Data semantic verification (Actors, plugins.js, index.html, data/*.json) ----
    {
        std::string actors;
        TEST_CHECK_MSG(vfs.read_text("data/Actors.json", actors, err), err);
        TEST_CHECK(actors.find("\"name\":\"\xE5\xBC\x9F\xE5\xBC\x9F\"") != std::string::npos); // 弟弟

        std::string plugins;
        TEST_CHECK_MSG(vfs.read_text("js/plugins.js", plugins, err), err);
        const std::size_t tm_pos = plugins.find("TMMapHpGauge");
        TEST_CHECK(tm_pos != std::string::npos);
        const std::size_t tm_end = plugins.find('\n', tm_pos);
        const std::string_view tm_line =
            std::string_view(plugins).substr(tm_pos, tm_end == std::string::npos ? std::string::npos
                                                                                 : tm_end - tm_pos);
        TEST_CHECK(tm_line.find("\xE6\x80\xA7\xE6\xAC\xB2") != std::string_view::npos); // 性欲
        TEST_CHECK(tm_line.find("\xE6\xB7\xAB\xE4\xB9\xB1") != std::string_view::npos); // 淫乱
        TEST_CHECK(tm_line.find("\xE4\xBE\x8D\xE5\xA5\x89") != std::string_view::npos); // 侍奉
        TEST_CHECK(tm_line.find("\xE5\x8F\x98\xE6\x80\x81") != std::string_view::npos); // 变态

        std::string html;
        TEST_CHECK_MSG(vfs.read_text("index.html", html, err), err);
        TEST_CHECK(html.find("\xE5\x86\xAC\xE6\x97\xA5\xE7\x8B\x82\xE6\x83\xB3\xE6\x9B\xB2") !=
                   std::string::npos); // 冬日狂想曲

        std::size_t json_files = 0u;
        for (const auto& k : vfs.list_entries_with_prefix("data/")) {
            if (ends_with(k, ".json")) ++json_files;
        }
        TEST_CHECK(json_files == 183u);
    }

    // ---- 4. ALL 74 non-ASCII filenames (73 GB18030 patch + 21 Steam, 20 overlap) ----
    {
        std::vector<std::string> non_ascii_keys;
        vfs.for_each_entry([&](const std::string& k, std::uint64_t) {
            if (has_non_ascii(k)) non_ascii_keys.push_back(k);
        });
        if (vfs.override_directory_file_count() == 0u) {
            TEST_CHECK_MSG(non_ascii_keys.size() == 74u,
                           "expected 74 unique non-ASCII files, got " +
                               std::to_string(non_ascii_keys.size()));
        } else {
            TEST_CHECK(non_ascii_keys.size() >= 74u);
        }

        for (const auto& k : non_ascii_keys) {
            RgbaImage img{};
            TEST_CHECK_MSG(load_image_from_vfs(vfs, k, img, err), k + ": " + err);
            TEST_CHECK_MSG(img.width > 0 && img.height > 0 && !img.rgba.empty(), k);
        }

        // Verify raw UTF-8 nested path, %2F encoded nested path, and %XX UTF-8 filename lookup.
        RgbaImage yui_raw{}, yui_enc{}, fish_enc{};
        TEST_CHECK_MSG(load_image_from_vfs(
                           vfs, "img/pictures/22/E_\xE7\xBB\x93\xE8\xA1\xA3_Horizon1.png", yui_raw,
                           err),
                       err);
        TEST_CHECK_MSG(load_image_from_vfs(
                           vfs, "img/pictures/22%2FE_%E7%BB%93%E8%A1%A3_Horizon1.png", yui_enc,
                           err),
                       err);
        TEST_CHECK(yui_raw.width == yui_enc.width && yui_raw.height == yui_enc.height &&
                   yui_raw.rgba == yui_enc.rgba);
        TEST_CHECK_MSG(load_image_from_vfs(
                           vfs, "img/pictures/87/Fish_%E4%B8%89%E5%88%BA%E9%B1%BC.png", fish_enc,
                           err),
                       err);
        TEST_CHECK(fish_enc.width > 0 && fish_enc.height > 0);

        // Real-asset A4d check: after decode_png_rgba() invokes bleed_zero_alpha_rgb(), zero
        // pure-white (255,255,255,0) border pixels may remain 8-adjacent to dark opaque pixels.
        for (const RgbaImage* sample_img : {&yui_raw, &fish_enc}) {
            std::size_t white_halo_px = 0u;
            for (int y = 0; y < sample_img->height; ++y) {
                for (int x = 0; x < sample_img->width; ++x) {
                    const std::uint8_t* p = px(*sample_img, x, y);
                    if (p[3] != 0u || p[0] != 255u || p[1] != 255u || p[2] != 255u) continue;
                    bool adj_dark_opaque = false;
                    for (int dy = -1; dy <= 1 && !adj_dark_opaque; ++dy) {
                        const int ny = y + dy;
                        if (ny < 0 || ny >= sample_img->height) continue;
                        for (int dx = -1; dx <= 1; ++dx) {
                            const int nx = x + dx;
                            if (nx < 0 || nx >= sample_img->width) continue;
                            const std::uint8_t* nb = px(*sample_img, nx, ny);
                            if (nb[3] == 255u && nb[0] < 100u && nb[1] < 100u && nb[2] < 100u) {
                                adj_dark_opaque = true;
                                break;
                            }
                        }
                    }
                    if (adj_dark_opaque) ++white_halo_px;
                }
            }
            TEST_CHECK(white_halo_px == 0u);
        }
        std::printf("[TEST] ALL 74 non-ASCII filenames (GB18030 + Steam UTF-8 + %%XX) + A4d real-asset halo-free OK\n");
    }

    // ---- 5. Image audit: 100% header/crypto/IHDR across all 67,990 images + full pixel decode ----
    //         of all >2048px, palette, 16-bit, plain, non-picture dirs, and per-subdir samples.
    {
        const auto ti0 = std::chrono::steady_clock::now();
        std::size_t total_imgs = 0u, enc_imgs = 0u, palette = 0u, deep16 = 0u, over2048 = 0u;
        int max_w = 0, max_h = 0;
        std::set<std::string> full_decode_targets;
        std::map<std::string, std::string> pic_dir_first;
        std::map<std::string, std::string> pic_dir_last;

        std::vector<std::string> image_keys;
        image_keys.reserve(68000u);
        vfs.for_each_entry([&](const std::string& k, std::uint64_t) {
            if (ends_with(k, ".rpgmvp") || ends_with(k, ".png")) image_keys.push_back(k);
        });

        std::array<std::uint8_t, 32u> hdr{};
        for (const auto& k : image_keys) {
            auto st = vfs.open_stream(k, err);
            TEST_CHECK_MSG(st != nullptr, k + ": " + err);
            const std::size_t got = st->read(hdr.data(), hdr.size());
            TEST_CHECK_MSG(got >= 26u, k);
            const std::span<const std::uint8_t> hspan(hdr.data(), got);
            TEST_CHECK_MSG(sniff_image_format(hspan) == ImageFormat::Png, k);
            int pw = 0, ph = 0;
            TEST_CHECK_MSG(probe_image_dimensions(hspan, pw, ph), k);
            const bool is_palette = (hdr[25] == 3u);
            const bool is_16bit = (hdr[24] == 16u);
            const bool is_big = (pw > 2048 || ph > 2048);
            if (is_palette) ++palette;
            if (is_16bit) ++deep16;
            if (is_big) ++over2048;
            if (ends_with(k, ".rpgmvp")) ++enc_imgs;
            max_w = std::max(max_w, pw);
            max_h = std::max(max_h, ph);
            ++total_imgs;

            // Select comprehensive full-pixel decode coverage:
            //   all >2048px, palette, 16-bit, plain .png, all non-picture dirs, plus first+last
            //   file of every img/pictures/<subdir>/.
            if (is_big || is_palette || is_16bit || ends_with(k, ".png") ||
                k.compare(0u, 13u, "img/pictures/") != 0) {
                full_decode_targets.insert(k);
            } else {
                const std::size_t slash = k.rfind('/');
                const std::string dir = (slash == std::string::npos) ? "" : k.substr(0u, slash);
                if (pic_dir_first.find(dir) == pic_dir_first.end()) pic_dir_first[dir] = k;
                pic_dir_last[dir] = k;
            }
        }
        for (const auto& [_, p] : pic_dir_first) full_decode_targets.insert(p);
        for (const auto& [_, p] : pic_dir_last) full_decode_targets.insert(p);

        if (vfs.override_directory_file_count() == 0u) {
            TEST_CHECK(total_imgs == 67990u);
            TEST_CHECK(enc_imgs == 67987u);
        } else {
            TEST_CHECK(total_imgs >= 67990u);
            TEST_CHECK(enc_imgs <= total_imgs);
            TEST_CHECK(enc_imgs + vfs.override_directory_file_count() >= 67987u);
        }
        TEST_CHECK(palette == 7u);
        TEST_CHECK(deep16 == 1u);
        TEST_CHECK(over2048 == 4u);
        TEST_CHECK(max_w == 3326 && max_h == 2688);

        // Verify all 4 >2048px images explicitly with exact dimensions.
        struct BigExpect {
            const char* path;
            int w;
            int h;
        };
        static constexpr BigExpect kBigImages[] = {
            {"img/animations/firework.png", 960, 2688},
            {"img/pictures/OP_Mountain.png", 2130, 274},
            {"img/weather/Desert2.png", 3326, 700},
            {"img/weather/Parallax_01c.png", 2493, 2600},
        };
        for (const auto& b : kBigImages) {
            RgbaImage img{};
            TEST_CHECK_MSG(load_image_from_vfs(vfs, b.path, img, err), std::string(b.path) + ": " + err);
            TEST_CHECK(img.width == b.w && img.height == b.h);
            TEST_CHECK(img.has_non_empty_bounds);
        }

        // Full pixel decode of the selected diverse subset (~900+ real PNGs).
        std::uint64_t decoded_rgba_bytes = 0u;
        for (const auto& k : full_decode_targets) {
            RgbaImage img{};
            TEST_CHECK_MSG(load_image_from_vfs(vfs, k, img, err), k + ": " + err);
            TEST_CHECK(!img.empty() && img.has_non_empty_bounds);
            decoded_rgba_bytes += img.rgba.size();
        }
        const auto ti1 = std::chrono::steady_clock::now();
        const auto img_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(ti1 - ti0).count();
        std::printf("[TEST] images OK: %zu/67990 headers+crypto verified (%zu enc, %zu palette, "
                    "%zu 16-bit, %zu >2048px, max %dx%d); %zu diverse PNGs fully decoded "
                    "(%.1f MiB RGBA) in %lld ms\n",
                    total_imgs, enc_imgs, palette, deep16, over2048, max_w, max_h,
                    full_decode_targets.size(),
                    static_cast<double>(decoded_rgba_bytes) / (1024.0 * 1024.0),
                    static_cast<long long>(img_ms));
    }

    // ---- 6. Audio: ALL 1,262 .rpgmvo streamed through RpgmvDecryptStream + AudioStream ----
    {
        const auto ta0 = std::chrono::steady_clock::now();
        std::vector<std::string> audio_keys;
        vfs.for_each_entry([&](const std::string& k, std::uint64_t) {
            if (ends_with(k, ".rpgmvo")) audio_keys.push_back(k);
        });
        TEST_CHECK(audio_keys.size() == 1262u);

        std::map<int, int> rates;
        std::map<int, int> chans;
        std::size_t loops = 0u, decoded_streams = 0u, empty_stubs = 0u;
        std::vector<std::int16_t> pcm(2048u * 2u);
        for (const auto& k : audio_keys) {
            auto bs = vfs.open_audio_stream(k, err);
            TEST_CHECK_MSG(bs != nullptr, k + ": " + err);
            auto as = audio::AudioStream::open_stream(std::move(bs), k);
            TEST_CHECK_MSG(as != nullptr, k);
            TEST_CHECK(as->codec() == audio::AudioCodec::OggVorbis);
            rates[as->sample_rate()]++;
            chans[as->channels()]++;
            if (as->total_frames() == 0) {
                TEST_CHECK(as->read_frames(pcm.data(), 2048u) == 0u);
                ++empty_stubs;
                continue;
            }
            TEST_CHECK_MSG(as->total_frames() > 0, k);
            if (as->loop_start_frame() >= 0 && as->loop_end_frame() > as->loop_start_frame()) {
                ++loops;
            }
            const std::size_t got = as->read_frames(pcm.data(), 2048u);
            TEST_CHECK_MSG(got > 0u, k);
            ++decoded_streams;
        }
        TEST_CHECK(loops >= 81u);
        TEST_CHECK(rates.count(44100) && rates.count(22050) && rates.count(48000) &&
                   rates.count(32000));
        TEST_CHECK(chans[1] > 0 && chans[2] > 0);

        // Extension-less MV audio name + random-seek consistency across 16-byte XOR boundary.
        {
            auto s = vfs.open_audio_stream("audio/bgm/quiet-room-1", err);
            TEST_CHECK_MSG(s != nullptr, err);
            std::vector<std::uint8_t> whole;
            TEST_CHECK(vfs.read_file("audio/bgm/quiet-room-1.ogg", whole, err));
            TEST_CHECK(whole.size() > 4u && std::memcmp(whole.data(), "OggS", 4u) == 0);
            TEST_CHECK(s->size() == static_cast<std::int64_t>(whole.size()));
            std::mt19937 rng(1234u);
            std::vector<std::uint8_t> buf(300);
            for (int i = 0; i < 300; ++i) {
                const std::int64_t off =
                    (i % 3 == 0)
                        ? static_cast<std::int64_t>(rng() % 48u)
                        : static_cast<std::int64_t>(
                              rng() % static_cast<std::uint32_t>(whole.size()));
                TEST_CHECK(s->seek(off, SEEK_SET));
                const std::size_t got = s->read(buf.data(), buf.size());
                const std::size_t expect =
                    std::min<std::size_t>(buf.size(), whole.size() - static_cast<std::size_t>(off));
                TEST_CHECK(got == expect &&
                           (got == 0u || std::memcmp(buf.data(), whole.data() + off, got) == 0));
            }
        }
        const auto ta1 = std::chrono::steady_clock::now();
        const auto aud_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(ta1 - ta0).count();
        std::printf("[TEST] ALL %zu Vorbis .rpgmvo streams OK (44.1k=%d 22.05k=%d 48k=%d 32k=%d, "
                    "mono=%d stereo=%d, loops=%zu, decoded=%zu, empty_stubs=%zu) in %lld ms\n",
                    audio_keys.size(), rates[44100], rates[22050], rates[48000], rates[32000],
                    chans[1], chans[2], loops, decoded_streams, empty_stubs,
                    static_cast<long long>(aud_ms));
    }

    // ---- 7. Full 168 maps + 1,000 CommonEvents + DB asset cross-audit ----
    {
        JSRuntime* rt = JS_NewRuntime();
        TEST_CHECK(rt != nullptr);
        JSContext* ctx = JS_NewContext(rt);
        TEST_CHECK(ctx != nullptr);

        auto eval_json = [&](std::string_view vpath) -> JSValue {
            std::string txt;
            TEST_CHECK_MSG(vfs.read_text(vpath, txt, err), std::string(vpath) + ": " + err);
            const char* p = txt.c_str();
            std::size_t len = txt.size();
            if (len >= 3u && static_cast<unsigned char>(p[0]) == 0xEFu &&
                static_cast<unsigned char>(p[1]) == 0xBBu &&
                static_cast<unsigned char>(p[2]) == 0xBFu) {
                p += 3u;
                len -= 3u;
            }
            JSValue v = JS_ParseJSON(ctx, p, len, std::string(vpath).c_str());
            TEST_CHECK_MSG(!JS_IsException(v), vpath);
            return v;
        };

        const char* extractor_js = R"JS(
          function collectCmdList(list, imgs, audios) {
            if (!Array.isArray(list)) return;
            for (var i = 0; i < list.length; ++i) {
              var c = list[i];
              if (!c || !Array.isArray(c.parameters)) continue;
              var p = c.parameters;
              if (c.code === 231 && p[1]) imgs.push('img/pictures/' + p[1] + '.png');
              else if (c.code === 284 && p[0]) imgs.push('img/parallaxes/' + p[0] + '.png');
              else if (c.code === 101 && p[0]) imgs.push('img/faces/' + p[0] + '.png');
              else if (c.code === 241 && p[0] && p[0].name) audios.push('audio/bgm/' + p[0].name + '.ogg');
              else if (c.code === 245 && p[0] && p[0].name) audios.push('audio/bgs/' + p[0].name + '.ogg');
              else if (c.code === 249 && p[0] && p[0].name) audios.push('audio/me/' + p[0].name + '.ogg');
              else if (c.code === 250 && p[0] && p[0].name) audios.push('audio/se/' + p[0].name + '.ogg');
              else if (c.code === 356 && p[0]) {
                var parts = String(p[0]).trim().split(/\s+/);
                if (parts[0] === 'PictureGallery' && parts[1] === 'SetFile' && parts[3]) {
                  imgs.push('img/pictures/' + parts[3] + '.png');
                }
              }
            }
          }
          function extractMapRefs(m) {
            var imgs = [], audios = [];
            if (m.parallaxName) imgs.push('img/parallaxes/' + m.parallaxName + '.png');
            if (m.bgm && m.bgm.name) audios.push('audio/bgm/' + m.bgm.name + '.ogg');
            if (m.bgs && m.bgs.name) audios.push('audio/bgs/' + m.bgs.name + '.ogg');
            if (Array.isArray(m.events)) {
              for (var i = 0; i < m.events.length; ++i) {
                var ev = m.events[i];
                if (!ev || !Array.isArray(ev.pages)) continue;
                for (var j = 0; j < ev.pages.length; ++j) {
                  var pg = ev.pages[j];
                  if (pg.image && pg.image.characterName) imgs.push('img/characters/' + pg.image.characterName + '.png');
                  collectCmdList(pg.list, imgs, audios);
                }
              }
            }
            return { imgs: imgs, audios: audios };
          }
          function extractCeRefs(ces) {
            var imgs = [], audios = [];
            for (var i = 0; i < ces.length; ++i) {
              if (ces[i]) collectCmdList(ces[i].list, imgs, audios);
            }
            return { imgs: imgs, audios: audios };
          }
          function extractDbRefs(sys, anims, tilesets, actors) {
            var imgs = [], audios = [];
            if (sys.title1Name) imgs.push('img/titles1/' + sys.title1Name + '.png');
            if (sys.title2Name) imgs.push('img/titles2/' + sys.title2Name + '.png');
            ['titleBgm','battleBgm'].forEach(function(k){ if (sys[k] && sys[k].name) audios.push('audio/bgm/' + sys[k].name + '.ogg'); });
            ['victoryMe','defeatMe','gameoverMe'].forEach(function(k){ if (sys[k] && sys[k].name) audios.push('audio/me/' + sys[k].name + '.ogg'); });
            (sys.sounds || []).forEach(function(s){ if (s && s.name) audios.push('audio/se/' + s.name + '.ogg'); });
            anims.forEach(function(a){
              if (!a) return;
              if (a.animation1Name) imgs.push('img/animations/' + a.animation1Name + '.png');
              if (a.animation2Name) imgs.push('img/animations/' + a.animation2Name + '.png');
              (a.timings || []).forEach(function(t){ if (t && t.se && t.se.name) audios.push('audio/se/' + t.se.name + '.ogg'); });
            });
            tilesets.forEach(function(ts){
              if (!ts || !Array.isArray(ts.tilesetNames)) return;
              ts.tilesetNames.forEach(function(n){ if (n) imgs.push('img/tilesets/' + n + '.png'); });
            });
            actors.forEach(function(ac){
              if (!ac) return;
              if (ac.characterName) imgs.push('img/characters/' + ac.characterName + '.png');
              if (ac.faceName) imgs.push('img/faces/' + ac.faceName + '.png');
            });
            return { imgs: imgs, audios: audios };
          }
        )JS";
        JSValue r = JS_Eval(ctx, extractor_js, std::strlen(extractor_js), "<audit>", JS_EVAL_TYPE_GLOBAL);
        TEST_CHECK(!JS_IsException(r));
        JS_FreeValue(ctx, r);

        // Known original broken image references in clean_v104 (unrenamed Japanese stems left
        // behind in Map026/Map039 skill hover tooltips + unreachable dev-note Map059).
        const std::set<std::string> known_orig_missing_imgs = {
            "img/pictures/EV_\xE7\xB5\x90\xE8\xA1\xA3\xE3\x81\xAE\xE9\x83\xA8\xE5\xB1\x8B_EV1_0000.png",
            "img/pictures/Skill_(\xE5\xA4\x89\xE6\x85\x8B)\xE3\x83\x88\xE3\x82\xA4\xE3\x83\xAC\xE6\xB1\x8E\xE7\x94\xA8.png",
            "img/pictures/Skill_(\xE5\xA5\x89\xE4\xBB\x95)\xE3\x83\x8F\xE3\x83\xBC\xE3\x83\x89\xE3\x83\x95\xE3\x82\xA7\xE3\x83\xA9.png",
            "img/pictures/Skill_(\xE5\xA5\x89\xE4\xBB\x95)\xE5\xB0\xBB\xE3\x82\xB3\xE3\x82\xAD.png",
            "img/pictures/Skill_(\xE6\xB7\xAB\xE4\xB9\xB1)\xE8\x86\xA3\xE5\x86\x85\xE6\x94\xBE\xE5\xB0\xBF.png",
        };

        std::set<std::string> checked_imgs;
        std::set<std::string> checked_audios;
        std::size_t unexpected_missing_imgs = 0u;
        std::size_t known_missing_imgs = 0u;
        std::size_t missing_audios = 0u;
        auto verify_bag = [&](JSValue bag, const std::string& owner) {
            auto check_arr = [&](const char* field, bool is_img) {
                JSValue arr = JS_GetPropertyStr(ctx, bag, field);
                JSValue lval = JS_GetPropertyStr(ctx, arr, "length");
                int32_t len = 0;
                JS_ToInt32(ctx, &len, lval);
                JS_FreeValue(ctx, lval);
                for (int32_t i = 0; i < len; ++i) {
                    JSValue item = JS_GetPropertyUint32(ctx, arr, static_cast<std::uint32_t>(i));
                    const char* s = JS_ToCString(ctx, item);
                    if (s) {
                        const std::string path(s);
                        JS_FreeCString(ctx, s);
                        auto& seen = is_img ? checked_imgs : checked_audios;
                        if (seen.insert(path).second) {
                            if (!vfs.exists(path)) {
                                if (is_img && known_orig_missing_imgs.contains(path)) {
                                    ++known_missing_imgs;
                                } else {
                                    std::fprintf(stderr, "[AUDIT][UNEXPECTED MISSING] %s -> %s\n",
                                                 owner.c_str(), path.c_str());
                                    if (is_img) ++unexpected_missing_imgs;
                                    else ++missing_audios;
                                }
                            }
                        }
                    }
                    JS_FreeValue(ctx, item);
                }
                JS_FreeValue(ctx, arr);
            };
            check_arr("imgs", true);
            check_arr("audios", false);
        };

        JSValue global = JS_GetGlobalObject(ctx);
        JSValue fn_map = JS_GetPropertyStr(ctx, global, "extractMapRefs");
        JSValue fn_ce = JS_GetPropertyStr(ctx, global, "extractCeRefs");
        JSValue fn_db = JS_GetPropertyStr(ctx, global, "extractDbRefs");

        int map_count = 0;
        for (int mid = 1; mid <= 200; ++mid) {
            char buf[64]{};
            std::snprintf(buf, sizeof(buf), "data/Map%03d.json", mid);
            if (!vfs.exists(buf)) continue;
            ++map_count;
            JSValue mj = eval_json(buf);
            JSValue bag = JS_Call(ctx, fn_map, global, 1, &mj);
            TEST_CHECK(!JS_IsException(bag));
            verify_bag(bag, buf);
            JS_FreeValue(ctx, bag);
            JS_FreeValue(ctx, mj);
        }
        TEST_CHECK(map_count == 168);

        {
            JSValue cej = eval_json("data/CommonEvents.json");
            JSValue len_v = JS_GetPropertyStr(ctx, cej, "length");
            int32_t ce_len = 0;
            JS_ToInt32(ctx, &ce_len, len_v);
            JS_FreeValue(ctx, len_v);
            TEST_CHECK(ce_len == 1001); // null + 1,000 CommonEvents
            JSValue bag = JS_Call(ctx, fn_ce, global, 1, &cej);
            TEST_CHECK(!JS_IsException(bag));
            verify_bag(bag, "data/CommonEvents.json");
            JS_FreeValue(ctx, bag);
            JS_FreeValue(ctx, cej);
        }

        {
            JSValue args[4] = {
                eval_json("data/System.json"),
                eval_json("data/Animations.json"),
                eval_json("data/Tilesets.json"),
                eval_json("data/Actors.json"),
            };
            JSValue bag = JS_Call(ctx, fn_db, global, 4, args);
            TEST_CHECK(!JS_IsException(bag));
            verify_bag(bag, "DB");
            JS_FreeValue(ctx, bag);
            for (auto& a : args) JS_FreeValue(ctx, a);
        }

        JS_FreeValue(ctx, fn_db);
        JS_FreeValue(ctx, fn_ce);
        JS_FreeValue(ctx, fn_map);
        JS_FreeValue(ctx, global);
        JS_FreeContext(ctx);
        JS_FreeRuntime(rt);

        TEST_CHECK_MSG(missing_audios == 0u, "missing audio references across 168 maps + 1,000 CEs");
        TEST_CHECK_MSG(unexpected_missing_imgs == 0u,
                       "unexpected missing image references across 168 maps + 1,000 CEs");
        TEST_CHECK(known_missing_imgs == known_orig_missing_imgs.size());
        std::printf("[TEST] 168 maps + 1,000 CEs + DB asset audit OK: %zu unique image refs "
                    "(%zu known orig broken, 0 unexpected), %zu unique audio refs (0 missing)\n",
                    checked_imgs.size(), known_missing_imgs, checked_audios.size());
    }

    // ---- 8. MvImageDecodeWorker real-asset concurrent prefetch/dedup/LRU/join ----
    {
        MvImageDecodeWorker worker;
        TEST_CHECK(worker.start_with_budget(&vfs, 4u * 1024u * 1024u, 64u));
        TEST_CHECK(worker.is_running());

        static constexpr const char* kUrls[] = {
            "img/pictures/22/E_\xE7\xBB\x93\xE8\xA1\xA3_Horizon1.png",
            "img/pictures/87/Fish_%E4%B8%89%E5%88%BA%E9%B1%BC.png",
            "img/pictures/OP_Mountain.png",
            "img/system/Window.png",
            "img/system/MadeWithMv.png",
            "img/pictures/OP_\xE7\xA4\xBE\xE4\xBC\x9A\xE7\xA7\x91.png",
        };

        std::vector<std::uint64_t> pending_ids;
        std::uint64_t next_id = 1u;
        for (const char* u : kUrls) {
            std::shared_ptr<const RgbaImage> hit;
            if (!worker.enqueue_async(next_id, u, hit)) {
                pending_ids.push_back(next_id);
            }
            ++next_id;
        }
        for (int i = 0; i < 3; ++i) {
            worker.enqueue_prefetch(kUrls[i]);
            std::shared_ptr<const RgbaImage> hit;
            if (!worker.enqueue_async(next_id, kUrls[i], hit)) {
                pending_ids.push_back(next_id);
            }
            ++next_id;
        }

        std::size_t received = 0u;
        std::vector<MvImageDecodeWorker::CompletedDecode> batch;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (received < pending_ids.size() && std::chrono::steady_clock::now() < deadline) {
            worker.drain_completed(batch);
            for (const auto& item : batch) {
                TEST_CHECK_MSG(item.ok && item.image && !item.image->empty(), item.normalized_url);
                ++received;
            }
            if (received < pending_ids.size()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
        TEST_CHECK(received == pending_ids.size());
        TEST_CHECK(worker.dedup_hit_count() >= 3u);
        TEST_CHECK(worker.cache_bytes() <= worker.cache_budget_bytes());
        TEST_CHECK(worker.cached_count() > 0u);

        worker.shutdown();
        TEST_CHECK(!worker.is_running());
        TEST_CHECK(worker.cache_bytes() == 0u);
        std::printf("[TEST] MvImageDecodeWorker real-asset concurrent decode + dedup (%llu) + LRU + join OK\n",
                    static_cast<unsigned long long>(worker.dedup_hit_count()));
    }
}

} // namespace

int main() {
    test_key_parsing();
    test_xor_roundtrip_and_header_guards();
    test_decrypt_stream();
    test_path_normalization();
    test_synthetic_vfs();
    test_binary_vfs_index_and_data_preload();
    test_override_directory();
    test_png_color_types();
    test_base64_and_data_urls();
    test_decode_worker_synthetic();
    test_bleed_zero_alpha_rgb();
    test_quickjs_link_smoke();
    test_real_assets();
    std::printf("[TEST] ALL MV VFS TESTS PASSED!\n");
    return 0;
}
