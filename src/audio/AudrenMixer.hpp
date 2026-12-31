#pragma once

#include "audio/AudioDecoder.hpp"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef __SWITCH__
#include <switch.h>
#endif

namespace winter::audio {

enum class ChannelBus : std::uint8_t {
    Bgm = 0,
    Voice = 1,
    Se = 2,
};

// Optional callback used by AudrenMixer to load encoded audio bytes on Core 2 without
// coupling Phase 3 directly to any specific archive/VFS concrete class.
using AudioDataLoader = std::function<bool(const std::string& key, std::vector<std::uint8_t>& out_bytes)>;

// Direct streaming factory executed on Core 2 OUTSIDE mutex_ (e.g. archive entry stream -> ov_callbacks).
using AudioStreamFactory = std::function<std::unique_ptr<AudioStream>()>;

// Native Nintendo Switch `libnx audren` 48-channel hardware mixer (+ Host testable logical router):
// - Configures `kArConfig.num_voices = 48` (24 simultaneous stereo hardware voices)
// - Pools Voice 0 (BGM) + Voices 1..23 across 50 logical mixer channels (0..49; BGM / BGS / SE slots)
// - Independent `ChannelBus::Bgm`, `ChannelBus::Voice`, and `ChannelBus::Se` volume scaling
// - Always calls `audrvVoiceDrop` when stopping/recycling and checks `audrvVoiceInit` return value
// - Ping-pong double-buffered DMA wavebuf banks + `audrvUpdate` / bounded `audrenGetFrameEvent` sync before reuse
// - Core 2 feeder thread at priority `0x2B` with predicate-guarded `cv_.wait_for` and < 4 KiB stack frame
// - Clean reverse-order teardown (`audrenStopAudioRenderer`, `audrvMemPoolDetach`, `audrvClose`, `audrenExit`)
class AudrenMixer {
public:
    static constexpr int kAudrenConfigNumVoices = 48; // 48 mono slots = 24 simultaneous stereo voices
    static constexpr int kTotalHwVoices = 24;         // Voice 0 = BGM, Voices 1..23 = pooled dwave voices
    static constexpr int kPooledHwVoiceStart = 1;
    static constexpr int kLogicalChannels = 50;       // Logical mixer channels (0..49)
    static constexpr int kBuffersPerVoice = 4;
    static constexpr int kDmaBanksPerVoice = 2;       // Ping-pong banks prevent overwriting in-flight DMA PCM
    static constexpr std::size_t kSlotBytes = 16384u; // 16 KiB per wavebuf (multiple of 0x40 & 0x1000/4)
    static constexpr float kMaxVoiceGain = 2.5f;      // Headroom for engine track volume * bus gain (<= 2.4x)
    static constexpr float kMinPitch = 0.25f;
    static constexpr float kMaxPitch = 4.0f;

    // Core-2-only short-SE PCM16 LRU cache bounds (heap-owned inside AudrenMixer, 0 B static .bss).
    static constexpr std::size_t kMaxCachedSePcmBytes = 384u * 1024u;     // <= 384 KiB per SE entry
    static constexpr std::size_t kMaxSePcmCacheBytes = 6u * 1024u * 1024u; // <= 6 MiB total cache
    static constexpr std::size_t kMaxSePcmCacheEntries = 64u;             // <= 64 entries

    // Linear stereo pan balance for pan in [-1, +1] (center pan==0 preserves exact 1.0/1.0 unity).
    static constexpr void compute_pan_gains(float pan, float& out_left, float& out_right) noexcept {
        const float p = (pan >= -1.0f && pan <= 1.0f)
                            ? pan
                            : ((pan < -1.0f) ? -1.0f : ((pan > 1.0f) ? 1.0f : 0.0f));
        out_left = (p > 0.0f) ? (1.0f - p) : 1.0f;
        out_right = (p < 0.0f) ? (1.0f + p) : 1.0f;
    }

