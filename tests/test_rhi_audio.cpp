#include "audio/AudioDecoder.hpp"
#include "audio/AudrenMixer.hpp"
#include "platform/AppletLifecycle.hpp"
#include "platform/SharedFontService.hpp"
#include "rhi/Deko3dBackend.hpp"
#include "rhi/FontAtlas.hpp"

#include <algorithm>
#include <memory>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

#define TEST_CHECK(expr)                                                                 \
    do {                                                                                 \
        if (!(expr)) {                                                                   \
            std::fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #expr);       \
            std::abort();                                                                \
        }                                                                                \
    } while (0)

namespace {

void append_le16(std::vector<std::uint8_t>& out, std::uint16_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
}

void append_le32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 24) & 0xFFu));
}

void append_tag(std::vector<std::uint8_t>& out, const char tag[4]) {
    out.insert(out.end(), tag, tag + 4);
}

std::vector<std::uint8_t> make_wav_pcm16_stereo(int sample_rate,
                                                const std::vector<std::int16_t>& samples,
                                                std::uint32_t override_data_chunk_len = 0u) {
    const std::uint32_t payload_bytes = static_cast<std::uint32_t>(samples.size() * sizeof(std::int16_t));
    const std::uint32_t hdr_data_len = (override_data_chunk_len > 0u) ? override_data_chunk_len : payload_bytes;
    std::vector<std::uint8_t> wav;
    append_tag(wav, "RIFF");
    append_le32(wav, 36u + hdr_data_len);
    append_tag(wav, "WAVE");
    append_tag(wav, "fmt ");
    append_le32(wav, 16u);
    append_le16(wav, 1u); // WAVE_FORMAT_PCM
    append_le16(wav, 2u); // stereo
    append_le32(wav, static_cast<std::uint32_t>(sample_rate));
    append_le32(wav, static_cast<std::uint32_t>(sample_rate * 4));
    append_le16(wav, 4u);
    append_le16(wav, 16u);
    append_tag(wav, "data");
    append_le32(wav, hdr_data_len);
    for (std::int16_t s : samples) {
        append_le16(wav, static_cast<std::uint16_t>(s));
    }
    return wav;
}

// PCM16 WAV with `channels` (1/2) and a deterministic per-frame ramp (frame index & 0x7FFF on
// every channel) so loop seams can be verified sample-accurately.
std::vector<std::uint8_t> make_wav_pcm16_ramp(int sample_rate, int channels, std::uint32_t frames) {
    const std::uint32_t block = static_cast<std::uint32_t>(channels) * 2u;
    const std::uint32_t payload = frames * block;
    std::vector<std::uint8_t> wav;
    append_tag(wav, "RIFF");
    append_le32(wav, 36u + payload);
    append_tag(wav, "WAVE");
    append_tag(wav, "fmt ");
    append_le32(wav, 16u);
    append_le16(wav, 1u);
    append_le16(wav, static_cast<std::uint16_t>(channels));
    append_le32(wav, static_cast<std::uint32_t>(sample_rate));
    append_le32(wav, static_cast<std::uint32_t>(sample_rate) * block);
    append_le16(wav, static_cast<std::uint16_t>(block));
    append_le16(wav, 16u);
    append_tag(wav, "data");
    append_le32(wav, payload);
    for (std::uint32_t f = 0u; f < frames; ++f) {
        for (int c = 0; c < channels; ++c) append_le16(wav, static_cast<std::uint16_t>(f & 0x7FFFu));
    }
    return wav;
}

std::vector<std::uint8_t> make_wav_ieee_float_stereo(int sample_rate,
                                                     const std::vector<float>& samples) {
    const std::uint32_t payload_bytes = static_cast<std::uint32_t>(samples.size() * sizeof(float));
    std::vector<std::uint8_t> wav;
    append_tag(wav, "RIFF");
    append_le32(wav, 36u + payload_bytes);
    append_tag(wav, "WAVE");
    append_tag(wav, "fmt ");
    append_le32(wav, 16u);
    append_le16(wav, 3u); // WAVE_FORMAT_IEEE_FLOAT
    append_le16(wav, 2u);
    append_le32(wav, static_cast<std::uint32_t>(sample_rate));
    append_le32(wav, static_cast<std::uint32_t>(sample_rate * 8));
    append_le16(wav, 8u);
    append_le16(wav, 32u);
    append_tag(wav, "data");
    append_le32(wav, payload_bytes);
    for (float f : samples) {
        std::uint32_t bits = 0u;
        std::memcpy(&bits, &f, sizeof(bits));
        append_le32(wav, bits);
    }
    return wav;
}

std::vector<std::uint8_t> make_wav_extensible(int sample_rate, std::uint16_t subformat_tag,
                                              std::uint16_t bits_per_sample,
                                              const std::vector<std::uint8_t>& payload) {
    const std::uint16_t block_align = static_cast<std::uint16_t>(2u * (bits_per_sample / 8u));
    std::vector<std::uint8_t> wav;
    append_tag(wav, "RIFF");
    append_le32(wav, static_cast<std::uint32_t>(60u + payload.size()));
    append_tag(wav, "WAVE");
    append_tag(wav, "fmt ");
    append_le32(wav, 40u);
    append_le16(wav, 0xFFFEu); // WAVE_FORMAT_EXTENSIBLE
    append_le16(wav, 2u);
    append_le32(wav, static_cast<std::uint32_t>(sample_rate));
    append_le32(wav, static_cast<std::uint32_t>(sample_rate * block_align));
    append_le16(wav, block_align);
    append_le16(wav, bits_per_sample);
    append_le16(wav, 22u); // cbSize
    append_le16(wav, bits_per_sample);
    append_le32(wav, 3u); // SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT
    // 16-byte SubFormat GUID
    append_le16(wav, subformat_tag);
    append_le16(wav, 0x0000u);
    static constexpr std::uint8_t kGuidTail[12] = {
        0x00u, 0x00u, 0x10u, 0x00u,
        0x80u, 0x00u, 0x00u, 0xAAu,
        0x00u, 0x38u, 0x9Bu, 0x71u,
    };
    wav.insert(wav.end(), kGuidTail, kGuidTail + 12);
    append_tag(wav, "data");
    append_le32(wav, static_cast<std::uint32_t>(payload.size()));
    wav.insert(wav.end(), payload.begin(), payload.end());
    return wav;
}

bool read_whole_file(const std::string& path, std::vector<std::uint8_t>& out) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) return false;
    const std::streamsize sz = ifs.tellg();
    if (sz <= 0) return false;
    out.resize(static_cast<std::size_t>(sz));
    ifs.seekg(0, std::ios::beg);
    return static_cast<bool>(ifs.read(reinterpret_cast<char*>(out.data()), sz));
}

// Non-owning in-memory IByteStream used to exercise the direct streaming decode path.
class TestMemStream final : public winter::audio::IByteStream {
public:
    explicit TestMemStream(std::vector<std::uint8_t> bytes) : bytes_(std::move(bytes)) {}
    std::size_t read(void* dst, std::size_t n) override {
        if (pos_ >= bytes_.size()) return 0u;
        const std::size_t take = std::min(n, bytes_.size() - pos_);
        std::memcpy(dst, bytes_.data() + pos_, take);
        pos_ += take;
        ++reads_;
        return take;
    }
    bool seek(std::int64_t off, int whence) override {
        std::int64_t base = (whence == SEEK_SET) ? 0
                          : (whence == SEEK_CUR) ? static_cast<std::int64_t>(pos_)
                          : (whence == SEEK_END) ? static_cast<std::int64_t>(bytes_.size())
                                                 : -1;
        if (base < 0) return false;
        const std::int64_t next = base + off;
        if (next < 0 || next > static_cast<std::int64_t>(bytes_.size())) return false;
        pos_ = static_cast<std::size_t>(next);
        return true;
    }
    std::int64_t tell() const override { return static_cast<std::int64_t>(pos_); }
    std::int64_t size() const override { return static_cast<std::int64_t>(bytes_.size()); }
    std::size_t reads() const noexcept { return reads_; }

private:
    std::vector<std::uint8_t> bytes_;
    std::size_t pos_ = 0u;
    std::size_t reads_ = 0u;
};

