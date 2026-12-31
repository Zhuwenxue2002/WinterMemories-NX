#include "audio/AudrenMixer.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>

namespace winter::audio {

namespace {

inline constexpr std::size_t align_up_sz(std::size_t v, std::size_t align) noexcept {
    return (v + align - 1u) & ~(align - 1u);
}

inline constexpr float clamp_gain(float v) noexcept {
    if (!(v > 0.0f)) return 0.0f;
    return (v > AudrenMixer::kMaxVoiceGain) ? AudrenMixer::kMaxVoiceGain : v;
}

inline float clamp_pitch(float v) noexcept {
    if (!std::isfinite(v) || v <= 0.0f) return 1.0f;
    return std::clamp(v, AudrenMixer::kMinPitch, AudrenMixer::kMaxPitch);
}

inline float clamp_pan(float v) noexcept {
    if (!std::isfinite(v)) return 0.0f;
    return std::clamp(v, -1.0f, 1.0f);
}

inline constexpr bool is_looping_count(int loop_count) noexcept {
    return loop_count < 0 || loop_count > 1;
}

inline constexpr int clamp_pos_ms(int pos_ms, int total_ms) noexcept {
    const int p = (pos_ms < 0) ? 0 : pos_ms;
    return (total_ms > 0 && p > total_ms) ? total_ms : p;
}

#ifdef __SWITCH__
inline void wait_one_audren_frame_bounded() noexcept {
    Event* ev = audrenGetFrameEvent();
    if (ev) {
        (void)eventWait(ev, 20'000'000ULL);
    }
}
#endif

} // namespace

struct AudrenMixer::SePcmCache {
    struct Entry {
        std::string key;
        std::shared_ptr<const Pcm16Buffer> pcm;
        std::uint64_t last_use_seq = 0u;
    };

