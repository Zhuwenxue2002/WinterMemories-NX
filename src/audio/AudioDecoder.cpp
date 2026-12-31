#include "audio/AudioDecoder.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#ifdef __SWITCH__
#include <tremor/ivorbisfile.h>
#else
#include <vorbis/vorbisfile.h>
#endif

namespace winter::audio {

namespace {

constexpr int kMaxConsecutiveOvHoles = 16;

inline std::string_view trim_ascii(std::string_view s) noexcept {
    auto is_ws = [](char c) noexcept {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n';
    };
    while (!s.empty() && is_ws(s.front())) s.remove_prefix(1u);
    while (!s.empty() && is_ws(s.back())) s.remove_suffix(1u);
    return s;
}

inline bool iequals_ascii(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0u; i < a.size(); ++i) {
        unsigned char ca = static_cast<unsigned char>(a[i]);
        unsigned char cb = static_cast<unsigned char>(b[i]);
        if (ca >= 'a' && ca <= 'z') ca = static_cast<unsigned char>(ca - 'a' + 'A');
        if (cb >= 'a' && cb <= 'z') cb = static_cast<unsigned char>(cb - 'a' + 'A');
        if (ca != cb) return false;
    }
    return true;
}

inline bool parse_nonneg_i64(std::string_view s, std::int64_t& out) noexcept {
    s = trim_ascii(s);
    if (s.empty()) return false;
    std::uint64_t acc = 0u;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        const std::uint64_t d = static_cast<std::uint64_t>(c - '0');
        if (acc > (static_cast<std::uint64_t>(9223372036854775807LL) - d) / 10u) {
            return false;
        }
        acc = acc * 10u + d;
    }
    out = static_cast<std::int64_t>(acc);
    return true;
}

void parse_ogg_loop_comments(OggVorbis_File& vf, std::int64_t total_frames,
                             std::int64_t& out_start, std::int64_t& out_end) noexcept {
    out_start = -1;
    out_end = -1;
    vorbis_comment* vc = ov_comment(&vf, -1);
    if (!vc || !vc->user_comments || !vc->comment_lengths || vc->comments <= 0) {
        return;
    }

    bool has_start = false;
    bool has_length = false;
    bool has_end = false;
    std::int64_t loop_start = -1;
    std::int64_t loop_length = -1;
    std::int64_t loop_end = -1;

    for (int i = 0; i < vc->comments; ++i) {
        const char* raw = vc->user_comments[i];
        const int len = vc->comment_lengths[i];
        if (!raw || len <= 0) continue;
        const std::string_view entry(raw, static_cast<std::size_t>(len));
        const std::size_t eq = entry.find('=');
        if (eq == std::string_view::npos) continue;
        const std::string_view key = trim_ascii(entry.substr(0u, eq));
        const std::string_view val = trim_ascii(entry.substr(eq + 1u));
        std::int64_t parsed = 0;
        if (!parse_nonneg_i64(val, parsed)) continue;
        if (iequals_ascii(key, "LOOPSTART")) {
            loop_start = parsed;
            has_start = true;
        } else if (iequals_ascii(key, "LOOPLENGTH")) {
            loop_length = parsed;
            has_length = true;
        } else if (iequals_ascii(key, "LOOPEND")) {
            loop_end = parsed;
            has_end = true;
        }
    }

    if (!has_start || loop_start < 0) {
        return;
    }

    std::int64_t resolved_end = -1;
    if (has_length && loop_length > 0) {
        if (loop_start <= (9223372036854775807LL - loop_length)) {
            resolved_end = loop_start + loop_length;
        } else {
            resolved_end = total_frames;
        }
    } else if (has_end && loop_end > loop_start) {
        resolved_end = loop_end;
    } else if (total_frames > loop_start) {
        resolved_end = total_frames;
    }

    if (total_frames > 0 && resolved_end > total_frames) {
        resolved_end = total_frames;
    }
    if (resolved_end > loop_start && (total_frames <= 0 || loop_start < total_frames)) {
        out_start = loop_start;
        out_end = resolved_end;
    }
}

inline std::uint16_t read_le16(const std::uint8_t* p) noexcept {
    return static_cast<std::uint16_t>(p[0]) |
           static_cast<std::uint16_t>(static_cast<std::uint16_t>(p[1]) << 8);
}