// Self-synthesized, copyright-free Ogg Vorbis fixture: 0.25 s 440 Hz stereo sine at 22050 Hz,
// generated locally with:
//   ffmpeg -f lavfi -i "sine=frequency=440:duration=0.25:sample_rate=22050" -ac 2
//          -c:a libvorbis -q:a 0 sine.ogg
constexpr std::uint8_t kSineOggStereo22k[4189] = {
    0x4f, 0x67, 0x67, 0x53, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xe8, 0xba,
    0xf3, 0x2e, 0x00, 0x00, 0x00, 0x00, 0xfe, 0x4d, 0x57, 0x86, 0x01, 0x1e, 0x01, 0x76, 0x6f, 0x72,
    0x62, 0x69, 0x73, 0x00, 0x00, 0x00, 0x00, 0x02, 0x22, 0x56, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x3a, 0x8f, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xaa, 0x01, 0x4f, 0x67, 0x67, 0x53, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xe8, 0xba, 0xf3, 0x2e, 0x01, 0x00, 0x00, 0x00,
    0xe6, 0x57, 0x0f, 0xeb, 0x0f, 0x40, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0xff, 0xff, 0xff, 0xe3, 0x03, 0x76, 0x6f, 0x72, 0x62, 0x69, 0x73, 0x0d, 0x00, 0x00, 0x00, 0x4c,
    0x61, 0x76, 0x66, 0x36, 0x33, 0x2e, 0x31, 0x36, 0x2e, 0x31, 0x30, 0x30, 0x01, 0x00, 0x00, 0x00,
    0x1f, 0x00, 0x00, 0x00, 0x65, 0x6e, 0x63, 0x6f, 0x64, 0x65, 0x72, 0x3d, 0x4c, 0x61, 0x76, 0x63,
    0x36, 0x33, 0x2e, 0x32, 0x34, 0x2e, 0x31, 0x30, 0x30, 0x20, 0x6c, 0x69, 0x62, 0x76, 0x6f, 0x72,
    0x62, 0x69, 0x73, 0x01, 0x05, 0x76, 0x6f, 0x72, 0x62, 0x69, 0x73, 0x24, 0x42, 0x43, 0x56, 0x01,
    0x00, 0x08, 0x00, 0x00, 0x80, 0x20, 0x0a, 0x19, 0xc6, 0x80, 0xd0, 0x90, 0x55, 0x00, 0x00, 0x10,
    0x00, 0x00, 0x42, 0x88, 0x46, 0xc6, 0x50, 0xa7, 0x94, 0x04, 0x97, 0x82, 0x85, 0x10, 0x47, 0xc4,
    0x50, 0x87, 0x90, 0xf3, 0x50, 0x6a, 0xe9, 0x20, 0x78, 0x4a, 0x61, 0xc9, 0x98, 0xf4, 0x14, 0x6b,
    0x10, 0x42, 0x08, 0xdf, 0x7b, 0xcf, 0xbd, 0xf7, 0xde, 0x7b, 0x20, 0x34, 0x64, 0x15, 0x00, 0x00,
    0x04, 0x00, 0x40, 0x18, 0x05, 0x0e, 0x62, 0xe0, 0x31, 0x09, 0x42, 0x08, 0xa1, 0x18, 0xc5, 0x09,
    0x51, 0x9c, 0x29, 0x08, 0x42, 0x08, 0x61, 0x39, 0x09, 0x96, 0x72, 0x1e, 0x3a, 0x09, 0x42, 0xf7,
    0x20, 0x84, 0x10, 0x2e, 0xe7, 0xde, 0x72, 0xee, 0xbd, 0xf7, 0x1e, 0x08, 0x0d, 0x59, 0x05, 0x00,
    0x00, 0x02, 0x00, 0x30, 0x08, 0x21, 0x84, 0x10, 0x42, 0x08, 0x21, 0x84, 0x10, 0x42, 0x0a, 0x29,
    0xa5, 0x14, 0x52, 0x8a, 0x29, 0xa6, 0x98, 0x62, 0xca, 0x31, 0xc7, 0x1c, 0x73, 0xcc, 0x31, 0xc8,
    0x20, 0x83, 0x0c, 0x3a, 0xe8, 0xa4, 0x93, 0x4e, 0x32, 0xa9, 0xa4, 0x93, 0x8e, 0x32, 0xc9, 0xa8,
    0xa3, 0xd4, 0x5a, 0x4a, 0x2d, 0xc5, 0x14, 0x53, 0x6c, 0xb9, 0xc5, 0x58, 0x6b, 0xad, 0x35, 0xe7,
    0xdc, 0x6b, 0x50, 0xca, 0x18, 0x63, 0x8c, 0x31, 0xc6, 0x18, 0x63, 0x8c, 0x31, 0xc6, 0x18, 0x63,
    0x8c, 0x31, 0xc6, 0x08, 0x42, 0x43, 0x56, 0x01, 0x00, 0x20, 0x00, 0x00, 0x84, 0x41, 0x06, 0x19,
    0x64, 0x10, 0x42, 0x08, 0x21, 0x85, 0x14, 0x52, 0x8a, 0x29, 0xa6, 0x1c, 0x73, 0xcc, 0x31, 0xc7,
    0x80, 0xd0, 0x90, 0x55, 0x00, 0x00, 0x20, 0x00, 0x80, 0x00, 0x00, 0x00, 0x00, 0x47, 0x91, 0x14,
    0xc9, 0x91, 0x1c, 0xc9, 0x91, 0x24, 0x49, 0xb2, 0x24, 0x4b, 0xd2, 0x24, 0xcf, 0xf2, 0x2c, 0xcf,
    0xf2, 0x2c, 0x4f, 0x13, 0x35, 0x51, 0x53, 0x45, 0x55, 0x75, 0x55, 0xdb, 0xb5, 0x7d, 0xdb, 0x97,
    0x7d, 0xdb, 0x77, 0x75, 0xd9, 0xb7, 0x7d, 0xd9, 0x76, 0x75, 0x59, 0x97, 0x65, 0x59, 0x77, 0x6d,
    0x5b, 0x97, 0x75, 0x57, 0xd7, 0x75, 0x5d, 0xd7, 0x75, 0x5d, 0xd7, 0x75, 0x5d, 0xd7, 0x75, 0x5d,
    0xd7, 0x75, 0x5d, 0xd7, 0x75, 0x20, 0x34, 0x64, 0x15, 0x00, 0x20, 0x01, 0x00, 0xa0, 0x23, 0x39,
    0x8e, 0x23, 0x39, 0x8e, 0x23, 0x39, 0x92, 0x23, 0x29, 0x92, 0x02, 0x84, 0x86, 0xac, 0x02, 0x00,
    0x64, 0x00, 0x00, 0x04, 0x00, 0xe0, 0x28, 0x8e, 0xe2, 0x38, 0x92, 0x23, 0x39, 0x96, 0x63, 0x49,
    0x96, 0xa4, 0x49, 0x9a, 0xe5, 0x59, 0x9e, 0xe5, 0x69, 0x9e, 0x26, 0x6a, 0xa2, 0x07, 0x84, 0x86,
    0xac, 0x02, 0x00, 0x00, 0x01, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0xa0, 0x28, 0x8a, 0xe2,
    0x28, 0x8e, 0x23, 0x49, 0x96, 0xa5, 0x69, 0x9a, 0xe7, 0xa9, 0x9e, 0x28, 0x8a, 0xa6, 0xaa, 0xaa,
    0xa2, 0x69, 0xaa, 0xaa, 0xaa, 0x9a, 0xa6, 0x69, 0x9a, 0xa6, 0x69, 0x9a, 0xa6, 0x69, 0x9a, 0xa6,
    0x69, 0x9a, 0xa6, 0x69, 0x9a, 0xa6, 0x69, 0x9a, 0xa6, 0x69, 0x9a, 0xa6, 0x69, 0x9a, 0xa6, 0x69,
    0x9a, 0xa6, 0x69, 0x9a, 0xa6, 0x69, 0x9a, 0x40, 0x68, 0xc8, 0x2a, 0x00, 0x40, 0x02, 0x00, 0x40,
    0xc7, 0x71, 0x1c, 0xc7, 0x51, 0x1c, 0xc7, 0x71, 0x1c, 0xc9, 0x91, 0x24, 0x09, 0x08, 0x0d, 0x59,
    0x05, 0x00, 0xc8, 0x00, 0x00, 0x08, 0x00, 0xc0, 0x50, 0x14, 0x47, 0x91, 0x1c, 0xcb, 0xb1, 0x24,
    0xcd, 0xd2, 0x2c, 0xcf, 0xf2, 0x34, 0xd1, 0x33, 0x3d, 0x57, 0x94, 0x4d, 0xdd, 0xd4, 0x55, 0x1b,
    0x08, 0x0d, 0x59, 0x05, 0x00, 0x00, 0x02, 0x00, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0xc0, 0xf1,
    0x1c, 0xcf, 0xf1, 0x1c, 0x4f, 0xf2, 0x24, 0xcf, 0xf2, 0x1c, 0xcf, 0xf1, 0x24, 0x4f, 0xd2, 0x34,
    0x4d, 0xd3, 0x34, 0x4d, 0xd3, 0x34, 0x4d, 0xd3, 0x34, 0x4d, 0xd3, 0x34, 0x4d, 0xd3, 0x34, 0x4d,
    0xd3, 0x34, 0x4d, 0xd3, 0x34, 0x4d, 0xd3, 0x34, 0x4d, 0xd3, 0x34, 0x4d, 0xd3, 0x34, 0x4d, 0xd3,
    0x34, 0x4d, 0xd3, 0x34, 0x4d, 0xd3, 0x34, 0x4d, 0xd3, 0x80, 0xd0, 0x90, 0x55, 0x00, 0x00, 0x02,
    0x00, 0x00, 0x20, 0x88, 0x42, 0x86, 0x31, 0x20, 0x34, 0x64, 0x15, 0x00, 0x00, 0x04, 0x00, 0x80,
    0x10, 0xa2, 0x91, 0x31, 0xd4, 0x29, 0x25, 0xc1, 0xa5, 0x60, 0x21, 0xc4, 0x11, 0x31, 0xd4, 0x21,
    0xe4, 0x3c, 0x94, 0x5a, 0x3a, 0x08, 0x9e, 0x52, 0x58, 0x32, 0x26, 0x3d, 0xc5, 0x1a, 0x84, 0x10,
    0xc2, 0xf7, 0xde, 0x73, 0xef, 0xbd, 0xf7, 0x1e, 0x08, 0x0d, 0x59, 0x05, 0x00, 0x00, 0x01, 0x00,
    0x10, 0x46, 0x81, 0x83, 0x18, 0x78, 0x4c, 0x82, 0x10, 0x42, 0x28, 0x46, 0x71, 0x42, 0x14, 0x67,
    0x0a, 0x82, 0x10, 0x42, 0x58, 0x4e, 0x82, 0xa5, 0x9c, 0x87, 0x4e, 0x82, 0xd0, 0x3d, 0x08, 0x21,
    0x84, 0xcb, 0xb9, 0xb7, 0x9c, 0x7b, 0xef, 0xbd, 0x07, 0x42, 0x43, 0x56, 0x01, 0x00, 0x80, 0x00,
    0x00, 0x0c, 0x42, 0x08, 0x21, 0x84, 0x10, 0x42, 0x08, 0x21, 0x84, 0x90, 0x42, 0x4a, 0x29, 0x85,
    0x94, 0x62, 0x8a, 0x29, 0xa6, 0x98, 0x72, 0xcc, 0x31, 0xc7, 0x1c, 0x73, 0x0c, 0x32, 0xc8, 0x20,
    0x83, 0x0e, 0x3a, 0xe9, 0xa4, 0x93, 0x4c, 0x2a, 0xe9, 0xa4, 0xa3, 0x4c, 0x32, 0xea, 0x28, 0xb5,
    0x96, 0x52, 0x4b, 0x31, 0xc5, 0x14, 0x5b, 0x6e, 0x31, 0xd6, 0x5a, 0x6b, 0xcd, 0x39, 0xf7, 0x1a,
    0x94, 0x32, 0xc6, 0x18, 0x63, 0x8c, 0x31, 0xc6, 0x18, 0x63, 0x8c, 0x31, 0xc6, 0x18, 0x63, 0x8c,
    0x31, 0x82, 0xd0, 0x90, 0x55, 0x00, 0x00, 0x08, 0x00, 0x00, 0x61, 0x90, 0x41, 0x06, 0x19, 0x84,
    0x10, 0x42, 0x48, 0x21, 0x85, 0x94, 0x62, 0x8a, 0x29, 0xc7, 0x1c, 0x73, 0xcc, 0x31, 0x20, 0x34,
    0x64, 0x15, 0x00, 0x00, 0x08, 0x00, 0x20, 0x00, 0x00, 0x00, 0xc0, 0x51, 0x24, 0x45, 0x72, 0x24,
    0x47, 0x72, 0x24, 0x49, 0x92, 0x2c, 0xc9, 0x92, 0x34, 0xc9, 0xb3, 0x3c, 0xcb, 0xb3, 0x3c, 0xcb,
    0xd3, 0x44, 0x4d, 0xd4, 0x54, 0x51, 0x55, 0x5d, 0xd5, 0x76, 0x6d, 0xdf, 0xf6, 0x65, 0xdf, 0xf6,
    0x5d, 0x5d, 0xf6, 0x6d, 0x5f, 0xb6, 0x5d, 0x5d, 0xd6, 0x65, 0x59, 0xd6, 0x5d, 0xdb, 0xd6, 0x65,
    0xdd, 0xd5, 0x75, 0x5d, 0xd7, 0x75, 0x5d, 0xd7, 0x75, 0x5d, 0xd7, 0x75, 0x5d, 0xd7, 0x75, 0x5d,
    0xd7, 0x75, 0x1d, 0x08, 0x0d, 0x59, 0x05, 0x00, 0x48, 0x00, 0x00, 0xe8, 0x48, 0x8e, 0xe3, 0x48,
    0x8e, 0xe3, 0x48, 0x8e, 0xe4, 0x48, 0x8a, 0xa4, 0x00, 0xa1, 0x21, 0xab, 0x00, 0x00, 0x19, 0x00,
    0x00, 0x01, 0x00, 0x38, 0x8a, 0xa3, 0x38, 0x8e, 0xe4, 0x48, 0x8e, 0xe5, 0x58, 0x92, 0x25, 0x69,
    0x92, 0x66, 0x79, 0x96, 0x67, 0x79, 0x9a, 0xa7, 0x89, 0x9a, 0xe8, 0x01, 0xa1, 0x21, 0xab, 0x00,
    0x00, 0x40, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x28, 0x8a, 0xa2, 0x38, 0x8a, 0xe3,
    0x48, 0x92, 0x65, 0x69, 0x9a, 0xe6, 0x79, 0xaa, 0x27, 0x8a, 0xa2, 0xa9, 0xaa, 0xaa, 0x68, 0x9a,
    0xaa, 0xaa, 0xaa, 0xa6, 0x69, 0x9a, 0xa6, 0x69, 0x9a, 0xa6, 0x69, 0x9a, 0xa6, 0x69, 0x9a, 0xa6,
    0x69, 0x9a, 0xa6, 0x69, 0x9a, 0xa6, 0x69, 0x9a, 0xa6, 0x69, 0x9a, 0xa6, 0x69, 0x9a, 0xa6, 0x69,
    0x9a, 0xa6, 0x69, 0x9a, 0x26, 0x10, 0x1a, 0xb2, 0x0a, 0x00, 0x90, 0x00, 0x00, 0xd0, 0x71, 0x1c,
    0xc7, 0x71, 0x14, 0xc7, 0x71, 0x1c, 0x47, 0x72, 0x24, 0x49, 0x02, 0x42, 0x43, 0x56, 0x01, 0x00,
    0x32, 0x00, 0x00, 0x02, 0x00, 0x30, 0x14, 0xc5, 0x51, 0x24, 0xc7, 0x72, 0x2c, 0x49, 0xb3, 0x34,
    0xcb, 0xb3, 0x3c, 0x4d, 0xf4, 0x4c, 0xcf, 0x15, 0x65, 0x53, 0x37, 0x75, 0xd5, 0x06, 0x42, 0x43,
    0x56, 0x01, 0x00, 0x80, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x70, 0x3c, 0xc7, 0x73,
    0x3c, 0xc7, 0x93, 0x3c, 0xc9, 0xb3, 0x3c, 0xc7, 0x73, 0x3c, 0xc9, 0x93, 0x34, 0x4d, 0xd3, 0x34,
    0x4d, 0xd3, 0x34, 0x4d, 0xd3, 0x34, 0x4d, 0xd3, 0x34, 0x4d, 0xd3, 0x34, 0x4d, 0xd3, 0x34, 0x4d,
    0xd3, 0x34, 0x4d, 0xd3, 0x34, 0x4d, 0xd3, 0x34, 0x4d, 0xd3, 0x34, 0x4d, 0xd3, 0x34, 0x4d, 0xd3,
    0x34, 0x4d, 0xd3, 0x34, 0x4d, 0xd3, 0x34, 0x20, 0x34, 0x64, 0x25, 0x00, 0x40, 0x06, 0x00, 0x80,
    0x18, 0xd2, 0x20, 0x73, 0x14, 0x5a, 0x03, 0xc8, 0x62, 0xcc, 0x49, 0x8a, 0xc5, 0x18, 0x63, 0x8c,
    0x31, 0xc6, 0x78, 0x4a, 0x3c, 0x08, 0xa9, 0xd5, 0x22, 0x2a, 0x11, 0x99, 0x83, 0xd4, 0x8a, 0xa6,
    0xc4, 0x63, 0x8c, 0x41, 0x0a, 0x9e, 0x13, 0x91, 0x29, 0xe5, 0x28, 0x98, 0x52, 0x5c, 0xe8, 0x18,
    0xb4, 0x22, 0x73, 0xd1, 0x31, 0x95, 0x94, 0x8b, 0x2d, 0xc6, 0x18, 0xe3, 0x7b, 0x31, 0x82, 0xd0,
    0x90, 0x15, 0x02, 0x40, 0x68, 0x06, 0x80, 0xc1, 0x71, 0x00, 0x49, 0xd3, 0x00, 0x49, 0xd3, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x40, 0xf2, 0x3c, 0xc0, 0x13, 0x4d, 0x40, 0x13, 0x4d, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x90, 0x3c, 0x0f, 0xd0, 0x44, 0x11, 0xd0, 0x44, 0x11, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0xc9, 0xf3, 0x00, 0xcf, 0x34, 0x01, 0xcf, 0x34, 0x01, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x40, 0x33, 0x4d, 0x40, 0x14, 0x5d, 0xc0, 0x74, 0x55, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0xd0, 0x4c, 0x13, 0x10, 0x5d, 0x13, 0x30, 0x55, 0x17, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xc9,
    0xf3, 0x00, 0xcf, 0x34, 0x01, 0xcf, 0x34, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x40, 0x33,
    0x4d, 0xc0, 0x74, 0x55, 0x40, 0x34, 0x5d, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xd0, 0x4c,
    0x13, 0x30, 0x55, 0x17, 0x10, 0x5d, 0x11, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x40, 0x00, 0x00,
    0x40, 0x80, 0x03, 0x00, 0x40, 0x80, 0x85, 0x50, 0x68, 0xc8, 0x8a, 0x00, 0x20, 0x4e, 0x00, 0xc0,
    0xe0, 0x38, 0x96, 0x05, 0x00, 0x00, 0x8e, 0x65, 0x69, 0x16, 0x00, 0x00, 0x38, 0x96, 0x65, 0x59,
    0x00, 0x00, 0x60, 0x59, 0x96, 0x28, 0x02, 0x00, 0x80, 0x65, 0x59, 0xa2, 0x08, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0x00, 0x00,
    0x60, 0xc0, 0x01, 0x00, 0x20, 0xc0, 0x84, 0x32, 0x50, 0x68, 0xc8, 0x4a, 0x00, 0x20, 0x0a, 0x00,
    0xc0, 0xa0, 0x18, 0x9a, 0x07, 0xb0, 0x2c, 0x80, 0x65, 0x01, 0x34, 0x0d, 0xa0, 0x69, 0x00, 0xcf,
    0x03, 0x78, 0x1e, 0x40, 0x14, 0x01, 0x80, 0x00, 0x00, 0x80, 0x02, 0x07, 0x00, 0x80, 0x00, 0x1b,
    0x34, 0x25, 0x16, 0x07, 0x28, 0x34, 0x64, 0x25, 0x00, 0x10, 0x05, 0x00, 0x60, 0x50, 0x14, 0xcb,
    0xb2, 0x2c, 0xcf, 0x83, 0xa6, 0x69, 0x9a, 0xe7, 0x41, 0xd3, 0x34, 0xcd, 0xf3, 0xa0, 0x69, 0x9e,
    0x27, 0x8a, 0xd0, 0x34, 0xcf, 0x13, 0x45, 0x78, 0xa2, 0xe7, 0x99, 0x26, 0x3c, 0xcf, 0xf3, 0x4c,
    0x13, 0xa6, 0x29, 0x8a, 0xa6, 0x09, 0x44, 0xd1, 0x34, 0x05, 0x00, 0x00, 0x14, 0x38, 0x00, 0x00,
    0x04, 0xd8, 0xa0, 0x29, 0xb1, 0x38, 0x40, 0xa1, 0x21, 0x2b, 0x01, 0x80, 0x90, 0x00, 0x00, 0x83,
    0xe2, 0x58, 0x96, 0xa6, 0x79, 0x9e, 0xe7, 0x89, 0xa2, 0x69, 0xaa, 0x2a, 0x34, 0xcd, 0xf3, 0x44,
    0x51, 0x14, 0x4d, 0xd3, 0x54, 0x55, 0x15, 0x96, 0xe5, 0x79, 0xa2, 0x28, 0x8a, 0xa6, 0xa9, 0xaa,
    0xaa, 0x0a, 0x4d, 0xf3, 0x3c, 0x51, 0x14, 0x45, 0xd3, 0x54, 0x55, 0xd7, 0x85, 0xa6, 0x79, 0x9e,
    0x28, 0x8a, 0xa2, 0x69, 0xaa, 0xaa, 0xeb, 0xc2, 0xf3, 0x44, 0xd1, 0x34, 0x4d, 0x53, 0x55, 0x5d,
    0xd7, 0x75, 0xe1, 0x79, 0xa2, 0x68, 0x9a, 0xa6, 0xa9, 0xaa, 0xae, 0xeb, 0xca, 0x10, 0x45, 0x51,
    0x34, 0x4d, 0xd3, 0x54, 0x55, 0xd7, 0x95, 0x65, 0x60, 0x9a, 0xa6, 0x69, 0x9a, 0xaa, 0xea, 0xba,
    0xb2, 0x0c, 0x44, 0xd1, 0x34, 0x55, 0xd5, 0x75, 0x65, 0x59, 0x96, 0x81, 0x28, 0x9a, 0xa6, 0xaa,
    0xba, 0xae, 0x2c, 0xcb, 0x36, 0x30, 0x4d, 0x53, 0x55, 0x55, 0xd7, 0x95, 0x65, 0xd9, 0x06, 0x98,
    0xa6, 0xaa, 0xba, 0xae, 0x2c, 0xdb, 0x36, 0x40, 0x55, 0x5d, 0x57, 0x96, 0x65, 0xd9, 0xb6, 0x01,
    0xaa, 0xea, 0xba, 0xae, 0x2c, 0xdb, 0xba, 0x0d, 0x70, 0x5d, 0xd7, 0x95, 0x65, 0xd9, 0xb6, 0x75,
    0x00, 0xae, 0x2b, 0xcb, 0xb6, 0x6c, 0xdb, 0x02, 0x00, 0x00, 0x0e, 0x1c, 0x00, 0x00, 0x02, 0x8c,
    0xa0, 0x93, 0x8c, 0x2a, 0x8b, 0xb0, 0xd1, 0x84, 0x0b, 0x0f, 0x40, 0xa1, 0x21, 0x2b, 0x02, 0x80,
    0x28, 0x00, 0x00, 0xc0, 0x18, 0xa5, 0x14, 0x53, 0xca, 0x30, 0x46, 0xa5, 0xa4, 0x54, 0x1a, 0xc6,
    0xa4, 0x94, 0x54, 0x4a, 0x25, 0x25, 0xa5, 0x94, 0x52, 0xa9, 0x20, 0xa4, 0xd6, 0x52, 0x08, 0x15,
    0x94, 0xd4, 0x5a, 0x0a, 0x25, 0xa3, 0x94, 0x52, 0x6a, 0xb1, 0x55, 0x50, 0x52, 0x29, 0x2d, 0xc6,
    0x4a, 0x42, 0x2a, 0x25, 0xb5, 0x58, 0x00, 0x00, 0xd8, 0x81, 0x03, 0x00, 0xd8, 0x81, 0x85, 0x50,
    0x68, 0xc8, 0x4a, 0x00, 0x20, 0x0f, 0x00, 0x00, 0x20, 0x46, 0x29, 0xc6, 0x9c, 0x73, 0x4e, 0x4a,
    0xc9, 0x98, 0x73, 0x0e, 0x42, 0x28, 0xa5, 0x54, 0xcc, 0x39, 0xe7, 0xa0, 0x93, 0x52, 0x32, 0xe6,
    0x1c, 0x84, 0x10, 0x4a, 0x29, 0x19, 0x73, 0x0e, 0x42, 0x07, 0xa5, 0x94, 0xce, 0x41, 0x08, 0x21,
    0x84, 0x94, 0x52, 0xe7, 0x20, 0x84, 0x10, 0x4a, 0x49, 0x29, 0x84, 0x10, 0x42, 0x08, 0x25, 0xa5,
    0x54, 0x52, 0x08, 0x21, 0x94, 0x90, 0x52, 0x2a, 0xa9, 0x94, 0x10, 0x4a, 0x49, 0x29, 0xa5, 0x14,
    0x42, 0x08, 0xa5, 0x14, 0x00, 0x00, 0x54, 0xe0, 0x00, 0x00, 0x10, 0x60, 0xa3, 0xc8, 0xe6, 0x04,
    0x23, 0x41, 0x85, 0x86, 0xac, 0x04, 0x00, 0x52, 0x01, 0x00, 0x0c, 0x8e, 0xa3, 0x69, 0x9a, 0xa6,
    0x59, 0x9e, 0x67, 0x9a, 0x96, 0x64, 0x79, 0x9e, 0xe7, 0x79, 0x9e, 0x27, 0x9a, 0xa6, 0x66, 0x59,
    0x9e, 0xe7, 0x79, 0x9e, 0xe7, 0x79, 0xa6, 0xc9, 0xf3, 0x3c, 0x4f, 0xf4, 0x44, 0x51, 0x34, 0x4d,
    0x93, 0xe8, 0x79, 0x9e, 0x28, 0x7a, 0x9e, 0x28, 0x9a, 0x26, 0x57, 0xf5, 0x3c, 0x51, 0x14, 0x45,
    0xd3, 0x54, 0x4d, 0xae, 0xec, 0x79, 0xa2, 0x29, 0x8a, 0xaa, 0xaa, 0xba, 0xf0, 0x3c, 0xcf, 0x33,
    0x45, 0x57, 0x76, 0x6d, 0x78, 0x9e, 0x27, 0x9a, 0xa6, 0xeb, 0xca, 0x36, 0x64, 0x59, 0x14, 0x55,
    0x15, 0x1b, 0x6c, 0xdb, 0x34, 0x5d, 0xd5, 0xb5, 0x6d, 0x1b, 0xa8, 0xaa, 0x2c, 0xdb, 0xb2, 0x6d,
    0x03, 0x57, 0x96, 0x5d, 0xd9, 0xb6, 0x6d, 0x01, 0x00, 0xe0, 0x09, 0x0e, 0x00, 0x40, 0x05, 0x36,
    0xac, 0x8e, 0x70, 0x52, 0x34, 0x16, 0x58, 0x68, 0xc8, 0x4a, 0x00, 0x20, 0x03, 0x00, 0x00, 0x30,
    0x04, 0x21, 0xc6, 0x98, 0x52, 0x8c, 0x31, 0x84, 0x18, 0x63, 0x4a, 0x31, 0xc6, 0x94, 0x12, 0x00,
    0x00, 0x30, 0xe0, 0x00, 0x00, 0x10, 0x60, 0x42, 0x19, 0x28, 0x34, 0x64, 0x45, 0x00, 0x10, 0x05,
    0x00, 0x00, 0x38, 0xe7, 0x9c, 0x73, 0xce, 0x39, 0xe7, 0x9c, 0x73, 0xce, 0x39, 0xe7, 0x9c, 0x73,
    0xce, 0x39, 0xe7, 0x9c, 0x73, 0xce, 0x31, 0xc6, 0x18, 0x63, 0x8c, 0x31, 0xc6, 0x18, 0x63, 0x8c,
    0x31, 0xc6, 0x18, 0x63, 0x8c, 0x31, 0xc6, 0x18, 0x63, 0x8c, 0x31, 0xc6, 0x18, 0x63, 0x8c, 0x31,
    0xc6, 0x18, 0x63, 0x8c, 0x09, 0x00, 0xd8, 0x89, 0x70, 0x00, 0xd8, 0x89, 0xb0, 0x10, 0x0a, 0x0d,
    0x59, 0x09, 0x00, 0x84, 0x03, 0x00, 0x00, 0x08, 0x21, 0x04, 0x29, 0x95, 0x52, 0x4a, 0x29, 0x25,
    0x53, 0x4a, 0x29, 0x29, 0xa5, 0x94, 0x52, 0x4a, 0x29, 0x99, 0x52, 0x4a, 0x49, 0x28, 0xa5, 0x94,
    0x52, 0x4a, 0x29, 0x19, 0x73, 0x50, 0x4a, 0x29, 0xa5, 0x94, 0x52, 0x4a, 0xe9, 0x98, 0x94, 0x12,
    0x4a, 0x29, 0xa5, 0x94, 0x52, 0x4a, 0x29, 0xa5, 0x94, 0x52, 0x4a, 0x29, 0xa5, 0x94, 0x52, 0x4a,
    0x29, 0xa5, 0x94, 0x52, 0x4a, 0x29, 0xa5, 0x94, 0x52, 0x4a, 0x29, 0xa5, 0x94, 0x52, 0x4a, 0x29,
    0xa5, 0x94, 0x52, 0x4a, 0x29, 0xa5, 0x94, 0x52, 0x4a, 0x29, 0xa5, 0x94, 0x52, 0x4a, 0x29, 0xa5,
    0x94, 0x52, 0x4a, 0x29, 0xa5, 0x94, 0x52, 0x4a, 0x29, 0xa5, 0x94, 0x52, 0x4a, 0x29, 0xa5, 0x94,
    0x52, 0x4a, 0x29, 0xa5, 0x94, 0x52, 0x4a, 0x29, 0xa5, 0x94, 0x52, 0x4a, 0x29, 0xa5, 0x94, 0x52,
    0x4a, 0x29, 0xa5, 0x94, 0x52, 0x4a, 0x29, 0xa5, 0x94, 0x52, 0x4a, 0x29, 0xa5, 0x94, 0x52, 0x4a,
    0x29, 0xa5, 0x94, 0x02, 0x00, 0x4c, 0x1e, 0x1c, 0x00, 0xa0, 0x12, 0x6c, 0x9c, 0x61, 0x25, 0xe9,
    0xac, 0x70, 0x34, 0xb8, 0xd0, 0x90, 0x95, 0x00, 0x40, 0x6e, 0x00, 0x00, 0x80, 0x10, 0x73, 0x8e,
    0x41, 0x08, 0xad, 0xa5, 0xd6, 0x4a, 0x49, 0xad, 0xb5, 0xd4, 0x5a, 0x07, 0x1d, 0x83, 0x52, 0x52,
    0x2a, 0xa9, 0x95, 0x56, 0x5a, 0x6b, 0xa9, 0xa5, 0xd0, 0x39, 0x28, 0xa1, 0x83, 0xd2, 0x5a, 0x4a,
    0x2d, 0x95, 0xd4, 0x52, 0x6b, 0x1d, 0x84, 0x50, 0x52, 0x4b, 0x2d, 0xa5, 0x94, 0x5a, 0x4b, 0xa9,
    0xb5, 0x94, 0x42, 0xe8, 0x20, 0xa4, 0x10, 0x4a, 0x48, 0x29, 0xa5, 0x96, 0x52, 0x69, 0xad, 0x85,
    0x96, 0x4a, 0x4a, 0x29, 0xb5, 0xd6, 0x52, 0x4a, 0xad, 0xb4, 0xd6, 0x4a, 0x09, 0x25, 0x94, 0x12,
    0x42, 0x28, 0xa5, 0x95, 0x94, 0x42, 0x4a, 0x25, 0xa5, 0x54, 0x4a, 0x09, 0xa1, 0x94, 0x10, 0x4a,
    0x4a, 0x25, 0x95, 0x54, 0x52, 0x2a, 0x29, 0xa5, 0x12, 0x4a, 0x09, 0x25, 0x84, 0x14, 0x42, 0x2a,
    0x25, 0xa5, 0x52, 0x52, 0x49, 0x1d, 0xa4, 0x54, 0x42, 0x49, 0xa9, 0xa4, 0x54, 0x4a, 0x49, 0x25,
    0x94, 0x92, 0x42, 0x29, 0x21, 0x95, 0x52, 0x4a, 0x2a, 0x29, 0x85, 0x54, 0x52, 0x29, 0x29, 0x95,
    0x52, 0x42, 0x29, 0x29, 0xa5, 0x50, 0x4a, 0x29, 0x25, 0x95, 0x52, 0x42, 0x29, 0xa9, 0x94, 0x52,
    0x4a, 0x28, 0xa9, 0x94, 0x52, 0x52, 0x4a, 0xa5, 0x94, 0x52, 0x52, 0x49, 0x25, 0x95, 0x52, 0x42,
    0x4a, 0xa5, 0x94, 0x94, 0x4a, 0x29, 0xa5, 0x94, 0x52, 0x52, 0x0a, 0xa5, 0x94, 0x54, 0x52, 0x29,
    0x25, 0x85, 0x92, 0x4a, 0x2a, 0x25, 0x94, 0x52, 0x52, 0x49, 0xa5, 0x94, 0x52, 0x52, 0x2a, 0x29,
    0x95, 0x92, 0x52, 0x09, 0xa1, 0x94, 0x52, 0x4a, 0x48, 0xa1, 0x94, 0x92, 0x52, 0x29, 0xa5, 0xa4,
    0x94, 0x4a, 0x08, 0xa5, 0xa4, 0x52, 0x4a, 0x29, 0x29, 0xa5, 0x52, 0x4a, 0x4a, 0x29, 0x94, 0x52,
    0x4a, 0x28, 0xa1, 0xa4, 0x92, 0x4a, 0x49, 0xa9, 0xa4, 0x94, 0x52, 0x2a, 0xa9, 0x94, 0x12, 0x52,
    0x2a, 0x29, 0xa5, 0x94, 0x52, 0x4a, 0xa9, 0xa4, 0x52, 0x4a, 0x49, 0xa5, 0xa4, 0x50, 0x4a, 0x29,
    0x00, 0x00, 0xe8, 0xc0, 0x01, 0x00, 0x20, 0xc0, 0x88, 0x4a, 0x0b, 0xb1, 0xd3, 0x8c, 0x2b, 0x8f,
    0xc0, 0x11, 0x85, 0x0c, 0x13, 0x50, 0x00, 0x00, 0x20, 0x08, 0x00, 0x30, 0x10, 0x21, 0x33, 0x81,
    0x40, 0x01, 0x14, 0x18, 0xc8, 0x00, 0x80, 0x03, 0x84, 0x04, 0x29, 0x00, 0xa0, 0xb0, 0xc0, 0x50,
    0xba, 0xd0, 0x05, 0x21, 0x44, 0x90, 0x2e, 0x82, 0x2c, 0x1e, 0xb8, 0x70, 0xe2, 0xc6, 0x13, 0x37,
    0x9c, 0xd0, 0xa1, 0x0d, 0x00, 0x30, 0x10, 0x21, 0x33, 0x01, 0x42, 0x31, 0x44, 0x48, 0xc8, 0x06,
    0x80, 0x09, 0x8a, 0x0a, 0xe9, 0x00, 0x60, 0x71, 0x81, 0x51, 0xba, 0xd0, 0x05, 0x21, 0x44, 0x90,
    0x2e, 0x82, 0x2c, 0x1e, 0xb8, 0x70, 0xe2, 0xc6, 0x13, 0x37, 0x9c, 0xd0, 0xa1, 0x05, 0x04, 0x00,
    0x00, 0x00, 0x00, 0xc0, 0x07, 0x00, 0x3e, 0x00, 0x00, 0x12, 0x0c, 0x20, 0x20, 0x22, 0x9a, 0xb9,
    0x0c, 0x8d, 0x0d, 0x8e, 0x0e, 0x8f, 0x0f, 0x90, 0x10, 0x91, 0x11, 0x12, 0x00, 0x00, 0x40, 0x00,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0x4f, 0x67, 0x67, 0x53, 0x00, 0x04,
    0x89, 0x15, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xe8, 0xba, 0xf3, 0x2e, 0x02, 0x00, 0x00, 0x00,
    0xe0, 0x60, 0x63, 0x28, 0x0c, 0x27, 0x25, 0x24, 0x24, 0x23, 0x25, 0x22, 0x24, 0x24, 0x25, 0x24,
    0x2d, 0x2e, 0x51, 0x6e, 0x6f, 0x52, 0x00, 0xca, 0xa3, 0x70, 0x89, 0x72, 0x7b, 0x93, 0x02, 0x50,
    0x1e, 0x05, 0x63, 0x90, 0x59, 0xa9, 0x0a, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0x34, 0x22,
    0x37, 0x0b, 0x05, 0x88, 0xd1, 0x64, 0x34, 0x28, 0x3e, 0x57, 0xc9, 0x4e, 0x56, 0x00, 0xc9, 0xd7,
    0xe0, 0x73, 0x95, 0xec, 0x64, 0x05, 0x90, 0x7c, 0x0d, 0x18, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x20, 0x24, 0x00, 0x08, 0xe9, 0x99, 0x36, 0x83, 0x0c, 0x93, 0x01, 0x00, 0x3e, 0x57, 0xc9,
    0x4e, 0xe9, 0x00, 0x92, 0x0f, 0xc2, 0xe7, 0x2a, 0xd9, 0x29, 0x1d, 0x40, 0xf2, 0x41, 0x60, 0x40,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80, 0x14, 0x23, 0x00, 0x12, 0x49, 0xe9, 0x0d, 0xc9, 0x11,
    0x00, 0x3e, 0x57, 0xc9, 0x4e, 0xa9, 0x00, 0x92, 0x4f, 0x80, 0xcf, 0x55, 0xb2, 0x53, 0x2a, 0x80,
    0xe4, 0x13, 0x80, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x14, 0x04, 0x00, 0xa4, 0x6f,
    0x2a, 0x91, 0x48, 0x01, 0x00, 0x3e, 0x57, 0xc9, 0x4e, 0x9b, 0x00, 0x24, 0xaf, 0xc1, 0xe7, 0x2a,
    0xd9, 0x69, 0x13, 0x80, 0xe4, 0x35, 0x60, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80, 0x2c,
    0x00, 0x20, 0x29, 0x26, 0x32, 0x8c, 0x00, 0x00, 0x3e, 0x57, 0xc9, 0x4e, 0x56, 0x00, 0xc9, 0xc7,
    0xe0, 0x73, 0x95, 0xec, 0x64, 0x05, 0x90, 0x7c, 0x0c, 0x18, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x20, 0x16, 0x00, 0x80, 0x98, 0x3e, 0x19, 0x99, 0x61, 0xba, 0x64, 0x00, 0x3e, 0x57, 0xc9,
    0x8e, 0x57, 0x00, 0xc9, 0x17, 0xe0, 0x73, 0x95, 0xec, 0x78, 0x05, 0x90, 0x7c, 0x01, 0xd8, 0x10,
    0x0d, 0x34, 0x50, 0x06, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x48, 0xb9, 0x95, 0x00, 0x00, 0x3e,
    0x57, 0xc9, 0x8e, 0x57, 0x00, 0xc9, 0x17, 0xe0, 0x73, 0x95, 0xec, 0x78, 0x05, 0x90, 0x7c, 0x01,
    0x18, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0xe4, 0x08, 0x80, 0x90, 0x1e, 0x89, 0x98,
    0xfe, 0x14, 0x00, 0x3e, 0x57, 0xc9, 0x4e, 0x76, 0x00, 0xc9, 0x17, 0xe1, 0x73, 0x95, 0xec, 0x64,
    0x07, 0x90, 0x7c, 0x11, 0x18, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0xe6, 0x00, 0x80,
    0x98, 0x5e, 0x19, 0x66, 0x54, 0x0a, 0x00, 0x3e, 0x57, 0xc9, 0x4e, 0xe9, 0x00, 0x92, 0x17, 0xe1,
    0x73, 0x95, 0xec, 0x94, 0x0e, 0x20, 0x79, 0x11, 0x18, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x20, 0x87, 0x00, 0x80, 0xa4, 0xe4, 0xf4, 0x49, 0x97, 0x36, 0x01, 0x00, 0x3a, 0x57, 0x61, 0x47,
    0x05, 0x00, 0xf1, 0x8d, 0xd0, 0xb9, 0x0a, 0x3b, 0x2a, 0x00, 0x88, 0x6f, 0x04, 0x06, 0x08, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0x01, 0xc0, 0x4b, 0xa4, 0x4b, 0x97, 0x26, 0x95, 0x0c, 0x00,
    0x26, 0x4f, 0xe6, 0x69, 0x16, 0xa1, 0x9d, 0xf2, 0x3a, 0x02, 0x93, 0x27, 0xf3, 0x34, 0x8b, 0xd0,
    0x4e, 0x79, 0x1d, 0x01, 0xb6, 0xd1, 0xd9, 0x00, 0x00, 0x20, 0x02, 0x00, 0x00, 0x80, 0x4e, 0x47,
    0xdb, 0x74, 0x7b, 0x93, 0x0a, 0xc1, 0x0e, 0xbb, 0xc6, 0x9d, 0x34, 0x1e, 0x00,
};