    std::vector<Entry> entries;
    std::size_t total_bytes = 0u;
    std::uint64_t use_seq = 0u;
    // Heap-owned decode chunk scratch buffer (0 B on Core 2 thread stack).
    std::vector<std::int16_t> decode_chunk;
};

AudrenMixer::AudrenMixer() = default;

AudrenMixer::~AudrenMixer() {
    shutdown();
}

bool AudrenMixer::init() {
    if (initialized_) return true;

    for (int i = 0; i < kTotalHwVoices; ++i) {
        HwVoiceSlot& v = hw_voices_[static_cast<std::size_t>(i)];
        v = HwVoiceSlot{};
        v.voice_id = i;
        v.logical_ch = -1;
        v.bus = (i == 0) ? ChannelBus::Bgm : ChannelBus::Se;
        v.script_vol = 1.0f;
        v.fade_gain = 1.0f;
    }
    for (int ch = 0; ch < kLogicalChannels; ++ch) {
        logical_channels_[static_cast<std::size_t>(ch)] = LogicalChannel{};
    }
    for (std::size_t i = 0u; i < kPendingSlots; ++i) {
        desired_[i] = SlotDesiredState{};
        desired_[i].bus = (i == 0u) ? ChannelBus::Bgm : ChannelBus::Se;
        pending_[i] = PendingRequest{};
    }
    focus_paused_ = false;
    control_dirty_ = false;
    command_seq_ = 0u;
    processed_seq_ = 0u;
    voice_alloc_seq_ = 1u;

    se_pcm_cache_ = std::make_unique<SePcmCache>();
    se_cache_clear_req_.store(false, std::memory_order_release);
    se_cache_hits_.store(0u, std::memory_order_release);
    se_cache_misses_.store(0u, std::memory_order_release);
    se_cache_evictions_.store(0u, std::memory_order_release);
    se_cache_bypassed_.store(0u, std::memory_order_release);
    se_cache_bytes_.store(0u, std::memory_order_release);
    se_cache_entries_.store(0u, std::memory_order_release);

#ifdef __SWITCH__
    // 48 mono voice slots = 24 simultaneous stereo hardware voices (Voice 0 BGM + 23 pooled dwave voices)
    static const AudioRendererConfig kArConfig = {
        .output_rate     = AudioRendererOutputRate_48kHz,
        .num_voices      = kAudrenConfigNumVoices,
        .num_effects     = 0,
        .num_sinks       = 1,
        .num_mix_objs    = 1,
        .num_mix_buffers = 2,
    };

    const std::size_t total_slots =
        static_cast<std::size_t>(kTotalHwVoices) *
        static_cast<std::size_t>(kDmaBanksPerVoice) *
        static_cast<std::size_t>(kBuffersPerVoice);
    mempool_bytes_ = align_up_sz(total_slots * kSlotBytes, AUDREN_MEMPOOL_ALIGNMENT);
    mempool_ptr_ = ::aligned_alloc(AUDREN_MEMPOOL_ALIGNMENT, mempool_bytes_);
    if (!mempool_ptr_) {
        return false;
    }
    std::memset(mempool_ptr_, 0, mempool_bytes_);
    armDCacheFlush(mempool_ptr_, mempool_bytes_);

    if (R_FAILED(audrenInitialize(&kArConfig))) {
        std::free(mempool_ptr_);
        mempool_ptr_ = nullptr;
        mempool_bytes_ = 0u;
        return false;
    }
    audren_inited_ = true;

    if (R_FAILED(audrvCreate(&drv_, &kArConfig, 2))) {
        audrenExit();
        audren_inited_ = false;
        std::free(mempool_ptr_);
        mempool_ptr_ = nullptr;
        mempool_bytes_ = 0u;
        return false;
    }
    driver_inited_ = true;

    mempool_id_ = audrvMemPoolAdd(&drv_, mempool_ptr_, mempool_bytes_);
    if (mempool_id_ < 0 || !audrvMemPoolAttach(&drv_, mempool_id_)) {
        audrvClose(&drv_);
        driver_inited_ = false;
        audrenExit();
        audren_inited_ = false;
        std::free(mempool_ptr_);
        mempool_ptr_ = nullptr;
        mempool_bytes_ = 0u;
        mempool_id_ = -1;
        return false;
    }

    static const u8 kSinkChannels[2] = {0, 1};
    (void)audrvDeviceSinkAdd(&drv_, AUDREN_DEFAULT_DEVICE_NAME, 2, kSinkChannels);

    (void)audrvUpdate(&drv_);
    (void)audrenStartAudioRenderer();
#endif

    stopping_.store(false, std::memory_order_release);
    initialized_ = true;
    feeder_thread_ = std::thread([this]() { feeder_thread_main(); });
    return true;
}

void AudrenMixer::shutdown() {
    if (!initialized_) return;

    // 1. Stop and join Core 2 feeder thread FIRST so no decode/wavebuf update is in flight.
    stopping_.store(true, std::memory_order_release);
    cv_.notify_all();
    if (feeder_thread_.joinable()) {
        feeder_thread_.join();
    }

    // 2. Drop all HW voices, stop AudioRenderer, detach MemPool, close driver, exit audren, THEN free MemPool!
    {
        std::lock_guard<std::mutex> lk(mutex_);
        for (std::size_t i = 0u; i < kPendingSlots; ++i) {
            desired_[i] = SlotDesiredState{};
            desired_[i].bus = (i == 0u) ? ChannelBus::Bgm : ChannelBus::Se;
            pending_[i] = PendingRequest{};
        }
        for (LogicalChannel& lc : logical_channels_) {
            lc.active = false;
            lc.hw_voice_idx = -1;
            lc.active_key.clear();
        }
        for (int i = 0; i < kTotalHwVoices; ++i) {
            HwVoiceSlot& v = hw_voices_[static_cast<std::size_t>(i)];
            v.stream.reset();
            v.active = false;
            v.eof_reached = false;
            v.logical_ch = -1;
            v.active_key.clear();
#ifdef __SWITCH__
            if (driver_inited_ && v.hw_configured) {
                audrvVoiceStop(&drv_, v.voice_id);
                audrvVoiceDrop(&drv_, v.voice_id);
                v.hw_configured = false;
            }
#endif
        }

#ifdef __SWITCH__
        if (driver_inited_) {
            (void)audrvUpdate(&drv_);
            (void)audrenStopAudioRenderer();
            if (mempool_id_ >= 0) {
                (void)audrvMemPoolDetach(&drv_, mempool_id_);
                (void)audrvUpdate(&drv_);
                (void)audrvMemPoolRemove(&drv_, mempool_id_);
                mempool_id_ = -1;
            }
            audrvClose(&drv_);
            driver_inited_ = false;
        }
        if (audren_inited_) {
            audrenExit();
            audren_inited_ = false;
        }
        if (mempool_ptr_) {
            std::free(mempool_ptr_);
            mempool_ptr_ = nullptr;
            mempool_bytes_ = 0u;
        }
#endif
    }

    // Core 2 feeder thread has joined and all voice streams are released: free heap SE cache cleanly.
    se_pcm_cache_.reset();
    se_cache_clear_req_.store(false, std::memory_order_release);
    se_cache_bytes_.store(0u, std::memory_order_release);
    se_cache_entries_.store(0u, std::memory_order_release);

    initialized_ = false;
}

bool AudrenMixer::has_pending_work_locked() const noexcept {
    for (const PendingRequest& p : pending_) {
        if (p.valid) return true;
    }
    return false;
}

void AudrenMixer::play_bgm(AudioDataLoader loader, const std::string& key, bool loop) {
    if (!initialized_) return;
    if (key.empty()) {
        stop_bgm(0);
        return;
    }
    std::lock_guard<std::mutex> lk(mutex_);
    const HwVoiceSlot& bgm = hw_voices_[0];
    if (bgm.active && !pending_[0].valid && !desired_[0].loading &&
        bgm.active_key == key && bgm.fade_step_per_sec == 0.0f) {
        return;
    }
    SlotDesiredState& ds = desired_[0];
    const int loop_count = loop ? -1 : 0;
    ds.loading = true;
    ds.paused = false;
    ds.bus = ChannelBus::Bgm;
    ds.loop_count = loop_count;
    ds.loop_start_ms = 0;
    ds.loop_end_ms = 0;
    ds.pending_seek_ms = 0;
    ds.pitch = 1.0f;
    ds.pan = 0.0f;
    const std::uint64_t gen = ++ds.play_gen;

    PendingRequest req{};
    req.valid = true;
    req.stop_only = false;
    req.loader = std::move(loader);
    req.key = key;
    req.loop = is_looping_count(loop_count);
    req.loop_count = loop_count;
    req.initial_script_vol = -1.0f;
    req.play_gen = gen;
    req.bus = ChannelBus::Bgm;
    pending_[0] = std::move(req);
    control_dirty_ = true;
    ++command_seq_;
    cv_.notify_one();
}

void AudrenMixer::play_bgm_memory(std::vector<std::uint8_t> encoded_bytes, const std::string& key,
                                  bool loop) {
    if (!initialized_) return;
    if (encoded_bytes.empty()) {
        stop_bgm(0);
        return;
    }
    std::lock_guard<std::mutex> lk(mutex_);
    SlotDesiredState& ds = desired_[0];
    const int loop_count = loop ? -1 : 0;
    ds.loading = true;
    ds.paused = false;
    ds.bus = ChannelBus::Bgm;
    ds.loop_count = loop_count;
    ds.loop_start_ms = 0;
    ds.loop_end_ms = 0;
    ds.pending_seek_ms = 0;
    ds.pitch = 1.0f;
    ds.pan = 0.0f;
    const std::uint64_t gen = ++ds.play_gen;

    PendingRequest req{};
    req.valid = true;
    req.stop_only = false;
    req.inline_bytes = std::move(encoded_bytes);
    req.key = key;
    req.loop = is_looping_count(loop_count);
    req.loop_count = loop_count;
    req.initial_script_vol = -1.0f;
    req.play_gen = gen;
    req.bus = ChannelBus::Bgm;
    pending_[0] = std::move(req);
    control_dirty_ = true;
    ++command_seq_;
    cv_.notify_one();
}

void AudrenMixer::stop_bgm(int fadeout_ms) {
    if (!initialized_) return;
    std::lock_guard<std::mutex> lk(mutex_);
    if (fadeout_ms > 40 && hw_voices_[0].active && !pending_[0].valid && !desired_[0].loading) {
        hw_voices_[0].fade_step_per_sec = 1000.0f / static_cast<float>(fadeout_ms);
        return;
    }
    SlotDesiredState& ds = desired_[0];
    ds.loading = false;
    ds.pending_seek_ms = -1;
    const std::uint64_t gen = ++ds.play_gen;

    PendingRequest req{};
    req.valid = true;
    req.stop_only = true;
    req.play_gen = gen;
    req.bus = ChannelBus::Bgm;
    pending_[0] = std::move(req);
    control_dirty_ = true;
    ++command_seq_;
    cv_.notify_one();
}

void AudrenMixer::play_dwave(AudioDataLoader loader, int channel, const std::string& key,
                             bool loop, ChannelBus bus) {
    if (!initialized_) return;
    const int ch = std::clamp(channel, 0, kLogicalChannels - 1);
    if (key.empty()) {
        stop_dwave(ch);
        return;
    }
    std::lock_guard<std::mutex> lk(mutex_);
    const std::size_t slot_idx = static_cast<std::size_t>(1 + ch);
    const ChannelBus eff_bus = (bus == ChannelBus::Bgm) ? ChannelBus::Se : bus;
    const int loop_count = loop ? -1 : 0;
    SlotDesiredState& ds = desired_[slot_idx];
    ds.loading = true;
    ds.paused = false;
    ds.bus = eff_bus;
    ds.loop_count = loop_count;
    ds.loop_start_ms = 0;
    ds.loop_end_ms = 0;
    ds.pending_seek_ms = 0;
    ds.pitch = 1.0f;
    ds.pan = 0.0f;
    const std::uint64_t gen = ++ds.play_gen;

    PendingRequest req{};
    req.valid = true;
    req.stop_only = false;
    req.loader = std::move(loader);
    req.key = key;
    req.loop = is_looping_count(loop_count);
    req.loop_count = loop_count;
    req.initial_script_vol = -1.0f;
    req.play_gen = gen;
    req.bus = eff_bus;
    pending_[slot_idx] = std::move(req);
    control_dirty_ = true;
    ++command_seq_;
    cv_.notify_one();
}

void AudrenMixer::play_dwave_memory(int channel, std::vector<std::uint8_t> encoded_bytes,
                                    const std::string& key, bool loop, ChannelBus bus) {
    if (!initialized_) return;
    const int ch = std::clamp(channel, 0, kLogicalChannels - 1);
    if (encoded_bytes.empty()) {
        stop_dwave(ch);
        return;
    }
    std::lock_guard<std::mutex> lk(mutex_);
    const std::size_t slot_idx = static_cast<std::size_t>(1 + ch);
    const ChannelBus eff_bus = (bus == ChannelBus::Bgm) ? ChannelBus::Se : bus;
    const int loop_count = loop ? -1 : 0;
    SlotDesiredState& ds = desired_[slot_idx];
    ds.loading = true;
    ds.paused = false;
    ds.bus = eff_bus;
    ds.loop_count = loop_count;
    ds.loop_start_ms = 0;
    ds.loop_end_ms = 0;
    ds.pending_seek_ms = 0;
    ds.pitch = 1.0f;
    ds.pan = 0.0f;
    const std::uint64_t gen = ++ds.play_gen;

    PendingRequest req{};
    req.valid = true;
    req.stop_only = false;
    req.inline_bytes = std::move(encoded_bytes);
    req.key = key;
    req.loop = is_looping_count(loop_count);
    req.loop_count = loop_count;
    req.initial_script_vol = -1.0f;
    req.play_gen = gen;
    req.bus = eff_bus;
    pending_[slot_idx] = std::move(req);
    control_dirty_ = true;
    ++command_seq_;
    cv_.notify_one();
}

void AudrenMixer::play_stream(int logical_channel, AudioStreamFactory factory,
                              const std::string& key, ChannelBus bus,
                              int loop_count, int loop_start_ms, int loop_end_ms,
                              float initial_script_vol, int initial_seek_ms,
                              float initial_pitch, float initial_pan) {
    if (!initialized_) return;
    if (!factory || key.empty()) {
        if (logical_channel < 0) {
            stop_bgm(0);
        } else {
            stop_dwave(logical_channel);
        }
        return;
    }
    std::lock_guard<std::mutex> lk(mutex_);
    const std::size_t slot_idx = (logical_channel < 0)
        ? 0u
        : static_cast<std::size_t>(1 + std::clamp(logical_channel, 0, kLogicalChannels - 1));
    const ChannelBus eff_bus = (logical_channel < 0) ? ChannelBus::Bgm : bus;
    const int s_ms = std::max(0, loop_start_ms);
    const int e_ms = std::max(0, loop_end_ms);
    const int seek_ms = std::max(0, initial_seek_ms);
    const float vol = clamp_gain(initial_script_vol);
    const float pitch = clamp_pitch(initial_pitch);
    const float pan = clamp_pan(initial_pan);

    SlotDesiredState& ds = desired_[slot_idx];
    ds.loading = true;
    ds.paused = false;
    ds.bus = eff_bus;
    ds.loop_count = loop_count;
    ds.loop_start_ms = s_ms;
    ds.loop_end_ms = e_ms;
    ds.pending_seek_ms = seek_ms;
    ds.script_vol = vol;
    ds.pitch = pitch;
    ds.pan = pan;
    const std::uint64_t gen = ++ds.play_gen;

    PendingRequest req{};
    req.valid = true;
    req.stop_only = false;
    req.stream_factory = std::move(factory);
    req.key = key;
    req.loop = is_looping_count(loop_count);
    req.loop_count = loop_count;
    req.loop_start_ms = s_ms;
    req.loop_end_ms = e_ms;
    req.initial_script_vol = vol;
    req.initial_pitch = pitch;
    req.initial_pan = pan;
    req.play_gen = gen;
    req.bus = eff_bus;
    pending_[slot_idx] = std::move(req);
    control_dirty_ = true;
    ++command_seq_;
    cv_.notify_one();
}

void AudrenMixer::pause_channel(int logical_channel, bool paused) {
    if (!initialized_) return;
    std::lock_guard<std::mutex> lk(mutex_);
    if (logical_channel < 0) {
        desired_[0].paused = paused;
        if (!desired_[0].loading) {
            hw_voices_[0].paused = paused;
        }
    } else if (logical_channel < kLogicalChannels) {
        const std::size_t slot_idx = static_cast<std::size_t>(1 + logical_channel);
        desired_[slot_idx].paused = paused;
        LogicalChannel& lc = logical_channels_[static_cast<std::size_t>(logical_channel)];
        lc.paused = paused;
        if (lc.hw_voice_idx >= kPooledHwVoiceStart && lc.hw_voice_idx < kTotalHwVoices) {
            HwVoiceSlot& v = hw_voices_[static_cast<std::size_t>(lc.hw_voice_idx)];
            if (v.logical_ch == logical_channel) {
                v.paused = paused;
            }
        }
    } else {
        return;
    }
    control_dirty_ = true;
    cv_.notify_one();
}

void AudrenMixer::seek_channel_ms(int logical_channel, int ms) {
    if (!initialized_) return;
    std::lock_guard<std::mutex> lk(mutex_);
    const int target = std::max(0, ms);
    if (logical_channel < 0) {
        desired_[0].pending_seek_ms = target;
        if (!desired_[0].loading) {
            hw_voices_[0].pending_seek_ms = target;
        }
    } else if (logical_channel < kLogicalChannels) {
        const std::size_t slot_idx = static_cast<std::size_t>(1 + logical_channel);
        desired_[slot_idx].pending_seek_ms = target;
        const int hw_idx = logical_channels_[static_cast<std::size_t>(logical_channel)].hw_voice_idx;
        if (hw_idx >= kPooledHwVoiceStart && hw_idx < kTotalHwVoices) {
            HwVoiceSlot& v = hw_voices_[static_cast<std::size_t>(hw_idx)];
            if (v.logical_ch == logical_channel) {
                v.pending_seek_ms = target;
            }
        }
    } else {
        return;
    }
    control_dirty_ = true;
    cv_.notify_one();
}

void AudrenMixer::set_channel_loop(int logical_channel, int count, int start_ms, int end_ms) {
    if (!initialized_) return;
    std::lock_guard<std::mutex> lk(mutex_);
    const int s_ms = std::max(0, start_ms);
    const int e_ms = std::max(0, end_ms);
    const bool looping = is_looping_count(count);
    if (logical_channel < 0) {
        SlotDesiredState& ds = desired_[0];
        ds.loop_count = count;
        ds.loop_start_ms = s_ms;
        ds.loop_end_ms = e_ms;
        if (pending_[0].valid && !pending_[0].stop_only) {
            pending_[0].loop = looping;
            pending_[0].loop_count = count;
            pending_[0].loop_start_ms = s_ms;
            pending_[0].loop_end_ms = e_ms;
        }
        if (!ds.loading) {
            HwVoiceSlot& v = hw_voices_[0];
            v.loop = looping;
            v.loop_count = count;
            v.loop_start_ms = s_ms;
            v.loop_end_ms = e_ms;
        }
    } else if (logical_channel < kLogicalChannels) {
        const std::size_t slot_idx = static_cast<std::size_t>(1 + logical_channel);
        SlotDesiredState& ds = desired_[slot_idx];
        ds.loop_count = count;
        ds.loop_start_ms = s_ms;
        ds.loop_end_ms = e_ms;
        LogicalChannel& lc = logical_channels_[static_cast<std::size_t>(logical_channel)];
        lc.loop = looping;
        lc.loop_count = count;
        lc.loop_start_ms = s_ms;
        lc.loop_end_ms = e_ms;
        if (pending_[slot_idx].valid && !pending_[slot_idx].stop_only) {
            pending_[slot_idx].loop = looping;
            pending_[slot_idx].loop_count = count;
            pending_[slot_idx].loop_start_ms = s_ms;
            pending_[slot_idx].loop_end_ms = e_ms;
        }
        if (lc.hw_voice_idx >= kPooledHwVoiceStart && lc.hw_voice_idx < kTotalHwVoices) {
            HwVoiceSlot& v = hw_voices_[static_cast<std::size_t>(lc.hw_voice_idx)];
            if (v.logical_ch == logical_channel) {
                v.loop = looping;
                v.loop_count = count;
                v.loop_start_ms = s_ms;
                v.loop_end_ms = e_ms;
            }
        }
    } else {
        return;
    }
    control_dirty_ = true;
    cv_.notify_one();
}

void AudrenMixer::set_channel_script_volume_float(int logical_channel, float vol_gain) {
    std::lock_guard<std::mutex> lk(mutex_);
    const float vol = clamp_gain(vol_gain);
    if (logical_channel < 0) {
        desired_[0].script_vol = vol;
        if (!desired_[0].loading) {
            hw_voices_[0].script_vol = vol;
        }
        if (pending_[0].valid && !pending_[0].stop_only) {
            pending_[0].initial_script_vol = vol;
        }
        control_dirty_ = true;
        cv_.notify_one();
        return;
    }
    if (logical_channel >= kLogicalChannels) return;
    const std::size_t slot_idx = static_cast<std::size_t>(1 + logical_channel);
    desired_[slot_idx].script_vol = vol;
    LogicalChannel& lc = logical_channels_[static_cast<std::size_t>(logical_channel)];
    lc.script_vol = vol;
    if (lc.hw_voice_idx >= kPooledHwVoiceStart && lc.hw_voice_idx < kTotalHwVoices) {
        HwVoiceSlot& hv = hw_voices_[static_cast<std::size_t>(lc.hw_voice_idx)];
        if (hv.logical_ch == logical_channel) {
            hv.script_vol = vol;
        }
    }
    if (pending_[slot_idx].valid && !pending_[slot_idx].stop_only) {
        pending_[slot_idx].initial_script_vol = vol;
    }
    control_dirty_ = true;
    cv_.notify_one();
}

void AudrenMixer::set_channel_pitch(int logical_channel, float pitch_ratio) {
    std::lock_guard<std::mutex> lk(mutex_);
    const float pitch = clamp_pitch(pitch_ratio);
    if (logical_channel < 0) {
        desired_[0].pitch = pitch;
        if (!desired_[0].loading) {
            hw_voices_[0].pitch = pitch;
        }
        if (pending_[0].valid && !pending_[0].stop_only) {
            pending_[0].initial_pitch = pitch;
        }
        control_dirty_ = true;
        cv_.notify_one();
        return;
    }
    if (logical_channel >= kLogicalChannels) return;
    const std::size_t slot_idx = static_cast<std::size_t>(1 + logical_channel);
    desired_[slot_idx].pitch = pitch;
    LogicalChannel& lc = logical_channels_[static_cast<std::size_t>(logical_channel)];
    lc.pitch = pitch;
    if (lc.hw_voice_idx >= kPooledHwVoiceStart && lc.hw_voice_idx < kTotalHwVoices) {
        HwVoiceSlot& hv = hw_voices_[static_cast<std::size_t>(lc.hw_voice_idx)];
        if (hv.logical_ch == logical_channel) {
            hv.pitch = pitch;
        }
    }
    if (pending_[slot_idx].valid && !pending_[slot_idx].stop_only) {
        pending_[slot_idx].initial_pitch = pitch;
    }
    control_dirty_ = true;
    cv_.notify_one();
}

void AudrenMixer::set_channel_pan(int logical_channel, float pan_value) {
    std::lock_guard<std::mutex> lk(mutex_);
    const float pan = clamp_pan(pan_value);
    if (logical_channel < 0) {
        desired_[0].pan = pan;
        if (!desired_[0].loading) {
            hw_voices_[0].pan = pan;
        }
        if (pending_[0].valid && !pending_[0].stop_only) {
            pending_[0].initial_pan = pan;
        }
        control_dirty_ = true;
        cv_.notify_one();
        return;
    }
    if (logical_channel >= kLogicalChannels) return;
    const std::size_t slot_idx = static_cast<std::size_t>(1 + logical_channel);
    desired_[slot_idx].pan = pan;
    LogicalChannel& lc = logical_channels_[static_cast<std::size_t>(logical_channel)];
    lc.pan = pan;
    if (lc.hw_voice_idx >= kPooledHwVoiceStart && lc.hw_voice_idx < kTotalHwVoices) {
        HwVoiceSlot& hv = hw_voices_[static_cast<std::size_t>(lc.hw_voice_idx)];
        if (hv.logical_ch == logical_channel) {
            hv.pan = pan;
        }
    }
    if (pending_[slot_idx].valid && !pending_[slot_idx].stop_only) {
        pending_[slot_idx].initial_pan = pan;
    }
    control_dirty_ = true;
    cv_.notify_one();
}

bool AudrenMixer::get_channel_timing(int logical_channel, int& out_pos_ms, int& out_total_ms,
                                     bool& out_playing) const {
    std::lock_guard<std::mutex> lk(mutex_);
    if (logical_channel < 0) {
        if (desired_[0].loading) {
            out_pos_ms = -1;
            out_total_ms = 0;
            out_playing = true;
            return true;
        }
        const HwVoiceSlot& v = hw_voices_[0];
        out_pos_ms = v.cached_pos_ms;
        out_total_ms = v.cached_total_ms;
        out_playing = v.active;
        return true;
    }
    if (logical_channel >= kLogicalChannels) return false;
    const std::size_t slot_idx = static_cast<std::size_t>(1 + logical_channel);
    if (desired_[slot_idx].loading) {
        out_pos_ms = -1;
        out_total_ms = 0;
        out_playing = true;
        return true;
    }
    const LogicalChannel& lc = logical_channels_[static_cast<std::size_t>(logical_channel)];
    out_pos_ms = lc.cached_pos_ms;
    out_total_ms = lc.cached_total_ms;
    out_playing = lc.active;
    return true;
}

void AudrenMixer::stop_dwave(int channel) {
    if (!initialized_) return;
    std::lock_guard<std::mutex> lk(mutex_);
    if (channel < 0) {
        for (int ch = 0; ch < kLogicalChannels; ++ch) {
            const std::size_t slot_idx = static_cast<std::size_t>(1 + ch);
            SlotDesiredState& ds = desired_[slot_idx];
            ds.loading = false;
            ds.pending_seek_ms = -1;
            const std::uint64_t gen = ++ds.play_gen;

            PendingRequest req{};
            req.valid = true;
            req.stop_only = true;
            req.play_gen = gen;
            pending_[slot_idx] = std::move(req);
        }
    } else if (channel < kLogicalChannels) {
        const std::size_t slot_idx = static_cast<std::size_t>(1 + channel);
        SlotDesiredState& ds = desired_[slot_idx];
        ds.loading = false;
        ds.pending_seek_ms = -1;
        const std::uint64_t gen = ++ds.play_gen;

        PendingRequest req{};
        req.valid = true;
        req.stop_only = true;
        req.play_gen = gen;
        pending_[slot_idx] = std::move(req);
    } else {
        return;
    }
    control_dirty_ = true;
    ++command_seq_;
    cv_.notify_one();
}

void AudrenMixer::stop_character_voices() {
    if (!initialized_) return;
    std::lock_guard<std::mutex> lk(mutex_);
    for (int ch = 0; ch < kLogicalChannels; ++ch) {
        const std::size_t p_idx = static_cast<std::size_t>(1 + ch);
        const PendingRequest& pr = pending_[p_idx];
        const SlotDesiredState& cur_ds = desired_[p_idx];
        const LogicalChannel& lc = logical_channels_[static_cast<std::size_t>(ch)];
        const bool is_voice = (pr.valid && !pr.stop_only)
            ? (pr.bus == ChannelBus::Voice)
            : (cur_ds.loading ? (cur_ds.bus == ChannelBus::Voice)
                              : (lc.active && lc.bus == ChannelBus::Voice));
        if (is_voice) {
            SlotDesiredState& ds = desired_[p_idx];
            ds.loading = false;
            ds.pending_seek_ms = -1;
            const std::uint64_t gen = ++ds.play_gen;

            PendingRequest req{};
            req.valid = true;
            req.stop_only = true;
            req.play_gen = gen;
            pending_[p_idx] = std::move(req);
        }
    }
    control_dirty_ = true;
    ++command_seq_;
    cv_.notify_one();
}

void AudrenMixer::stop_all() {
    if (!initialized_) return;
    std::lock_guard<std::mutex> lk(mutex_);
    for (std::size_t i = 0u; i < kPendingSlots; ++i) {
        SlotDesiredState& ds = desired_[i];
        ds.loading = false;
        ds.pending_seek_ms = -1;
        const std::uint64_t gen = ++ds.play_gen;

        PendingRequest req{};
        req.valid = true;
        req.stop_only = true;
        req.play_gen = gen;
        pending_[i] = std::move(req);
    }
    control_dirty_ = true;
    ++command_seq_;
    cv_.notify_one();
}

void AudrenMixer::set_master_volumes(int bgm_pct, int voice_pct, int se_pct) {
    std::lock_guard<std::mutex> lk(mutex_);
    cfg_bgm_vol_ = clamp_gain(static_cast<float>(bgm_pct) * 0.01f);
    cfg_voice_vol_ = clamp_gain(static_cast<float>(voice_pct) * 0.01f);
    cfg_se_vol_ = clamp_gain(static_cast<float>(se_pct) * 0.01f);
    control_dirty_ = true;
    cv_.notify_one();
}

void AudrenMixer::set_script_bgm_volume(int pct) {
    std::lock_guard<std::mutex> lk(mutex_);
    const float vol = clamp_gain(static_cast<float>(pct) * 0.01f);
    desired_[0].script_vol = vol;
    if (!desired_[0].loading) {
        hw_voices_[0].script_vol = vol;
    }
    if (pending_[0].valid && !pending_[0].stop_only) {
        pending_[0].initial_script_vol = vol;
    }
    control_dirty_ = true;
    cv_.notify_one();
}

void AudrenMixer::set_script_channel_volume(int channel, int pct) {
    if (channel < 0 || channel >= kLogicalChannels) return;
    std::lock_guard<std::mutex> lk(mutex_);
    const float vol = clamp_gain(static_cast<float>(pct) * 0.01f);
    const std::size_t slot_idx = static_cast<std::size_t>(1 + channel);
    desired_[slot_idx].script_vol = vol;
    LogicalChannel& lc = logical_channels_[static_cast<std::size_t>(channel)];
    lc.script_vol = vol;
    if (lc.hw_voice_idx >= kPooledHwVoiceStart && lc.hw_voice_idx < kTotalHwVoices) {
        HwVoiceSlot& hv = hw_voices_[static_cast<std::size_t>(lc.hw_voice_idx)];
        if (hv.logical_ch == channel) {
            hv.script_vol = vol;
        }
    }
    if (pending_[slot_idx].valid && !pending_[slot_idx].stop_only) {
        pending_[slot_idx].initial_script_vol = vol;
    }
    control_dirty_ = true;
    cv_.notify_one();
}

void AudrenMixer::set_focus_paused(bool paused) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (focus_paused_ == paused) return;
    focus_paused_ = paused;
    control_dirty_ = true;
    cv_.notify_one();
}