inline std::uint32_t read_le32(const std::uint8_t* p) noexcept {
    return static_cast<std::uint32_t>(p[0]) |
           (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) |
           (static_cast<std::uint32_t>(p[3]) << 24);
}

inline std::uint64_t read_le64(const std::uint8_t* p) noexcept {
    return static_cast<std::uint64_t>(read_le32(p)) |
           (static_cast<std::uint64_t>(read_le32(p + 4u)) << 32);
}

inline std::int16_t float_to_pcm16(float v) noexcept {
    if (!std::isfinite(v)) return 0;
    const float clamped = std::clamp(v, -1.0f, 1.0f);
    const long scaled = std::lround(clamped * 32767.0f);
    return static_cast<std::int16_t>(std::clamp<long>(scaled, -32768L, 32767L));
}

inline std::int16_t double_to_pcm16(double v) noexcept {
    if (!std::isfinite(v)) return 0;
    const double clamped = std::clamp(v, -1.0, 1.0);
    const long scaled = std::lround(clamped * 32767.0);
    return static_cast<std::int16_t>(std::clamp<long>(scaled, -32768L, 32767L));
}

bool is_ksdataformat_tail(const std::uint8_t* guid16) noexcept {
    // Standard Microsoft WAVEFORMATEXTENSIBLE base GUID tail bytes [4..15]:
    // 0000-0010-8000-00AA00389B71
    static constexpr std::uint8_t kTail[12] = {
        0x00u, 0x00u, 0x10u, 0x00u,
        0x80u, 0x00u, 0x00u, 0xAAu,
        0x00u, 0x38u, 0x9Bu, 0x71u,
    };
    return std::memcmp(guid16 + 4u, kTail, sizeof(kTail)) == 0;
}

struct MemCursor {
    const std::uint8_t* data = nullptr;
    std::size_t size = 0u;
    std::size_t pos = 0u;
};

std::size_t mem_ov_read(void* ptr, std::size_t size, std::size_t nmemb, void* datasource) {
    auto* mc = static_cast<MemCursor*>(datasource);
    if (!mc || size == 0u || nmemb == 0u || mc->pos >= mc->size) return 0u;
    const std::size_t avail_items = (mc->size - mc->pos) / size;
    const std::size_t take = std::min(nmemb, avail_items);
    if (take > 0u) {
        std::memcpy(ptr, mc->data + mc->pos, take * size);
        mc->pos += take * size;
    }
    return take;
}

int mem_ov_seek(void* datasource, ogg_int64_t offset, int whence) {
    auto* mc = static_cast<MemCursor*>(datasource);
    if (!mc) return -1;
    std::int64_t next = 0;
    if (whence == SEEK_SET) {
        next = static_cast<std::int64_t>(offset);
    } else if (whence == SEEK_CUR) {
        next = static_cast<std::int64_t>(mc->pos) + static_cast<std::int64_t>(offset);
    } else if (whence == SEEK_END) {
        next = static_cast<std::int64_t>(mc->size) + static_cast<std::int64_t>(offset);
    } else {
        return -1;
    }
    if (next < 0 || static_cast<std::size_t>(next) > mc->size) return -1;
    mc->pos = static_cast<std::size_t>(next);
    return 0;
}

int mem_ov_close(void* /*datasource*/) {
    return 0;
}

long mem_ov_tell(void* datasource) {
    const auto* mc = static_cast<const MemCursor*>(datasource);
    return mc ? static_cast<long>(mc->pos) : -1L;
}

std::size_t stream_ov_read(void* ptr, std::size_t size, std::size_t nmemb, void* datasource) {
    auto* src = static_cast<IByteStream*>(datasource);
    if (!src || size == 0u || nmemb == 0u) return 0u;
    const std::size_t want = size * nmemb;
    const std::size_t got = src->read(ptr, want);
    return got / size;
}

int stream_ov_seek(void* datasource, ogg_int64_t offset, int whence) {
    auto* src = static_cast<IByteStream*>(datasource);
    if (!src) return -1;
    return src->seek(static_cast<std::int64_t>(offset), whence) ? 0 : -1;
}