// Builds a legal MPEG-1 Layer III frame stream (44.1 kHz, 128 kbps, mono). MP3 is intentionally
// unsupported in this product (libmpg123 banned), so the decoder must reject it cleanly.
std::vector<std::uint8_t> make_silent_mp3_frames(std::size_t frame_count) {
    constexpr std::size_t kFrameBytes = 417u; // 144 * 128000 / 44100
    std::vector<std::uint8_t> out(frame_count * kFrameBytes, 0u);
    for (std::size_t i = 0u; i < frame_count; ++i) {
        std::uint8_t* f = out.data() + i * kFrameBytes;
        f[0] = 0xFFu; // sync
        f[1] = 0xFBu; // sync | MPEG-1 | Layer III | no CRC
        f[2] = 0x90u; // 128 kbps | 44100 Hz | no padding
        f[3] = 0xC0u; // mono
    }
    return out;
}

template <std::size_t N>
std::vector<std::uint8_t> fixture_bytes(const std::uint8_t (&arr)[N]) {
    return std::vector<std::uint8_t>(arr, arr + N);
}

void test_font_atlas_and_shared_fonts() {
    using namespace winter::rhi;
    using namespace winter::platform;

    // 1. Synthetic 1-bit MSB-first FT_PIXEL_MODE_MONO unpacking (positive pitch)
    // Width = 13 pixels, Rows = 2, Pitch = 2 bytes (tight allocation: only 4 bytes total!).
    // Old buggy memcpy(tight, srow, bw=13) would crash immediately under ASan here!
    {
        std::vector<std::uint8_t> mono_buf = {
            0xA5u, 0xC0u, // Row 0 bits: 10100101 11000... (13 pixels)
            0x5Au, 0x18u, // Row 1 bits: 01011010 00011... (13 pixels)
        };
        std::vector<std::uint8_t> r8;
        TEST_CHECK(FontAtlas::unpack_bitmap_to_r8(13u, 2u, 2, FT_PIXEL_MODE_MONO, 2u,
                                              mono_buf.data(), r8));
        TEST_CHECK(r8.size() == 26u);
        const std::uint8_t expected_row0[13] = {
            255, 0, 255, 0, 0, 255, 0, 255, 255, 255, 0, 0, 0
        };
        const std::uint8_t expected_row1[13] = {
            0, 255, 0, 255, 255, 0, 255, 0, 0, 0, 0, 255, 255
        };
        for (std::size_t x = 0u; x < 13u; ++x) {
            TEST_CHECK(r8[x] == expected_row0[x]);
            TEST_CHECK(r8[13u + x] == expected_row1[x]);
        }

        // Negative pitch (-2): buffer[0..1] is bottom row (row 1), buffer[2..3] is top row (row 0).
        std::vector<std::uint8_t> r8_neg;
        TEST_CHECK(FontAtlas::unpack_bitmap_to_r8(13u, 2u, -2, FT_PIXEL_MODE_MONO, 2u,
                                              mono_buf.data(), r8_neg));
        TEST_CHECK(r8_neg.size() == 26u);
        for (std::size_t x = 0u; x < 13u; ++x) {
            TEST_CHECK(r8_neg[x] == expected_row1[x]);
            TEST_CHECK(r8_neg[13u + x] == expected_row0[x]);
        }

        // Reject under-sized pitch safely without reading OOB
        std::vector<std::uint8_t> bad;
        TEST_CHECK(!FontAtlas::unpack_bitmap_to_r8(13u, 2u, 1, FT_PIXEL_MODE_MONO, 2u,
                                               mono_buf.data(), bad));
    }

    // 2. Synthetic GRAY negative pitch test
    {
        std::vector<std::uint8_t> gray_buf = {
            10u, 20u, 30u, 0u, // bottom row (padded pitch=4)
            40u, 50u, 60u, 0u, // top row
        };
        std::vector<std::uint8_t> r8;
        TEST_CHECK(FontAtlas::unpack_bitmap_to_r8(3u, 2u, -4, FT_PIXEL_MODE_GRAY, 256u,
                                              gray_buf.data(), r8));
        TEST_CHECK(r8.size() == 6u);
        TEST_CHECK(r8[0] == 40u && r8[1] == 50u && r8[2] == 60u);
        TEST_CHECK(r8[3] == 10u && r8[4] == 20u && r8[5] == 30u);
    }

    // 3. SharedFontService chain ordering verification (UI chain & CJK game fallback chain)
    {
        const std::uint8_t dummy_std[4] = {1, 2, 3, 4};
        const std::uint8_t dummy_sc[4] = {5, 6, 7, 8};
        const std::uint8_t dummy_ext_sc[4] = {9, 10, 11, 12};
        const std::uint8_t dummy_game[4] = {13, 14, 15, 16};

        SharedFontService sfs;
        sfs.set_host_fonts_for_test({dummy_std, 4u}, {dummy_sc, 4u}, {dummy_ext_sc, 4u});
        const auto ui_chain = sfs.ui_font_chain();
        TEST_CHECK(ui_chain.size() == 3u);
        // ChineseSimplified MUST precede Standard to prevent Japanese kanji variant mixing in Chinese UI.
        TEST_CHECK(ui_chain[0].data == dummy_sc);
        TEST_CHECK(ui_chain[1].data == dummy_ext_sc);
        TEST_CHECK(ui_chain[2].data == dummy_std);

        const auto game_chain = sfs.build_game_font_chain({dummy_game, 4u});
        TEST_CHECK(game_chain.size() == 4u);
        TEST_CHECK(game_chain[0].data == dummy_game);
        TEST_CHECK(game_chain[1].data == dummy_sc);
        TEST_CHECK(game_chain[2].data == dummy_ext_sc);
        TEST_CHECK(game_chain[3].data == dummy_std);
        sfs.shutdown();
    }

    // 4. Optional real-asset glyph test with the original `LOLITA.ttf` (read-only sample
    //    `样本/clean_v104/fonts/`, never committed): outline rasterization at 16/18/20/32px under
    //    ASan, zero leaks.
    std::vector<std::uint8_t> font_bytes;
    const bool have_font =
        read_whole_file(std::string(WINTER_SOURCE_DIR) + "/样本/clean_v104/fonts/LOLITA.ttf", font_bytes);
    if (have_font) {
        Deko3dBackend gpu;
        std::string err;
        TEST_CHECK(gpu.init("", 1280, 720, true, err));

        FontAtlas atlas;
        const FontFaceSpan spans[1] = {{font_bytes.data(), font_bytes.size()}};
        TEST_CHECK(atlas.init(gpu, spans));
        TEST_CHECK(gpu.live_textures() == 1u);

        const std::uint32_t sample_cps[] = {
            0x0041u, // 'A'
            0x51ACu, // 冬
            0x65E5u, // 日
            0x5F1Fu, // 弟
            0x96EAu, // 雪
        };
        const int test_sizes[] = {16, 18, 20, 32};
        bool saw_gray_outline = false;

        TEST_CHECK(gpu.begin_frame(Color4::rgba(0, 0, 0, 255)));
        for (int px : test_sizes) {
            for (std::uint32_t cp : sample_cps) {
                FontAtlas::GlyphMetrics m{};
                TEST_CHECK(atlas.probe_glyph(gpu, cp, px, m));
                TEST_CHECK(m.ascender > 0.0f);
                TEST_CHECK(m.advance > 0.0f);
                if (m.pixel_mode == FT_PIXEL_MODE_GRAY) saw_gray_outline = true;
            }
            const float w = atlas.draw_text(gpu, "冬日狂想曲 A123", 40.0f, 40.0f, px,
                                            Color4::rgba(255, 255, 255, 255), 0.0f, true, false);
            TEST_CHECK(w > 0.0f);
        }
        gpu.end_frame();
        TEST_CHECK(gpu.missing_texture_draw_count() == 0u);
        TEST_CHECK(gpu.mid_frame_flushed_uploads() > 0u);
        TEST_CHECK(saw_gray_outline);

        atlas.shutdown(&gpu);
        gpu.wait_idle();
        TEST_CHECK(gpu.live_textures() == 0u);
        TEST_CHECK(gpu.retired_textures() == 0u);
        gpu.shutdown();
        TEST_CHECK(gpu.live_textures() == 0u);
        std::printf("[TEST] FontAtlas LOLITA.ttf 16/18/20/32px GRAY ASan PASS (live_textures=0)\n");
    } else {
        std::printf("[TEST] FontAtlas synthetic MONO/negative-pitch PASS (sample LOLITA.ttf absent)\n");
    }
}

