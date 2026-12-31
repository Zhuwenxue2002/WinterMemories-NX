#include "core/AtomicFile.hpp"
#include "core/Endian.hpp"
#include "core/FlatContainers.hpp"
#include "core/Log.hpp"
#include "core/UsbTelemetry.hpp"
#include "platform/SwitchSwkbd.hpp"
#include "ui/UiKit.hpp"

#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

int g_failures = 0;

#define EXPECT_TRUE(cond)                                                                          \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << ": " << #cond << "\n";        \
            ++g_failures;                                                                          \
        }                                                                                          \
    } while (0)

#define EXPECT_EQ(a, b)                                                                            \
    do {                                                                                           \
        const auto _a = (a);                                                                       \
        const auto _b = (b);                                                                       \
        if (!(_a == _b)) {                                                                         \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << ": " << #a << " != " << #b    \
                      << "\n";                                                                     \
            ++g_failures;                                                                          \
        }                                                                                          \
    } while (0)

struct TempDir {
    std::filesystem::path path;

    explicit TempDir(std::string_view tag) {
        const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() /
               ("winter_foundation_test_" + std::string(tag) + "_" + std::to_string(now));
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
        std::filesystem::create_directories(path, ec);
    }

    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

void test_flat_containers_lvalue_safety_and_transparent() {
    // Regression test for devkitA64 GCC 15.2/16.1 std::flat_map _M_try_emplace std::move(__k) bug:
    // non-const std::string lvalue keys MUST NEVER be moved from.
    winter::FlatMap<std::string, int, std::less<>> fm;

    std::string k1 = "sdmc:/winter/[汉化] 冬日狂想曲 [DLC]/0.txt";
    fm[k1] = 10;
    EXPECT_EQ(k1, std::string("sdmc:/winter/[汉化] 冬日狂想曲 [DLC]/0.txt"));
    EXPECT_EQ(fm.at(std::string_view(k1)), 10);

    // Repeat operator[] on existing non-const lvalue key
    fm[k1] += 5;
    EXPECT_EQ(k1, std::string("sdmc:/winter/[汉化] 冬日狂想曲 [DLC]/0.txt"));
    EXPECT_EQ(fm.at(k1), 15);

    std::string k2 = "data/Map057.json_long_heap_allocated_string_key_to_defeat_sso_1234567890";
    auto [it2, ins2] = fm.try_emplace(k2, 42);
    EXPECT_TRUE(ins2);
    EXPECT_EQ(k2, std::string("data/Map057.json_long_heap_allocated_string_key_to_defeat_sso_1234567890"));
    EXPECT_EQ(it2->second, 42);

    // Existing key try_emplace must preserve lvalue and not overwrite mapped value
    auto [it2b, ins2b] = fm.try_emplace(k2, 99);
    EXPECT_TRUE(!ins2b);
    EXPECT_EQ(k2, std::string("data/Map057.json_long_heap_allocated_string_key_to_defeat_sso_1234567890"));
    EXPECT_EQ(it2b->second, 42);

    std::string k3 = "save1.dat_another_non_sso_long_key_for_insert_or_assign_check";
    auto [it3, ins3] = fm.insert_or_assign(k3, 7);
    EXPECT_TRUE(ins3);
    EXPECT_EQ(k3, std::string("save1.dat_another_non_sso_long_key_for_insert_or_assign_check"));
    EXPECT_EQ(it3->second, 7);

    auto [it3b, ins3b] = fm.insert_or_assign(k3, 8);
    EXPECT_TRUE(!ins3b);
    EXPECT_EQ(k3, std::string("save1.dat_another_non_sso_long_key_for_insert_or_assign_check"));
    EXPECT_EQ(it3b->second, 8);

    std::string k4 = "gloval.sav_long_heap_key_for_emplace_two_args_lvalue_safety";
    auto [it4, ins4] = fm.emplace(k4, 123);
    EXPECT_TRUE(ins4);
    EXPECT_EQ(k4, std::string("gloval.sav_long_heap_key_for_emplace_two_args_lvalue_safety"));
    EXPECT_EQ(it4->second, 123);

    // Transparent string_view lookups & mutations
    const std::string_view sv2 = k2;
    EXPECT_TRUE(fm.contains(sv2));
    EXPECT_EQ(fm.count(sv2), 1u);
    EXPECT_TRUE(fm.find(sv2) != fm.end());
    EXPECT_EQ(fm.find(sv2)->second, 42);
    EXPECT_EQ(fm.erase(sv2), 1u);
    EXPECT_TRUE(!fm.contains(sv2));

    // Self-referencing reallocation safety under ASan
    winter::FlatMap<std::string, std::string, std::less<>> alias_map;
    alias_map.emplace("seed_key_000000000000000000000000", "seed_val_000000000000000000000000");
    for (int i = 0; i < 64; ++i) {
        const std::string& existing_val = alias_map.begin()->second;
        std::string new_key = "k_" + std::to_string(i) + "_padding_heap_buffer_realloc_test";
        alias_map.try_emplace(new_key, existing_val);
        EXPECT_EQ(alias_map.at(new_key), std::string("seed_val_000000000000000000000000"));
        // Also insert an existing key reference directly while forcing vector growth
        const std::string& ref_key = alias_map.keys().front();
        const auto [it, inserted] = alias_map.try_emplace(ref_key, "should_not_replace");
        EXPECT_TRUE(!inserted);
        EXPECT_TRUE(it != alias_map.end());
    }

    // FlatSet non-const lvalue preservation & transparent lookup
    winter::FlatSet<std::string, std::less<>> fs;
    std::string sk1 = "script_label_long_non_sso_identifier_for_flatset_lvalue_test";
    auto [sit1, sins1] = fs.insert(sk1);
    EXPECT_TRUE(sins1);
    EXPECT_EQ(sk1, std::string("script_label_long_non_sso_identifier_for_flatset_lvalue_test"));
    EXPECT_EQ(*sit1, sk1);
    auto [sit2, sins2] = fs.emplace(sk1);
    EXPECT_TRUE(!sins2);
    EXPECT_EQ(sk1, std::string("script_label_long_non_sso_identifier_for_flatset_lvalue_test"));
    EXPECT_TRUE(fs.contains(std::string_view(sk1)));
    EXPECT_EQ(fs.erase(std::string_view(sk1)), 1u);
    EXPECT_TRUE(fs.empty());
}

void test_flat_containers_fuzz_parity_1600() {
    std::mt19937 rng(0x7B4A1600u);
    std::map<std::string, int, std::less<>> ref_map;
    winter::FlatMap<std::string, int, std::less<>> flat_map;
    std::set<std::string, std::less<>> ref_set;
    winter::FlatSet<std::string, std::less<>> flat_set;

    auto make_key = [](int idx) {
        char buf[64]{};
        std::snprintf(buf, sizeof(buf), "key_%04d_payload_%04d_ns", idx, (idx * 37) % 997);
        return std::string(buf);
    };

    // Insert 1,600 unique keys in randomized order using mixed non-const lvalue & rvalue paths
    std::vector<int> order(1600);
    for (int i = 0; i < 1600; ++i) {
        order[static_cast<std::size_t>(i)] = i;
    }
    std::shuffle(order.begin(), order.end(), rng);

    for (std::size_t step = 0u; step < order.size(); ++step) {
        const int id = order[step];
        std::string key = make_key(id);
        const std::string key_copy = key;
        const int val = id * 3 + 1;

        switch (step % 4u) {
        case 0u: {
            auto [rit, rins] = ref_map.try_emplace(key, val);
            auto [fit, fins] = flat_map.try_emplace(key, val);
            EXPECT_EQ(rins, fins);
            EXPECT_EQ(key, key_copy);
            EXPECT_EQ(rit->second, fit->second);
            break;
        }
        case 1u: {
            auto [rit, rins] = ref_map.insert_or_assign(key, val);
            auto [fit, fins] = flat_map.insert_or_assign(key, val);
            EXPECT_EQ(rins, fins);
            EXPECT_EQ(key, key_copy);
            EXPECT_EQ(rit->second, fit->second);
            break;
        }
        case 2u: {
            ref_map[key] = val;
            flat_map[key] = val;
            EXPECT_EQ(key, key_copy);
            break;
        }
        default: {
            std::string key_rval = key;
            auto [rit, rins] = ref_map.emplace(key, val);
            auto [fit, fins] = flat_map.emplace(std::move(key_rval), val);
            EXPECT_EQ(rins, fins);
            EXPECT_EQ(rit->second, fit->second);
            break;
        }
        }

        auto [rsit, rsins] = ref_set.insert(key);
        auto [fsit, fsins] = flat_set.insert(key);
        EXPECT_EQ(rsins, fsins);
        EXPECT_EQ(key, key_copy);
        EXPECT_EQ(*rsit, *fsit);
    }

    EXPECT_EQ(flat_map.size(), 1600u);
    EXPECT_EQ(flat_map.size(), ref_map.size());
    EXPECT_EQ(flat_set.size(), 1600u);

    // Random updates, lookups, bounds, erases across 2,000 operations
    for (int op = 0; op < 2000; ++op) {
        const int id = static_cast<int>(rng() % 1800u);
        std::string key = make_key(id);
        const std::string_view sv = key;
        const unsigned action = rng() % 6u;

        if (action == 0u) {
            const int v = static_cast<int>(rng() % 100000u);
            auto [rit, rins] = ref_map.insert_or_assign(key, v);
            auto [fit, fins] = flat_map.insert_or_assign(key, v);
            EXPECT_EQ(rins, fins);
            EXPECT_EQ(rit->second, fit->second);
            EXPECT_EQ(ref_set.insert(key).second, flat_set.insert(key).second);
        } else if (action == 1u) {
            EXPECT_EQ(ref_map.erase(key), flat_map.erase(sv));
            EXPECT_EQ(ref_set.erase(key), flat_set.erase(sv));
        } else if (action == 2u) {
            const auto rit = ref_map.find(sv);
            const auto fit = flat_map.find(sv);
            EXPECT_EQ(rit == ref_map.end(), fit == flat_map.end());
            if (rit != ref_map.end() && fit != flat_map.end()) {
                EXPECT_EQ(rit->second, fit->second);
            }
        } else if (action == 3u) {
            const auto rlb = ref_map.lower_bound(sv);
            const auto flb = flat_map.lower_bound(sv);
            EXPECT_EQ(rlb == ref_map.end(), flb == flat_map.end());
            if (rlb != ref_map.end() && flb != flat_map.end()) {
                EXPECT_EQ(rlb->first, flb->first);
                EXPECT_EQ(rlb->second, flb->second);
            }
        } else if (action == 4u) {
            const auto rub = ref_map.upper_bound(sv);
            const auto fub = flat_map.upper_bound(sv);
            EXPECT_EQ(rub == ref_map.end(), fub == flat_map.end());
            if (rub != ref_map.end() && fub != flat_map.end()) {
                EXPECT_EQ(rub->first, fub->first);
            }
        } else {
            EXPECT_EQ(ref_set.contains(sv), flat_set.contains(sv));
        }
    }

    // Verify erase_if parity
    const auto rem_ref = std::erase_if(ref_map, [](const auto& kv) { return (kv.second % 7) == 0; });
    const auto rem_flat = winter::erase_if(flat_map, [](const auto& kv) { return (kv.second % 7) == 0; });
    EXPECT_EQ(rem_ref, rem_flat);
    EXPECT_EQ(ref_map.size(), flat_map.size());

    auto rit = ref_map.begin();
    auto fit = flat_map.begin();
    while (rit != ref_map.end() && fit != flat_map.end()) {
        EXPECT_EQ(rit->first, fit->first);
        EXPECT_EQ(rit->second, fit->second);
        ++rit;
        ++fit;
    }
    EXPECT_TRUE(rit == ref_map.end() && fit == flat_map.end());
}

void test_atomic_file_backup_rollback_and_json_brackets() {
    TempDir tmp("atomic");
    const std::string target = (tmp.path / "save1.dat").string();
    const std::string bak = target + ".bak";

    // 1. Initial atomic write + overwrite leaves no stray .bak
    EXPECT_TRUE(winter::write_text_atomic(target, "save_v1_payload"));
    EXPECT_TRUE(!std::filesystem::exists(bak));
    std::string read_back;
    EXPECT_TRUE(winter::read_text_with_bak_recovery(target, read_back));
    EXPECT_EQ(read_back, std::string("save_v1_payload"));

    EXPECT_TRUE(winter::write_text_atomic(target, "save_v2_payload"));
    EXPECT_TRUE(!std::filesystem::exists(bak));
    EXPECT_TRUE(winter::read_text_with_bak_recovery(target, read_back));
    EXPECT_EQ(read_back, std::string("save_v2_payload"));

    // 2. Simulated failure during .tmp -> target commit MUST roll back .bak -> target
    int rename_call = 0;
    const std::string v3 = "save_v3_should_fail";
    int err = 0;
    const bool ok_fail = winter::write_bytes_atomic_rollback_with_rename(
        target, v3.data(), v3.size(),
        [&rename_call](const char* from, const char* to) noexcept -> int {
            ++rename_call;
            if (rename_call == 2) {
                // Fail commit (.tmp -> target)
                errno = EIO;
                return -1;
            }
            return std::rename(from, to);
        },
        &err);
    EXPECT_TRUE(!ok_fail);
    EXPECT_EQ(err, EIO);
    EXPECT_TRUE(std::filesystem::exists(target));
    EXPECT_TRUE(winter::read_text_with_bak_recovery(target, read_back));
    EXPECT_EQ(read_back, std::string("save_v2_payload"));

    // 3. Simulated double failure (commit AND rollback fail): preserve .bak AND .tmp, recover via .bak!
    int call2 = 0;
    const bool ok_double_fail = winter::write_bytes_atomic_rollback_with_rename(
        target, v3.data(), v3.size(),
        [&call2](const char* from, const char* to) noexcept -> int {
            ++call2;
            if (call2 == 1) {
                return std::rename(from, to); // target -> .bak succeeds
            }
            errno = EIO;
            return -1; // fail commit AND injected rollback
        },
        &err);
    EXPECT_TRUE(!ok_double_fail);
    // Note: fallback std::rename inside rollback recovers target if FS allows; verify target intact!
    EXPECT_TRUE(winter::read_text_with_bak_recovery(target, read_back));
    EXPECT_EQ(read_back, std::string("save_v2_payload"));

    // 4. Crash-after-backup simulation: primary deleted, only .bak exists -> auto-recovery!
    EXPECT_EQ(std::rename(target.c_str(), bak.c_str()), 0);
    EXPECT_TRUE(!std::filesystem::exists(target));
    bool recovered = false;
    EXPECT_TRUE(winter::read_text_with_bak_recovery(target, read_back, &recovered));
    EXPECT_TRUE(recovered);
    EXPECT_EQ(read_back, std::string("save_v2_payload"));
    EXPECT_TRUE(std::filesystem::exists(target));

    // 5. RFC 8259 JSON config roundtrip with `[汉化]` brackets, braces, quotes, escapes & CJK
    const std::string cfg_path = (tmp.path / "nested" / "config.json").string();
    winter::JsonArray scan_dirs;
    scan_dirs.emplace_back("sdmc:/switch/WinterMemories/");
    scan_dirs.emplace_back("sdmc:/switch/WinterMemories/data/");
    scan_dirs.emplace_back("sdmc:/games/[汉化] 冬日狂想曲 [DLC]");
    scan_dirs.emplace_back("sdmc:/games/[汉化][完全版] {测试} \"引\" \\\\ 路径");

    winter::JsonObject audio_cfg;
    audio_cfg.insert_or_assign("bgm", winter::JsonValue(85));
    audio_cfg.insert_or_assign("voice", winter::JsonValue(100));
    audio_cfg.insert_or_assign("se", winter::JsonValue(90));

    winter::JsonObject cfg;
    cfg.insert_or_assign("theme", winter::JsonValue("dark"));
    cfg.insert_or_assign("cas_sharpness", winter::JsonValue(0.65));
    cfg.insert_or_assign("usb_telemetry", winter::JsonValue(false));
    cfg.insert_or_assign("scan_dirs", winter::JsonValue(std::move(scan_dirs)));
    cfg.insert_or_assign("audio", winter::JsonValue(std::move(audio_cfg)));
    cfg.insert_or_assign("last_game", winter::JsonValue("[汉化] 冬日狂想曲 [DLC]"));
    cfg.insert_or_assign("nullable", winter::JsonValue(nullptr));

    EXPECT_TRUE(winter::write_json_config_atomic(cfg_path, cfg));

    winter::JsonObject loaded;
    EXPECT_TRUE(winter::read_json_config_with_recovery(cfg_path, loaded));
    EXPECT_EQ(loaded, cfg);

    const auto* loaded_dirs = loaded.at("scan_dirs").as_array();
    EXPECT_TRUE(loaded_dirs != nullptr && loaded_dirs->size() == 4u);
    if (loaded_dirs && loaded_dirs->size() == 4u) {
        EXPECT_EQ(*(*loaded_dirs)[2].as_string(), std::string("sdmc:/games/[汉化] 冬日狂想曲 [DLC]"));
        EXPECT_EQ(*(*loaded_dirs)[3].as_string(),
                  std::string("sdmc:/games/[汉化][完全版] {测试} \"引\" \\\\ 路径"));
    }

    // Corrupt primary JSON on disk while valid .bak exists -> automatic recovery from .bak!
    const std::string cfg_bak = cfg_path + ".bak";
    EXPECT_TRUE(winter::write_json_config_atomic(cfg_bak, cfg));
    {
        std::ofstream corrupt_out(cfg_path, std::ios::binary | std::ios::trunc);
        corrupt_out << "{corrupted_json: [1, 2";
    }
    bool cfg_recovered = false;
    winter::JsonObject loaded2;
    EXPECT_TRUE(winter::read_json_config_with_recovery(cfg_path, loaded2, &cfg_recovered));
    EXPECT_TRUE(cfg_recovered);
    EXPECT_EQ(loaded2, cfg);

    // Path normalization without std::filesystem::equivalent
    EXPECT_TRUE(winter::same_file_path("sdmc:/Winter/./[汉化] 冬日狂想曲 [DLC]/",
                                      "sdmc:/winter/[汉化] 冬日狂想曲 [DLC]"));
}

void test_json_invalid_utf8_sanitization() {
    auto is_valid_utf8 = [](std::string_view sv) noexcept -> bool {
        std::size_t i = 0u;
        const std::size_t n = sv.size();
        while (i < n) {
            const unsigned char b0 = static_cast<unsigned char>(sv[i]);
            if (b0 < 0x80u) {
                ++i;
            } else if (b0 >= 0xC2u && b0 <= 0xDFu) {
                if (i + 1u >= n || (static_cast<unsigned char>(sv[i + 1u]) & 0xC0u) != 0x80u) {
                    return false;
                }
                i += 2u;
            } else if (b0 >= 0xE0u && b0 <= 0xEFu) {
                const unsigned char lo = (b0 == 0xE0u) ? 0xA0u : 0x80u;
                const unsigned char hi = (b0 == 0xEDu) ? 0x9Fu : 0xBFu;
                if (i + 2u >= n) return false;
                const unsigned char b1 = static_cast<unsigned char>(sv[i + 1u]);
                const unsigned char b2 = static_cast<unsigned char>(sv[i + 2u]);
                if (b1 < lo || b1 > hi || (b2 & 0xC0u) != 0x80u) return false;
                i += 3u;
            } else if (b0 >= 0xF0u && b0 <= 0xF4u) {
                const unsigned char lo = (b0 == 0xF0u) ? 0x90u : 0x80u;
                const unsigned char hi = (b0 == 0xF4u) ? 0x8Fu : 0xBFu;
                if (i + 3u >= n) return false;
                const unsigned char b1 = static_cast<unsigned char>(sv[i + 1u]);
                const unsigned char b2 = static_cast<unsigned char>(sv[i + 2u]);
                const unsigned char b3 = static_cast<unsigned char>(sv[i + 3u]);
                if (b1 < lo || b1 > hi || (b2 & 0xC0u) != 0x80u || (b3 & 0xC0u) != 0x80u) {
                    return false;
                }
                i += 4u;
            } else {
                return false;
            }
        }
        return true;
    };

    const std::string kRep = "\xEF\xBF\xBD"; // U+FFFD

    // 1. Valid multi-byte UTF-8 (ASCII + 2B Latin + 3B CJK + 4B emoji) preserved byte-for-byte
    {
        const std::string valid = "Winter \xC3\xA9 \xE5\x86\xAC\xE6\x97\xA5\xE7\x8B\x82\xE6\x83\xB3\xE6\x9B\xB2 \xF0\x9F\x8E\xB5";
        const std::string ser = winter::serialize_json(winter::JsonValue(valid), 0);
        EXPECT_TRUE(is_valid_utf8(ser));
        const auto parsed = winter::parse_json(ser);
        EXPECT_TRUE(parsed.has_value() && parsed->is_string());
        if (parsed && parsed->is_string()) {
            EXPECT_EQ(*parsed->as_string(), valid);
        }
    }

    // 2. Lone continuation bytes (0x80, 0xBF)
    {
        const std::string raw("a\x80\xBF""b", 4u);
        const std::string ser = winter::serialize_json(winter::JsonValue(raw), 0);
        EXPECT_TRUE(is_valid_utf8(ser));
        const auto parsed = winter::parse_json(ser);
        EXPECT_TRUE(parsed.has_value() && parsed->is_string());
        if (parsed && parsed->is_string()) {
            EXPECT_EQ(*parsed->as_string(), "a" + kRep + kRep + "b");
        }
    }

    // 3. Truncated 2-byte, 3-byte, and 4-byte sequences (both mid-string and at EOS)
    {
        const std::string trunc2_mid("x\xC2y", 3u);
        const std::string trunc2_eos("x\xC2", 2u);
        const std::string trunc3_mid("x\xE6\xB2z", 4u);
        const std::string trunc3_eos("x\xE6\xB2", 3u);
        const std::string trunc4_mid("x\xF0\x9F\x98!", 5u);
        const std::string trunc4_eos("x\xF0\x9F\x98", 4u);

        auto check_roundtrip = [&](const std::string& input, const std::string& expected) {
            const std::string ser = winter::serialize_json(winter::JsonValue(input), 0);
            EXPECT_TRUE(is_valid_utf8(ser));
            const auto parsed = winter::parse_json(ser);
            EXPECT_TRUE(parsed.has_value() && parsed->is_string());
            if (parsed && parsed->is_string()) {
                EXPECT_EQ(*parsed->as_string(), expected);
            }
        };

        check_roundtrip(trunc2_mid, "x" + kRep + "y");
        check_roundtrip(trunc2_eos, "x" + kRep);
        check_roundtrip(trunc3_mid, "x" + kRep + "z");
        check_roundtrip(trunc3_eos, "x" + kRep);
        check_roundtrip(trunc4_mid, "x" + kRep + "!");
        check_roundtrip(trunc4_eos, "x" + kRep);
    }

    // 4. Overlong encodings (C0 AF, E0 80 AF, F0 80 80 AF), UTF-16 surrogates (ED A0 80), >U+10FFFF (F4 90 80 80), 0xFF
    {
        winter::JsonObject obj;
        obj.insert_or_assign("overlong2", winter::JsonValue(std::string("\xC0\xAF", 2u)));
        obj.insert_or_assign("overlong3", winter::JsonValue(std::string("\xE0\x80\xAF", 3u)));
        obj.insert_or_assign("surrogate", winter::JsonValue(std::string("\xED\xA0\x80", 3u)));
        obj.insert_or_assign("above_max", winter::JsonValue(std::string("\xF4\x90\x80\x80", 4u)));
        obj.insert_or_assign("raw_ff", winter::JsonValue(std::string("\xFF", 1u)));
        // Also verify malformed bytes in object keys are sanitized
        obj.insert_or_assign(std::string("k\x80"), winter::JsonValue("ok"));

        const std::string ser = winter::serialize_json(winter::JsonValue(obj), 2);
        EXPECT_TRUE(is_valid_utf8(ser));
        const auto parsed = winter::parse_json(ser);
        EXPECT_TRUE(parsed.has_value() && parsed->is_object());
        if (parsed && parsed->is_object()) {
            const auto& m = *parsed->as_object();
            EXPECT_EQ(*m.at("overlong2").as_string(), kRep + kRep);
            EXPECT_EQ(*m.at("overlong3").as_string(), kRep + kRep + kRep);
            EXPECT_EQ(*m.at("surrogate").as_string(), kRep + kRep + kRep);
            EXPECT_EQ(*m.at("above_max").as_string(), kRep + kRep + kRep + kRep);
            EXPECT_EQ(*m.at("raw_ff").as_string(), kRep);
            EXPECT_EQ(*m.at("k" + kRep).as_string(), std::string("ok"));
        }
    }
}

void test_save_path_double_slash_folding() {
    // `save://` double-slash folding (MV save keys are joined as "save:/" + "/file1.rpgsave")
    EXPECT_EQ(winter::normalize_fs_path("save://"), std::string("save:/"));
    EXPECT_EQ(winter::normalize_fs_path("save:"), std::string("save:/"));
    EXPECT_EQ(winter::normalize_fs_path("save://file1.rpgsave"), std::string("save:/file1.rpgsave"));
    EXPECT_EQ(winter::normalize_fs_path("save:///slots//01///thumb.jpg"),
              std::string("save:/slots/01/thumb.jpg"));
    EXPECT_EQ(winter::normalize_fs_path("save:\\slots\\02.sav"), std::string("save:/slots/02.sav"));
    EXPECT_EQ(winter::normalize_fs_path("sdmc:/switch/WinterMemories//data/"),
              std::string("sdmc:/switch/WinterMemories/data"));
    EXPECT_EQ(winter::normalize_fs_path("/"), std::string("/"));
    EXPECT_EQ(winter::normalize_fs_path("//tmp//x//"), std::string("/tmp/x"));
    EXPECT_EQ(winter::parent_dir_fs_path("save://file1.rpgsave"), std::string("save:/"));
    EXPECT_EQ(winter::parent_dir_fs_path("save://slots//01.sav"), std::string("save:/slots"));
    EXPECT_EQ(winter::parent_dir_fs_path("/a.sav"), std::string("/"));

    // Real atomic write + .bak self-heal through a double-slashed host path.
    TempDir tmp("savefold");
    const std::string root = tmp.path.string();
    const std::string doubled = root + "//slots//file1.rpgsave";
    const std::string folded = root + "/slots/file1.rpgsave";
    EXPECT_EQ(winter::normalize_fs_path(doubled), winter::normalize_fs_path(folded));
    EXPECT_TRUE(winter::ensure_dir_recursive_fat32_safe(root + "//slots//"));
    EXPECT_TRUE(winter::write_text_atomic(doubled, "slot_v1"));
    EXPECT_TRUE(winter::write_text_atomic(doubled, "slot_v2"));
    std::string back;
    EXPECT_TRUE(winter::read_text_with_bak_recovery(folded, back));
    EXPECT_EQ(back, std::string("slot_v2"));
    EXPECT_TRUE(!std::filesystem::exists(folded + ".tmp"));
    EXPECT_TRUE(!std::filesystem::exists(folded + ".bak"));

    // Corrupted/missing primary falls back to the surviving .bak.
    {
        std::ofstream bak_out(folded + ".bak", std::ios::binary);
        bak_out << "slot_bak";
    }
    std::error_code ec;
    std::filesystem::remove(folded, ec);
    EXPECT_TRUE(winter::read_text_with_bak_recovery(doubled, back));
    EXPECT_EQ(back, std::string("slot_bak"));

    // RFC 8259 JSON: invalid UTF-8 in a save-path value is sanitized to U+FFFD and round-trips.
    winter::JsonObject cfg;
    cfg.insert_or_assign("save_root", winter::JsonValue(std::string("save://\xFF\xFEslot")));
    const std::string json = winter::serialize_json(winter::JsonValue(cfg), 0);
    EXPECT_TRUE(json.find("\xEF\xBF\xBD") != std::string::npos);
    EXPECT_TRUE(json.find('\xFF') == std::string::npos);
    const auto parsed = winter::parse_json(json);
    EXPECT_TRUE(parsed.has_value());
}

void test_endian_roundtrips() {
    std::array<std::uint8_t, 32> buf{};
    // Use unaligned offsets to confirm zero-UB memcpy reads/writes under UBSan
    winter::endian::write_le16(buf.data() + 1u, 0xBEEFu);
    EXPECT_EQ(winter::endian::read_le16(buf.data() + 1u), 0xBEEFu);
    EXPECT_EQ(buf[1], 0xEFu);
    EXPECT_EQ(buf[2], 0xBEu);

    winter::endian::write_le32(buf.data() + 3u, 0x12345678u);
    EXPECT_EQ(winter::endian::read_le32(buf.data() + 3u), 0x12345678u);
    EXPECT_EQ(winter::endian::read_le24(buf.data() + 3u), 0x345678u);

    winter::endian::write_le32(buf.data() + 7u, 0xFFFFFFFEu);
    EXPECT_EQ(winter::endian::read_le_i32(buf.data() + 7u), -2);

    winter::endian::write_le64(buf.data() + 11u, 0x0123456789ABCDEFULL);
    EXPECT_EQ(winter::endian::read_le64(buf.data() + 11u), 0x0123456789ABCDEFULL);

    winter::endian::write_be16(buf.data() + 19u, 0xCAFEu);
    EXPECT_EQ(winter::endian::read_be16(buf.data() + 19u), 0xCAFEu);
    EXPECT_EQ(buf[19], 0xCAu);

    winter::endian::write_be32(buf.data() + 21u, 0x89ABCDEFu);
    EXPECT_EQ(winter::endian::read_be32(buf.data() + 21u), 0x89ABCDEFu);
    EXPECT_EQ(winter::endian::read_be24(buf.data() + 21u), 0x89ABCDu);

    winter::endian::write_be64(buf.data() + 23u, 0xFEDCBA9876543210ULL);
    EXPECT_EQ(winter::endian::read_be64(buf.data() + 23u), 0xFEDCBA9876543210ULL);
}

void test_log_and_usb_telemetry_onx1_sanitization() {
    auto& tel = winter::UsbTelemetry::instance();
    tel.reset_for_test();
    winter::clear_ring_logs();

    // Default-OFF contract
    EXPECT_TRUE(!tel.is_enabled());
    tel.record_log(1, "APP", "should_be_ignored_while_disabled");
    EXPECT_EQ(tel.format_logs_jsonl(false), std::string{});

    // Validate ONX1 parser whitelisting (strictly read-only)
    const std::array<std::uint8_t, 4> cmd_ping = {'O', 'N', 'X', 'P'};
    const std::array<std::uint8_t, 4> cmd_snap = {'O', 'N', 'X', 'S'};
    const std::array<std::uint8_t, 4> cmd_logs = {'O', 'N', 'X', 'L'};
    const std::array<std::uint8_t, 4> cmd_drain = {'O', 'N', 'X', 'D'};
    const std::array<std::uint8_t, 4> cmd_errs = {'O', 'N', 'X', 'E'};
    const std::array<std::uint8_t, 4> cmd_bad_op = {'O', 'N', 'X', 'W'};
    const std::array<std::uint8_t, 4> cmd_bad_magic = {'K', 'M', 'X', 'P'};

    EXPECT_TRUE(winter::parse_usb_command(cmd_ping).has_value());
    EXPECT_TRUE(!winter::parse_usb_command(cmd_bad_op).has_value());
    EXPECT_EQ(winter::parse_usb_command(cmd_bad_op).error(),
              winter::UsbTelemetryParseError::UnknownOpcode);
    EXPECT_EQ(winter::parse_usb_command(cmd_bad_magic).error(),
              winter::UsbTelemetryParseError::BadMagic);

    // Reply header encoding check ("ONXR" + LE32 cmd + LE32 len)
    std::array<std::uint8_t, 12> hdr{};
    winter::encode_reply_header(hdr, static_cast<std::uint32_t>('S'), 0x1234u);
    EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(hdr.data()), 4u), "ONXR");
    EXPECT_EQ(winter::endian::read_le32(hdr.data() + 4u), static_cast<std::uint32_t>('S'));
    EXPECT_EQ(winter::endian::read_le32(hdr.data() + 8u), 0x1234u);

    // Enable telemetry + attach log sink
    EXPECT_TRUE(tel.set_usb_service_enabled(true, true));
    EXPECT_TRUE(tel.is_enabled());

    winter::log_info("BOOT", "Loaded /home/secretuser/games/winter with password=hunter2 "
                            "https://admin:topsecret@example.invalid/a?token=abc123");

    const auto ring = winter::get_recent_ring_logs(16u);
    EXPECT_EQ(ring.size(), 1u);
    if (!ring.empty()) {
        EXPECT_TRUE(ring[0].msg.find("secretuser") == std::string::npos);
        EXPECT_TRUE(ring[0].msg.find("hunter2") == std::string::npos);
        EXPECT_TRUE(ring[0].msg.find("topsecret") == std::string::npos);
        EXPECT_TRUE(ring[0].msg.find("<home>") != std::string::npos);
    }

    tel.record_error(winter::TelemetryErrorDomain::Save, -5, "/home/alice/save1.dat",
                     "token=my_secret_value io_fail", 13, 2u, winter::UsbTelemetry::kFlagRetrying);

    winter::TelemetrySnapshot snap{};
    snap.uptime_ms = 12345u;
    snap.fps_x10 = 600u;
    snap.gpu_live_textures = 7u;
    snap.audio_active_voices = 4u;
    snap.script_line = 256u;
    snap.memory_mode = 1u;
    snap.set_active_scene("InGame");
    snap.set_active_game_id("/home/alice/winter");
    tel.update_snapshot(snap);

    std::uint32_t echo = 0u;
    EXPECT_EQ(tel.dispatch_read_only_command(cmd_ping, echo), std::string("PONG ONX1\n"));
    EXPECT_EQ(echo, static_cast<std::uint32_t>('P'));

    const std::string snap_json = tel.dispatch_read_only_command(cmd_snap, echo);
    EXPECT_TRUE(snap_json.find("\"proto\":\"ONX1\"") != std::string::npos);
    EXPECT_TRUE(snap_json.find("\"audio_active_voices\":4") != std::string::npos);
    EXPECT_TRUE(snap_json.find("alice") == std::string::npos);
    EXPECT_TRUE(winter::parse_json(snap_json).has_value());

    const std::string errs_json = tel.dispatch_read_only_command(cmd_errs, echo);
    EXPECT_TRUE(errs_json.find("alice") == std::string::npos);
    EXPECT_TRUE(errs_json.find("my_secret_value") == std::string::npos);
    EXPECT_TRUE(winter::parse_json(errs_json).has_value());

    const std::string logs_all = tel.dispatch_read_only_command(cmd_logs, echo);
    EXPECT_TRUE(logs_all.find("secretuser") == std::string::npos);
    EXPECT_TRUE(logs_all.find("abc123") == std::string::npos);

    // Transactional DrainLogs: cursor must NOT advance until commit_drain_cursor() is called
    std::uint64_t pending_cursor = 0u;
    const std::string drain1 = tel.dispatch_read_only_command(cmd_drain, echo, &pending_cursor);
    EXPECT_TRUE(!drain1.empty());
    EXPECT_TRUE(pending_cursor > 0u);
    const std::string drain1_retry = tel.dispatch_read_only_command(cmd_drain, echo, &pending_cursor);
    EXPECT_EQ(drain1, drain1_retry);
    tel.commit_drain_cursor(pending_cursor);
    const std::string drain2 = tel.dispatch_read_only_command(cmd_drain, echo, &pending_cursor);
    EXPECT_TRUE(drain2.empty());
    EXPECT_EQ(pending_cursor, 0u);

    const std::string bad_reply = tel.dispatch_read_only_command(cmd_bad_op, echo);
    EXPECT_EQ(bad_reply, std::string("ERR read_only_unknown_cmd\n"));

    EXPECT_TRUE(tel.set_usb_service_enabled(false, false));
    EXPECT_TRUE(!tel.is_enabled());
}