int stream_ov_close(void* /*datasource*/) {
    return 0;
}

long stream_ov_tell(void* datasource) {
    const auto* src = static_cast<const IByteStream*>(datasource);
    return src ? static_cast<long>(src->tell()) : -1L;
}

} // namespace

struct AudioStream::Impl {
    std::vector<std::uint8_t> raw;
    MemCursor cursor{};
    std::unique_ptr<IByteStream> byte_stream;

    // WAV PCM / IEEE Float state
    std::size_t wav_data_offset = 0u;
    std::size_t wav_data_bytes = 0u;
    std::size_t wav_read_bytes = 0u;
    int wav_src_channels = 2;
    int wav_bits_per_sample = 16;
    bool wav_is_ieee_float = false;

    // Ogg Vorbis state (heap-owned inside Impl, zero large stack frames!)
    bool ogg_open = false;
    int ogg_src_channels = 2;
    std::int64_t ogg_total_frames = 0;
    std::int64_t ogg_loop_start_frame = -1;
    std::int64_t ogg_loop_end_frame = -1;
    OggVorbis_File vf{};

    // Shared immutable PCM16 buffer state (zero-copy Core-2 SE cache hits)
    std::shared_ptr<const Pcm16Buffer> pcm16;
    std::size_t pcm16_frame_pos = 0u;

    // Heap-allocated multi-channel downmix scratch buffer
    std::vector<std::int16_t> scratch;

    ~Impl() {
        if (ogg_open) {
            ov_clear(&vf);
            ogg_open = false;
        }
        byte_stream.reset();
    }
};

AudioStream::AudioStream() = default;
AudioStream::~AudioStream() = default;