void test_deko3d_backend_host_mock() {
    using namespace winter::rhi;

    // 1. Applet mode upload progress + > 14 MiB & 16384px tall row-chunked upload non-deadlock
    {
        Deko3dBackend gpu;
        std::string err;
        TEST_CHECK(gpu.init("", 1280, 720, /*full_ram_mode=*/false, err));
        TEST_CHECK(!gpu.is_full_ram_mode());
        TEST_CHECK(gpu.dyn_capacity_bytes() == 4u * 1024u * 1024u);
        TEST_CHECK(gpu.dynamic_vram_cap_bytes() == Deko3dBackend::kAppletDynamicVramCapBytes);
        TEST_CHECK(gpu.mesh_reserve_bytes() == 512u * 1024u);
        TEST_CHECK(gpu.mesh_reserve_bytes() < gpu.dyn_capacity_bytes());

        // Render targets are immediately gpu_ready upon creation.
        const TextureHandle rt_probe = gpu.create_render_target(64, 64, false);
        TEST_CHECK(rt_probe != 0u && gpu.is_texture_gpu_ready(rt_probe));
        gpu.destroy_texture(rt_probe);
        gpu.wait_idle();

        // 2048x2048 RGBA8 = 16 MiB (> 14 MiB) + tall 256x16384 RGBA8 = 16 MiB staff roll
        const TextureHandle huge_tex = gpu.create_texture(2048, 2048, TextureFormat::RGBA8, nullptr, true);
        const TextureHandle tall_tex = gpu.create_texture(256, 16384, TextureFormat::RGBA8, nullptr, true);
        TEST_CHECK(huge_tex != 0u && tall_tex != 0u);
        TEST_CHECK(!gpu.is_texture_gpu_ready(huge_tex));
        TEST_CHECK(!gpu.is_texture_gpu_ready(tall_tex));
        TEST_CHECK(gpu.pending_upload_count() == 2u);

        // Regression test (P1): In Frame 1 of Applet mode, while `huge_tex` (16 MiB) is STILL
        // mid-chunk at pending_uploads_[0], a newly queued mid-frame FontAtlas glyph on a DIFFERENT
        // TextureHandle MUST upload in Frame 1 (never starved behind `huge_tex`!), while a subrect
        // targeting the SAME `huge_tex` handle MUST strictly preserve FIFO order behind its initial upload!
        TEST_CHECK(gpu.begin_frame(Color4::rgba(16, 16, 20, 255)));
        TEST_CHECK(!gpu.host_is_texture_uploaded(huge_tex));
        TEST_CHECK(!gpu.is_texture_gpu_ready(huge_tex));
        TEST_CHECK(gpu.pending_upload_count() == 2u);

        const std::vector<std::uint8_t> frame1_glyph_px(32u * 32u, 255u);
        const TextureHandle frame1_glyph = gpu.create_texture(32, 32, TextureFormat::R8,
                                                              frame1_glyph_px.data(), /*dynamic_lru=*/false);
        TEST_CHECK(frame1_glyph != 0u);
        TEST_CHECK(!gpu.host_is_texture_uploaded(frame1_glyph));

        const std::vector<std::uint8_t> same_handle_patch(16u * 16u * 4u, 0xABu);
        gpu.update_texture_subrect(huge_tex, 0, 0, 16, 16, same_handle_patch.data());
        TEST_CHECK(gpu.pending_upload_count() == 4u);

        // Drawing unready `huge_tex` via both MeshBatch and MvQuad MUST be skipped cleanly (no flash!)
        // without incrementing missing_texture_draw_count().
        gpu.draw_quad(RectF{0, 0, 64, 64}, RectF{0, 0, 1, 1}, huge_tex,
                      Color4::rgba(255, 255, 255, 255), false);
        MvQuadParams unready_mq{};
        unready_mq.tex = huge_tex;
        unready_mq.pos_xy[2] = 64.0f; unready_mq.pos_xy[4] = 64.0f;
        unready_mq.pos_xy[5] = 64.0f; unready_mq.pos_xy[7] = 64.0f;
        unready_mq.uv_xy[2] = 1.0f; unready_mq.uv_xy[4] = 1.0f;
        unready_mq.uv_xy[5] = 1.0f; unready_mq.uv_xy[7] = 1.0f;
        gpu.draw_mv_quad(unready_mq);

        gpu.draw_quad(RectF{12, 12, 32, 32}, RectF{0, 0, 1, 1}, frame1_glyph,
                      Color4::rgba(255, 255, 255, 255), true);
        gpu.end_frame();

        // Mid-frame glyph uploaded in Frame 1 even while `huge_tex` is still chunking at [0]!
        TEST_CHECK(gpu.host_is_texture_uploaded(frame1_glyph));
        TEST_CHECK(gpu.is_texture_gpu_ready(frame1_glyph));
        TEST_CHECK(!gpu.host_is_texture_uploaded(huge_tex));
        TEST_CHECK(!gpu.is_texture_gpu_ready(huge_tex));
        TEST_CHECK(gpu.skipped_unready_texture_draws() == 2u);
        TEST_CHECK(gpu.pending_upload_count() == 3u); // huge_tex + tall_tex + same_handle_patch (FIFO preserved!)
        TEST_CHECK(gpu.missing_texture_draw_count() == 0u);

        int frames = 1;
        while (gpu.pending_upload_count() > 0u && frames < 40) {
            TEST_CHECK(gpu.begin_frame(Color4::rgba(16, 16, 20, 255)));
            gpu.end_frame();
            ++frames;
        }
        TEST_CHECK(gpu.pending_upload_count() == 0u);
        TEST_CHECK(frames >= 4 && frames < 40);
        TEST_CHECK(gpu.host_is_texture_uploaded(huge_tex));
        TEST_CHECK(gpu.is_texture_gpu_ready(huge_tex));
        TEST_CHECK(gpu.host_is_texture_uploaded(tall_tex));
        TEST_CHECK(gpu.is_texture_gpu_ready(tall_tex));

        // Subsequent partial subrect update on an already gpu_ready texture MUST keep gpu_ready=true!
        gpu.update_texture_subrect(huge_tex, 0, 0, 16, 16, same_handle_patch.data());
        TEST_CHECK(gpu.is_texture_gpu_ready(huge_tex));
        TEST_CHECK(gpu.begin_frame(Color4::rgba(16, 16, 20, 255)));
        gpu.draw_quad(RectF{0, 0, 64, 64}, RectF{0, 0, 1, 1}, huge_tex,
                      Color4::rgba(255, 255, 255, 255), false);
        gpu.end_frame();
        TEST_CHECK(gpu.skipped_unready_texture_draws() == 2u); // No skip once ready!

        TEST_CHECK(gpu.total_uploaded_chunks() >= 8u);
        // 256x16384 staff-roll texture alone needs >= 16384 / 2048 = 8 bounded row chunks.
        TEST_CHECK(gpu.max_upload_chunk_rows() > 0u &&
                   gpu.max_upload_chunk_rows() <= Deko3dBackend::kMaxUploadChunkRows);
        TEST_CHECK(gpu.total_uploaded_chunks() >= 16384u / Deko3dBackend::kMaxUploadChunkRows);
        TEST_CHECK(gpu.total_uploaded_bytes() ==
                   32ULL * 1024ULL * 1024ULL + frame1_glyph_px.size() + 2u * same_handle_patch.size());
        gpu.destroy_texture(frame1_glyph);
        gpu.wait_idle();

        // 2. Mid-frame glyph upload flush & deferred mid-frame destroy (no white-block eviction!)
        TEST_CHECK(gpu.begin_frame(Color4::rgba(0, 0, 0, 255)));
        const std::vector<std::uint8_t> glyph_px(32u * 32u, 255u);
        const TextureHandle mid_glyph = gpu.create_texture(32, 32, TextureFormat::R8,
                                                           glyph_px.data(), /*dynamic_lru=*/false);
        TEST_CHECK(mid_glyph != 0u);
        TEST_CHECK(!gpu.host_is_texture_uploaded(mid_glyph));

        const std::uint64_t mid_before = gpu.mid_frame_flushed_uploads();
        gpu.draw_quad(RectF{10, 10, 32, 32}, RectF{0, 0, 1, 1}, mid_glyph,
                      Color4::rgba(255, 255, 255, 255), true);
        // Destroy mid-frame right after drawing: handle MUST survive execute_draw_list!
        gpu.destroy_texture(mid_glyph);
        TEST_CHECK(gpu.live_textures() == 3u); // Still alive in textures_ until end_frame!

        // Untextured quad (tex == 0u) binds white 1x1 texture without incrementing missing count
        gpu.draw_quad(RectF{0, 0, 100, 100}, RectF{0, 0, 1, 1}, 0u,
                      Color4::rgba(255, 255, 255, 255), false);

        gpu.end_frame();
        TEST_CHECK(gpu.mid_frame_flushed_uploads() > mid_before);
        TEST_CHECK(gpu.missing_texture_draw_count() == 0u);
        TEST_CHECK(gpu.live_textures() == 2u); // Erased cleanly right after execute_draw_list!
        TEST_CHECK(gpu.retired_textures() == 1u); // GPU resources retired to fence slot!

        gpu.shutdown();
        TEST_CHECK(gpu.live_textures() == 0u);
        TEST_CHECK(gpu.retired_textures() == 0u);
        TEST_CHECK(gpu.dynamic_vram_bytes() == 0u);
    }

    // 3. Descriptor-pressure LRU eviction (triggers when free_descs_.size() <= 16)
    {
        Deko3dBackend gpu;
        std::string err;
        TEST_CHECK(gpu.init("", 1920, 1080, /*full_ram_mode=*/true, err));
        gpu.set_host_descriptor_limit_for_test(24u); // Tight pool: threshold = 16

        std::vector<TextureHandle> created;
        for (int i = 0; i < 20; ++i) {
            TEST_CHECK(gpu.begin_frame(Color4::rgba(0, 0, 0, 255)));
            const TextureHandle h = gpu.create_texture(64, 64, TextureFormat::RGBA8, nullptr, true);
            TEST_CHECK(h != 0u);
            created.push_back(h);
            gpu.end_frame();
        }
        TEST_CHECK(gpu.total_lru_evictions() > 0u);
        TEST_CHECK(gpu.free_descriptor_count() > 0u);

        gpu.shutdown();
        TEST_CHECK(gpu.live_textures() == 0u);
        TEST_CHECK(gpu.retired_textures() == 0u);
        TEST_CHECK(gpu.dynamic_vram_bytes() == 0u);
    }

    // 4. Deko3dBackend Wave 2: is_texture_alive, texture_storage_bytes, and pending_destroy_dynamic_vram_bytes_
    {
        Deko3dBackend gpu;
        std::string err;
        // Applet mode (64 MiB cap): 4 x 16 MiB fills the cap exactly so deferred destroy of t1
        // + immediate alloc of t5 exercises pending_destroy_dynamic_vram_bytes_ with 0 evictions.
        TEST_CHECK(gpu.init("", 1280, 720, /*full_ram_mode=*/false, err));
        TEST_CHECK(!gpu.is_texture_alive(0u));
        TEST_CHECK(gpu.texture_storage_bytes(0u) == 0u);

        constexpr std::size_t k16MiB = 16u * 1024u * 1024u;
        TEST_CHECK(gpu.begin_frame(Color4::rgba(0, 0, 0, 255)));
        const TextureHandle t1 = gpu.create_texture(2048, 2048, TextureFormat::RGBA8, nullptr, true);
        const TextureHandle t2 = gpu.create_texture(2048, 2048, TextureFormat::RGBA8, nullptr, true);
        const TextureHandle t3 = gpu.create_texture(2048, 2048, TextureFormat::RGBA8, nullptr, true);
        const TextureHandle t4 = gpu.create_texture(2048, 2048, TextureFormat::RGBA8, nullptr, true);
        TEST_CHECK(t1 != 0u && t2 != 0u && t3 != 0u && t4 != 0u);
        TEST_CHECK(gpu.is_texture_alive(t1) && gpu.is_texture_alive(t2) &&
                   gpu.is_texture_alive(t3) && gpu.is_texture_alive(t4));
        TEST_CHECK(gpu.texture_storage_bytes(t1) >= k16MiB);
        gpu.end_frame();
        TEST_CHECK(gpu.total_lru_evictions() == 0u);

        // Mid-frame churn: destroy t1 (deferred) then allocate t5 (16 MiB).
        // pending_destroy_dynamic_vram_bytes_ keeps live VRAM at 48 + 16 = 64 MiB -> ZERO evictions!
        TEST_CHECK(gpu.begin_frame(Color4::rgba(0, 0, 0, 255)));
        gpu.destroy_texture(t1);
        TEST_CHECK(!gpu.is_texture_alive(t1)); // Immediately reports not alive once deferred
        const TextureHandle t5 = gpu.create_texture(2048, 2048, TextureFormat::RGBA8, nullptr, true);
        TEST_CHECK(t5 != 0u);
        TEST_CHECK(gpu.is_texture_alive(t2) && gpu.is_texture_alive(t3) &&
                   gpu.is_texture_alive(t4) && gpu.is_texture_alive(t5));
        TEST_CHECK(gpu.total_lru_evictions() == 0u);
        gpu.end_frame();
        TEST_CHECK(!gpu.is_texture_alive(t1));
        TEST_CHECK(gpu.texture_storage_bytes(t1) == 0u);
        TEST_CHECK(gpu.live_textures() == 4u);

        // Immediate destroy outside frame clears liveness & storage bytes immediately.
        gpu.destroy_texture(t2);
        TEST_CHECK(!gpu.is_texture_alive(t2));
        TEST_CHECK(gpu.texture_storage_bytes(t2) == 0u);
        TEST_CHECK(gpu.live_textures() == 3u);

        gpu.shutdown();
        TEST_CHECK(gpu.live_textures() == 0u);
        TEST_CHECK(gpu.dynamic_vram_bytes() == 0u);
    }

    std::printf("[TEST] Deko3dBackend host mock (Applet, 16MiB/16384px chunking, mid-frame flush, desc LRU, pending VRAM, 0 leaks) PASS\n");
}

void test_mv_canvas_viewport_and_dual_samplers() {
    using namespace winter::rhi;

    static_assert(sampler_slot(SamplerFilter::Linear) == 0u);
    static_assert(sampler_slot(SamplerFilter::Nearest) == 1u);
    static_assert(Deko3dBackend::sampler_descriptor_count() == 2u);
    static_assert(Deko3dBackend::kCanvasW == 745.0f && Deko3dBackend::kCanvasH == 400.0f);

    // 1. Deterministic 745x400 aspect-fit viewport with symmetric whole-pixel black bars.
    static_assert(compute_aspect_fit_viewport(1280, 720, 745.0f, 400.0f) == ViewportRect{0, 16, 1280, 688});
    static_assert(compute_aspect_fit_viewport(1920, 1080, 745.0f, 400.0f) == ViewportRect{0, 24, 1920, 1032});
    static_assert(compute_aspect_fit_viewport(1280, 720, 1280.0f, 720.0f) == ViewportRect{0, 0, 1280, 720});
    static_assert(compute_aspect_fit_viewport(1280, 720, 640.0f, 480.0f) == ViewportRect{160, 0, 960, 720});
    static_assert(compute_aspect_fit_viewport(0, 720, 745.0f, 400.0f).empty());
    static_assert(compute_aspect_fit_viewport(1280, 720, 0.0f, 400.0f).empty());
    {
        const ViewportRect hh = compute_aspect_fit_viewport(1280, 720, 745.0f, 400.0f);
        TEST_CHECK(hh.y * 2 + hh.h == 720 && hh.x == 0 && hh.w == 1280);
        // Touch inverse mapping: letterbox bars are ignored, corners map onto the canvas.
        float cx = -1.0f;
        float cy = -1.0f;
        TEST_CHECK(!map_screen_to_canvas(hh, 745.0f, 400.0f, 640.0f, 8.0f, cx, cy));
        TEST_CHECK(!map_screen_to_canvas(hh, 745.0f, 400.0f, 640.0f, 712.0f, cx, cy));
        TEST_CHECK(!map_screen_to_canvas(hh, 745.0f, 400.0f, 640.0f, 15.9f, cx, cy));
        TEST_CHECK(cx == -1.0f && cy == -1.0f); // untouched on rejection
        TEST_CHECK(map_screen_to_canvas(hh, 745.0f, 400.0f, 0.0f, 16.0f, cx, cy));
        TEST_CHECK(cx == 0.0f && cy == 0.0f);
        TEST_CHECK(map_screen_to_canvas(hh, 745.0f, 400.0f, 640.0f, 360.0f, cx, cy));
        TEST_CHECK(std::fabs(cx - 372.5f) < 0.01f && std::fabs(cy - 200.0f) < 0.01f);
        TEST_CHECK(map_screen_to_canvas(hh, 745.0f, 400.0f, 1279.9f, 703.9f, cx, cy));
        TEST_CHECK(cx <= 745.0f && cy <= 400.0f && cx > 744.0f && cy > 399.0f);
        float sx = 0.0f;
        float sy = 0.0f;
        map_canvas_to_screen(hh, 745.0f, 400.0f, 372.5f, 200.0f, sx, sy);
        TEST_CHECK(std::fabs(sx - 640.0f) < 0.01f && std::fabs(sy - 360.0f) < 0.01f);
        const ViewportRect dock = compute_aspect_fit_viewport(1920, 1080, 745.0f, 400.0f);
        TEST_CHECK(!map_screen_to_canvas(dock, 745.0f, 400.0f, 960.0f, 23.0f, cx, cy));
        TEST_CHECK(map_screen_to_canvas(dock, 745.0f, 400.0f, 960.0f, 540.0f, cx, cy));
        TEST_CHECK(std::fabs(cx - 372.5f) < 0.01f && std::fabs(cy - 200.0f) < 0.01f);
    }

    std::uint32_t w = 0u;
    std::uint32_t h = 0u;
    Deko3dBackend::compute_canvas_physical(745.0f, 400.0f, 1280u, 720u, w, h);
    TEST_CHECK(w == 1280u && h == 688u);
    Deko3dBackend::compute_canvas_physical(745.0f, 400.0f, 1920u, 1080u, w, h);
    TEST_CHECK(w == 1920u && h == 1032u);
    Deko3dBackend::compute_canvas_physical(640.0f, 480.0f, 1280u, 720u, w, h); // 4:3 pillarbox
    TEST_CHECK(w == 960u && h == 720u);
    Deko3dBackend::compute_canvas_physical(745.0f, 400.0f, 4096u, 4096u, w, h); // clamped
    TEST_CHECK(w <= Deko3dBackend::kSceneMaxW && h <= Deko3dBackend::kSceneMaxH);

    // 2. PIXI-exact ToneFilter colour matrices.
    {
        const ColorMatrix45 id = ColorMatrix45::identity();
        const ColorMatrix45 tone = ColorMatrix45::tone(255.0f, -127.5f, 0.0f);
        TEST_CHECK(tone.m[3] == 1.0f && std::fabs(tone.m[8] + 0.5f) < 1e-6f && tone.m[13] == 0.0f);
        const ColorMatrix45 clamped = ColorMatrix45::tone(999.0f, -999.0f, 0.0f);
        TEST_CHECK(clamped.m[3] == 1.0f && clamped.m[8] == -1.0f);
        const ColorMatrix45 gray = ColorMatrix45::saturation(-255.0f);
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 3; ++c) TEST_CHECK(std::fabs(gray.m[r * 5 + c] - 1.0f / 3.0f) < 1e-6f);
        }
        const ColorMatrix45 hue0 = ColorMatrix45::hue(0.0f);
        const ColorMatrix45 hue360 = ColorMatrix45::hue(360.0f);
        for (int k = 0; k < 20; ++k) {
            TEST_CHECK(std::fabs(hue0.m[k] - id.m[k]) < 1e-5f);
            TEST_CHECK(std::fabs(hue360.m[k] - id.m[k]) < 1e-4f);
        }
        const ColorMatrix45 h120 = ColorMatrix45::hue(120.0f);
        // 120 deg hue rotation permutes R -> G (row g takes column r).
        TEST_CHECK(std::fabs(h120.m[5] - 1.0f) < 1e-4f && std::fabs(h120.m[0]) < 1e-4f);
        const ColorMatrix45 comb = ColorMatrix45::multiply(id, tone);
        for (int k = 0; k < 20; ++k) TEST_CHECK(comb.m[k] == tone.m[k]);
        const ColorMatrix45 two = ColorMatrix45::multiply(tone, tone);
        TEST_CHECK(two.m[3] == 2.0f); // alpha-column tone offsets accumulate like PIXI
    }

    // 2b. Per-draw scissor_rect (MV WindowLayer._windowMask) -> conservative physical pixels.
    {
        constexpr auto scissor_of = [](RectF clip, float lw, float lh, std::uint32_t rw, std::uint32_t rh) {
            ScissorRect sc{};
            return compute_scissor_physical(clip, lw, lh, rw, rh, sc) ? sc : ScissorRect{0u, 0u, 0u, 0u};
        };
        // 745x400 canvas on the 1280x688 handheld target: floor(min) / ceil(max).
        static_assert(scissor_of(RectF{100, 100, 32, 32}, 745.0f, 400.0f, 1280u, 688u) ==
                      ScissorRect{171u, 172u, 56u, 56u});
        // Full-canvas window on the 1920x1032 docked target covers every pixel exactly.
        static_assert(scissor_of(RectF{0, 0, 745, 400}, 745.0f, 400.0f, 1920u, 1032u) ==
                      ScissorRect{0u, 0u, 1920u, 1032u});
        // 1:1 offscreen RT is bit-exact; out-of-bounds edges clamp to the bound target.
        static_assert(scissor_of(RectF{10, 20, 30, 40}, 128.0f, 128.0f, 128u, 128u) ==
                      ScissorRect{10u, 20u, 30u, 40u});
        static_assert(scissor_of(RectF{-10, -10, 50, 50}, 100.0f, 100.0f, 100u, 100u) ==
                      ScissorRect{0u, 0u, 40u, 40u});
        ScissorRect sc{};
        TEST_CHECK(!compute_scissor_physical(RectF{200, 200, 10, 10}, 100.0f, 100.0f, 100u, 100u, sc));
        TEST_CHECK(!compute_scissor_physical(RectF{10, 10, 0, 5}, 100.0f, 100.0f, 100u, 100u, sc));
        TEST_CHECK(!compute_scissor_physical(RectF{10, 10, 5, 5}, 100.0f, 100.0f, 0u, 100u, sc));
        TEST_CHECK(compute_scissor_physical(RectF{372.5f, 200.0f, 0.2f, 0.2f}, 745.0f, 400.0f, 1280u, 688u, sc));
        TEST_CHECK(sc.w >= 1u && sc.h >= 1u && sc.x + sc.w <= 1280u && sc.y + sc.h <= 688u);
    }

    Deko3dBackend gpu;
    std::string err;
    TEST_CHECK(gpu.init("", 1280, 720, /*full_ram_mode=*/true, err));
    const std::vector<std::uint8_t> px(16u * 16u * 4u, 0x80u);
    const TextureHandle chip = gpu.create_texture(16, 16, TextureFormat::RGBA8, px.data(), true);
    const TextureHandle pic = gpu.create_texture(16, 16, TextureFormat::RGBA8, px.data(), true);
    TEST_CHECK(chip != 0u && pic != 0u);

    // 3. Per-layer sampler selection: Nearest batches merge, a Linear switch splits the batch.
    TEST_CHECK(gpu.begin_frame(Color4::rgba(0, 0, 0, 255)));
    gpu.begin_game_canvas(Deko3dBackend::kCanvasW, Deko3dBackend::kCanvasH, Color4::rgba(0, 0, 0, 255));
    TEST_CHECK(gpu.scene_physical_width() == 1280u && gpu.scene_physical_height() == 688u);
    TEST_CHECK(gpu.canvas_viewport_physical() == (ViewportRect{0, 16, 1280, 688}));
    const Color4 white = Color4::rgba(255, 255, 255, 255);
    gpu.draw_quad(RectF{0, 0, 48, 48}, RectF{0, 0, 1, 1}, chip, white, false, SamplerFilter::Nearest);
    gpu.draw_quad(RectF{48, 0, 48, 48}, RectF{0, 0, 1, 1}, chip, white, false, SamplerFilter::Nearest);
    gpu.draw_quad(RectF{96, 0, 48, 48}, RectF{0, 0, 1, 1}, chip, white, false, SamplerFilter::Linear);

    MvQuadParams mq{};
    mq.tex = chip;
    mq.filter = SamplerFilter::Nearest;
    mq.blend = MvBlend::Add;
    const float quad_pos[8] = {100, 100, 164, 100, 164, 164, 100, 164};
    const float quad_uv[8] = {0, 0, 1, 0, 1, 1, 0, 1};
    std::memcpy(mq.pos_xy, quad_pos, sizeof(quad_pos));
    std::memcpy(mq.uv_xy, quad_uv, sizeof(quad_uv));
    mq.tone[3] = 1.0f; // gray
    mq.blend_color[3] = 0.5f;
    gpu.draw_mv_quad(mq);

    MvQuadParams sq = mq; // Screen blend + window-mask scissor, Linear
    sq.blend = MvBlend::Screen;
    sq.filter = SamplerFilter::Linear;
    sq.tex = pic;
    sq.clip_enabled = true;
    sq.clip_rect = RectF{100, 100, 32, 32};
    gpu.draw_mv_quad(sq);

    MvQuadParams tq = mq; // ToneFilter colour matrix, Multiply blend, Linear
    tq.shader = MvShaderKind::Tone;
    tq.blend = MvBlend::Multiply;
    tq.filter = SamplerFilter::Linear;
    tq.tex = pic;
    tq.color_matrix = ColorMatrix45::multiply(ColorMatrix45::tone(68, -34, 0), ColorMatrix45::hue(30.0f));
    gpu.draw_mv_quad(tq);

    MvQuadParams normal = mq;
    normal.blend = MvBlend::Normal;
    gpu.draw_mv_quad(normal);

    MvQuadParams invisible = mq; // opacity 0 (non-multiply) is culled before recording
    invisible.color = Color4::rgba(255, 255, 255, 0);
    gpu.draw_mv_quad(invisible);
    MvQuadParams empty_clip = mq; // empty window mask is culled before recording
    empty_clip.clip_enabled = true;
    empty_clip.clip_rect = RectF{10, 10, 0, 0};
    gpu.draw_mv_quad(empty_clip);

    gpu.end_game_canvas();
    gpu.present_game_canvas_fit();
    const RectF logical_vp = gpu.canvas_viewport_logical();
    TEST_CHECK(logical_vp.x == 0.0f && logical_vp.y == 16.0f && logical_vp.w == 1280.0f && logical_vp.h == 688.0f);
    gpu.end_frame();
    TEST_CHECK(gpu.missing_texture_draw_count() == 0u);
    // Nearest: merged mesh batch + Add quad + Normal quad + 1:1 fit presentation;
    // Linear: mesh + Screen quad + Tone quad.
    TEST_CHECK(gpu.nearest_draw_count() == 4u);
    TEST_CHECK(gpu.linear_draw_count() == 3u);
    TEST_CHECK(gpu.mv_blend_draw_count(MvBlend::Normal) == 1u);
    TEST_CHECK(gpu.mv_blend_draw_count(MvBlend::Add) == 1u);
    TEST_CHECK(gpu.mv_blend_draw_count(MvBlend::Multiply) == 1u);
    TEST_CHECK(gpu.mv_blend_draw_count(MvBlend::Screen) == 1u);
    TEST_CHECK(gpu.mv_tone_draw_count() == 1u);
    TEST_CHECK(gpu.mv_clipped_draw_count() == 1u);

    // 4. Dock to 1080p: canvas follows the aspect-fit physical size; fit presentation stays 1:1.
    gpu.set_display_crop(1920, 1080);
    TEST_CHECK(gpu.begin_frame(Color4::rgba(0, 0, 0, 255)));
    gpu.begin_game_canvas(Deko3dBackend::kCanvasW, Deko3dBackend::kCanvasH, Color4::rgba(0, 0, 0, 255));
    TEST_CHECK(gpu.scene_physical_width() == 1920u && gpu.scene_physical_height() == 1032u);
    TEST_CHECK(gpu.canvas_viewport_physical() == (ViewportRect{0, 24, 1920, 1032}));
    const RectF dock_vp = gpu.canvas_viewport_logical();
    TEST_CHECK(dock_vp.y == 16.0f && dock_vp.h == 688.0f);
    gpu.end_game_canvas();
    gpu.present_game_canvas_fit();                         // 1:1 -> Nearest
    gpu.present_game_canvas_plain(RectF{0, 0, 640, 360});  // non 1:1 -> Linear
    gpu.end_frame();
    TEST_CHECK(gpu.nearest_draw_count() == 5u);
    TEST_CHECK(gpu.linear_draw_count() == 4u);

    gpu.destroy_texture(chip);
    gpu.destroy_texture(pic);
    gpu.wait_idle();
    TEST_CHECK(gpu.live_textures() == 0u);
    gpu.shutdown();
    TEST_CHECK(gpu.live_textures() == 0u && gpu.retired_textures() == 0u);
    std::printf("[TEST] Deko3dBackend 745x400 aspect-fit viewport (720p {0,16,1280,688} / 1080p {0,24,1920,1032}) "
                "+ touch inverse map + dual sampler + MV Normal/Add/Multiply/Screen/Tone/scissor PASS\n");
}