void test_usb_telemetry_b7_core1_backoff_cooldown_and_resume() {
    using winter::UsbTelemetry;

    // B7-1: Core 1 pinning (slot_hint=0 -> Core 1, never Core 2 AudrenMixer)
    static_assert(UsbTelemetry::kWorkerPreferredCore == 1);
    static_assert(UsbTelemetry::preferred_worker_core(0u) == 1);
    static_assert(UsbTelemetry::preferred_worker_core(1u) == 2);

    // B7-2: Sliced <= 250ms interruptible sleep bounds
    static_assert(UsbTelemetry::kSleepSliceNs == 250'000'000ULL);
    static_assert(UsbTelemetry::next_sleep_slice_ns(2'000'000'000ULL) == 250'000'000ULL);
    static_assert(UsbTelemetry::next_sleep_slice_ns(300'000'000ULL) == 250'000'000ULL);
    static_assert(UsbTelemetry::next_sleep_slice_ns(250'000'000ULL) == 250'000'000ULL);
    static_assert(UsbTelemetry::next_sleep_slice_ns(50'000'000ULL) == 50'000'000ULL);
    static_assert(UsbTelemetry::next_sleep_slice_ns(0ULL) == 0ULL);

    // B7-3: Exponential unattached backoff (300 -> 600 -> 1200 -> 2000 -> 2000 ms)
    static_assert(UsbTelemetry::kDisconnectedMinBackoffNs == 300'000'000ULL);
    static_assert(UsbTelemetry::kDisconnectedMaxBackoffNs == 2'000'000'000ULL);
    EXPECT_EQ(UsbTelemetry::next_unattached_backoff_ns(0ULL), 300'000'000ULL);
    const std::uint64_t b1 = UsbTelemetry::next_unattached_backoff_ns(300'000'000ULL);
    const std::uint64_t b2 = UsbTelemetry::next_unattached_backoff_ns(b1);
    const std::uint64_t b3 = UsbTelemetry::next_unattached_backoff_ns(b2);
    const std::uint64_t b4 = UsbTelemetry::next_unattached_backoff_ns(b3);
    EXPECT_EQ(b1, 600'000'000ULL);
    EXPECT_EQ(b2, 1'200'000'000ULL);
    EXPECT_EQ(b3, 2'000'000'000ULL);
    EXPECT_EQ(b4, 2'000'000'000ULL);

    // B7-4: kMinIdleRecycleIntervalNs = 10s cooldown when unplugged (!had_active_rx)
    static_assert(UsbTelemetry::kMinIdleRecycleIntervalNs == 10'000'000'000ULL);
    static_assert(UsbTelemetry::kRecycleErrorThreshold == 3u);
    EXPECT_TRUE(!UsbTelemetry::should_recycle_on_io_error(2u, true, 60'000'000'000ULL));
    EXPECT_TRUE(!UsbTelemetry::should_recycle_on_io_error(3u, false, 1'200'000'000ULL));
    EXPECT_TRUE(!UsbTelemetry::should_recycle_on_io_error(10u, false, 9'999'999'999ULL));
    EXPECT_TRUE(UsbTelemetry::should_recycle_on_io_error(3u, false, 10'000'000'000ULL));
    EXPECT_TRUE(UsbTelemetry::should_recycle_on_io_error(3u, true, 0ULL));

    // B7-5: notify_resume() and notify_platform_resume() bump resume_generation() cleanly,
    // and default-OFF contract remains intact.
    auto& tel = UsbTelemetry::instance();
    tel.reset_for_test();
    EXPECT_TRUE(!tel.is_enabled());
    EXPECT_EQ(tel.resume_generation(), 0u);
    tel.notify_resume();
    EXPECT_EQ(tel.resume_generation(), 1u);
    tel.notify_platform_resume();
    EXPECT_EQ(tel.resume_generation(), 2u);
    tel.reset_for_test();
    EXPECT_EQ(tel.resume_generation(), 0u);
    EXPECT_TRUE(!tel.is_enabled());
    std::cout << "[TEST] UsbTelemetry B7 (Core 1, <=250ms slice, 300..2000ms backoff, 10s cooldown, resume wake) PASS\n";
}

void test_switch_swkbd_utf8_and_mock() {
    using winter::platform::SwitchSwkbd;
    using winter::platform::SwkbdRequest;
    using winter::platform::SwkbdResult;

    const std::string didi = "\xE5\xBC\x9F\xE5\xBC\x9F"; // 弟弟
    // 1. Code-point counting / truncation never splits a multi-byte sequence.
    EXPECT_EQ(SwitchSwkbd::count_codepoints(didi), std::size_t{2});
    EXPECT_EQ(SwitchSwkbd::count_codepoints("ab\xE5\x86\xAC\xF0\x9F\x8D\x89"), std::size_t{4});
    EXPECT_EQ(SwitchSwkbd::truncate_codepoints("\xE5\x86\xAC\xE6\x97\xA5\xE7\x8B\x82\xE6\x83\xB3\xE6\x9B\xB2", 4),
              std::string("\xE5\x86\xAC\xE6\x97\xA5\xE7\x8B\x82\xE6\x83\xB3"));
    EXPECT_EQ(SwitchSwkbd::truncate_codepoints("a\xF0\x9F\x8D\x89" "bcd", 2), std::string("a\xF0\x9F\x8D\x89"));
    EXPECT_EQ(SwitchSwkbd::truncate_codepoints("", 4), std::string());
    EXPECT_EQ(SwitchSwkbd::truncate_codepoints("abc", 0), std::string());

    // 2. Sanitization: malformed / overlong / surrogate bytes and control characters are dropped.
    EXPECT_EQ(SwitchSwkbd::sanitize_utf8("a\xFF" "b\xC0\xAF" "c"), std::string("abc"));
    EXPECT_EQ(SwitchSwkbd::sanitize_utf8("\xED\xA0\x80x"), std::string("x"));       // UTF-16 surrogate
    EXPECT_EQ(SwitchSwkbd::sanitize_utf8("\xE6\x88"), std::string());                 // truncated sequence
    EXPECT_EQ(SwitchSwkbd::sanitize_utf8("A\nB\tC\x7F" "D"), std::string("ABCD"));
    EXPECT_EQ(SwitchSwkbd::sanitize_utf8(didi), didi);
    EXPECT_TRUE(SwitchSwkbd::is_blank(""));
    EXPECT_TRUE(SwitchSwkbd::is_blank(" \xE3\x80\x80 ")); // ASCII + ideographic space
    EXPECT_TRUE(!SwitchSwkbd::is_blank(didi));

    SwkbdRequest req{};
    req.header_text = "\xE8\xAF\xB7\xE8\xBE\x93\xE5\x85\xA5\xE5\x90\x8D\xE5\xAD\x97"; // 请输入名字
    req.initial_text = didi;
    req.max_chars = 4u;

    // 3. finalize(): submit truncates to max_chars; empty / blank submit and cancel fall back.
    SwkbdResult r = SwitchSwkbd::finalize(true, "\xE5\x86\xAC\xE6\x97\xA5\xE7\x8B\x82\xE6\x83\xB3\xE6\x9B\xB2", req);
    EXPECT_TRUE(r.submitted);
    EXPECT_EQ(SwitchSwkbd::count_codepoints(r.text), std::size_t{4});
    r = SwitchSwkbd::finalize(true, "", req);
    EXPECT_TRUE(r.submitted);
    EXPECT_EQ(r.text, didi);
    r = SwitchSwkbd::finalize(true, "  \xE3\x80\x80", req);
    EXPECT_EQ(r.text, didi);
    r = SwitchSwkbd::finalize(false, "ignored", req);
    EXPECT_TRUE(!r.submitted);
    EXPECT_EQ(r.text, didi);
    SwkbdRequest zero = req;
    zero.max_chars = 0u; // clamped to >= 1
    EXPECT_EQ(SwitchSwkbd::effective_max_chars(zero), std::size_t{1});
    EXPECT_EQ(SwitchSwkbd::finalize(true, "abc", zero).text, std::string("a"));
    SwkbdRequest bad_init = req;
    bad_init.initial_text = "\xFF\xE5\xBC\x9F\xE5\xBC\x9F\xE5\xBC\x9F\xE5\xBC\x9F\xE5\xBC\x9F\n";
    r = SwitchSwkbd::finalize(false, {}, bad_init);
    EXPECT_EQ(r.text, std::string("\xE5\xBC\x9F\xE5\xBC\x9F\xE5\xBC\x9F\xE5\xBC\x9F"));

    // 4. Host show(): no mock -> initial text; deterministic mock callback -> sanitized result.
    SwitchSwkbd::clear_host_mock();
    const std::size_t shows_before = SwitchSwkbd::host_show_count();
    r = SwitchSwkbd::show(req);
    EXPECT_TRUE(r.submitted);
    EXPECT_EQ(r.text, didi);

    std::string seen_header;
    std::size_t seen_max = 0u;
    SwitchSwkbd::set_host_mock([&](const SwkbdRequest& q) {
        seen_header = q.header_text;
        seen_max = q.max_chars;
        return SwkbdResult{true, "\xE5\xB0\x8F\xE6\x98\x8E\xFF\xE5\xB0\x8F\xE7\xBA\xA2\xE5\xB0\x8F\xE5\x88\x9A"};
    });
    r = SwitchSwkbd::show(req);
    EXPECT_TRUE(r.submitted);
    EXPECT_EQ(r.text, std::string("\xE5\xB0\x8F\xE6\x98\x8E\xE5\xB0\x8F\xE7\xBA\xA2")); // 小明小红
    EXPECT_EQ(seen_header, req.header_text);
    EXPECT_EQ(seen_max, std::size_t{4});

    SwitchSwkbd::set_host_mock([](const SwkbdRequest&) { return SwkbdResult{true, ""}; });
    r = SwitchSwkbd::show(req);
    EXPECT_TRUE(r.submitted);
    EXPECT_EQ(r.text, didi); // empty-input fallback

    SwitchSwkbd::set_host_mock([](const SwkbdRequest&) { return SwkbdResult{false, "xyz"}; });
    r = SwitchSwkbd::show(req);
    EXPECT_TRUE(!r.submitted);
    EXPECT_EQ(r.text, didi); // cancel keeps the default
    EXPECT_EQ(SwitchSwkbd::host_show_count(), shows_before + 4u);
    SwitchSwkbd::clear_host_mock();
    std::cout << "[TEST] SwitchSwkbd UTF-8 truncation/sanitize + empty fallback + host mock PASS\n";
}

void test_missing_data_screen_copy() {
    using winter::ui::MissingDataScreen;
    EXPECT_EQ(MissingDataScreen::kTitle, std::string_view("\xE5\x86\xAC\xE6\x97\xA5\xE7\x8B\x82\xE6\x83\xB3\xE6\x9B\xB2"));
    EXPECT_EQ(MissingDataScreen::kMessage,
              std::string_view("\xE6\x9C\xAA\xE6\x89\xBE\xE5\x88\xB0\xE6\xB8\xB8\xE6\x88\x8F\xE6\x95\xB0\xE6\x8D\xAE"));
    EXPECT_EQ(MissingDataScreen::kExitHint, std::string_view("\xE6\x8C\x89 + \xE9\x80\x80\xE5\x87\xBA"));
    constexpr winter::rhi::RectF t = MissingDataScreen::title_rect();
    constexpr winter::rhi::RectF m = MissingDataScreen::message_rect();
    constexpr winter::rhi::RectF h = MissingDataScreen::hint_rect();
    static_assert(t.y + t.h <= m.y && m.y + m.h <= h.y);
    EXPECT_TRUE((t.y + (h.y + h.h)) * 0.5f > 340.0f && (t.y + (h.y + h.h)) * 0.5f < 380.0f);
}

} // namespace

int main() {
    test_flat_containers_lvalue_safety_and_transparent();
    test_flat_containers_fuzz_parity_1600();
    test_atomic_file_backup_rollback_and_json_brackets();
    test_json_invalid_utf8_sanitization();
    test_save_path_double_slash_folding();
    test_endian_roundtrips();
    test_log_and_usb_telemetry_onx1_sanitization();
    test_usb_telemetry_b7_core1_backoff_cooldown_and_resume();
    test_switch_swkbd_utf8_and_mock();
    test_missing_data_screen_copy();

    if (g_failures != 0) {
        std::cerr << "[FoundationTests] FAILED with " << g_failures << " error(s)\n";
        return 1;
    }
    std::cout << "[FoundationTests] ALL PASSED\n";
    return 0;
}