std::unique_ptr<AudioStream> AudioStream::open_memory(std::vector<std::uint8_t>&& encoded_bytes,
                                                      std::string_view /*hint_key*/) {
    if (encoded_bytes.size() < 16u) return nullptr;

    auto st = std::unique_ptr<AudioStream>(new AudioStream());
    st->impl_ = std::make_unique<Impl>();
    st->impl_->raw = std::move(encoded_bytes);
    st->impl_->cursor.data = st->impl_->raw.data();
    st->impl_->cursor.size = st->impl_->raw.size();
    st->impl_->cursor.pos = 0u;

    const std::uint8_t* p = st->impl_->raw.data();
    const std::size_t sz = st->impl_->raw.size();

    // 1. Check "OggS" magic FIRST!
    if (sz >= 32u && std::memcmp(p, "OggS", 4u) == 0) {
        ov_callbacks cb{};
        cb.read_func = &mem_ov_read;
        cb.seek_func = &mem_ov_seek;
        cb.close_func = &mem_ov_close;
        cb.tell_func = &mem_ov_tell;
        if (ov_open_callbacks(&st->impl_->cursor, &st->impl_->vf, nullptr, 0L, cb) == 0) {
            vorbis_info* vi = ov_info(&st->impl_->vf, -1);
            if (vi && vi->rate > 0 && vi->channels > 0) {
                st->impl_->ogg_open = true;
                st->impl_->ogg_src_channels = vi->channels;
                const ogg_int64_t tot = ov_pcm_total(&st->impl_->vf, -1);
                st->impl_->ogg_total_frames = (tot > 0) ? static_cast<std::int64_t>(tot) : 0;
                parse_ogg_loop_comments(st->impl_->vf, st->impl_->ogg_total_frames,
                                        st->impl_->ogg_loop_start_frame,
                                        st->impl_->ogg_loop_end_frame);
                st->codec_ = AudioCodec::OggVorbis;
                st->sample_rate_ = static_cast<int>(vi->rate);
                st->channels_ = (vi->channels == 1) ? 1 : 2;
                st->pcm16_verified_ = true;
                return st;
            }
            ov_clear(&st->impl_->vf);
        }
        return nullptr;
    }

    // 2. RIFF WAVE ("RIFF" ... "WAVE"): PCM, IEEE_FLOAT, EXTENSIBLE, clamped data
    if (sz >= 36u && std::memcmp(p, "RIFF", 4u) == 0 && std::memcmp(p + 8u, "WAVE", 4u) == 0) {
        std::size_t off = 12u;
        int fmt_tag = 0;
        int src_ch = 0;
        int rate = 0;
        int bits = 0;
        std::size_t data_off = 0u;
        std::size_t data_len = 0u;

        while (off + 8u <= sz) {
            const char* cid = reinterpret_cast<const char*>(p + off);
            const std::uint32_t clen = read_le32(p + off + 4u);
            off += 8u;
            const std::size_t avail = sz - off;

            if (std::memcmp(cid, "data", 4u) == 0) {
                data_off = off;
                // Clamp truncated `data` chunk length safely to remaining buffer size (`sz - off`)!
                data_len = std::min<std::size_t>(static_cast<std::size_t>(clen), avail);
                break;
            }

            if (static_cast<std::size_t>(clen) > avail) {
                break;
            }

            if (std::memcmp(cid, "fmt ", 4u) == 0 && clen >= 16u) {
                fmt_tag = static_cast<int>(read_le16(p + off));
                src_ch = static_cast<int>(read_le16(p + off + 2u));
                rate = static_cast<int>(read_le32(p + off + 4u));
                bits = static_cast<int>(read_le16(p + off + 14u));

                // Resolve WAVE_FORMAT_EXTENSIBLE (0xFFFE) SubFormat GUID
                if (fmt_tag == 0xFFFE && clen >= 40u) {
                    const std::uint8_t* sub_guid = p + off + 24u;
                    if (is_ksdataformat_tail(sub_guid)) {
                        fmt_tag = static_cast<int>(read_le16(sub_guid));
                    } else {
                        fmt_tag = 0;
                    }
                }
            }

            const std::size_t pad = (clen & 1u);
            if (static_cast<std::size_t>(clen) + pad > avail) break;
            off += static_cast<std::size_t>(clen) + pad;
        }

        const bool valid_pcm = (fmt_tag == 1) &&
                               (bits == 8 || bits == 16 || bits == 24 || bits == 32);
        const bool valid_float = (fmt_tag == 3) && (bits == 32 || bits == 64);

        if ((valid_pcm || valid_float) &&
            src_ch >= 1 && src_ch <= 8 &&
            rate >= 4000 && rate <= 192000 &&
            data_len > 0u) {
            st->impl_->wav_data_offset = data_off;
            st->impl_->wav_data_bytes = data_len;
            st->impl_->wav_read_bytes = 0u;
            st->impl_->wav_src_channels = src_ch;
            st->impl_->wav_bits_per_sample = bits;
            st->impl_->wav_is_ieee_float = valid_float;
            st->codec_ = AudioCodec::WavPcm;
            st->sample_rate_ = rate;
            st->channels_ = (src_ch == 1) ? 1 : 2;
            st->pcm16_verified_ = true;
            return st;
        }
        return nullptr;
    }

    return nullptr;
}

std::unique_ptr<AudioStream> AudioStream::open_stream(std::unique_ptr<IByteStream> source,
                                                      std::string_view hint_key) {
    if (!source || source->size() < 16) return nullptr;

    std::uint8_t magic[4]{};
    const std::size_t peeked = source->read(magic, sizeof(magic));
    if (!source->seek(0, SEEK_SET) || peeked < 4u) {
        return nullptr;
    }

    if (std::memcmp(magic, "OggS", 4u) == 0) {
        auto st = std::unique_ptr<AudioStream>(new AudioStream());
        st->impl_ = std::make_unique<Impl>();
        st->impl_->byte_stream = std::move(source);

        ov_callbacks cb{};
        cb.read_func = &stream_ov_read;
        cb.seek_func = &stream_ov_seek;
        cb.close_func = &stream_ov_close;
        cb.tell_func = &stream_ov_tell;
        if (ov_open_callbacks(st->impl_->byte_stream.get(), &st->impl_->vf, nullptr, 0L, cb) == 0) {
            vorbis_info* vi = ov_info(&st->impl_->vf, -1);
            if (vi && vi->rate > 0 && vi->channels > 0) {
                st->impl_->ogg_open = true;
                st->impl_->ogg_src_channels = vi->channels;
                const ogg_int64_t tot = ov_pcm_total(&st->impl_->vf, -1);
                st->impl_->ogg_total_frames = (tot > 0) ? static_cast<std::int64_t>(tot) : 0;
                parse_ogg_loop_comments(st->impl_->vf, st->impl_->ogg_total_frames,
                                        st->impl_->ogg_loop_start_frame,
                                        st->impl_->ogg_loop_end_frame);
                st->codec_ = AudioCodec::OggVorbis;
                st->sample_rate_ = static_cast<int>(vi->rate);
                st->channels_ = (vi->channels == 1) ? 1 : 2;
                st->pcm16_verified_ = true;
                return st;
            }
            ov_clear(&st->impl_->vf);
        }
        return nullptr;
    }

    const std::int64_t sz = source->size();
    if (sz <= 0 || sz > 64LL * 1024LL * 1024LL) return nullptr;
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(sz));
    const std::size_t got = source->read(bytes.data(), bytes.size());
    bytes.resize(got);
    return open_memory(std::move(bytes), hint_key);
}