float AudrenMixer::bus_master_volume_locked(ChannelBus bus) const noexcept {
    if (bus == ChannelBus::Bgm) return cfg_bgm_vol_;
    if (bus == ChannelBus::Voice) return cfg_voice_vol_;
    return cfg_se_vol_;
}

float AudrenMixer::compute_effective_volume_locked(const HwVoiceSlot& slot) const noexcept {
    return clamp_gain(bus_master_volume_locked(slot.bus) * slot.script_vol * slot.fade_gain);
}

bool AudrenMixer::is_bgm_playing() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return hw_voices_[0].active;
}

bool AudrenMixer::is_bgm_playing_or_loading() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return hw_voices_[0].active || desired_[0].loading;
}

bool AudrenMixer::is_channel_active(int logical_channel) const {
    if (logical_channel < 0 || logical_channel >= kLogicalChannels) return false;
    std::lock_guard<std::mutex> lk(mutex_);
    return logical_channels_[static_cast<std::size_t>(logical_channel)].active;
}

bool AudrenMixer::is_channel_playing_or_loading(int logical_channel) const {
    if (logical_channel < 0 || logical_channel >= kLogicalChannels) return false;
    std::lock_guard<std::mutex> lk(mutex_);
    return logical_channels_[static_cast<std::size_t>(logical_channel)].active ||
           desired_[static_cast<std::size_t>(1 + logical_channel)].loading;
}