    // Supported source formats (RPG Maker MV `.rpgmvo` audit: 22050 / 32000 / 44100 / 48000 Hz,
    // 597 mono + 301 stereo). `audrvVoiceInit` receives the TRUE rate/channel count (audren SRC
    // resamples to the 48 kHz final mix; mono is up-mixed to both output channels).
    static constexpr bool is_supported_source_format(int sample_rate, int channels) noexcept {
        return sample_rate >= 8000 && sample_rate <= 48000 && (channels == 1 || channels == 2);
    }
    // PCM16 interleaved frame stride for `channels` (never hard-coded to stereo).
    static constexpr std::size_t pcm16_frame_bytes(int channels) noexcept {
        return static_cast<std::size_t>(channels < 1 ? 1 : channels) * 2u;
    }
    // Whole frames that fit one 16 KiB DMA wavebuf slot (mono 8192 / stereo 4096).
    static constexpr std::size_t wavebuf_frames_per_slot(int channels) noexcept {
        return kSlotBytes / pcm16_frame_bytes(channels);
    }
    // Byte offset of DMA slot `slot_index` inside the audren mempool (always 0x40-aligned).
    static constexpr std::size_t wavebuf_slot_offset(std::size_t slot_index) noexcept {
        return slot_index * kSlotBytes;
    }
    // Sample-rate exact conversions shared by loop windows and played-position reporting.
    static constexpr std::int64_t ms_to_frames(int ms, int sample_rate) noexcept {
        return (static_cast<std::int64_t>(ms < 0 ? 0 : ms) *
                static_cast<std::int64_t>(sample_rate < 1 ? 1 : sample_rate)) / 1000LL;
    }
    static constexpr int frames_to_ms(std::uint64_t frames, int sample_rate) noexcept {
        return static_cast<int>((frames * 1000ULL) /
                                static_cast<std::uint64_t>(sample_rate < 1 ? 1 : sample_rate));
    }

    AudrenMixer();
    ~AudrenMixer();

    AudrenMixer(const AudrenMixer&) = delete;
    AudrenMixer& operator=(const AudrenMixer&) = delete;

    bool init();
    void shutdown();

    bool is_initialized() const noexcept { return initialized_; }

    // Playback commands via external loader (executed off Core 0 on Core 2 feeder thread)
    void play_bgm(AudioDataLoader loader, const std::string& key, bool loop);
    void play_bgm_memory(std::vector<std::uint8_t> encoded_bytes, const std::string& key, bool loop);
    void stop_bgm(int fadeout_ms = 0);

    void play_dwave(AudioDataLoader loader, int channel, const std::string& key,
                    bool loop, ChannelBus bus);
    void play_dwave_memory(int channel, std::vector<std::uint8_t> encoded_bytes,
                           const std::string& key, bool loop, ChannelBus bus);
    // Direct Core-2 streaming API with sample-accurate BGM_LOOP_POINT (loop_count: 0=once, <0=inf, >1=N).
    // logical_channel < 0 targets dedicated HW Voice 0 (BGM); 0..49 targets pooled HW Voices 1..23.
    void play_stream(int logical_channel, AudioStreamFactory factory, const std::string& key,
                     ChannelBus bus, int loop_count = 0, int loop_start_ms = 0,
                     int loop_end_ms = 0, float initial_script_vol = 1.0f,
                     int initial_seek_ms = 0, float initial_pitch = 1.0f,
                     float initial_pan = 0.0f);
    void pause_channel(int logical_channel, bool paused);
    void seek_channel_ms(int logical_channel, int ms);
    void set_channel_loop(int logical_channel, int count, int start_ms, int end_ms);
    void set_channel_script_volume_float(int logical_channel, float vol_gain);
    // Thread-safe pitch control ([kMinPitch, kMaxPitch]); applied strictly on Core 2 (`audrvVoiceSetPitch`).
    void set_channel_pitch(int logical_channel, float pitch);
    // Thread-safe stereo pan balance ([-1, +1]); applied strictly on Core 2 (`audrvVoiceSetMixFactor`).
    void set_channel_pan(int logical_channel, float pan);
    bool get_channel_timing(int logical_channel, int& out_pos_ms, int& out_total_ms,
                            bool& out_playing) const;
    void stop_dwave(int channel); // channel < 0 stops all 50 logical dwave channels
    void stop_character_voices(); // stops ONLY logical channels tagged ChannelBus::Voice
    void stop_all();

    // Volume controls (supports >100% passthrough up to kMaxVoiceGain)
    void set_master_volumes(int bgm_pct, int voice_pct, int se_pct);
    void set_script_bgm_volume(int pct);
    void set_script_channel_volume(int channel, int pct);

    // Applet focus hook: pauses/resumes all active hardware voices
    void set_focus_paused(bool paused);