void test_vram_lru_cap() {
    using namespace winter::rhi;

    // 1. Applet mode: 4 MiB staging + 64 MiB dynamic VRAM cap (six 16 MiB textures evict oldest 2).
    {
        Deko3dBackend gpu;
        std::string err;
        TEST_CHECK(gpu.init("", 1280, 720, /*full_ram_mode=*/false, err));
        TEST_CHECK(gpu.dyn_capacity_bytes() == Deko3dBackend::kAppletDynBytes);
        TEST_CHECK(gpu.dynamic_vram_cap_bytes() == Deko3dBackend::kAppletDynamicVramCapBytes);
        std::vector<TextureHandle> handles;
        for (int i = 0; i < 6; ++i) {
            TEST_CHECK(gpu.begin_frame(Color4::rgba(0, 0, 0, 255)));
            const TextureHandle t = gpu.create_texture(2048, 2048, TextureFormat::RGBA8, nullptr, true);
            TEST_CHECK(t != 0u);
            handles.push_back(t);
            gpu.end_frame();
            TEST_CHECK(gpu.dynamic_vram_bytes() <= Deko3dBackend::kAppletDynamicVramCapBytes);
        }
        TEST_CHECK(gpu.total_lru_evictions() >= 2u);
        TEST_CHECK(!gpu.is_texture_alive(handles[0]));
        TEST_CHECK(!gpu.is_texture_alive(handles[1]));
        TEST_CHECK(gpu.is_texture_alive(handles[5]));
        for (TextureHandle t : handles) {
            if (gpu.is_texture_alive(t)) gpu.destroy_texture(t);
        }
        gpu.wait_idle();
        TEST_CHECK(gpu.live_textures() == 0u && gpu.dynamic_vram_bytes() == 0u);
        gpu.shutdown();
    }

    // 2. Full-RAM mode: 24 MiB staging + 320 MiB dynamic VRAM cap + 2048 descriptors
    //    (22 x 16 MiB = 352 MiB evicts oldest 2; first 20 = 320 MiB incur 0 evictions).
    {
        Deko3dBackend gpu;
        std::string err;
        TEST_CHECK(gpu.init("", 1280, 720, /*full_ram_mode=*/true, err));
        TEST_CHECK(Deko3dBackend::kFullDynamicVramCapBytes == 320u * 1024u * 1024u);
        TEST_CHECK(Deko3dBackend::kMaxDescs == 2048u);
        TEST_CHECK(gpu.free_descriptor_count() == Deko3dBackend::kMaxDescs - Deko3dBackend::kDynDescBase);
        TEST_CHECK(gpu.dyn_capacity_bytes() == Deko3dBackend::kFullDynBytes);
        TEST_CHECK(gpu.dynamic_vram_cap_bytes() == Deko3dBackend::kFullDynamicVramCapBytes);
        std::vector<TextureHandle> handles;
        for (int i = 0; i < 22; ++i) {
            TEST_CHECK(gpu.begin_frame(Color4::rgba(0, 0, 0, 255)));
            const TextureHandle t = gpu.create_texture(2048, 2048, TextureFormat::RGBA8, nullptr, true);
            TEST_CHECK(t != 0u);
            handles.push_back(t);
            gpu.end_frame();
            TEST_CHECK(gpu.dynamic_vram_bytes() <= Deko3dBackend::kFullDynamicVramCapBytes);
            if (i < 20) {
                TEST_CHECK(gpu.total_lru_evictions() == 0u);
            }
        }
        TEST_CHECK(gpu.total_lru_evictions() >= 2u);
        TEST_CHECK(!gpu.is_texture_alive(handles[0]));
        TEST_CHECK(!gpu.is_texture_alive(handles[1]));
        TEST_CHECK(gpu.is_texture_alive(handles[21]));
        for (TextureHandle t : handles) {
            if (gpu.is_texture_alive(t)) gpu.destroy_texture(t);
        }
        gpu.wait_idle();
        TEST_CHECK(gpu.live_textures() == 0u && gpu.dynamic_vram_bytes() == 0u);
        gpu.shutdown();
    }

    // 3. Single-copy strided subrect upload: direct in-frame path vs strict FIFO & out-of-frame fallback.
    {
        Deko3dBackend gpu;
        std::string err;
        TEST_CHECK(gpu.init("", 1280, 720, /*full_ram_mode=*/true, err));
        std::vector<std::uint8_t> canvas(128u * 128u * 4u, 0x11u);
        const TextureHandle tex = gpu.create_texture(128, 128, TextureFormat::RGBA8, canvas.data(), true);
        TEST_CHECK(tex != 0u);

        // Drain initial creation upload in Frame 1 so `tex` is ready and has 0 pending uploads.
        TEST_CHECK(gpu.begin_frame(Color4::rgba(0, 0, 0, 255)));
        gpu.end_frame();
        TEST_CHECK(gpu.pending_upload_count() == 0u);
        TEST_CHECK(gpu.is_texture_gpu_ready(tex));

        // Frame 2: in_frame_ direct strided subrect (32x24 from stride=128*4) -> zero queue, 1 direct copy!
        TEST_CHECK(gpu.begin_frame(Color4::rgba(0, 0, 0, 255)));
        TEST_CHECK(gpu.frame_upload_count() == 0u && gpu.frame_upload_bytes() == 0u);
        const std::size_t stride = 128u * 4u;
        const std::uint8_t* sub_ptr = canvas.data() + 10u * stride + 8u * 4u;
        gpu.update_texture_subrect_strided(tex, 8, 10, 32, 24, sub_ptr, stride);
        TEST_CHECK(gpu.direct_subrect_uploads() == 1u);
        TEST_CHECK(gpu.pending_upload_count() == 0u);
        TEST_CHECK(gpu.frame_upload_count() == 1u);
        TEST_CHECK(gpu.frame_upload_bytes() == 32u * 24u * 4u);
        TEST_CHECK(gpu.is_texture_gpu_ready(tex));
        gpu.end_frame();

        // Out-of-frame strided subrect MUST fall back to pending_uploads_ and drain on Frame 3.
        gpu.update_texture_subrect_strided(tex, 8, 10, 16, 16, sub_ptr, stride);
        TEST_CHECK(gpu.direct_subrect_uploads() == 1u);
        TEST_CHECK(gpu.pending_upload_count() == 1u);
        TEST_CHECK(gpu.begin_frame(Color4::rgba(0, 0, 0, 255)));
        TEST_CHECK(gpu.pending_upload_count() == 0u);
        TEST_CHECK(gpu.frame_upload_count() == 1u);
        TEST_CHECK(gpu.frame_upload_bytes() == 16u * 16u * 4u);

        // Strict FIFO fallback: when another texture has an unfinished initial upload in pending_uploads_
        // (e.g. a newly created texture inside the frame), strided update on THAT same handle MUST queue!
        const TextureHandle tex2 = gpu.create_texture(64, 64, TextureFormat::RGBA8, canvas.data(), true);
        TEST_CHECK(tex2 != 0u && gpu.pending_upload_count() == 1u);
        gpu.update_texture_subrect_strided(tex2, 0, 0, 16, 16, canvas.data(), stride);
        TEST_CHECK(gpu.direct_subrect_uploads() == 1u); // Did NOT bypass FIFO!
        TEST_CHECK(gpu.pending_upload_count() == 2u);
        gpu.end_frame();
        TEST_CHECK(gpu.pending_upload_count() == 0u);
        TEST_CHECK(gpu.is_texture_gpu_ready(tex2));

        gpu.destroy_texture(tex);
        gpu.destroy_texture(tex2);
        gpu.wait_idle();
        TEST_CHECK(gpu.live_textures() == 0u);
        gpu.shutdown();
    }

    std::printf("[TEST] Deko3dBackend dual-mode VRAM LRU cap (Applet 64 MiB / Full-RAM 320 MiB / 2048 descs) + strided subrect PASS\n");
}

void test_mv_quad_batch_merging() {
    using namespace winter::rhi;
    Deko3dBackend gpu;
    std::string err;
    TEST_CHECK(gpu.init("", 1280, 720, /*full_ram_mode=*/true, err));
    TEST_CHECK(gpu.mv_batched_quad_merges() == 0u);
    TEST_CHECK(gpu.skipped_unready_texture_draws() == 0u);

    const std::vector<std::uint8_t> px(16u * 16u * 4u, 0xFFu);
    const TextureHandle t1 = gpu.create_texture(16, 16, TextureFormat::RGBA8, px.data(), true);
    const TextureHandle t2 = gpu.create_texture(16, 16, TextureFormat::RGBA8, px.data(), true);
    TEST_CHECK(t1 != 0u && t2 != 0u);

    MvQuadParams base{};
    base.shader = MvShaderKind::Quad;
    base.blend = MvBlend::Normal;
    base.filter = SamplerFilter::Nearest;
    base.tex = t1;
    base.pos_xy[2] = 48.0f; base.pos_xy[4] = 48.0f; base.pos_xy[5] = 48.0f; base.pos_xy[7] = 48.0f;
    base.uv_xy[2] = 1.0f;   base.uv_xy[4] = 1.0f;   base.uv_xy[5] = 1.0f;   base.uv_xy[7] = 1.0f;

    TEST_CHECK(gpu.begin_frame(Color4::rgba(0, 0, 0, 255)));
    gpu.begin_game_canvas(745.0f, 400.0f, Color4::rgba(0, 0, 0, 255));

    // 3 state-compatible MvQuad draws (even with differing vertex color tints) -> 1 draw call (2 merges)
    gpu.draw_mv_quad(base);
    MvQuadParams q2 = base;
    q2.color = Color4::rgba(200, 180, 255, 220);
    gpu.draw_mv_quad(q2);
    MvQuadParams q3 = base;
    q3.tone[0] = 1e-6f; // within 1e-5f tolerance -> still merges
    gpu.draw_mv_quad(q3);
    TEST_CHECK(gpu.mv_batched_quad_merges() == 2u);

    // Every incompatible state change MUST split the batch cleanly (no additional merges):
    MvQuadParams diff_tex = base; diff_tex.tex = t2;
    gpu.draw_mv_quad(diff_tex);

    MvQuadParams diff_filter = diff_tex; diff_filter.filter = SamplerFilter::Linear;
    gpu.draw_mv_quad(diff_filter);

    MvQuadParams diff_blend = diff_filter; diff_blend.blend = MvBlend::Add;
    gpu.draw_mv_quad(diff_blend);

    MvQuadParams diff_tone = diff_blend; diff_tone.tone[0] = 0.2f;
    gpu.draw_mv_quad(diff_tone);

    MvQuadParams diff_bc = diff_tone; diff_bc.blend_color[3] = 0.5f;
    gpu.draw_mv_quad(diff_bc);

    MvQuadParams diff_clamp = diff_bc; diff_clamp.uv_clamp[2] = 0.5f;
    gpu.draw_mv_quad(diff_clamp);

    MvQuadParams clipped = diff_clamp; clipped.clip_enabled = true; clipped.clip_rect = RectF{0, 0, 100, 100};
    gpu.draw_mv_quad(clipped);
    gpu.draw_mv_quad(clipped); // clip_enabled quads never merge

    MvQuadParams tone_sh = base; tone_sh.shader = MvShaderKind::Tone;
    gpu.draw_mv_quad(tone_sh);
    gpu.draw_mv_quad(tone_sh); // ToneFilter quads never merge

    MvQuadParams premul = base; premul.src_premultiplied = true;
    gpu.draw_mv_quad(premul);
    MvQuadParams solid = premul; solid.is_solid = true;
    gpu.draw_mv_quad(solid);

    gpu.end_game_canvas();
    gpu.end_frame();

    TEST_CHECK(gpu.mv_batched_quad_merges() == 2u);
    TEST_CHECK(gpu.missing_texture_draw_count() == 0u);
    // Nearest draws: 1 merged batch (3 quads) + diff_tex + 2 Tone + premul + solid = 6
    TEST_CHECK(gpu.nearest_draw_count() == 6u);
    // Linear draws: diff_filter + diff_blend + diff_tone + diff_bc + diff_clamp + 2 clipped = 7
    TEST_CHECK(gpu.linear_draw_count() == 7u);

    gpu.destroy_texture(t1);
    gpu.destroy_texture(t2);
    gpu.wait_idle();
    TEST_CHECK(gpu.live_textures() == 0u);
    gpu.shutdown();

    // Re-init resets mv_batched_quad_merges and skipped_unready_texture_draws.
    TEST_CHECK(gpu.init("", 1280, 720, /*full_ram_mode=*/true, err));
    TEST_CHECK(gpu.mv_batched_quad_merges() == 0u);
    TEST_CHECK(gpu.skipped_unready_texture_draws() == 0u);
    gpu.shutdown();
    std::printf("[TEST] Deko3dBackend MvQuad batch merging & state-split rules PASS\n");
}

void test_audio_decoder() {
    using namespace winter::audio;

    // 1. WAV PCM16 stereo + rewind
    {
        const std::vector<std::int16_t> pcm = {1000, -1000, 12345, -23456, 32000, -32000, 0, 42};
        auto st = AudioStream::open_memory(make_wav_pcm16_stereo(44100, pcm), "tone.wav");
        TEST_CHECK(st != nullptr);
        TEST_CHECK(st->codec() == AudioCodec::WavPcm);
        TEST_CHECK(st->sample_rate() == 44100);
        TEST_CHECK(st->channels() == 2);

        std::vector<std::int16_t> out(8u, 0);
        TEST_CHECK(st->read_frames(out.data(), 4u) == 4u);
        TEST_CHECK(out == pcm);
        TEST_CHECK(st->read_frames(out.data(), 4u) == 0u);

        TEST_CHECK(st->rewind());
        std::fill(out.begin(), out.end(), 0);
        TEST_CHECK(st->read_frames(out.data(), 4u) == 4u);
        TEST_CHECK(out == pcm);

        // seek_frame clamps past EOF cleanly
        TEST_CHECK(st->seek_frame(999999999));
        TEST_CHECK(st->read_frames(out.data(), 4u) == 0u);
    }

    // 2. WAV IEEE_FLOAT (fmt_tag = 3) -> PCM16 with clamping
    {
        const std::vector<float> flt = {1.0f, -1.0f, 0.5f, -0.5f, 2.5f, -3.0f};
        auto st = AudioStream::open_memory(make_wav_ieee_float_stereo(48000, flt), "flt.wav");
        TEST_CHECK(st != nullptr);
        TEST_CHECK(st->codec() == AudioCodec::WavPcm);
        TEST_CHECK(st->sample_rate() == 48000);
        std::vector<std::int16_t> out(6u, 0);
        TEST_CHECK(st->read_frames(out.data(), 3u) == 3u);
        TEST_CHECK(out[0] == 32767 && out[1] == -32767);
        TEST_CHECK(std::abs(out[2] - 16384) <= 1 && std::abs(out[3] + 16384) <= 1);
        TEST_CHECK(out[4] == 32767 && out[5] == -32767);
    }

    // 3. WAV WAVE_FORMAT_EXTENSIBLE (0xFFFE) with PCM and IEEE_FLOAT subformats
    {
        std::vector<std::uint8_t> pcm_bytes;
        append_le16(pcm_bytes, static_cast<std::uint16_t>(7777));
        append_le16(pcm_bytes, static_cast<std::uint16_t>(-8888));
        auto st = AudioStream::open_memory(make_wav_extensible(44100, 1u, 16u, pcm_bytes), "ext_pcm.wav");
        TEST_CHECK(st != nullptr && st->codec() == AudioCodec::WavPcm);
        std::int16_t out[2]{};
        TEST_CHECK(st->read_frames(out, 1u) == 1u);
        TEST_CHECK(out[0] == 7777 && out[1] == -8888);

        std::vector<std::uint8_t> flt_bytes;
        const float vals[2] = {0.25f, -0.75f};
        for (float v : vals) {
            std::uint32_t u = 0u;
            std::memcpy(&u, &v, sizeof(u));
            append_le32(flt_bytes, u);
        }
        auto stf = AudioStream::open_memory(make_wav_extensible(48000, 3u, 32u, flt_bytes), "ext_flt.wav");
        TEST_CHECK(stf != nullptr && stf->codec() == AudioCodec::WavPcm);
        std::int16_t outf[2]{};
        TEST_CHECK(stf->read_frames(outf, 1u) == 1u);
        TEST_CHECK(std::abs(outf[0] - 8192) <= 1 && std::abs(outf[1] + 24575) <= 1);
    }

    // 4. Truncated WAV `data` chunk length clamping (must clamp to `sz - off`, zero OOB!)
    {
        const std::vector<std::int16_t> pcm = {111, 222, 333, 444};
        auto trunc_wav = make_wav_pcm16_stereo(44100, pcm, /*override_data_chunk_len=*/999999u);
        auto st = AudioStream::open_memory(std::move(trunc_wav), "trunc.wav");
        TEST_CHECK(st != nullptr);
        std::vector<std::int16_t> out(16u, 0);
        const std::size_t got = st->read_frames(out.data(), 8u);
        TEST_CHECK(got == 2u);
        TEST_CHECK(out[0] == 111 && out[1] == 222 && out[2] == 333 && out[3] == 444);
    }

    // 5. Ogg Vorbis (self-synthesized stereo sine fixture) via memory AND direct IByteStream
    {
        auto st = AudioStream::open_memory(fixture_bytes(kSineOggStereo22k),
                                           "sine.ogg");
        TEST_CHECK(st != nullptr);
        TEST_CHECK(st->codec() == AudioCodec::OggVorbis);
        TEST_CHECK(st->sample_rate() == 22050);
        TEST_CHECK(st->channels() == 2);
        const std::int64_t total = st->total_frames();
        TEST_CHECK(total >= 5500 && total <= 6600);

        std::vector<std::int16_t> first_pass(2048u * 2u, 0);
        TEST_CHECK(st->read_frames(first_pass.data(), 2048u) == 2048u);
        TEST_CHECK(st->rewind());
        std::vector<std::int16_t> second_pass(2048u * 2u, 0);
        TEST_CHECK(st->read_frames(second_pass.data(), 2048u) == 2048u);
        TEST_CHECK(first_pass == second_pass);

        TEST_CHECK(st->seek_frame(999999999));
        std::vector<std::int16_t> tail_out(256u * 2u, 0);
        TEST_CHECK(st->read_frames(tail_out.data(), 256u) == 0u);

        auto ss = AudioStream::open_stream(
            std::make_unique<TestMemStream>(fixture_bytes(kSineOggStereo22k)),
            "sine.ogg");
        TEST_CHECK(ss != nullptr && ss->codec() == AudioCodec::OggVorbis);
        TEST_CHECK(ss->total_frames() == total);
        // Synthetic sine fixture carries no LOOPSTART/LOOPLENGTH Vorbis comments.
        TEST_CHECK(ss->loop_start_frame() == -1 && ss->loop_end_frame() == -1);
    }

    std::printf("[TEST] AudioDecoder OGG(sine fixture, memory+stream) + WAV(PCM/Float/Ext/Trunc) PASS\n");
}