ChannelBus AudrenMixer::channel_bus(int logical_channel) const {
    if (logical_channel < 0 || logical_channel >= kLogicalChannels) return ChannelBus::Se;
    std::lock_guard<std::mutex> lk(mutex_);
    return logical_channels_[static_cast<std::size_t>(logical_channel)].bus;
}

int AudrenMixer::bound_hw_voice(int logical_channel) const {
    if (logical_channel < 0 || logical_channel >= kLogicalChannels) return -1;
    std::lock_guard<std::mutex> lk(mutex_);
    return logical_channels_[static_cast<std::size_t>(logical_channel)].hw_voice_idx;
}

float AudrenMixer::bgm_effective_volume() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return compute_effective_volume_locked(hw_voices_[0]);
}

float AudrenMixer::channel_effective_volume(int logical_channel) const {
    if (logical_channel < 0 || logical_channel >= kLogicalChannels) return 0.0f;
    std::lock_guard<std::mutex> lk(mutex_);
    const LogicalChannel& lc = logical_channels_[static_cast<std::size_t>(logical_channel)];
    if (lc.hw_voice_idx >= kPooledHwVoiceStart && lc.hw_voice_idx < kTotalHwVoices) {
        return compute_effective_volume_locked(hw_voices_[static_cast<std::size_t>(lc.hw_voice_idx)]);
    }
    return clamp_gain(bus_master_volume_locked(lc.bus) * lc.script_vol);
}

float AudrenMixer::bgm_pitch() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return desired_[0].loading ? desired_[0].pitch : hw_voices_[0].pitch;
}

float AudrenMixer::channel_pitch(int logical_channel) const {
    if (logical_channel < 0 || logical_channel >= kLogicalChannels) return 1.0f;
    std::lock_guard<std::mutex> lk(mutex_);
    const std::size_t slot_idx = static_cast<std::size_t>(1 + logical_channel);
    if (desired_[slot_idx].loading) return desired_[slot_idx].pitch;
    return logical_channels_[static_cast<std::size_t>(logical_channel)].pitch;
}

float AudrenMixer::bgm_pan() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return desired_[0].loading ? desired_[0].pan : hw_voices_[0].pan;
}

float AudrenMixer::channel_pan(int logical_channel) const {
    if (logical_channel < 0 || logical_channel >= kLogicalChannels) return 0.0f;
    std::lock_guard<std::mutex> lk(mutex_);
    const std::size_t slot_idx = static_cast<std::size_t>(1 + logical_channel);
    if (desired_[slot_idx].loading) return desired_[slot_idx].pan;
    return logical_channels_[static_cast<std::size_t>(logical_channel)].pan;
}

std::size_t AudrenMixer::active_hw_voice_count() const {
    std::lock_guard<std::mutex> lk(mutex_);
    std::size_t n = 0u;
    for (const HwVoiceSlot& v : hw_voices_) {
        if (v.active) ++n;
    }
    return n;
}

void AudrenMixer::clear_se_cache() noexcept {
    if (!initialized_) return;
    se_cache_clear_req_.store(true, std::memory_order_release);
    cv_.notify_one();
}

void AudrenMixer::flush_pending_for_test() {
    if (!initialized_) return;
    std::unique_lock<std::mutex> lk(mutex_);
    // Force one complete feeder iteration (requests + control + seek/pitch pump) that starts
    // AFTER every command issued before this call, so control-only mutations (seek / pitch /
    // pause) are deterministically applied too.
    const std::uint64_t target = ++command_seq_;
    control_dirty_ = true;
    cv_.notify_one();
    flush_cv_.wait_for(lk, std::chrono::seconds(2), [this, target]() {
        return stopping_.load(std::memory_order_acquire) ||
               (processed_seq_ >= target && !has_pending_work_locked());
    });
}

void AudrenMixer::apply_control_dirty_locked(bool& out_drv_dirty) {
    if (!control_dirty_) return;
    control_dirty_ = false;
#ifdef __SWITCH__
    if (driver_inited_) {
        for (const HwVoiceSlot& v : hw_voices_) {
            if (v.active && v.hw_configured) {
                audrvVoiceSetPaused(&drv_, v.voice_id, focus_paused_ || v.paused);
                audrvVoiceSetVolume(&drv_, v.voice_id, compute_effective_volume_locked(v));
                audrvVoiceSetPitch(&drv_, v.voice_id, clamp_pitch(v.pitch));
                apply_voice_pan_locked(v);
                out_drv_dirty = true;
            }
        }
    }
#else
    (void)out_drv_dirty;
#endif
}

#ifdef __SWITCH__
void AudrenMixer::reset_wavebuf_tracking_locked(HwVoiceSlot& v) noexcept {
    for (AudioDriverWaveBuf& wb : v.wavebufs) {
        wb = AudioDriverWaveBuf{};
        wb.state = AudioDriverWaveBufState_Free;
    }
    v.wavebuf_frames.fill(0u);
    v.wavebuf_start_ms.fill(0);
    v.wavebuf_order.fill(0u);
    v.wavebuf_active.fill(false);
    v.next_wavebuf_order = 1u;
    v.base_played_samples = 0u;
    v.last_raw_played_samples = 0u;
    v.accum_played_samples = 0u;
    v.finished_frames = 0u;
}

void AudrenMixer::apply_voice_pan_locked(const HwVoiceSlot& v) noexcept {
    float left = 1.0f;
    float right = 1.0f;
    compute_pan_gains(v.pan, left, right);
    if (v.channels == 1) {
        audrvVoiceSetMixFactor(&drv_, v.voice_id, left, 0, 0);
        audrvVoiceSetMixFactor(&drv_, v.voice_id, right, 0, 1);
    } else {
        audrvVoiceSetMixFactor(&drv_, v.voice_id, left, 0, 0);
        audrvVoiceSetMixFactor(&drv_, v.voice_id, 0.0f, 0, 1);
        audrvVoiceSetMixFactor(&drv_, v.voice_id, 0.0f, 1, 0);
        audrvVoiceSetMixFactor(&drv_, v.voice_id, right, 1, 1);
    }
}

bool AudrenMixer::configure_hw_voice_locked(HwVoiceSlot& v) {
    if (!driver_inited_ || !v.stream) return false;
    const int ch = v.stream->channels();
    const int rate = v.stream->sample_rate();
    if (!is_supported_source_format(rate, ch)) {
        v.hw_configured = false;
        return false;
    }
    // CRITICAL: Check audrvVoiceInit return value before configuring channel mix factors!
    if (!audrvVoiceInit(&drv_, v.voice_id, ch, PcmFormat_Int16, rate)) {
        v.hw_configured = false;
        return false;
    }
    v.channels = ch;
    audrvVoiceSetDestinationMix(&drv_, v.voice_id, AUDREN_FINAL_MIX_ID);
    apply_voice_pan_locked(v);
    audrvVoiceSetVolume(&drv_, v.voice_id, compute_effective_volume_locked(v));
    audrvVoiceSetPitch(&drv_, v.voice_id, clamp_pitch(v.pitch));
    audrvVoiceSetPaused(&drv_, v.voice_id, focus_paused_ || v.paused);
    reset_wavebuf_tracking_locked(v);
    v.base_played_samples = audrvVoiceGetPlayedSampleCount(&drv_, v.voice_id);
    v.last_raw_played_samples = v.base_played_samples;
    v.accum_played_samples = 0u;
    v.hw_configured = true;
    return true;
}