std::unique_ptr<AudioStream> AudioStream::open_pcm16(std::shared_ptr<const Pcm16Buffer> pcm) {
    if (!pcm || pcm->samples.empty()) return nullptr;
    if (pcm->sample_rate < 4000 || pcm->sample_rate > 192000) return nullptr;
    if (pcm->channels != 1 && pcm->channels != 2) return nullptr;
    if ((pcm->samples.size() % static_cast<std::size_t>(pcm->channels)) != 0u) return nullptr;

    auto st = std::unique_ptr<AudioStream>(new AudioStream());
    st->impl_ = std::make_unique<Impl>();
    st->impl_->pcm16 = std::move(pcm);
    st->impl_->pcm16_frame_pos = 0u;
    st->codec_ = AudioCodec::Pcm16;
    st->sample_rate_ = st->impl_->pcm16->sample_rate;
    st->channels_ = st->impl_->pcm16->channels;
    st->pcm16_verified_ = true;
    return st;
}

std::int64_t AudioStream::total_frames() const noexcept {
    if (!impl_) return 0;
    if (codec_ == AudioCodec::Pcm16 && impl_->pcm16) {
        return static_cast<std::int64_t>(impl_->pcm16->frame_count());
    }
    if (codec_ == AudioCodec::OggVorbis && impl_->ogg_open) {
        return impl_->ogg_total_frames;
    }
    if (codec_ == AudioCodec::WavPcm) {
        const std::size_t frame_bytes =
            static_cast<std::size_t>(impl_->wav_bits_per_sample / 8) *
            static_cast<std::size_t>(impl_->wav_src_channels);
        return frame_bytes > 0u ? static_cast<std::int64_t>(impl_->wav_data_bytes / frame_bytes) : 0;
    }
    return 0;
}

std::int64_t AudioStream::current_frame() const noexcept {
    if (!impl_) return 0;
    if (codec_ == AudioCodec::Pcm16 && impl_->pcm16) {
        return static_cast<std::int64_t>(impl_->pcm16_frame_pos);
    }
    if (codec_ == AudioCodec::OggVorbis && impl_->ogg_open) {
        const ogg_int64_t pos = ov_pcm_tell(&impl_->vf);
        return (pos > 0) ? static_cast<std::int64_t>(pos) : 0;
    }
    if (codec_ == AudioCodec::WavPcm) {
        const std::size_t frame_bytes =
            static_cast<std::size_t>(impl_->wav_bits_per_sample / 8) *
            static_cast<std::size_t>(impl_->wav_src_channels);
        return frame_bytes > 0u ? static_cast<std::int64_t>(impl_->wav_read_bytes / frame_bytes) : 0;
    }
    return 0;
}

int AudioStream::total_time_ms() const noexcept {
    const std::int64_t tf = total_frames();
    if (tf <= 0 || sample_rate_ <= 0) return 0;
    return static_cast<int>((tf * 1000LL) / static_cast<std::int64_t>(sample_rate_));
}

int AudioStream::position_ms() const noexcept {
    const std::int64_t cf = current_frame();
    if (cf <= 0 || sample_rate_ <= 0) return 0;
    return static_cast<int>((cf * 1000LL) / static_cast<std::int64_t>(sample_rate_));
}