void test_mp3_rejected() {
    using namespace winter::audio;
    // MP3 is not part of the OGG/WAV-only audio stack: frame streams, ID3 tags and `.mp3` hints
    // must all be rejected without UB, both from memory and from a direct IByteStream.
    TEST_CHECK(AudioStream::open_memory(make_silent_mp3_frames(8u), {}) == nullptr);
    TEST_CHECK(AudioStream::open_memory(make_silent_mp3_frames(8u), "bgm/title.mp3") == nullptr);
    std::vector<std::uint8_t> id3(256u, 0u);
    id3[0] = 'I';
    id3[1] = 'D';
    id3[2] = '3';
    TEST_CHECK(AudioStream::open_memory(std::move(id3), "se/cursor.mp3") == nullptr);
    auto raw_stream = std::make_unique<TestMemStream>(make_silent_mp3_frames(8u));
    TEST_CHECK(AudioStream::open_stream(std::move(raw_stream), "se/cursor.mp3") == nullptr);
    std::printf("[TEST] AudioDecoder rejects MP3 (OGG/WAV-only stack, libmpg123 banned) PASS\n");
}

void test_audren_mixer_sample_rates_and_channels() {
    using namespace winter::audio;

    // 1. Format / stride / alignment / time-base contracts (never hard-coded to 44.1 kHz stereo).
    static_assert(AudrenMixer::kSlotBytes % 0x40u == 0u);
    static_assert(AudrenMixer::pcm16_frame_bytes(1) == 2u && AudrenMixer::pcm16_frame_bytes(2) == 4u);
    static_assert(AudrenMixer::wavebuf_frames_per_slot(1) == 8192u);
    static_assert(AudrenMixer::wavebuf_frames_per_slot(2) == 4096u);
    static_assert(AudrenMixer::wavebuf_slot_offset(7u) % 0x40u == 0u);
    static_assert(AudrenMixer::is_supported_source_format(22050, 1) && AudrenMixer::is_supported_source_format(32000, 1));
    static_assert(AudrenMixer::is_supported_source_format(44100, 2) && AudrenMixer::is_supported_source_format(48000, 1));
    static_assert(!AudrenMixer::is_supported_source_format(96000, 2) && !AudrenMixer::is_supported_source_format(44100, 6));
    static_assert(AudrenMixer::ms_to_frames(1000, 22050) == 22050 && AudrenMixer::ms_to_frames(250, 32000) == 8000);
    static_assert(AudrenMixer::ms_to_frames(-5, 48000) == 0);
    static_assert(AudrenMixer::frames_to_ms(48000u, 48000) == 1000 && AudrenMixer::frames_to_ms(22050u, 22050) == 1000);
    // 64-bit played-sample accounting: 2^33 frames (> 24.85 h at 44.1 kHz) converts without wrap.
    static_assert(AudrenMixer::frames_to_ms(1ULL << 33, 44100) == 194783097);

    struct Fmt {
        int rate;
        int channels;
    };
    const Fmt fmts[] = {{22050, 1}, {32000, 1}, {48000, 1}, {44100, 2}};
    AudrenMixer mixer;
    TEST_CHECK(mixer.init());
    mixer.set_master_volumes(100, 100, 100);
    int ch_idx = 10;
    for (const Fmt& f : fmts) {
        const std::uint32_t frames = static_cast<std::uint32_t>(f.rate) * 2u; // exactly 2.000 s
        const std::vector<std::uint8_t> wav = make_wav_pcm16_ramp(f.rate, f.channels, frames);

        // 2. Decoder reports the TRUE rate / channel count and timing.
        auto probe = AudioStream::open_memory(std::vector<std::uint8_t>(wav), "se/fmt.wav");
        TEST_CHECK(probe != nullptr);
        TEST_CHECK(probe->sample_rate() == f.rate && probe->channels() == f.channels);
        TEST_CHECK(probe->total_frames() == static_cast<std::int64_t>(frames));
        TEST_CHECK(probe->total_time_ms() == 2000);

        // 3. Sample-accurate explicit loop window (100..200 ms) at this rate: the frame right after
        //    the loop end must be the loop-start frame of the ramp on every channel.
        const std::int64_t ls = AudrenMixer::ms_to_frames(100, f.rate);
        const std::int64_t le = AudrenMixer::ms_to_frames(200, f.rate);
        const std::size_t want = static_cast<std::size_t>(le) + 64u;
        std::vector<std::int16_t> pcm(want * static_cast<std::size_t>(f.channels), 0);
        int loops_done = 0;
        bool eof = true;
        const std::size_t got = AudrenMixer::decode_frames_with_loop(*probe, pcm.data(), want, -1,
                                                                     loops_done, 100, 200, eof);
        TEST_CHECK(got == want && !eof && loops_done >= 1);
        for (int c = 0; c < f.channels; ++c) {
            const std::size_t seam = static_cast<std::size_t>(le) * static_cast<std::size_t>(f.channels) +
                                     static_cast<std::size_t>(c);
            TEST_CHECK(pcm[seam - static_cast<std::size_t>(f.channels)] == static_cast<std::int16_t>((le - 1) & 0x7FFF));
            TEST_CHECK(pcm[seam] == static_cast<std::int16_t>(ls & 0x7FFF));
        }

        // 4. Mixer playback: initial seek, timing, runtime seek and pitch at this rate/layout.
        const int ch = ch_idx++;
        const std::string fmt_key =
            "se/fmt_" + std::to_string(f.rate) + "_" + std::to_string(f.channels) + ".wav";
        mixer.play_stream(ch, [wav, fmt_key]() { return AudioStream::open_memory(std::vector<std::uint8_t>(wav), fmt_key); },
                          fmt_key, ChannelBus::Se, 0, 0, 0, 1.0f, 500, 1.5f);
        mixer.flush_pending_for_test();
        int pos = -2;
        int total = -2;
        bool playing = false;
        TEST_CHECK(mixer.get_channel_timing(ch, pos, total, playing));
        TEST_CHECK(playing && total == 2000);
        TEST_CHECK(std::abs(pos - 500) <= 1);
        TEST_CHECK(std::fabs(mixer.channel_pitch(ch) - 1.5f) < 1e-5f);

        mixer.seek_channel_ms(ch, 1250);
        mixer.set_channel_pitch(ch, 0.5f);
        mixer.flush_pending_for_test();
        TEST_CHECK(mixer.get_channel_timing(ch, pos, total, playing));
        TEST_CHECK(playing && total == 2000 && std::abs(pos - 1250) <= 1);
        TEST_CHECK(std::fabs(mixer.channel_pitch(ch) - 0.5f) < 1e-5f);
        mixer.set_channel_pitch(ch, 9.0f); // clamped to kMaxPitch
        mixer.flush_pending_for_test();
        TEST_CHECK(std::fabs(mixer.channel_pitch(ch) - AudrenMixer::kMaxPitch) < 1e-5f);
    }
    mixer.stop_all();
    mixer.flush_pending_for_test();
    TEST_CHECK(mixer.active_hw_voice_count() == 0u);
    mixer.shutdown();
    std::printf("[TEST] AudrenMixer 22050/32000/48000 Hz mono + 44100 Hz stereo (stride/align/loop seam/seek/pitch) PASS\n");
}

void test_audren_mixer_and_lifecycle() {
    using namespace winter::audio;
    using namespace winter::platform;

    // 1. AudrenMixer host-mode logical 50-channel routing, bus volumes, Voice/SE isolation & pooling
    {
        AudrenMixer mixer;
        TEST_CHECK(mixer.init());
        mixer.set_master_volumes(60, 90, 40);
        mixer.set_script_bgm_volume(50);

        const std::vector<std::int16_t> samples(512u, 1000);
        const auto wav = make_wav_pcm16_stereo(44100, samples);

        mixer.play_bgm_memory(wav, "bgm01.wav", true);
        mixer.play_dwave_memory(1, wav, "voice_winter.wav", false, ChannelBus::Voice);
        mixer.play_dwave_memory(48, wav, "voice_winter_sample.wav", false, ChannelBus::Voice);
        mixer.play_dwave_memory(2, wav, "se_door.wav", false, ChannelBus::Se);
        mixer.play_dwave_memory(49, wav, "se_rain.wav", true, ChannelBus::Se);
        mixer.set_script_channel_volume(48, 50);
        mixer.set_script_channel_volume(49, 50);
        mixer.flush_pending_for_test();

        TEST_CHECK(mixer.is_bgm_playing());
        TEST_CHECK(mixer.is_channel_active(1) && mixer.channel_bus(1) == ChannelBus::Voice);
        TEST_CHECK(mixer.is_channel_active(48) && mixer.channel_bus(48) == ChannelBus::Voice);
        TEST_CHECK(mixer.is_channel_active(2) && mixer.channel_bus(2) == ChannelBus::Se);
        TEST_CHECK(mixer.is_channel_active(49) && mixer.channel_bus(49) == ChannelBus::Se);

        TEST_CHECK(std::fabs(mixer.bgm_effective_volume() - 0.30f) < 1e-4f);
        TEST_CHECK(std::fabs(mixer.channel_effective_volume(1) - 0.90f) < 1e-4f);
        TEST_CHECK(std::fabs(mixer.channel_effective_volume(48) - 0.45f) < 1e-4f);
        TEST_CHECK(std::fabs(mixer.channel_effective_volume(2) - 0.40f) < 1e-4f);
        TEST_CHECK(std::fabs(mixer.channel_effective_volume(49) - 0.20f) < 1e-4f);

        // Voice/SE isolation: stop_character_voices() MUST stop ONLY ChannelBus::Voice!
        mixer.stop_character_voices();
        mixer.flush_pending_for_test();
        TEST_CHECK(!mixer.is_channel_active(1));
        TEST_CHECK(!mixer.is_channel_active(48));
        TEST_CHECK(mixer.is_channel_active(2));
        TEST_CHECK(mixer.is_channel_active(49));
        TEST_CHECK(mixer.is_bgm_playing());

        // Pool stress test: activate 30 logical channels simultaneously across 23 pooled HW voices
        for (int ch = 0; ch < 30; ++ch) {
            mixer.play_dwave_memory(ch, wav, "se_burst.wav", false, ChannelBus::Se);
        }
        mixer.flush_pending_for_test();
        TEST_CHECK(mixer.active_hw_voice_count() <= static_cast<std::size_t>(AudrenMixer::kTotalHwVoices));
        TEST_CHECK(mixer.is_bgm_playing());

        mixer.stop_all();
        mixer.flush_pending_for_test();
        TEST_CHECK(mixer.active_hw_voice_count() == 0u);
        mixer.shutdown();
        TEST_CHECK(!mixer.is_initialized());
    }

    // 1b. AudrenMixer Wave 2: loading timing window, initial_seek_ms, pause, loop counts, and race
    {
        AudrenMixer mixer;
        TEST_CHECK(mixer.init());
        mixer.set_master_volumes(100, 100, 100);

        // 2-second stereo 44.1 kHz WAV
        const std::vector<std::int16_t> long_pcm(44100u * 2u * 2u, 256);
        const auto long_wav = make_wav_pcm16_stereo(44100, long_pcm);

        // Synchronized blocking factory so we deterministically inspect the `loading` window
        // and race pending volume/pause/loop mutations before activation finishes.
        std::mutex gate_mu;
        std::condition_variable gate_cv;
        bool factory_entered = false;
        bool allow_finish = false;

        auto blocking_factory = [&, long_wav]() -> std::unique_ptr<AudioStream> {
            {
                std::lock_guard<std::mutex> lk(gate_mu);
                factory_entered = true;
            }
            gate_cv.notify_all();
            std::unique_lock<std::mutex> lk(gate_mu);
            gate_cv.wait(lk, [&]() { return allow_finish; });
            return AudioStream::open_memory(std::vector<std::uint8_t>(long_wav), "race.wav");
        };

        mixer.play_stream(-1, blocking_factory, "race.wav", ChannelBus::Bgm,
                          /*loop_count=*/1, 0, 0, 0.9f, /*initial_seek_ms=*/600);

        // Wait until Core 2 feeder has entered factory (or check loading immediately too)
        {
            std::unique_lock<std::mutex> lk(gate_mu);
            gate_cv.wait_for(lk, std::chrono::seconds(2), [&]() { return factory_entered; });
        }
        int pos = 999;
        int tot = 999;
        bool playing = false;
        TEST_CHECK(mixer.get_channel_timing(-1, pos, tot, playing));
        TEST_CHECK(playing);
        TEST_CHECK(pos == -1);
        TEST_CHECK(tot == 0);

        // Mutate desired state mid-load: latest volume, pause, and loop settings MUST win!
        mixer.set_channel_script_volume_float(-1, 0.35f);
        mixer.pause_channel(-1, true);
        mixer.set_channel_loop(-1, 2, 100, 400);

        {
            std::lock_guard<std::mutex> lk(gate_mu);
            allow_finish = true;
        }
        gate_cv.notify_all();
        mixer.flush_pending_for_test();

        TEST_CHECK(mixer.get_channel_timing(-1, pos, tot, playing));
        TEST_CHECK(playing);
        TEST_CHECK(tot >= 1990 && tot <= 2010);
        TEST_CHECK(pos >= 580 && pos <= 620);
        TEST_CHECK(std::fabs(mixer.bgm_effective_volume() - 0.35f) < 1e-4f);

        // Test loop_count == 1 (non-looping) vs -1 (infinite) vs 2 (finite loop) accepted cleanly
        auto make_wav_stream = [long_wav]() {
            return AudioStream::open_memory(std::vector<std::uint8_t>(long_wav), "loop.wav");
        };
        mixer.play_stream(3, make_wav_stream, "loop1.wav", ChannelBus::Se, 1, 100, 400, 0.5f, 250);
        mixer.play_stream(4, make_wav_stream, "loop_inf.wav", ChannelBus::Se, -1, 100, 400, 0.6f, 0);
        mixer.play_stream(5, make_wav_stream, "loop2.wav", ChannelBus::Se, 2, 100, 400, 0.7f, 0);
        mixer.flush_pending_for_test();

        int p3 = -1, t3 = 0; bool pl3 = false;
        TEST_CHECK(mixer.get_channel_timing(3, p3, t3, pl3) && pl3 && p3 >= 230 && p3 <= 270);
        TEST_CHECK(mixer.is_channel_active(4) && mixer.is_channel_active(5));
        TEST_CHECK(std::fabs(mixer.channel_effective_volume(3) - 0.5f) < 1e-4f);

        // Wave 6B: >100% gain passthrough (up to kMaxVoiceGain=2.5f) and Core-2 pitch control.
        mixer.play_stream(6, make_wav_stream, "pitched.wav", ChannelBus::Se, 0, 0, 0, 2.4f, 0, 1.35f);
        mixer.flush_pending_for_test();
        TEST_CHECK(std::fabs(mixer.channel_effective_volume(6) - 2.4f) < 1e-4f);
        TEST_CHECK(std::fabs(mixer.channel_pitch(6) - 1.35f) < 1e-4f);
        mixer.set_channel_pitch(6, 0.65f);
        mixer.set_channel_pitch(-1, 1.20f);
        mixer.flush_pending_for_test();
        TEST_CHECK(std::fabs(mixer.channel_pitch(6) - 0.65f) < 1e-4f);
        TEST_CHECK(std::fabs(mixer.bgm_pitch() - 1.20f) < 1e-4f);
        // Clamp bounds: pitch [0.25, 4.0], gain [0.0, 2.5]
        mixer.set_channel_pitch(6, 0.05f);
        mixer.set_channel_script_volume_float(6, 9.0f);
        mixer.flush_pending_for_test();
        TEST_CHECK(std::fabs(mixer.channel_pitch(6) - AudrenMixer::kMinPitch) < 1e-4f);
        TEST_CHECK(std::fabs(mixer.channel_effective_volume(6) - AudrenMixer::kMaxVoiceGain) < 1e-4f);

        mixer.stop_all();
        mixer.flush_pending_for_test();
        mixer.shutdown();
    }

    // 2. AppletLifecycle dt clamping, focus/dock, 17-slot touch finger_id tracking & resume guard
    {
        TEST_CHECK(std::fabs(AppletLifecycle::clamp_frame_dt(5.0f) - 0.05f) < 1e-6f);
        TEST_CHECK(std::fabs(AppletLifecycle::clamp_frame_dt(0.0001f) - 0.0005f) < 1e-6f);
        TEST_CHECK(std::fabs(AppletLifecycle::clamp_frame_dt(0.016f) - 0.016f) < 1e-6f);

        AppletLifecycle lc;
        TEST_CHECK(lc.init());
        int w = 0;
        int h = 0;
        lc.current_display_size(w, h);
        TEST_CHECK(w == 1280 && h == 720);

        lc.set_host_docked(true);
        TEST_CHECK(lc.consume_display_mode_changed(w, h));
        TEST_CHECK(w == 1920 && h == 1080);
        TEST_CHECK(lc.system_status().is_docked);
        TEST_CHECK(!lc.consume_display_mode_changed(w, h));

        // Resume / focus-loss button guard swallows wake-up A press until released.
        lc.set_host_focused(false);
        TEST_CHECK(!lc.is_focused());
        lc.set_host_focused(true);
        TEST_CHECK(lc.is_focused());
        InputFrame guarded_f{};
        TEST_CHECK(lc.apply_pad_resume_guard(0x1u, 0x1u, guarded_f));
        TEST_CHECK(guarded_f.buttons_down == 0u && guarded_f.buttons_held == 0u);
        // Still held next frame -> still swallowed
        TEST_CHECK(lc.apply_pad_resume_guard(0x0u, 0x1u, guarded_f));
        TEST_CHECK(guarded_f.buttons_down == 0u && guarded_f.buttons_held == 0u);
        // Released -> guard clears
        TEST_CHECK(lc.apply_pad_resume_guard(0x0u, 0x0u, guarded_f));
        // Fresh press now passes through cleanly
        TEST_CHECK(!lc.apply_pad_resume_guard(0x1u, 0x1u, guarded_f));
        TEST_CHECK(guarded_f.buttons_down == 0x1u && guarded_f.buttons_held == 0x1u);

        // OnResume generation bump also engages guard.
        lc.trigger_host_resume_for_test();
        TEST_CHECK(lc.apply_pad_resume_guard(0x2u, 0x0u, guarded_f));
        TEST_CHECK(guarded_f.buttons_down == 0u);
        TEST_CHECK(!lc.apply_pad_resume_guard(0x2u, 0x2u, guarded_f));
        TEST_CHECK(guarded_f.buttons_down == 0x2u);

        // Touch LIFO: inter-frame fast tap (press + lift between two frames) is never dropped!
        RawTouchSample burst[2]{};
        burst[0].sampling_number = 10u;
        burst[0].count = 1u;
        burst[0].contacts[0] = {42, 640.0f, 360.0f};
        burst[1].sampling_number = 11u;
        burst[1].count = 0u;
        InputFrame tf{};
        lc.process_touch_samples(burst, 2u, tf);
        TEST_CHECK(tf.touch_tapped && !tf.touch_down && !tf.touch_just_released);
        TEST_CHECK(std::fabs(tf.touch_x - 640.0f) < 1e-3f && std::fabs(tf.touch_y - 360.0f) < 1e-3f);

        // Multi-finger finger_id stability: palm/second finger at contacts[0] never hijacks active finger!
        RawTouchSample s1{};
        s1.sampling_number = 20u;
        s1.count = 1u;
        s1.contacts[0] = {7, 300.0f, 200.0f};
        tf = {};
        lc.process_touch_samples(&s1, 1u, tf);
        TEST_CHECK(tf.touch_down && tf.touch_just_pressed);
        TEST_CHECK(std::fabs(tf.touch_x - 300.0f) < 1e-3f);

        RawTouchSample s2{};
        s2.sampling_number = 21u;
        s2.count = 2u;
        s2.contacts[0] = {99, 1100.0f, 650.0f}; // interloper finger in slot 0
        s2.contacts[1] = {7, 306.0f, 204.0f};   // tracked finger #7 moved to slot 1
        tf = {};
        lc.process_touch_samples(&s2, 1u, tf);
        TEST_CHECK(tf.touch_down && !tf.touch_just_pressed);
        TEST_CHECK(std::fabs(tf.touch_x - 306.0f) < 1e-3f && std::fabs(tf.touch_y - 204.0f) < 1e-3f);
        TEST_CHECK(std::fabs(tf.touch_dx - 6.0f) < 1e-3f && std::fabs(tf.touch_dy - 4.0f) < 1e-3f);

        // Lifting finger #7 while finger #99 remains down emits release + tap cleanly.
        RawTouchSample s3{};
        s3.sampling_number = 22u;
        s3.count = 1u;
        s3.contacts[0] = {99, 1100.0f, 650.0f};
        tf = {};
        lc.process_touch_samples(&s3, 1u, tf);
        TEST_CHECK(!tf.touch_down && tf.touch_just_released && tf.touch_tapped);
        TEST_CHECK(std::fabs(tf.touch_x - 306.0f) < 1e-3f);

        lc.shutdown();
        TEST_CHECK(!lc.is_initialized());
    }

    // 3. B8: HidTouchScreenLifo pre-launch & focus-regain drain eliminates phantom Frame 1 tap
    {
        AppletLifecycle lc;
        TEST_CHECK(lc.init());
        TEST_CHECK(lc.last_touch_sampling_number() == 0u);

        // Simulate unsorted pre-launch HOME menu icon tap entries lingering in Horizon touch LIFO.
        RawTouchSample home_lifo[3]{};
        home_lifo[0].sampling_number = 498u;
        home_lifo[0].count = 1u;
        home_lifo[0].contacts[0] = {1, 200.0f, 350.0f};
        home_lifo[1].sampling_number = 502u;
        home_lifo[1].count = 0u;
        home_lifo[2].sampling_number = 500u;
        home_lifo[2].count = 1u;
        home_lifo[2].contacts[0] = {1, 201.0f, 351.0f};

        lc.drain_touch_samples(home_lifo, 3u);
        TEST_CHECK(lc.last_touch_sampling_number() == 502u);

        // Replaying the drained HOME LIFO on Frame 1 MUST emit zero phantom tap/press/release.
        InputFrame frame1{};
        lc.process_touch_samples(home_lifo, 3u, frame1);
        TEST_CHECK(!frame1.touch_down && !frame1.touch_just_pressed &&
                   !frame1.touch_just_released && !frame1.touch_tapped);

        // A genuinely newer Frame 2 touch (sn > 502) still registers normally.
        RawTouchSample fresh_tap[2]{};
        fresh_tap[0].sampling_number = 503u;
        fresh_tap[0].count = 1u;
        fresh_tap[0].contacts[0] = {2, 640.0f, 360.0f};
        fresh_tap[1].sampling_number = 504u;
        fresh_tap[1].count = 0u;
        InputFrame frame2{};
        lc.process_touch_samples(fresh_tap, 2u, frame2);
        TEST_CHECK(frame2.touch_tapped && !frame2.touch_down);
        TEST_CHECK(lc.last_touch_sampling_number() == 504u);

        // Mid-drag touch followed by focus-loss/resume drain clears active finger & advances watermark.
        RawTouchSample drag_start{};
        drag_start.sampling_number = 510u;
        drag_start.count = 1u;
        drag_start.contacts[0] = {5, 100.0f, 120.0f};
        InputFrame frame3{};
        lc.process_touch_samples(&drag_start, 1u, frame3);
        TEST_CHECK(frame3.touch_down && frame3.touch_just_pressed);

        RawTouchSample bg_stale[2]{};
        bg_stale[0].sampling_number = 515u;
        bg_stale[0].count = 1u;
        bg_stale[0].contacts[0] = {9, 900.0f, 500.0f};
        bg_stale[1].sampling_number = 516u;
        bg_stale[1].count = 0u;
        lc.drain_touch_samples(bg_stale, 2u);
        TEST_CHECK(lc.last_touch_sampling_number() == 516u);

        InputFrame frame4{};
        lc.process_touch_samples(bg_stale, 2u, frame4);
        TEST_CHECK(!frame4.touch_down && !frame4.touch_just_pressed &&
                   !frame4.touch_just_released && !frame4.touch_tapped);

        lc.shutdown();
    }

    std::printf("[TEST] AudrenMixer 50-ch pooling + Voice/SE isolation + AppletLifecycle B8 touch drain PASS\n");
}