bool AudrenMixer::has_in_flight_wavebuf_locked(const HwVoiceSlot& v) const noexcept {
    for (int b = 0; b < kBuffersPerVoice; ++b) {
        const auto st = v.wavebufs[static_cast<std::size_t>(b)].state;
        if (st == AudioDriverWaveBufState_Playing ||
            st == AudioDriverWaveBufState_Queued ||
            st == AudioDriverWaveBufState_Waiting) {
            return true;
        }
    }
    return false;
}

void AudrenMixer::reap_finished_wavebufs_locked(HwVoiceSlot& v) noexcept {
    for (int b = 0; b < kBuffersPerVoice; ++b) {
        const std::size_t idx = static_cast<std::size_t>(b);
        if (!v.wavebuf_active[idx]) continue;
        const auto st = v.wavebufs[idx].state;
        if (st != AudioDriverWaveBufState_Playing &&
            st != AudioDriverWaveBufState_Queued &&
            st != AudioDriverWaveBufState_Waiting) {
            v.finished_frames += v.wavebuf_frames[idx];
            v.wavebuf_frames[idx] = 0u;
            v.wavebuf_start_ms[idx] = 0;
            v.wavebuf_order[idx] = 0u;
            v.wavebuf_active[idx] = false;
        }
    }
}

int AudrenMixer::compute_played_pos_ms_locked(HwVoiceSlot& v,
                                              int fallback_pos_ms) noexcept {
    int oldest_b = -1;
    std::uint64_t oldest_order = std::numeric_limits<std::uint64_t>::max();
    for (int b = 0; b < kBuffersPerVoice; ++b) {
        const std::size_t idx = static_cast<std::size_t>(b);
        if (!v.wavebuf_active[idx]) continue;
        const auto st = v.wavebufs[idx].state;
        if (st != AudioDriverWaveBufState_Playing &&
            st != AudioDriverWaveBufState_Queued &&
            st != AudioDriverWaveBufState_Waiting) {
            continue;
        }
        if (v.wavebuf_order[idx] > 0u && v.wavebuf_order[idx] < oldest_order) {
            oldest_order = v.wavebuf_order[idx];
            oldest_b = b;
        }
    }
    if (oldest_b < 0) {
        const int pos = (v.eof_reached && v.cached_total_ms > 0)
                            ? v.cached_total_ms
                            : fallback_pos_ms;
        return clamp_pos_ms(pos, v.cached_total_ms);
    }

    const std::size_t idx = static_cast<std::size_t>(oldest_b);
    const std::uint32_t raw_played = audrvVoiceGetPlayedSampleCount(&drv_, v.voice_id);
    // Accumulate 32-bit unsigned delta into 64-bit counter so >24.85h continuous looping never wraps.
    const std::uint32_t delta_played = static_cast<std::uint32_t>(raw_played - v.last_raw_played_samples);
    v.last_raw_played_samples = raw_played;
    v.accum_played_samples += static_cast<std::uint64_t>(delta_played);
    const std::uint64_t total_played = v.accum_played_samples;
    std::uint64_t in_buf_frames = 0u;
    if (total_played > v.finished_frames) {
        in_buf_frames = std::min<std::uint64_t>(
            total_played - v.finished_frames,
            static_cast<std::uint64_t>(v.wavebuf_frames[idx]));
    }
    const int pos = v.wavebuf_start_ms[idx] + frames_to_ms(in_buf_frames, v.sample_rate);
    return clamp_pos_ms(pos, v.cached_total_ms);
}

void AudrenMixer::update_voice_cached_pos_locked(HwVoiceSlot& v, int fallback_pos_ms) noexcept {
    const int pos = compute_played_pos_ms_locked(v, fallback_pos_ms);
    v.cached_pos_ms = pos;
    if (v.logical_ch >= 0 && v.logical_ch < kLogicalChannels) {
        logical_channels_[static_cast<std::size_t>(v.logical_ch)].cached_pos_ms = pos;
    }
}
#endif

void AudrenMixer::release_hw_voice_locked(int hw_idx) {
    if (hw_idx < 0 || hw_idx >= kTotalHwVoices) return;
    HwVoiceSlot& v = hw_voices_[static_cast<std::size_t>(hw_idx)];

    if (v.logical_ch >= 0 && v.logical_ch < kLogicalChannels) {
        LogicalChannel& lc = logical_channels_[static_cast<std::size_t>(v.logical_ch)];
        if (lc.hw_voice_idx == hw_idx) {
            lc.hw_voice_idx = -1;
            lc.active = false;
            lc.active_key.clear();
        }
    }

#ifdef __SWITCH__
    if (driver_inited_ && v.hw_configured) {
        audrvVoiceStop(&drv_, v.voice_id);
        // CRITICAL: Always drop voice resources so channel slots return cleanly to the 48-voice pool!
        audrvVoiceDrop(&drv_, v.voice_id);
        v.hw_configured = false;
        // Flip ping-pong DMA bank ONLY on the false -> true transition of dma_drop_pending!
        if (!v.dma_drop_pending) {
            v.dma_bank ^= 1u;
            v.dma_drop_pending = true;
        }
        v.drop_update_sent = false;
        v.drop_elapsed_sec = 0.0f;
    }
    reset_wavebuf_tracking_locked(v);
#else
    if (v.active) {
        v.dma_bank ^= 1u;
    }
#endif

    v.stream.reset();
    v.active = false;
    v.paused = false;
    v.eof_reached = false;
    v.logical_ch = -1;
    v.loop = false;
    v.loop_count = 0;
    v.loops_done = 0;
    v.loop_start_ms = 0;
    v.loop_end_ms = 0;
    v.pending_seek_ms = -1;
    v.cached_pos_ms = 0;
    v.cached_total_ms = 0;
    v.sample_rate = 0; // unset until the next stream binds its true source rate
    v.channels = 2;
    v.active_key.clear();
    v.pitch = 1.0f;
    v.pan = 0.0f;
    v.fade_gain = 1.0f;
    v.fade_step_per_sec = 0.0f;
}

int AudrenMixer::allocate_hw_voice_locked(int logical_ch,
                                          const std::array<bool, kTotalHwVoices>& reserved) {
    if (logical_ch < 0 || logical_ch >= kLogicalChannels) return -1;

    // 1. Reuse the HW voice already bound to this logical channel
    const int existing = logical_channels_[static_cast<std::size_t>(logical_ch)].hw_voice_idx;
    if (existing >= kPooledHwVoiceStart && existing < kTotalHwVoices &&
        !reserved[static_cast<std::size_t>(existing)] &&
        hw_voices_[static_cast<std::size_t>(existing)].logical_ch == logical_ch) {
        return existing;
    }

    // 2. Find an idle HW voice in [1..23]
    for (int hv = kPooledHwVoiceStart; hv < kTotalHwVoices; ++hv) {
        if (!reserved[static_cast<std::size_t>(hv)] &&
            !hw_voices_[static_cast<std::size_t>(hv)].active) {
            return hv;
        }
    }

    // 3. Steal oldest pooled HW voice (prefer non-looping SE before Voice)
    int victim = -1;
    std::uint64_t best_seq = std::numeric_limits<std::uint64_t>::max();
    for (int pass = 0; pass < 2 && victim < 0; ++pass) {
        for (int hv = kPooledHwVoiceStart; hv < kTotalHwVoices; ++hv) {
            if (reserved[static_cast<std::size_t>(hv)]) continue;
            const HwVoiceSlot& slot = hw_voices_[static_cast<std::size_t>(hv)];
            if (pass == 0 && (slot.loop || slot.bus == ChannelBus::Voice)) continue;
            if (slot.start_seq < best_seq) {
                best_seq = slot.start_seq;
                victim = hv;
            }
        }
    }
    return (victim >= kPooledHwVoiceStart) ? victim : kPooledHwVoiceStart;
}