std::int64_t AudioStream::loop_start_frame() const noexcept {
    if (!impl_ || codec_ != AudioCodec::OggVorbis || !impl_->ogg_open) return -1;
    return impl_->ogg_loop_start_frame;
}

std::int64_t AudioStream::loop_end_frame() const noexcept {
    if (!impl_ || codec_ != AudioCodec::OggVorbis || !impl_->ogg_open) return -1;
    return impl_->ogg_loop_end_frame;
}

bool AudioStream::seek_frame(std::int64_t pcm_frame) {
    if (!impl_) return false;
    std::int64_t target = std::max<std::int64_t>(0, pcm_frame);
    if (codec_ == AudioCodec::Pcm16 && impl_->pcm16) {
        const std::size_t total = impl_->pcm16->frame_count();
        impl_->pcm16_frame_pos =
            std::min<std::size_t>(static_cast<std::size_t>(target), total);
        return true;
    }
    if (codec_ == AudioCodec::OggVorbis && impl_->ogg_open) {
        if (impl_->ogg_total_frames > 0) {
            target = std::min(target, impl_->ogg_total_frames);
        }
        return ov_pcm_seek(&impl_->vf, static_cast<ogg_int64_t>(target)) == 0;
    }
    if (codec_ == AudioCodec::WavPcm) {
        const std::size_t frame_bytes =
            static_cast<std::size_t>(impl_->wav_bits_per_sample / 8) *
            static_cast<std::size_t>(impl_->wav_src_channels);
        const std::size_t off = static_cast<std::size_t>(target) * frame_bytes;
        impl_->wav_read_bytes = std::min(off, impl_->wav_data_bytes);
        return true;
    }
    return false;
}

bool AudioStream::seek_ms(int ms) {
    if (sample_rate_ <= 0) return false;
    const std::int64_t clamped_ms = std::max<std::int64_t>(0, ms);
    const std::int64_t frame = (clamped_ms * static_cast<std::int64_t>(sample_rate_)) / 1000LL;
    return seek_frame(frame);
}