void test_audio_b11b_pcm16_stream_and_se_lru_cache() {
    using namespace winter::audio;

    static_assert(AudrenMixer::kMaxCachedSePcmBytes == 384u * 1024u);
    static_assert(AudrenMixer::kMaxSePcmCacheBytes == 6u * 1024u * 1024u);
    static_assert(AudrenMixer::kMaxSePcmCacheEntries == 64u);

    // 1. AudioStream::open_pcm16 validation + independent concurrent readers over one shared Pcm16Buffer
    {
        TEST_CHECK(AudioStream::open_pcm16(nullptr) == nullptr);
        auto bad = std::make_shared<Pcm16Buffer>();
        TEST_CHECK(AudioStream::open_pcm16(bad) == nullptr); // empty
        bad->sample_rate = 44100;
        bad->channels = 2;
        bad->samples = {1, 2, 3}; // odd stereo sample count
        TEST_CHECK(AudioStream::open_pcm16(bad) == nullptr);

        auto shared_pcm = std::make_shared<Pcm16Buffer>();
        shared_pcm->sample_rate = 22050;
        shared_pcm->channels = 1;
        shared_pcm->samples.resize(2205u); // 100 ms mono
        for (std::size_t i = 0u; i < shared_pcm->samples.size(); ++i) {
            shared_pcm->samples[i] = static_cast<std::int16_t>(i & 0x7FFFu);
        }
        TEST_CHECK(shared_pcm->frame_count() == 2205u);
        TEST_CHECK(shared_pcm->byte_size() == 2205u * 2u);

        auto s1 = AudioStream::open_pcm16(shared_pcm);
        auto s2 = AudioStream::open_pcm16(shared_pcm);
        TEST_CHECK(s1 && s2);
        TEST_CHECK(s1->codec() == AudioCodec::Pcm16 && s1->sample_rate() == 22050 &&
                   s1->channels() == 1 && s1->total_frames() == 2205 && s1->total_time_ms() == 100);
        TEST_CHECK(s1->loop_start_frame() == -1 && s1->loop_end_frame() == -1);

        std::vector<std::int16_t> b1(500u, 0);
        std::vector<std::int16_t> b2(500u, 0);
        TEST_CHECK(s1->read_frames(b1.data(), 500u) == 500u);
        TEST_CHECK(s1->current_frame() == 500 && s2->current_frame() == 0);
        TEST_CHECK(s2->seek_frame(1000) && s2->current_frame() == 1000);
        TEST_CHECK(s2->read_frames(b2.data(), 500u) == 500u);
        TEST_CHECK(b1[0] == 0 && b1[499] == 499);
        TEST_CHECK(b2[0] == 1000 && b2[499] == 1499);
        TEST_CHECK(s1->rewind() && s1->current_frame() == 0);
    }

    // 2. AudrenMixer Core-2 short-SE PCM16 LRU hit, concurrent playback, >384 KiB & loop bypass,
    //    64-entry & 6 MiB LRU eviction, and zero-leak teardown
    {
        AudrenMixer mixer;
        TEST_CHECK(mixer.init());
        mixer.set_master_volumes(100, 100, 100);
        TEST_CHECK(mixer.se_cache_hits() == 0u && mixer.se_cache_misses() == 0u &&
                   mixer.se_cache_entries() == 0u && mixer.se_cache_bytes() == 0u);

        // 2a. Short Ogg Vorbis SE (0.25s 22050 Hz stereo = ~22 KiB PCM16 <= 384 KiB)
        const auto ogg_bytes = fixture_bytes(kSineOggStereo22k);
        std::atomic<int> ogg_factory_calls{0};
        auto ogg_factory = [&]() -> std::unique_ptr<AudioStream> {
            ogg_factory_calls.fetch_add(1, std::memory_order_relaxed);
            return AudioStream::open_memory(std::vector<std::uint8_t>(ogg_bytes), "se/confirm.ogg");
        };

        // 1st play misses cache, decodes Vorbis once on Core 2, and inserts into LRU cache.
        mixer.play_stream(0, ogg_factory, "se/confirm", ChannelBus::Se, 0, 0, 0, 0.80f, 0, 1.0f, -0.5f);
        mixer.flush_pending_for_test();
        TEST_CHECK(ogg_factory_calls.load() == 1);
        TEST_CHECK(mixer.se_cache_misses() == 1u && mixer.se_cache_hits() == 0u);
        TEST_CHECK(mixer.se_cache_entries() == 1u && mixer.se_cache_bytes() > 0u &&
                   mixer.se_cache_bytes() <= AudrenMixer::kMaxCachedSePcmBytes);
        TEST_CHECK(mixer.is_channel_active(0));

        // Overlapping / concurrent playback of SAME cached SE across 4 channels with distinct
        // pitch, pan, and volume MUST bypass factory (0 extra Vorbis opens) and stay independent!
        mixer.play_stream(1, ogg_factory, "se/confirm", ChannelBus::Se, 0, 0, 0, 0.60f, 0, 1.25f, 0.5f);
        mixer.play_stream(2, ogg_factory, "se/confirm", ChannelBus::Se, 0, 0, 0, 0.40f, 0, 0.75f, 0.0f);
        mixer.play_stream(3, ogg_factory, "se/confirm", ChannelBus::Se, 0, 0, 0, 1.00f, 50, 1.50f, -1.0f);
        mixer.play_stream(4, ogg_factory, "se/confirm", ChannelBus::Se, 0, 0, 0, 0.90f, 100, 1.00f, 1.0f);
        mixer.flush_pending_for_test();
        TEST_CHECK(ogg_factory_calls.load() == 1); // Still 1! 4/4 hit Core-2 PCM16 cache!
        TEST_CHECK(mixer.se_cache_hits() == 4u && mixer.se_cache_misses() == 1u);
        TEST_CHECK(mixer.is_channel_active(1) && mixer.is_channel_active(2) &&
                   mixer.is_channel_active(3) && mixer.is_channel_active(4));
        TEST_CHECK(std::fabs(mixer.channel_effective_volume(1) - 0.60f) < 1e-4f);
        TEST_CHECK(std::fabs(mixer.channel_pitch(1) - 1.25f) < 1e-4f);
        TEST_CHECK(std::fabs(mixer.channel_pan(1) - 0.5f) < 1e-4f);
        TEST_CHECK(std::fabs(mixer.channel_pitch(3) - 1.50f) < 1e-4f);
        TEST_CHECK(std::fabs(mixer.channel_pan(3) - (-1.0f)) < 1e-4f);

        // 2b. Loop bypass: looping SE (!= one-shot) MUST bypass cache every time.
        std::atomic<int> loop_factory_calls{0};
        auto loop_factory = [&]() -> std::unique_ptr<AudioStream> {
            loop_factory_calls.fetch_add(1, std::memory_order_relaxed);
            return AudioStream::open_memory(std::vector<std::uint8_t>(ogg_bytes), "se/loop.ogg");
        };
        const std::size_t entries_before_loop = mixer.se_cache_entries();
        mixer.play_stream(5, loop_factory, "se/loop_inf", ChannelBus::Se, -1, 0, 0, 1.0f, 0, 1.0f, 0.0f);
        mixer.play_stream(6, loop_factory, "se/loop_inf", ChannelBus::Se, 2, 0, 0, 1.0f, 0, 1.0f, 0.0f);
        mixer.flush_pending_for_test();
        TEST_CHECK(loop_factory_calls.load() == 2);
        TEST_CHECK(mixer.se_cache_entries() == entries_before_loop);
        TEST_CHECK(mixer.se_cache_bypassed() >= 2u);

        // 2c. >384 KiB bypass: 44100 Hz stereo 2.5 s = 441,000 B (> 393,216 B cap)
        const auto big_wav = make_wav_pcm16_ramp(44100, 2, 44100u * 2u + 22050u);
        std::atomic<int> big_factory_calls{0};
        auto big_factory = [&]() -> std::unique_ptr<AudioStream> {
            big_factory_calls.fetch_add(1, std::memory_order_relaxed);
            return AudioStream::open_memory(std::vector<std::uint8_t>(big_wav), "se/long.wav");
        };
        const std::uint64_t bypassed_before_big = mixer.se_cache_bypassed();
        mixer.play_stream(7, big_factory, "se/long", ChannelBus::Se, 0, 0, 0, 1.0f, 0, 1.0f, 0.0f);
        mixer.flush_pending_for_test();
        mixer.play_stream(7, big_factory, "se/long", ChannelBus::Se, 0, 0, 0, 1.0f, 0, 1.0f, 0.0f);
        mixer.flush_pending_for_test();
        TEST_CHECK(big_factory_calls.load() == 2);
        TEST_CHECK(mixer.se_cache_bypassed() == bypassed_before_big + 2u);
        TEST_CHECK(mixer.se_cache_entries() == entries_before_loop);

        // 2d. 64-entry LRU eviction cap: keep "se/confirm" hot while inserting 68 distinct tiny SEs
        const auto tiny_wav = make_wav_pcm16_ramp(22050, 1, 2048u); // 4 KiB mono PCM16
        for (int i = 0; i < 68; ++i) {
            if (i == 32) {
                // Touch "se/confirm" mid-way so it stays MRU and survives 64-entry eviction!
                mixer.play_stream(8, ogg_factory, "se/confirm", ChannelBus::Se, 0, 0, 0, 1.0f, 0, 1.0f, 0.0f);
                mixer.flush_pending_for_test();
            }
            const std::string key = "se/tiny_" + std::to_string(i);
            mixer.play_stream(9, [tiny_wav, key]() {
                return AudioStream::open_memory(std::vector<std::uint8_t>(tiny_wav), key);
            }, key, ChannelBus::Se, 0, 0, 0, 1.0f, 0, 1.0f, 0.0f);
            mixer.flush_pending_for_test();
        }
        TEST_CHECK(mixer.se_cache_entries() <= AudrenMixer::kMaxSePcmCacheEntries);
        TEST_CHECK(mixer.se_cache_evictions() >= 5u);

        // "se/confirm" survived because it was touched at i==32 (still 1 factory call!)
        mixer.play_stream(8, ogg_factory, "se/confirm", ChannelBus::Se, 0, 0, 0, 1.0f, 0, 1.0f, 0.0f);
        mixer.flush_pending_for_test();
        TEST_CHECK(ogg_factory_calls.load() == 1);

        // "se/tiny_0" was LRU and evicted -> factory runs again on replay
        std::atomic<int> tiny0_calls{0};
        mixer.play_stream(9, [&]() {
            tiny0_calls.fetch_add(1, std::memory_order_relaxed);
            return AudioStream::open_memory(std::vector<std::uint8_t>(tiny_wav), "se/tiny_0");
        }, "se/tiny_0", ChannelBus::Se, 0, 0, 0, 1.0f, 0, 1.0f, 0.0f);
        mixer.flush_pending_for_test();
        TEST_CHECK(tiny0_calls.load() == 1);

        // 2e. 6 MiB byte budget cap: insert 20 distinct 360 KiB SEs (7.2 MiB total) while "se/confirm"
        //     is still actively playing on channels 1..4 (shared_ptr keeps playing voices alive!).
        const auto med_wav = make_wav_pcm16_ramp(48000, 2, 92160u); // 360 KiB stereo PCM16 (<= 384 KiB)
        for (int i = 0; i < 20; ++i) {
            const std::string key = "se/med_" + std::to_string(i);
            mixer.play_stream(10, [med_wav, key]() {
                return AudioStream::open_memory(std::vector<std::uint8_t>(med_wav), key);
            }, key, ChannelBus::Se, 0, 0, 0, 1.0f, 0, 1.0f, 0.0f);
            mixer.flush_pending_for_test();
            TEST_CHECK(mixer.se_cache_bytes() <= AudrenMixer::kMaxSePcmCacheBytes);
            TEST_CHECK(mixer.se_cache_entries() <= AudrenMixer::kMaxSePcmCacheEntries);
        }
        TEST_CHECK(mixer.is_channel_active(1) && mixer.is_channel_active(2));

        // 2f. Explicit clear_se_cache() + clean shutdown (0 LSan leaks)
        mixer.clear_se_cache();
        mixer.flush_pending_for_test();
        TEST_CHECK(mixer.se_cache_entries() == 0u && mixer.se_cache_bytes() == 0u);

        mixer.stop_all();
        mixer.flush_pending_for_test();
        mixer.shutdown();
        TEST_CHECK(mixer.se_cache_entries() == 0u && mixer.se_cache_bytes() == 0u);
    }

    std::printf("[TEST] B11b Core-2 short-SE PCM16 LRU cache (hit/concurrent/bypass/64-entry/6MiB eviction/0-leak) PASS\n");
}