[[gnu::noinline]] std::unique_ptr<AudioStream>
AudrenMixer::open_request_stream_core2(PendingRequest& r) {
    // Executed strictly on the Core 2 feeder thread OUTSIDE mutex_!
    const bool is_se_bus = (r.bus == ChannelBus::Se);
    const bool is_looping = r.loop || is_looping_count(r.loop_count);
    const bool cache_eligible =
        (se_pcm_cache_ != nullptr) && is_se_bus && !is_looping && !r.key.empty();

    // 1. Short-SE PCM16 LRU cache hit: bypass VFS open, XOR decrypt, and ov_open_callbacks().
    if (cache_eligible) {
        for (SePcmCache::Entry& e : se_pcm_cache_->entries) {
            if (e.key == r.key) {
                e.last_use_seq = ++se_pcm_cache_->use_seq;
                se_cache_hits_.fetch_add(1u, std::memory_order_relaxed);
                return AudioStream::open_pcm16(e.pcm);
            }
        }
        se_cache_misses_.fetch_add(1u, std::memory_order_relaxed);
    }

    // 2. Open underlying stream (streaming factory, inline memory, or loader).
    std::unique_ptr<AudioStream> st;
    if (r.stream_factory) {
        st = r.stream_factory();
    } else {
        std::vector<std::uint8_t> raw;
        std::string resolved = r.key;
        if (!r.inline_bytes.empty()) {
            raw = std::move(r.inline_bytes);
        } else if (r.loader && !r.key.empty()) {
            if (!r.loader(resolved, raw)) {
                const std::size_t dot = resolved.find_last_of('.');
                const std::string stem =
                    (dot == std::string::npos) ? resolved : resolved.substr(0u, dot);
                static constexpr const char* kTryExts[] = {".ogg", ".wav"};
                for (const char* ext : kTryExts) {
                    if (r.loader(stem + ext, raw) && !raw.empty()) {
                        resolved = stem + ext;
                        break;
                    }
                }
            }
        }
        if (!raw.empty()) {
            st = AudioStream::open_memory(std::move(raw), resolved);
        }
    }

    if (!st) return nullptr;

    // Looping SEs intentionally bypass the short-SE PCM16 cache.
    if (is_se_bus && is_looping) {
        se_cache_bypassed_.fetch_add(1u, std::memory_order_relaxed);
        return st;
    }

    if (!cache_eligible || st->codec() == AudioCodec::Pcm16) {
        return st;
    }

    // 3. Decode eligible short SE (<= 384 KiB PCM16) once on Core 2 and promote into LRU cache.
    const int ch = st->channels();
    const int sr = st->sample_rate();
    if (!is_supported_source_format(sr, ch)) {
        se_cache_bypassed_.fetch_add(1u, std::memory_order_relaxed);
        return st;
    }

    const std::size_t frame_bytes = pcm16_frame_bytes(ch);
    const std::size_t max_frames = kMaxCachedSePcmBytes / frame_bytes;
    const std::int64_t est_frames = st->total_frames();
    if (est_frames > 0 && static_cast<std::uint64_t>(est_frames) > max_frames) {
        se_cache_bypassed_.fetch_add(1u, std::memory_order_relaxed);
        return st;
    }

    auto pcm = std::make_shared<Pcm16Buffer>();
    pcm->sample_rate = sr;
    pcm->channels = ch;
    if (est_frames > 0) {
        pcm->samples.reserve(static_cast<std::size_t>(est_frames) * static_cast<std::size_t>(ch));
    }

    constexpr std::size_t kChunkFrames = 2048u;
    se_pcm_cache_->decode_chunk.resize(kChunkFrames * static_cast<std::size_t>(ch));
    std::size_t total_decoded = 0u;
    bool exceeded_cap = false;
    while (true) {
        const std::size_t got = st->read_frames(se_pcm_cache_->decode_chunk.data(), kChunkFrames);
        if (got == 0u) break;
        if (total_decoded + got > max_frames) {
            exceeded_cap = true;
            break;
        }
        pcm->samples.insert(pcm->samples.end(), se_pcm_cache_->decode_chunk.begin(),
                            se_pcm_cache_->decode_chunk.begin() +
                                static_cast<std::ptrdiff_t>(got * static_cast<std::size_t>(ch)));
        total_decoded += got;
    }

    if (exceeded_cap) {
        se_cache_bypassed_.fetch_add(1u, std::memory_order_relaxed);
        if (st->rewind()) {
            return st;
        }
        return r.stream_factory ? r.stream_factory() : nullptr;
    }

    if (pcm->samples.empty()) {
        return nullptr;
    }

    const std::size_t bytes = pcm->byte_size();
    if (bytes > kMaxCachedSePcmBytes) {
        se_cache_bypassed_.fetch_add(1u, std::memory_order_relaxed);
        return AudioStream::open_pcm16(std::move(pcm));
    }

    // Evict least-recently-used entries until both 6 MiB and 64-entry caps hold.
    while (!se_pcm_cache_->entries.empty() &&
           (se_pcm_cache_->total_bytes + bytes > kMaxSePcmCacheBytes ||
            se_pcm_cache_->entries.size() >= kMaxSePcmCacheEntries)) {
        std::size_t victim = 0u;
        for (std::size_t i = 1u; i < se_pcm_cache_->entries.size(); ++i) {
            if (se_pcm_cache_->entries[i].last_use_seq <
                se_pcm_cache_->entries[victim].last_use_seq) {
                victim = i;
            }
        }
        const std::size_t vbytes =
            se_pcm_cache_->entries[victim].pcm ? se_pcm_cache_->entries[victim].pcm->byte_size() : 0u;
        se_pcm_cache_->total_bytes =
            (se_pcm_cache_->total_bytes >= vbytes) ? (se_pcm_cache_->total_bytes - vbytes) : 0u;
        if (victim + 1u < se_pcm_cache_->entries.size()) {
            se_pcm_cache_->entries[victim] = std::move(se_pcm_cache_->entries.back());
        }
        se_pcm_cache_->entries.pop_back();
        se_cache_evictions_.fetch_add(1u, std::memory_order_relaxed);
    }

    se_pcm_cache_->entries.push_back(SePcmCache::Entry{r.key, pcm, ++se_pcm_cache_->use_seq});
    se_pcm_cache_->total_bytes += bytes;
    se_cache_bytes_.store(se_pcm_cache_->total_bytes, std::memory_order_release);
    se_cache_entries_.store(se_pcm_cache_->entries.size(), std::memory_order_release);

    return AudioStream::open_pcm16(std::move(pcm));
}

void AudrenMixer::feeder_thread_main() {
#ifdef __SWITCH__
    // Pin audio streaming worker strictly to Core 2 at elevated priority 0x2B (Core 0 = Deko3D, Core 3 = OS)
    (void)svcSetThreadCoreMask(CUR_THREAD_HANDLE, 2, 1U << 2);
    (void)svcSetThreadPriority(CUR_THREAD_HANDLE, 0x2B);
#endif

    // Heap-allocate batch buffers so feeder_thread_main() keeps a tiny (< 1 KiB) stack frame!
    std::vector<PendingRequest> req_batch(kPendingSlots);
    std::vector<std::unique_ptr<AudioStream>> opened_streams(kPendingSlots);
    std::vector<int> target_hw(kPendingSlots, -1);

    auto prev_tp = std::chrono::steady_clock::now();
    while (!stopping_.load(std::memory_order_acquire)) {
        bool any_req = false;
        std::uint64_t batch_seq = 0u;
        {
            std::unique_lock<std::mutex> lk(mutex_);
            cv_.wait_for(lk, std::chrono::milliseconds(10), [this]() {
                return stopping_.load(std::memory_order_acquire) ||
                       se_cache_clear_req_.load(std::memory_order_acquire) ||
                       has_pending_work_locked() ||
                       control_dirty_;
            });
            if (stopping_.load(std::memory_order_acquire)) break;

            batch_seq = command_seq_;
            for (std::size_t i = 0u; i < kPendingSlots; ++i) {
                if (pending_[i].valid) {
                    req_batch[i] = std::move(pending_[i]);
                    pending_[i] = PendingRequest{};
                    any_req = true;
                } else {
                    req_batch[i].valid = false;
                }
            }
        }

        if (se_cache_clear_req_.exchange(false, std::memory_order_acq_rel) && se_pcm_cache_) {
            se_pcm_cache_->entries.clear();
            se_pcm_cache_->total_bytes = 0u;
            se_pcm_cache_->use_seq = 0u;
            se_cache_bytes_.store(0u, std::memory_order_release);
            se_cache_entries_.store(0u, std::memory_order_release);
        }

        // Load & open streams OUTSIDE mutex_ so Core 0 never blocks on SD/VFS I/O or Vorbis init!
        if (any_req) {
            for (std::size_t i = 0u; i < kPendingSlots; ++i) {
                opened_streams[i].reset();
                PendingRequest& r = req_batch[i];
                if (!r.valid || r.stop_only) continue;
                opened_streams[i] = open_request_stream_core2(r);
            }
        }

        const auto now_tp = std::chrono::steady_clock::now();
        const float dt_sec = std::clamp(
            std::chrono::duration<float>(now_tp - prev_tp).count(), 0.0f, 0.1f);
        prev_tp = now_tp;

        if (any_req) {
            std::unique_lock<std::mutex> lk(mutex_);
            if (stopping_.load(std::memory_order_acquire)) break;

            std::array<bool, kTotalHwVoices> hw_reserved{};
            std::fill(target_hw.begin(), target_hw.end(), -1);
            bool need_dma_sync = false;
            [[maybe_unused]] bool drv_dirty = false;

            auto start_hw_voice = [&](int hw_idx, int logical_ch, std::unique_ptr<AudioStream> st,
                                      const PendingRequest& r, SlotDesiredState& ds) {
                if (hw_voices_[static_cast<std::size_t>(hw_idx)].active) {
                    release_hw_voice_locked(hw_idx);
                }
                if (!st) {
                    ds.loading = false;
                    ds.pending_seek_ms = -1;
                    return;
                }

                HwVoiceSlot& v = hw_voices_[static_cast<std::size_t>(hw_idx)];
                v.stream = std::move(st);
                v.logical_ch = logical_ch;
                v.bus = r.bus;
                v.loop_count = ds.loop_count;
                v.loop = is_looping_count(v.loop_count);
                v.loops_done = 0;
                v.loop_start_ms = ds.loop_start_ms;
                v.loop_end_ms = ds.loop_end_ms;
                v.pending_seek_ms = ds.pending_seek_ms;
                ds.pending_seek_ms = -1;
                v.paused = ds.paused;
                v.sample_rate = std::max(1, v.stream->sample_rate());
                v.channels = std::clamp(v.stream->channels(), 1, 2);
                v.cached_total_ms = v.stream->total_time_ms();
                v.cached_pos_ms = clamp_pos_ms(v.pending_seek_ms, v.cached_total_ms);
                v.script_vol = ds.script_vol;
                v.pitch = clamp_pitch(ds.pitch);
                v.pan = clamp_pan(ds.pan);
                v.fade_gain = 1.0f;
                v.fade_step_per_sec = 0.0f;
                v.eof_reached = false;
                v.start_seq = ++voice_alloc_seq_;
                v.active_key = r.key;

#ifdef __SWITCH__
                if (driver_inited_ && !v.dma_drop_pending) {
                    if (!configure_hw_voice_locked(v)) {
                        release_hw_voice_locked(hw_idx);
                        ds.loading = false;
                        return;
                    }
                    drv_dirty = true;
                }
#endif
                v.active = true;
                if (logical_ch >= 0 && logical_ch < kLogicalChannels) {
                    LogicalChannel& lc = logical_channels_[static_cast<std::size_t>(logical_ch)];
                    lc.bus = r.bus;
                    lc.loop = v.loop;
                    lc.loop_count = v.loop_count;
                    lc.loop_start_ms = v.loop_start_ms;
                    lc.loop_end_ms = v.loop_end_ms;
                    lc.script_vol = v.script_vol;
                    lc.pitch = v.pitch;
                    lc.pan = v.pan;
                    lc.active = true;
                    lc.paused = v.paused;
                    lc.cached_pos_ms = v.cached_pos_ms;
                    lc.cached_total_ms = v.cached_total_ms;
                    lc.hw_voice_idx = hw_idx;
                    lc.start_seq = v.start_seq;
                    lc.active_key = r.key;
                }
                ds.loading = false;
            };

            // Sub-pass 1: Process stop_only / open-failure requests and reserve/release targets.
            // Slot 0: BGM (dedicated Voice 0)
            if (req_batch[0].valid && req_batch[0].play_gen == desired_[0].play_gen) {
                if (req_batch[0].stop_only || !opened_streams[0]) {
                    release_hw_voice_locked(0);
                    desired_[0].loading = false;
                    desired_[0].pending_seek_ms = -1;
                    drv_dirty = true;
                } else {
                    target_hw[0] = 0;
                    hw_reserved[0] = true;
                    if (hw_voices_[0].active) {
                        release_hw_voice_locked(0);
                        drv_dirty = true;
                    }
                    if (hw_voices_[0].dma_drop_pending) {
                        need_dma_sync = true;
                    }
                }
            }

            // Slots 1..50: Logical channels 0..49 pooled onto HW Voices 1..23
            for (int ch = 0; ch < kLogicalChannels; ++ch) {
                const std::size_t p_idx = static_cast<std::size_t>(1 + ch);
                if (!req_batch[p_idx].valid || req_batch[p_idx].play_gen != desired_[p_idx].play_gen) {
                    continue;
                }

                LogicalChannel& lc = logical_channels_[static_cast<std::size_t>(ch)];
                if (req_batch[p_idx].stop_only || !opened_streams[p_idx]) {
                    if (lc.hw_voice_idx >= kPooledHwVoiceStart && lc.hw_voice_idx < kTotalHwVoices) {
                        release_hw_voice_locked(lc.hw_voice_idx);
                        drv_dirty = true;
                    }
                    lc.active = false;
                    lc.paused = false;
                    lc.hw_voice_idx = -1;
                    lc.active_key.clear();
                    desired_[p_idx].loading = false;
                    desired_[p_idx].pending_seek_ms = -1;
                } else {
                    const int hw_idx = allocate_hw_voice_locked(ch, hw_reserved);
                    if (hw_idx >= kPooledHwVoiceStart && hw_idx < kTotalHwVoices) {
                        hw_reserved[static_cast<std::size_t>(hw_idx)] = true;
                        target_hw[p_idx] = hw_idx;
                        if (hw_voices_[static_cast<std::size_t>(hw_idx)].active) {
                            release_hw_voice_locked(hw_idx);
                            drv_dirty = true;
                        }
                        if (hw_voices_[static_cast<std::size_t>(hw_idx)].dma_drop_pending) {
                            need_dma_sync = true;
                        }
                    } else {
                        desired_[p_idx].loading = false;
                        desired_[p_idx].pending_seek_ms = -1;
                    }
                }
            }

            apply_control_dirty_locked(drv_dirty);

#ifdef __SWITCH__
            if (need_dma_sync && driver_inited_) {
                std::uint32_t dropped_mask = 0u;
                for (int i = 0; i < kTotalHwVoices; ++i) {
                    if (hw_voices_[static_cast<std::size_t>(i)].dma_drop_pending) {
                        dropped_mask |= (1u << static_cast<unsigned>(i));
                    }
                }
                if (dropped_mask != 0u) {
                    (void)audrvUpdate(&drv_);
                    drv_dirty = false;
                    if (!stopping_.load(std::memory_order_acquire) && !focus_paused_) {
                        lk.unlock();
                        wait_one_audren_frame_bounded();
                        lk.lock();
                        if (stopping_.load(std::memory_order_acquire)) break;
                        for (int i = 0; i < kTotalHwVoices; ++i) {
                            if (dropped_mask & (1u << static_cast<unsigned>(i))) {
                                hw_voices_[static_cast<std::size_t>(i)].dma_drop_pending = false;
                                hw_voices_[static_cast<std::size_t>(i)].drop_update_sent = false;
                                hw_voices_[static_cast<std::size_t>(i)].drop_elapsed_sec = 0.0f;
                            }
                        }
                    }
                }
            }
#else
            (void)need_dma_sync;
#endif

            // Sub-pass 2: Activate reserved voices (re-checking play_gen in case superseded during wait).
            for (std::size_t p_idx = 0u; p_idx < kPendingSlots; ++p_idx) {
                const int hw_idx = target_hw[p_idx];
                if (hw_idx < 0) continue;
                if (req_batch[p_idx].play_gen != desired_[p_idx].play_gen) continue;
                start_hw_voice(hw_idx, static_cast<int>(p_idx) - 1,
                               std::move(opened_streams[p_idx]), req_batch[p_idx],
                               desired_[p_idx]);
            }

#ifdef __SWITCH__
            if (drv_dirty && driver_inited_) {
                (void)audrvUpdate(&drv_);
            }
#endif
        }

        // Destroy any unused/superseded opened streams OUTSIDE mutex_.
        for (std::size_t i = 0u; i < kPendingSlots; ++i) {
            opened_streams[i].reset();
        }

        // Pump PCM decoding OUTSIDE mutex_ (zero OGG/PCM decode under ANY lock!), then commit driver updates.
        pump_streams_and_driver(dt_sec);

        {
            std::lock_guard<std::mutex> lk(mutex_);
            if (batch_seq > processed_seq_) {
                processed_seq_ = batch_seq;
            }
            flush_cv_.notify_all();
        }
    }
}