std::size_t AudioStream::read_frames(std::int16_t* dst_pcm, std::size_t max_frames) {
    if (!impl_ || !dst_pcm || max_frames == 0u) return 0u;

    if (codec_ == AudioCodec::Pcm16 && impl_->pcm16) {
        const std::size_t total = impl_->pcm16->frame_count();
        if (impl_->pcm16_frame_pos >= total) return 0u;
        const std::size_t take = std::min(max_frames, total - impl_->pcm16_frame_pos);
        const std::size_t ch = static_cast<std::size_t>(channels_);
        std::memcpy(dst_pcm, impl_->pcm16->samples.data() + impl_->pcm16_frame_pos * ch,
                    take * ch * sizeof(std::int16_t));
        impl_->pcm16_frame_pos += take;
        return take;
    }

    if (codec_ == AudioCodec::OggVorbis && impl_->ogg_open) {
        const int src_ch = impl_->ogg_src_channels;
        auto read_vorbis_bytes = [&](std::uint8_t* dst_bytes, std::size_t target_bytes,
                                     std::size_t frame_bytes) -> std::size_t {
            std::size_t got_bytes = 0u;
            int hole_streak = 0;
            while (got_bytes + frame_bytes <= target_bytes) {
                int bitstream = 0;
                const int req = static_cast<int>(std::min<std::size_t>(target_bytes - got_bytes, 16384u));
#ifdef __SWITCH__
                const long r = ov_read(&impl_->vf,
                                       reinterpret_cast<char*>(dst_bytes + got_bytes),
                                       req, &bitstream);
#else
                const long r = ov_read(&impl_->vf,
                                       reinterpret_cast<char*>(dst_bytes + got_bytes),
                                       req, 0, 2, 1, &bitstream);
#endif
                if (r > 0) {
                    got_bytes += static_cast<std::size_t>(r);
                    hole_streak = 0;
                } else if (r == OV_HOLE) {
                    // Recoverable discontinuity / page gap: retry instead of treating as EOF!
                    if (++hole_streak > kMaxConsecutiveOvHoles) break;
                    continue;
                } else {
                    break;
                }
            }
            return got_bytes;
        };

        if (src_ch == channels_) {
            const std::size_t frame_bytes = static_cast<std::size_t>(channels_) * sizeof(std::int16_t);
            const std::size_t got = read_vorbis_bytes(
                reinterpret_cast<std::uint8_t*>(dst_pcm), max_frames * frame_bytes, frame_bytes);
            return got / frame_bytes;
        }

        // >2 channel Vorbis: decode into heap scratch and take front L/R
        impl_->scratch.resize(max_frames * static_cast<std::size_t>(src_ch));
        const std::size_t frame_bytes = static_cast<std::size_t>(src_ch) * sizeof(std::int16_t);
        const std::size_t got = read_vorbis_bytes(
            reinterpret_cast<std::uint8_t*>(impl_->scratch.data()),
            impl_->scratch.size() * sizeof(std::int16_t),
            frame_bytes);
        const std::size_t frames = got / frame_bytes;
        for (std::size_t f = 0u; f < frames; ++f) {
            dst_pcm[f * 2u + 0u] = impl_->scratch[f * static_cast<std::size_t>(src_ch) + 0u];
            dst_pcm[f * 2u + 1u] = impl_->scratch[f * static_cast<std::size_t>(src_ch) + 1u];
        }
        return frames;
    }

    if (codec_ == AudioCodec::WavPcm) {
        const std::size_t bytes_per_smp = static_cast<std::size_t>(impl_->wav_bits_per_sample / 8);
        const std::size_t frame_bytes = bytes_per_smp * static_cast<std::size_t>(impl_->wav_src_channels);
        if (frame_bytes == 0u || impl_->wav_read_bytes >= impl_->wav_data_bytes) return 0u;

        const std::size_t avail_frames = (impl_->wav_data_bytes - impl_->wav_read_bytes) / frame_bytes;
        const std::size_t take_frames = std::min(max_frames, avail_frames);
        const std::uint8_t* src = impl_->raw.data() + impl_->wav_data_offset + impl_->wav_read_bytes;

        const bool is_float = impl_->wav_is_ieee_float;
        const int bits = impl_->wav_bits_per_sample;

        auto read_s16 = [is_float, bits](const std::uint8_t* sp) noexcept -> std::int16_t {
            if (is_float) {
                if (bits == 32) {
                    const std::uint32_t u = read_le32(sp);
                    float fv = 0.0f;
                    std::memcpy(&fv, &u, sizeof(fv));
                    return float_to_pcm16(fv);
                }
                const std::uint64_t u = read_le64(sp);
                double dv = 0.0;
                std::memcpy(&dv, &u, sizeof(dv));
                return double_to_pcm16(dv);
            }
            if (bits == 16) {
                return static_cast<std::int16_t>(read_le16(sp));
            }
            if (bits == 8) {
                return static_cast<std::int16_t>((static_cast<int>(sp[0]) - 128) << 8);
            }
            if (bits == 24) {
                return static_cast<std::int16_t>(
                    static_cast<std::uint16_t>(sp[1]) |
                    static_cast<std::uint16_t>(static_cast<std::uint16_t>(sp[2]) << 8));
            }
            return static_cast<std::int16_t>(read_le16(sp + 2u));
        };

        for (std::size_t f = 0u; f < take_frames; ++f) {
            const std::uint8_t* fp = src + f * frame_bytes;
            if (channels_ == 1) {
                dst_pcm[f] = read_s16(fp);
            } else {
                dst_pcm[f * 2u + 0u] = read_s16(fp);
                dst_pcm[f * 2u + 1u] = read_s16(
                    fp + (impl_->wav_src_channels >= 2 ? bytes_per_smp : 0u));
            }
        }
        impl_->wav_read_bytes += take_frames * frame_bytes;
        return take_frames;
    }

    return 0u;
}

bool AudioStream::rewind() {
    if (!impl_) return false;
    if (codec_ == AudioCodec::Pcm16 && impl_->pcm16) {
        impl_->pcm16_frame_pos = 0u;
        return true;
    }
    if (codec_ == AudioCodec::OggVorbis && impl_->ogg_open) {
        return ov_pcm_seek(&impl_->vf, 0) == 0;
    }
    if (codec_ == AudioCodec::WavPcm) {
        impl_->wav_read_bytes = 0u;
        return true;
    }
    return false;
}

} // namespace winter::audio