    // State inspection (thread-safe; used for UI telemetry & host unit tests)
    bool is_bgm_playing() const;
    bool is_bgm_playing_or_loading() const;
    bool is_channel_active(int logical_channel) const;
    bool is_channel_playing_or_loading(int logical_channel) const;
    ChannelBus channel_bus(int logical_channel) const;
    int bound_hw_voice(int logical_channel) const;
    float bgm_effective_volume() const;
    float channel_effective_volume(int logical_channel) const;
    float bgm_pitch() const;
    float channel_pitch(int logical_channel) const;
    float bgm_pan() const;
    float channel_pan(int logical_channel) const;
    std::size_t active_hw_voice_count() const;
    void flush_pending_for_test();

    // Core-2 short-SE PCM16 LRU cache telemetry (lock-free atomics, safe from Core 0) & reset
    [[nodiscard]] std::uint64_t se_cache_hits() const noexcept {
        return se_cache_hits_.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::uint64_t se_cache_misses() const noexcept {
        return se_cache_misses_.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::uint64_t se_cache_evictions() const noexcept {
        return se_cache_evictions_.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::uint64_t se_cache_bypassed() const noexcept {
        return se_cache_bypassed_.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::size_t se_cache_bytes() const noexcept {
        return se_cache_bytes_.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::size_t se_cache_entries() const noexcept {
        return se_cache_entries_.load(std::memory_order_acquire);
    }
    void clear_se_cache() noexcept;

    // Stateless PCM loop decoder (uses explicit ms window when set, else sample-accurate OGG Vorbis
    // LOOPSTART/LOOPLENGTH tags when looping). Public for deterministic host testing.
    static std::size_t decode_frames_with_loop(AudioStream& st, std::int16_t* dst_pcm,
                                               std::size_t max_frames, int loop_count,
                                               int& loops_done, int loop_start_ms,
                                               int loop_end_ms, bool& out_eof);

private:
    static constexpr std::size_t kPendingSlots = 1u + static_cast<std::size_t>(kLogicalChannels); // 0=BGM, 1..50=logical

    struct SlotDesiredState {
        bool loading = false;
        bool paused = false;
        ChannelBus bus = ChannelBus::Se;
        int loop_count = 0;      // 0 = once, < 0 = infinite, > 1 = N plays
        int loop_start_ms = 0;
        int loop_end_ms = 0;
        int pending_seek_ms = -1;
        float script_vol = 1.0f;
        float pitch = 1.0f;
        float pan = 0.0f;
        std::uint64_t play_gen = 0u;
    };

    struct PendingRequest {
        bool valid = false;
        bool stop_only = false;
        AudioDataLoader loader;
        AudioStreamFactory stream_factory;
        std::vector<std::uint8_t> inline_bytes;
        std::string key;
        bool loop = false;
        int loop_count = 0;      // 0 = once, < 0 = infinite, > 1 = N plays
        int loop_start_ms = 0;
        int loop_end_ms = 0;
        float initial_script_vol = -1.0f; // >= 0 overrides slot script_vol
        float initial_pitch = 1.0f;
        float initial_pan = 0.0f;
        std::uint64_t play_gen = 0u;
        ChannelBus bus = ChannelBus::Se;
    };

    struct LogicalChannel {
        ChannelBus bus = ChannelBus::Se;
        bool active = false;
        bool paused = false;
        bool loop = false;
        int loop_count = 0;
        int loop_start_ms = 0;
        int loop_end_ms = 0;
        float script_vol = 1.0f;
        float pitch = 1.0f;
        float pan = 0.0f;
        int hw_voice_idx = -1; // -1 if unbound, else 1..23
        std::uint64_t start_seq = 0u;
        int cached_pos_ms = 0;
        int cached_total_ms = 0;
        std::string active_key;
    };

    struct HwVoiceSlot {
        int voice_id = 0;       // 0..23
        int logical_ch = -1;    // -1 for BGM or unbound, else 0..49
        ChannelBus bus = ChannelBus::Se;
        bool active = false;
        bool paused = false;
        bool loop = false;
        int loop_count = 0;
        int loops_done = 0;
        int loop_start_ms = 0;
        int loop_end_ms = 0;
        int pending_seek_ms = -1;
        int cached_pos_ms = 0;
        int cached_total_ms = 0;
        int sample_rate = 0; // true source rate of the bound stream (22050/32000/44100/48000)
        int channels = 2;    // true source channel count (1 or 2)
        bool eof_reached = false;
        bool hw_configured = false;
        bool dma_drop_pending = false;
        bool drop_update_sent = false;
        float drop_elapsed_sec = 0.0f;
        std::uint8_t dma_bank = 0u; // 0 or 1 ping-pong DMA bank
        std::uint64_t start_seq = 0u;
        std::string active_key;
        std::unique_ptr<AudioStream> stream;

        float script_vol = 1.0f;
        float pitch = 1.0f;
        float pan = 0.0f;
        float fade_gain = 1.0f;
        float fade_step_per_sec = 0.0f;

#ifdef __SWITCH__
        std::array<AudioDriverWaveBuf, kBuffersPerVoice> wavebufs{};
        std::array<std::size_t, kBuffersPerVoice> wavebuf_frames{};
        std::array<int, kBuffersPerVoice> wavebuf_start_ms{};
        std::array<std::uint64_t, kBuffersPerVoice> wavebuf_order{};
        std::array<bool, kBuffersPerVoice> wavebuf_active{};
        std::uint64_t next_wavebuf_order = 1u;
        std::uint32_t base_played_samples = 0u;
        std::uint32_t last_raw_played_samples = 0u;
        std::uint64_t accum_played_samples = 0u;
        std::uint64_t finished_frames = 0u;
#endif
    };

    struct SePcmCache;

    void feeder_thread_main();
    std::unique_ptr<AudioStream> open_request_stream_core2(PendingRequest& req);
    bool has_pending_work_locked() const noexcept;
    int allocate_hw_voice_locked(int logical_ch,
                                 const std::array<bool, kTotalHwVoices>& reserved);
    void release_hw_voice_locked(int hw_idx);
    void apply_control_dirty_locked(bool& out_drv_dirty);
#ifdef __SWITCH__
    bool configure_hw_voice_locked(HwVoiceSlot& v);
    void apply_voice_pan_locked(const HwVoiceSlot& v) noexcept;
    void reset_wavebuf_tracking_locked(HwVoiceSlot& v) noexcept;
    bool has_in_flight_wavebuf_locked(const HwVoiceSlot& v) const noexcept;
    void reap_finished_wavebufs_locked(HwVoiceSlot& v) noexcept;
    int compute_played_pos_ms_locked(HwVoiceSlot& v, int fallback_pos_ms) noexcept;
    void update_voice_cached_pos_locked(HwVoiceSlot& v, int fallback_pos_ms) noexcept;
#endif
    void pump_streams_and_driver(float dt_sec);
    float compute_effective_volume_locked(const HwVoiceSlot& slot) const noexcept;
    float bus_master_volume_locked(ChannelBus bus) const noexcept;

    bool initialized_ = false;

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::condition_variable flush_cv_;
    std::thread feeder_thread_;
    std::atomic<bool> stopping_{false};
    bool focus_paused_ = false;
    bool control_dirty_ = false;
    std::uint64_t command_seq_ = 0u;
    std::uint64_t processed_seq_ = 0u;
    std::uint64_t voice_alloc_seq_ = 1u;

    float cfg_bgm_vol_ = 0.80f;
    float cfg_voice_vol_ = 1.00f;
    float cfg_se_vol_ = 0.85f;

    std::array<HwVoiceSlot, kTotalHwVoices> hw_voices_{};
    std::array<LogicalChannel, kLogicalChannels> logical_channels_{};
    std::array<SlotDesiredState, kPendingSlots> desired_{};
    std::array<PendingRequest, kPendingSlots> pending_{};

    // Heap-owned Core-2-only short-SE PCM16 LRU cache (0 B static .bss; freed in shutdown after join)
    std::unique_ptr<SePcmCache> se_pcm_cache_;
    std::atomic<bool> se_cache_clear_req_{false};
    std::atomic<std::uint64_t> se_cache_hits_{0u};
    std::atomic<std::uint64_t> se_cache_misses_{0u};
    std::atomic<std::uint64_t> se_cache_evictions_{0u};
    std::atomic<std::uint64_t> se_cache_bypassed_{0u};
    std::atomic<std::size_t> se_cache_bytes_{0u};
    std::atomic<std::size_t> se_cache_entries_{0u};

#ifdef __SWITCH__
    bool audren_inited_ = false;
    bool driver_inited_ = false;
    AudioDriver drv_{};
    void* mempool_ptr_ = nullptr;
    std::size_t mempool_bytes_ = 0u;
    int mempool_id_ = -1;
#endif
};

} // namespace winter::audio