std::size_t AudrenMixer::decode_frames_with_loop(AudioStream& st, std::int16_t* dst_pcm,
                                                 std::size_t max_frames, int loop_count,
                                                 int& loops_done, int loop_start_ms,
                                                 int loop_end_ms, bool& out_eof) {
    out_eof = false;
    if (!dst_pcm || max_frames == 0u) return 0u;
    const int sr = std::max(1, st.sample_rate());
    const int ch = std::max(1, st.channels());
    const bool looping = is_looping_count(loop_count);
    const bool has_explicit_ms = (loop_end_ms > loop_start_ms) || (loop_start_ms > 0);

    bool has_loop_window = false;
    std::int64_t loop_start_frame = 0;
    std::int64_t loop_end_frame = 0;
    if (looping) {
        if (has_explicit_ms) {
            loop_start_frame = ms_to_frames(loop_start_ms, sr);
            if (loop_end_ms > loop_start_ms) {
                loop_end_frame = ms_to_frames(loop_end_ms, sr);
                has_loop_window = true;
            }
        } else {
            // Prefer exact sample-level Ogg Vorbis LOOPSTART/LOOPLENGTH tags when present.
            const std::int64_t tag_start = st.loop_start_frame();
            const std::int64_t tag_end = st.loop_end_frame();
            if (tag_start >= 0 && tag_end > tag_start) {
                loop_start_frame = tag_start;
                loop_end_frame = tag_end;
                has_loop_window = true;
            }
        }
    }

    std::size_t filled = 0u;
    int guard = 0;
    while (filled < max_frames && guard++ < 8) {
        std::size_t want = max_frames - filled;
        if (has_loop_window) {
            const std::int64_t cur = st.current_frame();
            if (cur >= loop_end_frame) {
                const bool infinite = (loop_count < 0);
                const bool more = (loop_count > 1 && (loops_done + 1) < loop_count);
                if (infinite || more) {
                    if (loops_done < std::numeric_limits<int>::max()) ++loops_done;
                    if (!st.seek_frame(loop_start_frame)) {
                        out_eof = true;
                        break;
                    }
                    continue;
                }
                out_eof = true;
                break;
            }
            const std::int64_t rem = loop_end_frame - cur;
            if (rem < static_cast<std::int64_t>(want)) {
                want = static_cast<std::size_t>(rem);
            }
        }

        const std::size_t got = st.read_frames(dst_pcm + filled * static_cast<std::size_t>(ch), want);
        if (got > 0u) {
            filled += got;
            continue;
        }

        // Reached stream EOF
        const bool infinite = (loop_count < 0);
        const bool more = (loop_count > 1 && (loops_done + 1) < loop_count);
        if (infinite || more) {
            if (loops_done < std::numeric_limits<int>::max()) ++loops_done;
            const bool rewound = (loop_start_frame > 0) ? st.seek_frame(loop_start_frame) : st.rewind();
            if (!rewound) {
                out_eof = true;
                break;
            }
            continue;
        }
        out_eof = true;
        break;
    }
    return filled;
}