void test_adaptive_upload_chunk_rows() {
    using namespace winter::rhi;

    // Exact adaptive formula: max_rows = clamp(staging_budget / (row_bytes * 2), 1, kMaxUploadChunkRows).
    constexpr std::size_t kFullBeginBudget =
        Deko3dBackend::kFullDynBytes -
        (Deko3dBackend::kFullMeshReserveBytes + Deko3dBackend::kMidFrameUploadReserveBytes);
    constexpr std::size_t kFullMidBudget =
        Deko3dBackend::kFullDynBytes - Deko3dBackend::kFullMeshReserveBytes;
    constexpr std::size_t kAppletBeginBudget =
        Deko3dBackend::kAppletDynBytes -
        (Deko3dBackend::kAppletMeshReserveBytes + Deko3dBackend::kMidFrameUploadReserveBytes);
    constexpr std::size_t kAppletMidBudget =
        Deko3dBackend::kAppletDynBytes - Deko3dBackend::kAppletMeshReserveBytes;

    // Parallax_01c (2493x2600 RGBA8, row_bytes = 9972) and Desert2 (3326x700 RGBA8, row_bytes = 13304)
    constexpr std::size_t kParallaxRow = 2493u * 4u;
    constexpr std::size_t kDesertRow = 3326u * 4u;
    static_assert(Deko3dBackend::kMaxUploadChunkRows == 2048u);
    static_assert(Deko3dBackend::compute_adaptive_chunk_rows(24u * 1024u * 1024u - 768u * 1024u, kParallaxRow) == 1222u);
    static_assert(Deko3dBackend::compute_adaptive_chunk_rows(kFullBeginBudget, kParallaxRow) == 1143u);
    static_assert(Deko3dBackend::compute_adaptive_chunk_rows(kFullBeginBudget, kDesertRow) == 857u);
    static_assert(Deko3dBackend::compute_adaptive_chunk_rows(kAppletBeginBudget, kParallaxRow) == 170u);
    static_assert(Deko3dBackend::compute_adaptive_chunk_rows(kAppletBeginBudget, kDesertRow) == 128u);
    // Small row width clamps to kMaxUploadChunkRows; tiny budget clamps to 1 row (never 0).
    static_assert(Deko3dBackend::compute_adaptive_chunk_rows(kAppletBeginBudget, 32u) ==
                  Deko3dBackend::kMaxUploadChunkRows);
    static_assert(Deko3dBackend::compute_adaptive_chunk_rows(1024u, 65536u) == 1u);
    static_assert(Deko3dBackend::compute_adaptive_chunk_rows(kFullBeginBudget, 0u) == 1u);

    auto run_oversize_upload_case = [&](bool full_ram_mode) {
        Deko3dBackend gpu;
        std::string err;
        TEST_CHECK(gpu.init("", 1280, 720, full_ram_mode, err));

        const std::size_t mid_budget = full_ram_mode ? kFullMidBudget : kAppletMidBudget;
        const std::uint32_t expected_max_parallax =
            Deko3dBackend::compute_adaptive_chunk_rows(mid_budget, kParallaxRow);

        const TextureHandle parallax =
            gpu.create_texture(2493, 2600, TextureFormat::RGBA8, nullptr, /*dynamic_lru=*/true);
        const TextureHandle desert =
            gpu.create_texture(3326, 700, TextureFormat::RGBA8, nullptr, /*dynamic_lru=*/true);
        TEST_CHECK(parallax != 0u && desert != 0u);
        TEST_CHECK(!gpu.is_texture_gpu_ready(parallax));
        TEST_CHECK(!gpu.is_texture_gpu_ready(desert));

        // Frame 1: queue a mid-frame 32x32 R8 glyph while Parallax_01c + Desert2 are pending.
        // Adaptive chunking guarantees staging headroom remains so the glyph uploads same-frame!
        TEST_CHECK(gpu.begin_frame(Color4::rgba(0, 0, 0, 255)));
        const std::vector<std::uint8_t> glyph_px(32u * 32u, 255u);
        const TextureHandle glyph =
            gpu.create_texture(32, 32, TextureFormat::R8, glyph_px.data(), /*dynamic_lru=*/false);
        TEST_CHECK(glyph != 0u);
        gpu.draw_quad(RectF{8, 8, 32, 32}, RectF{0, 0, 1, 1}, glyph,
                      Color4::rgba(255, 255, 255, 255), true);
        gpu.end_frame();
        TEST_CHECK(gpu.is_texture_gpu_ready(glyph));
        TEST_CHECK(gpu.missing_texture_draw_count() == 0u);

        int frames = 1;
        while (gpu.pending_upload_count() > 0u && frames < 40) {
            TEST_CHECK(gpu.begin_frame(Color4::rgba(0, 0, 0, 255)));
            gpu.end_frame();
            ++frames;
        }
        TEST_CHECK(gpu.pending_upload_count() == 0u);
        TEST_CHECK(gpu.is_texture_gpu_ready(parallax));
        TEST_CHECK(gpu.is_texture_gpu_ready(desert));
        TEST_CHECK(gpu.max_upload_chunk_rows() > 0u &&
                   gpu.max_upload_chunk_rows() <= expected_max_parallax);
        const std::uint64_t expected_bytes =
            2493ULL * 2600ULL * 4ULL + 3326ULL * 700ULL * 4ULL + glyph_px.size();
        TEST_CHECK(gpu.total_uploaded_bytes() == expected_bytes);

        if (!full_ram_mode) {
            // Applet mode: 3326x700 strided subrect exceeds adaptive_max_rows (137), so
            // update_texture_subrect_strided MUST fall back to chunked queue instead of direct push.
            std::vector<std::uint8_t> desert_row_patch(3326u * 700u * 4u, 0x5Au);
            TEST_CHECK(gpu.begin_frame(Color4::rgba(0, 0, 0, 255)));
            const std::uint64_t direct_before = gpu.direct_subrect_uploads();
            gpu.update_texture_subrect_strided(desert, 0, 0, 3326, 700,
                                               desert_row_patch.data(), kDesertRow);
            TEST_CHECK(gpu.direct_subrect_uploads() == direct_before);
            TEST_CHECK(gpu.pending_upload_count() == 1u);
            gpu.end_frame();
            int drain_frames = 0;
            while (gpu.pending_upload_count() > 0u && drain_frames < 20) {
                TEST_CHECK(gpu.begin_frame(Color4::rgba(0, 0, 0, 255)));
                gpu.end_frame();
                ++drain_frames;
            }
            TEST_CHECK(gpu.pending_upload_count() == 0u);
        }

        gpu.destroy_texture(glyph);
        gpu.destroy_texture(desert);
        gpu.destroy_texture(parallax);
        gpu.wait_idle();
        TEST_CHECK(gpu.live_textures() == 0u);
        TEST_CHECK(gpu.retired_textures() == 0u);
        TEST_CHECK(gpu.dynamic_vram_bytes() == 0u);
        gpu.shutdown();
    };

    run_oversize_upload_case(/*full_ram_mode=*/true);
    run_oversize_upload_case(/*full_ram_mode=*/false);
    std::printf("[TEST] Deko3dBackend adaptive chunk-row uploads (2493x2600 Parallax_01c + 3326x700 Desert2, Full-RAM & Applet) PASS\n");
}

void test_one_gob_tile_fix_h_le_8() {
    using namespace winter::rhi;

    static_assert(!Deko3dBackend::needs_one_gob_tile_fix(-1));
    static_assert(!Deko3dBackend::needs_one_gob_tile_fix(0));
    static_assert(Deko3dBackend::needs_one_gob_tile_fix(1));
    static_assert(Deko3dBackend::needs_one_gob_tile_fix(2));
    static_assert(Deko3dBackend::needs_one_gob_tile_fix(5));
    static_assert(Deko3dBackend::needs_one_gob_tile_fix(6));
    static_assert(Deko3dBackend::needs_one_gob_tile_fix(7));
    static_assert(Deko3dBackend::needs_one_gob_tile_fix(8));
    static_assert(!Deko3dBackend::needs_one_gob_tile_fix(9));
    static_assert(!Deko3dBackend::needs_one_gob_tile_fix(16));
    static_assert(!Deko3dBackend::needs_one_gob_tile_fix(400));

    Deko3dBackend gpu;
    std::string err;
    TEST_CHECK(gpu.init("", 1280, 720, /*full_ram_mode=*/true, err));
    TEST_CHECK(!gpu.uses_one_gob_tile_fix(0u));

    const std::vector<std::uint8_t> bar_px(470u * 9u * 4u, 0xCCu);
    const std::vector<std::uint8_t> r8_px(64u * 8u, 0xAAu);

    const TextureHandle t_h1 = gpu.create_texture(64, 1, TextureFormat::RGBA8, bar_px.data(), true);
    const TextureHandle t_h6 = gpu.create_texture(256, 6, TextureFormat::RGBA8, bar_px.data(), true);
    const TextureHandle t_h7 = gpu.create_texture(128, 7, TextureFormat::RGBA8, bar_px.data(), true);
    const TextureHandle t_h8 = gpu.create_texture(470, 8, TextureFormat::RGBA8, bar_px.data(), true);
    const TextureHandle t_r8 = gpu.create_texture(64, 8, TextureFormat::R8, r8_px.data(), false);
    const TextureHandle t_h9 = gpu.create_texture(470, 9, TextureFormat::RGBA8, bar_px.data(), true);
    const TextureHandle rt_h8 = gpu.create_render_target(128, 8, false);
    const TextureHandle rt_h9 = gpu.create_render_target(128, 9, false);

    TEST_CHECK(t_h1 && t_h6 && t_h7 && t_h8 && t_r8 && t_h9 && rt_h8 && rt_h9);
    TEST_CHECK(gpu.uses_one_gob_tile_fix(t_h1));
    TEST_CHECK(gpu.uses_one_gob_tile_fix(t_h6));
    TEST_CHECK(gpu.uses_one_gob_tile_fix(t_h7));
    TEST_CHECK(gpu.uses_one_gob_tile_fix(t_h8));
    TEST_CHECK(gpu.uses_one_gob_tile_fix(t_r8));
    TEST_CHECK(!gpu.uses_one_gob_tile_fix(t_h9));
    TEST_CHECK(gpu.uses_one_gob_tile_fix(rt_h8));
    TEST_CHECK(!gpu.uses_one_gob_tile_fix(rt_h9));

    TEST_CHECK(gpu.begin_frame(Color4::rgba(0, 0, 0, 255)));
    for (TextureHandle h : {t_h1, t_h6, t_h7, t_h8, t_h9}) {
        gpu.draw_quad(RectF{0, 0, 64, 8}, RectF{0, 0, 1, 1}, h,
                      Color4::rgba(255, 255, 255, 255), false);
    }
    gpu.end_frame();
    TEST_CHECK(gpu.pending_upload_count() == 0u);
    TEST_CHECK(gpu.missing_texture_draw_count() == 0u);

    for (TextureHandle h : {t_h1, t_h6, t_h7, t_h8, t_r8, t_h9, rt_h8, rt_h9}) {
        gpu.destroy_texture(h);
    }
    TEST_CHECK(!gpu.uses_one_gob_tile_fix(t_h8));
    gpu.wait_idle();
    TEST_CHECK(gpu.live_textures() == 0u);
    gpu.shutdown();
    std::printf("[TEST] Deko3dBackend h <= 8 DkTileSize_OneGob tile-layout fix PASS\n");
}

void test_wave11_rhi_hardening() {
    using namespace winter::rhi;

    // A1: GM20B non-coherent L2 + Full barrier contract flags
    static_assert(Deko3dBackend::kCpuWrittenBlocksUseGpuUncached);
    static_assert(Deko3dBackend::kDescriptorBarrierInvalidatesL2AndShader);
    static_assert(Deko3dBackend::kUploadBarrierInvalidatesL2AndShader);

    // A4b: MvBlend premultiplied fixed-function blend factors (Add fixed from One/DstAlpha -> One/One)
    static_assert(Deko3dBackend::kMvAddUsesOneOne);
    static_assert(Deko3dBackend::mv_blend_factors(MvBlend::Normal) ==
                  Deko3dBackend::MvBlendFactors{Deko3dBackend::BlendFactorTag::One,
                                                Deko3dBackend::BlendFactorTag::InvSrcAlpha,
                                                Deko3dBackend::BlendFactorTag::One,
                                                Deko3dBackend::BlendFactorTag::InvSrcAlpha});
    static_assert(Deko3dBackend::mv_blend_factors(MvBlend::Add) ==
                  Deko3dBackend::MvBlendFactors{Deko3dBackend::BlendFactorTag::One,
                                                Deko3dBackend::BlendFactorTag::One,
                                                Deko3dBackend::BlendFactorTag::One,
                                                Deko3dBackend::BlendFactorTag::One});
    static_assert(Deko3dBackend::mv_blend_factors(MvBlend::Multiply) ==
                  Deko3dBackend::MvBlendFactors{Deko3dBackend::BlendFactorTag::DstColor,
                                                Deko3dBackend::BlendFactorTag::InvSrcAlpha,
                                                Deko3dBackend::BlendFactorTag::DstAlpha,
                                                Deko3dBackend::BlendFactorTag::InvSrcAlpha});
    static_assert(Deko3dBackend::mv_blend_factors(MvBlend::Screen) ==
                  Deko3dBackend::MvBlendFactors{Deko3dBackend::BlendFactorTag::One,
                                                Deko3dBackend::BlendFactorTag::InvSrcColor,
                                                Deko3dBackend::BlendFactorTag::One,
                                                Deko3dBackend::BlendFactorTag::InvSrcAlpha});

    // A3: Full-RAM 2 MiB mesh reserve vs Applet 512 KiB mesh reserve, multi-chunk Frame-0 direct upload,
    //     draw_quad contiguity guard, and A2 same-frame CopyBufferToImage WAW barrier.
    {
        Deko3dBackend gpu;
        std::string err;
        TEST_CHECK(gpu.init("", 1280, 720, /*full_ram_mode=*/true, err));
        TEST_CHECK(gpu.mesh_reserve_bytes() == 2u * 1024u * 1024u);
        TEST_CHECK(gpu.mesh_reserve_bytes() == Deko3dBackend::kFullMeshReserveBytes);
        TEST_CHECK(gpu.same_frame_copy_barriers() == 0u);

        // A2a: FontAtlas pattern 1 — create_texture(1024x1024 R8, zero_fill=true) before Frame 1,
        //      uploads zero-fill in begin_frame(), then direct subrect in Frame 1 MUST emit WAW barrier.
        const TextureHandle page0 =
            gpu.create_texture(1024, 1024, TextureFormat::R8, nullptr, /*dynamic_lru=*/false);
        TEST_CHECK(page0 != 0u);
        TEST_CHECK(gpu.pending_upload_count() == 1u);

        TEST_CHECK(gpu.begin_frame(Color4::rgba(0, 0, 0, 255)));
        TEST_CHECK(gpu.pending_upload_count() == 0u);
        TEST_CHECK(gpu.is_texture_gpu_ready(page0));
        TEST_CHECK(gpu.same_frame_copy_barriers() == 0u);

        const std::vector<std::uint8_t> glyph(16u * 16u, 0xFFu);
        gpu.update_texture_subrect(page0, 2, 2, 16, 16, glyph.data());
        TEST_CHECK(gpu.direct_subrect_uploads() == 1u);
        TEST_CHECK(gpu.same_frame_copy_barriers() == 1u); // Serialized after same-frame zero_fill!

        // Second glyph in same frame into same page0 also serializes (shared 64B GOB safety).
        gpu.update_texture_subrect(page0, 20, 2, 16, 16, glyph.data());
        TEST_CHECK(gpu.direct_subrect_uploads() == 2u);
        TEST_CHECK(gpu.same_frame_copy_barriers() == 2u);

        // Independent texture uploaded ONCE in Frame 1 does NOT trigger a same-frame WAW barrier.
        const std::vector<std::uint8_t> icon(32u * 32u * 4u, 0xAAu);
        const TextureHandle other = gpu.create_texture(
            32, 32, TextureFormat::RGBA8, icon.data(), /*dynamic_lru=*/true,
            /*allow_direct_upload=*/true);
        TEST_CHECK(other != 0u && gpu.is_texture_gpu_ready(other));
        TEST_CHECK(gpu.same_frame_copy_barriers() == 2u);
        gpu.end_frame();

        // Next frame: first subrect on page0 has last_copy_frame != frame_index_ -> 0 extra barriers.
        TEST_CHECK(gpu.begin_frame(Color4::rgba(0, 0, 0, 255)));
        gpu.update_texture_subrect(page0, 40, 2, 16, 16, glyph.data());
        TEST_CHECK(gpu.same_frame_copy_barriers() == 2u);

        // A2b: FontAtlas pattern 2 — mid-frame page creation (zero_fill=true) + immediate subrect
        //      in SAME frame both flush via record_pending_uploads -> MUST emit WAW barrier between them!
        const TextureHandle page1 =
            gpu.create_texture(1024, 1024, TextureFormat::R8, nullptr, /*dynamic_lru=*/false);
        TEST_CHECK(page1 != 0u);
        gpu.update_texture_subrect(page1, 2, 2, 16, 16, glyph.data());
        TEST_CHECK(gpu.pending_upload_count() == 2u);
        gpu.end_frame();
        TEST_CHECK(gpu.pending_upload_count() == 0u);
        TEST_CHECK(gpu.is_texture_gpu_ready(page1));
        TEST_CHECK(gpu.same_frame_copy_barriers() == 3u);

        // A3a: Multi-chunk direct upload for tall texture (firework.png 960x2688 = 9.84 MiB) in Full-RAM
        //      uploads in Frame 0 as 2 chunks (2048 + 640 <= kMaxUploadChunkRows) and is gpu_ready immediately!
        const std::vector<std::uint8_t> fw_px(960u * 2688u * 4u, 0x55u);
        TEST_CHECK(gpu.begin_frame(Color4::rgba(0, 0, 0, 255)));
        const std::uint64_t chunks_before = gpu.total_uploaded_chunks();
        const std::uint64_t direct_create_before = gpu.direct_create_uploads();
        const std::uint64_t waw_before = gpu.same_frame_copy_barriers();
        const TextureHandle fw = gpu.create_texture(
            960, 2688, TextureFormat::RGBA8, fw_px.data(), /*dynamic_lru=*/true,
            /*allow_direct_upload=*/true);
        TEST_CHECK(fw != 0u);
        TEST_CHECK(gpu.is_texture_gpu_ready(fw));
        TEST_CHECK(gpu.pending_upload_count() == 0u);
        TEST_CHECK(gpu.direct_create_uploads() == direct_create_before + 1u);
        TEST_CHECK(gpu.total_uploaded_chunks() == chunks_before + 2u); // 2048 + 640 rows
        TEST_CHECK(gpu.max_upload_chunk_rows() <= Deko3dBackend::kMaxUploadChunkRows);
        TEST_CHECK(gpu.same_frame_copy_barriers() == waw_before + 1u); // serialized between chunks!
        gpu.draw_quad(RectF{0, 0, 192, 192}, RectF{0, 0, 1, 1}, fw,
                      Color4::rgba(255, 255, 255, 255), false, SamplerFilter::Linear);
        gpu.end_frame();
        TEST_CHECK(gpu.skipped_unready_texture_draws() == 0u);

        // A3b: Huge texture exceeding remaining Full-RAM staging (Parallax_01c 2493x2600 = 24.73 MiB)
        //      cleanly stays on deferred chunked path.
        const std::vector<std::uint8_t> parallax_px(2493u * 2600u * 4u, 0x33u);
        TEST_CHECK(gpu.begin_frame(Color4::rgba(0, 0, 0, 255)));
        const TextureHandle parallax = gpu.create_texture(
            2493, 2600, TextureFormat::RGBA8, parallax_px.data(), /*dynamic_lru=*/true,
            /*allow_direct_upload=*/true);
        TEST_CHECK(parallax != 0u);
        TEST_CHECK(!gpu.is_texture_gpu_ready(parallax));
        TEST_CHECK(gpu.pending_upload_count() == 1u);
        gpu.end_frame();
        int drain = 0;
        while (gpu.pending_upload_count() > 0u && drain < 20) {
            TEST_CHECK(gpu.begin_frame(Color4::rgba(0, 0, 0, 255)));
            gpu.end_frame();
            ++drain;
        }
        TEST_CHECK(gpu.pending_upload_count() == 0u && gpu.is_texture_gpu_ready(parallax));

        // A3c: draw_quad batch merge & index contiguity guard
        TEST_CHECK(gpu.begin_frame(Color4::rgba(0, 0, 0, 255)));
        const std::uint64_t lin_before = gpu.linear_draw_count();
        gpu.draw_quad(RectF{0, 0, 16, 16}, RectF{0, 0, 1, 1}, other,
                      Color4::rgba(255, 255, 255, 255), false, SamplerFilter::Linear);
        gpu.draw_quad(RectF{16, 0, 16, 16}, RectF{0, 0, 1, 1}, other,
                      Color4::rgba(255, 255, 255, 255), false, SamplerFilter::Linear);
        // Interleave an MvQuad (breaks batch and advances index buffer)
        MvQuadParams mq{};
        mq.tex = other;
        mq.filter = SamplerFilter::Nearest;
        mq.pos_xy[2] = 16.0f; mq.pos_xy[4] = 16.0f; mq.pos_xy[5] = 16.0f; mq.pos_xy[7] = 16.0f;
        mq.uv_xy[2] = 1.0f;   mq.uv_xy[4] = 1.0f;   mq.uv_xy[5] = 1.0f;   mq.uv_xy[7] = 1.0f;
        gpu.draw_mv_quad(mq);
        gpu.draw_quad(RectF{32, 0, 16, 16}, RectF{0, 0, 1, 1}, other,
                      Color4::rgba(255, 255, 255, 255), false, SamplerFilter::Linear);
        gpu.end_frame();
        TEST_CHECK(gpu.linear_draw_count() == lin_before + 2u); // 2 merged + 1 separate batch

        gpu.destroy_texture(page0);
        gpu.destroy_texture(page1);
        gpu.destroy_texture(other);
        gpu.destroy_texture(fw);
        gpu.destroy_texture(parallax);
        gpu.wait_idle();
        TEST_CHECK(gpu.live_textures() == 0u);
        TEST_CHECK(gpu.retired_textures() == 0u);
        gpu.shutdown();
    }

    // A3d: Applet mode keeps 512 KiB mesh reserve and defers 960x2688 (9.84 MiB > 3.5 MiB usable)
    {
        Deko3dBackend gpu;
        std::string err;
        TEST_CHECK(gpu.init("", 1280, 720, /*full_ram_mode=*/false, err));
        TEST_CHECK(gpu.mesh_reserve_bytes() == 512u * 1024u);
        TEST_CHECK(gpu.mesh_reserve_bytes() == Deko3dBackend::kAppletMeshReserveBytes);

        const std::vector<std::uint8_t> fw_px(960u * 2688u * 4u, 0x55u);
        TEST_CHECK(gpu.begin_frame(Color4::rgba(0, 0, 0, 255)));
        const TextureHandle fw = gpu.create_texture(
            960, 2688, TextureFormat::RGBA8, fw_px.data(), /*dynamic_lru=*/true,
            /*allow_direct_upload=*/true);
        TEST_CHECK(fw != 0u);
        TEST_CHECK(!gpu.is_texture_gpu_ready(fw));
        TEST_CHECK(gpu.pending_upload_count() == 1u);
        gpu.end_frame();

        gpu.destroy_texture(fw);
        gpu.wait_idle();
        TEST_CHECK(gpu.live_textures() == 0u);
        gpu.shutdown();
    }

    std::printf("[TEST] Wave 11 RHI hardening (A1 L2/barriers, A2 same-frame WAW, A3 multi-chunk direct + 2MiB reserve, A4b Add=One/One) PASS\n");
}

} // namespace

int main() {
    test_font_atlas_and_shared_fonts();
    test_deko3d_backend_host_mock();
    test_mv_canvas_viewport_and_dual_samplers();
    test_vram_lru_cap();
    test_mv_quad_batch_merging();
    test_adaptive_upload_chunk_rows();
    test_one_gob_tile_fix_h_le_8();
    test_wave11_rhi_hardening();
    test_audio_decoder();
    test_mp3_rejected();
    test_audren_mixer_sample_rates_and_channels();
    test_audren_mixer_and_lifecycle();
    test_audio_b11b_pcm16_stream_and_se_lru_cache();
    std::printf("[TEST] ALL RHI + AUDIO + PLATFORM FOUNDATION TESTS PASSED!\n");
    return 0;
}
