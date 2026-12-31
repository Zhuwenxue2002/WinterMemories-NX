#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>
#include <vector>

namespace winter::audio {

enum class AudioCodec : std::uint8_t {
    Unknown = 0,
    OggVorbis = 1,
    WavPcm = 2,
    Pcm16 = 3,
};

// Shared immutable pre-decoded PCM16 buffer for zero-latency Core-2 short-SE playback.
struct Pcm16Buffer {
    int sample_rate = 44100;
    int channels = 2; // 1 (Mono) or 2 (Stereo)
    std::vector<std::int16_t> samples;

    [[nodiscard]] std::size_t frame_count() const noexcept {
        return (channels > 0) ? (samples.size() / static_cast<std::size_t>(channels)) : 0u;
    }

    [[nodiscard]] std::size_t byte_size() const noexcept {
        return samples.size() * sizeof(std::int16_t);
    }
};

// Abstract seekable byte stream consumed directly by Vorbis `ov_callbacks` (e.g. an
// on-the-fly XOR-decrypting `.rpgmvo` stream) without buffering entire encoded files in RAM. `seek` follows SEEK_SET / SEEK_CUR / SEEK_END semantics.
class IByteStream {
public:
    virtual ~IByteStream() = default;
    virtual std::size_t read(void* dst, std::size_t bytes) = 0;
    virtual bool seek(std::int64_t offset, int whence) = 0;
    virtual std::int64_t tell() const = 0;
    virtual std::int64_t size() const = 0;
};

// Streaming PCM16 audio decoder over an in-memory buffer OR a direct seekable IByteStream.
// - Ogg Vorbis: Tremor (`vorbisidec`) on Switch, `libvorbisfile` on Linux host;
//   streams directly through `ov_callbacks`, recovers gracefully from `OV_HOLE` (-3),
//   and supports sample-accurate `seek_frame` / `seek_ms` for BGM loop points.
// - MP3 is intentionally NOT supported (all 1,262 RPG Maker MV `.rpgmvo` assets are Vorbis OGG;
//   libmpg123 is banned by Gate A / Gate B).
// - WAV: PCM (8/16/24/32-bit), IEEE_FLOAT (fmt_tag=3, 32/64-bit -> PCM16),
//   WAVE_FORMAT_EXTENSIBLE (0xFFFE),
//   and clamps truncated `data` chunk lengths safely to remaining buffer size.
// - All decode/scratch buffers are heap-allocated so worker stack frames stay well below 4 KiB.
class AudioStream {
public:
    AudioStream();
    ~AudioStream();

    AudioStream(const AudioStream&) = delete;
    AudioStream& operator=(const AudioStream&) = delete;

    static std::unique_ptr<AudioStream> open_memory(std::vector<std::uint8_t>&& encoded_bytes,
                                                    std::string_view hint_key = {});
    static std::unique_ptr<AudioStream> open_stream(std::unique_ptr<IByteStream> source,
                                                    std::string_view hint_key = {});
    static std::unique_ptr<AudioStream> open_pcm16(std::shared_ptr<const Pcm16Buffer> pcm);

    AudioCodec codec() const noexcept { return codec_; }
    int sample_rate() const noexcept { return sample_rate_; }
    int channels() const noexcept { return channels_; } // Normalized to 1 (Mono) or 2 (Stereo)
    bool is_pcm16_output() const noexcept { return pcm16_verified_; }

    std::int64_t total_frames() const noexcept;
    std::int64_t current_frame() const noexcept;
    int total_time_ms() const noexcept;
    int position_ms() const noexcept;

    // Sample-accurate loop points parsed from Ogg Vorbis Comments (`LOOPSTART` / `LOOPLENGTH` /
    // `LOOPEND`, trimmed & clamped to `total_frames()`). Returns -1 when absent or invalid.
    std::int64_t loop_start_frame() const noexcept;
    std::int64_t loop_end_frame() const noexcept;

    // Decodes up to `max_frames` PCM16 sample frames (each frame = `channels()` int16_t samples).
    // Returns 0 on EOF.
    std::size_t read_frames(std::int16_t* dst_pcm, std::size_t max_frames);

    // Seeks cleanly to an exact PCM frame or millisecond offset without re-opening the stream.
    bool seek_frame(std::int64_t pcm_frame);
    bool seek_ms(int ms);
    bool rewind();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    AudioCodec codec_ = AudioCodec::Unknown;
    int sample_rate_ = 44100;
    int channels_ = 2;
    bool pcm16_verified_ = true;
};

} // namespace winter::audio