void AudrenMixer::pump_streams_and_driver(float dt_sec) {
    struct DecodeJob {
        int hw_idx = -1;
        int buf_idx = -1;
        std::int16_t* slot_ptr = nullptr;
        std::size_t max_frames = 0u;
        std::size_t frame_bytes = 0u;
        int loop_count = 0;
        int loop_start_ms = 0;
        int loop_end_ms = 0;
        int pending_seek_ms = -1;
        std::size_t decoded_frames = 0u;
        bool hit_eof = false;
        int start_pos_ms = 0;
        int new_pos_ms = 0;
    };

    std::vector<DecodeJob> jobs;
    jobs.reserve(16u);

    {
        std::unique_lock<std::mutex> lk(mutex_);
        [[maybe_unused]] bool drv_dirty = false;
        apply_control_dirty_locked(drv_dirty);
        if (focus_paused_) {
#ifdef __SWITCH__
            if (drv_dirty && driver_inited_) {
                (void)audrvUpdate(&drv_);
            }
#endif
            return;
        }

#ifdef __SWITCH__
        if (driver_inited_) {
            // Flush active-voice wavebufs cleanly on pending_seek_ms using safe DMA bank sync.
            // Idle voices released on natural EOF already sent audrvUpdate at the end of the prior
            // pump; let them retire after 2 audren frames (>= 10 ms) without stalling Core 2 for 5 ms
            // unless an active voice is waiting to reconfigure immediately.
            std::uint32_t dropped_mask = 0u;
            for (int i = 0; i < kTotalHwVoices; ++i) {
                HwVoiceSlot& v = hw_voices_[static_cast<std::size_t>(i)];
                if (!v.active && v.dma_drop_pending && v.drop_update_sent) {
                    v.drop_elapsed_sec += dt_sec;
                    if (v.drop_elapsed_sec >= 0.010f) {
                        v.dma_drop_pending = false;
                        v.drop_update_sent = false;
                        v.drop_elapsed_sec = 0.0f;
                    }
                }
                if (v.active && v.stream && v.pending_seek_ms >= 0) {
                    if (v.hw_configured && has_in_flight_wavebuf_locked(v)) {
                        audrvVoiceStop(&drv_, v.voice_id);
                        if (!v.dma_drop_pending) {
                            v.dma_bank ^= 1u;
                            v.dma_drop_pending = true;
                        }
                        v.drop_update_sent = false;
                        v.drop_elapsed_sec = 0.0f;
                        reset_wavebuf_tracking_locked(v);
                        drv_dirty = true;
                    }
                    v.eof_reached = false;
                }
                if (v.active && v.dma_drop_pending) {
                    dropped_mask |= (1u << static_cast<unsigned>(i));
                }
            }
            if (dropped_mask != 0u) {
                (void)audrvUpdate(&drv_);
                drv_dirty = false;
                if (stopping_.load(std::memory_order_acquire) || focus_paused_) {
                    return;
                }
                lk.unlock();
                wait_one_audren_frame_bounded();
                lk.lock();
                if (stopping_.load(std::memory_order_acquire)) {
                    return;
                }
                for (int i = 0; i < kTotalHwVoices; ++i) {
                    if (dropped_mask & (1u << static_cast<unsigned>(i))) {
                        HwVoiceSlot& v = hw_voices_[static_cast<std::size_t>(i)];
                        v.dma_drop_pending = false;
                        v.drop_update_sent = false;
                        v.drop_elapsed_sec = 0.0f;
                    }
                }
                apply_control_dirty_locked(drv_dirty);
                if (focus_paused_) {
                    if (drv_dirty && driver_inited_) {
                        (void)audrvUpdate(&drv_);
                    }
                    return;
                }
            }
        }
#endif

        for (int i = 0; i < kTotalHwVoices; ++i) {
            HwVoiceSlot& v = hw_voices_[static_cast<std::size_t>(i)];
            if (!v.active || !v.stream) continue;

            if (v.fade_step_per_sec > 0.0f) {
                v.fade_gain -= v.fade_step_per_sec * dt_sec;
                if (v.fade_gain <= 0.0f) {
                    release_hw_voice_locked(i);
                    drv_dirty = true;
                    continue;
                }
            }

#ifdef __SWITCH__
            if (!v.hw_configured && driver_inited_ && !v.dma_drop_pending) {
                if (!configure_hw_voice_locked(v)) {
                    release_hw_voice_locked(i);
                    drv_dirty = true;
                    continue;
                }
                drv_dirty = true;
            }
#endif
            if (v.paused) continue;

            const std::size_t ds_idx = (v.logical_ch < 0)
                ? 0u
                : static_cast<std::size_t>(1 + v.logical_ch);

#ifdef __SWITCH__
            if (!driver_inited_ || !v.hw_configured || !mempool_ptr_) continue;
            audrvVoiceSetVolume(&drv_, v.voice_id, compute_effective_volume_locked(v));
            reap_finished_wavebufs_locked(v);
            update_voice_cached_pos_locked(v, v.cached_pos_ms);

            if (v.pending_seek_ms >= 0) {
                if (has_in_flight_wavebuf_locked(v)) {
                    // Concurrent seek arrived while Phase 0 was unlocked; defer to next Phase 0 flush.
                    continue;
                }
                v.eof_reached = false;
            }

            const int ch = v.stream->channels();
            const std::size_t frame_bytes = pcm16_frame_bytes(ch);
            const std::size_t max_frames_per_slot = wavebuf_frames_per_slot(ch);
            auto* pool_base = static_cast<std::uint8_t*>(mempool_ptr_);

            for (int b = 0; b < kBuffersPerVoice; ++b) {
                AudioDriverWaveBuf& wb = v.wavebufs[static_cast<std::size_t>(b)];
                if (wb.state == AudioDriverWaveBufState_Playing ||
                    wb.state == AudioDriverWaveBufState_Queued ||
                    wb.state == AudioDriverWaveBufState_Waiting) {
                    continue;
                }
                if (v.eof_reached && v.pending_seek_ms < 0) continue;

                const std::size_t slot_index =
                    (static_cast<std::size_t>(i) * static_cast<std::size_t>(kDmaBanksPerVoice) +
                     static_cast<std::size_t>(v.dma_bank & 1u)) *
                        static_cast<std::size_t>(kBuffersPerVoice) +
                    static_cast<std::size_t>(b);
                DecodeJob job{};
                job.hw_idx = i;
                job.buf_idx = b;
                job.slot_ptr = reinterpret_cast<std::int16_t*>(pool_base + wavebuf_slot_offset(slot_index));
                job.max_frames = max_frames_per_slot;
                job.frame_bytes = frame_bytes;
                job.loop_count = v.loop_count;
                job.loop_start_ms = v.loop_start_ms;
                job.loop_end_ms = v.loop_end_ms;
                job.pending_seek_ms = v.pending_seek_ms;
                if (v.pending_seek_ms >= 0) {
                    v.pending_seek_ms = -1;
                    if (ds_idx < kPendingSlots && !desired_[ds_idx].loading) {
                        desired_[ds_idx].pending_seek_ms = -1;
                    }
                }
                jobs.push_back(job);
            }
#else
            if (v.pending_seek_ms >= 0) {
                v.eof_reached = false;
                DecodeJob job{};
                job.hw_idx = i;
                job.buf_idx = -1;
                job.pending_seek_ms = v.pending_seek_ms;
                v.pending_seek_ms = -1;
                if (ds_idx < kPendingSlots && !desired_[ds_idx].loading) {
                    desired_[ds_idx].pending_seek_ms = -1;
                }
                jobs.push_back(job);
            }
#endif
        }
    }

    // Execute all Vorbis/WAV seeks and PCM decoding on Core 2 completely OUTSIDE mutex_!
    // (v.stream is exclusively owned by feeder_thread_main until feeder_thread_.join() in shutdown().)
    std::array<bool, kTotalHwVoices> voice_hit_eof{};
    for (DecodeJob& job : jobs) {
        HwVoiceSlot& v = hw_voices_[static_cast<std::size_t>(job.hw_idx)];
        if (!v.stream) continue;
        if (voice_hit_eof[static_cast<std::size_t>(job.hw_idx)] && job.pending_seek_ms < 0) {
            job.hit_eof = true;
            continue;
        }
        if (job.pending_seek_ms >= 0) {
            if (job.pending_seek_ms > 0 || v.stream->current_frame() != 0) {
                (void)v.stream->seek_ms(job.pending_seek_ms);
            }
            voice_hit_eof[static_cast<std::size_t>(job.hw_idx)] = false;
        }
        job.start_pos_ms = v.stream->position_ms();
        if (job.slot_ptr && job.max_frames > 0u) {
            job.decoded_frames = decode_frames_with_loop(
                *v.stream, job.slot_ptr, job.max_frames, job.loop_count,
                v.loops_done, job.loop_start_ms, job.loop_end_ms, job.hit_eof);
            if (job.hit_eof && !is_looping_count(job.loop_count)) {
                voice_hit_eof[static_cast<std::size_t>(job.hw_idx)] = true;
            }
        }
        job.new_pos_ms = v.stream->position_ms();
    }

    // Commit decoded DMA wavebufs and timing back under brief mutex_.
    // NEVER discard decoded buffers/timing if focus_paused_ flipped true during Phase 2!
    {
        std::lock_guard<std::mutex> lk(mutex_);
        [[maybe_unused]] bool drv_dirty = false;
        apply_control_dirty_locked(drv_dirty);

        for (const DecodeJob& job : jobs) {
            HwVoiceSlot& v = hw_voices_[static_cast<std::size_t>(job.hw_idx)];
            if (!v.active || !v.stream) continue;
            if (job.hit_eof) {
                v.eof_reached = true;
            }
#ifdef __SWITCH__
            if (driver_inited_ && v.hw_configured && job.buf_idx >= 0 && job.decoded_frames > 0u) {
                const std::size_t pcm_bytes = job.decoded_frames * job.frame_bytes;
                const std::size_t flush_bytes = align_up_sz(pcm_bytes, AUDREN_BUFFER_ALIGNMENT);
                if (flush_bytes > pcm_bytes) {
                    std::memset(reinterpret_cast<std::uint8_t*>(job.slot_ptr) + pcm_bytes, 0,
                                flush_bytes - pcm_bytes);
                }
                armDCacheFlush(job.slot_ptr, flush_bytes);

                const std::size_t b_idx = static_cast<std::size_t>(job.buf_idx);
                AudioDriverWaveBuf& wb = v.wavebufs[b_idx];
                wb = AudioDriverWaveBuf{};
                wb.data_raw = job.slot_ptr;
                wb.size = flush_bytes; // 64-byte aligned (zero-padded <= kSlotBytes); end_sample_offset bounds playback
                wb.start_sample_offset = 0;
                wb.end_sample_offset = static_cast<s32>(job.decoded_frames);
                wb.is_looping = false;
                if (audrvVoiceAddWaveBuf(&drv_, v.voice_id, &wb)) {
                    v.wavebuf_frames[b_idx] = job.decoded_frames;
                    v.wavebuf_start_ms[b_idx] = job.start_pos_ms;
                    v.wavebuf_order[b_idx] = v.next_wavebuf_order++;
                    v.wavebuf_active[b_idx] = true;
                    drv_dirty = true;
                }
            }
            update_voice_cached_pos_locked(v, job.new_pos_ms);
#else
            const int clamped_pos = clamp_pos_ms(job.new_pos_ms, v.cached_total_ms);
            v.cached_pos_ms = clamped_pos;
            if (v.logical_ch >= 0 && v.logical_ch < kLogicalChannels) {
                logical_channels_[static_cast<std::size_t>(v.logical_ch)].cached_pos_ms = clamped_pos;
            }
#endif
        }

#ifdef __SWITCH__
        if (driver_inited_) {
            for (int i = 0; i < kTotalHwVoices; ++i) {
                HwVoiceSlot& v = hw_voices_[static_cast<std::size_t>(i)];
                if (!v.active || !v.hw_configured) continue;
                const bool any_in_flight = has_in_flight_wavebuf_locked(v);
                if (any_in_flight && !audrvVoiceIsPlaying(&drv_, v.voice_id) &&
                    !focus_paused_ && !v.paused) {
                    audrvVoiceStart(&drv_, v.voice_id);
                    drv_dirty = true;
                } else if (!any_in_flight && v.eof_reached && v.pending_seek_ms < 0) {
                    release_hw_voice_locked(i);
                    drv_dirty = true;
                } else if (focus_paused_) {
                    audrvVoiceSetPaused(&drv_, v.voice_id, true);
                    drv_dirty = true;
                }
            }
            if (!focus_paused_ || drv_dirty) {
                (void)audrvUpdate(&drv_);
                for (HwVoiceSlot& v : hw_voices_) {
                    if (!v.active && v.dma_drop_pending && !v.drop_update_sent) {
                        v.drop_update_sent = true;
                        v.drop_elapsed_sec = 0.0f;
                    }
                }
            }
        }
#endif
    }
}

} // namespace winter::audio
