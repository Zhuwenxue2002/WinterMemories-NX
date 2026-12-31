#pragma once

#include "audio/AudrenMixer.hpp"
#include "mv/MvTypes.hpp"
#include "vfs/RpgmvVfs.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace winter::app {

// Bridges `mv::IMvAudioSink` (called on Core 0 by QuickJS WebAudio shim) onto the 48-voice
// native `audio::AudrenMixer` (streaming `.rpgmvo` XOR + Vorbis decoding strictly on Core 2).
// ZERO direct low-level audio driver calls in this translation unit!
class MvAudrenSink final : public mv::IMvAudioSink {
public:
    MvAudrenSink() = default;
    ~MvAudrenSink() override;

    MvAudrenSink(const MvAudrenSink&) = delete;
    MvAudrenSink& operator=(const MvAudrenSink&) = delete;

    // Non-owning references to initialized mixer and mounted VFS.
    // Sets AudrenMixer master volumes to (100, 100, 100) for 100% original MV passthrough.
    bool init(audio::AudrenMixer& mixer, const vfs::RpgmvVfs& vfs);
    void shutdown();

    // Forwarded from AppletLifecycle focus loss/gain.
    void set_focus_paused(bool paused);

    // mv::IMvAudioSink overrides (Core 0)
    mv::AudioHandle create_voice(std::string_view virtual_url) override;
    void destroy_voice(mv::AudioHandle h) override;
    void play(mv::AudioHandle h, bool loop, double offset_sec, float volume, float pitch,
              float pan) override;
    void stop(mv::AudioHandle h) override;
    void set_params(mv::AudioHandle h, float volume, float pitch, float pan) override;
    void fade_in(mv::AudioHandle h, float duration_sec) override;
    void fade_out(mv::AudioHandle h, float duration_sec) override;
    void set_master_volume(float volume) override;
    [[nodiscard]] bool is_ready(mv::AudioHandle h) const override;
    [[nodiscard]] bool is_playing(mv::AudioHandle h) const override;
    [[nodiscard]] double seek_seconds(mv::AudioHandle h) const override;
    void tick(double dt_sec, std::vector<mv::AudioHandle>& out_finished) override;

    [[nodiscard]] std::size_t live_voice_count() const noexcept { return voices_.size(); }
    [[nodiscard]] std::uint64_t play_count() const noexcept { return play_count_; }
    [[nodiscard]] std::uint64_t stream_open_failures() const noexcept {
        return open_failures_ ? open_failures_->load(std::memory_order_relaxed) : 0u;
    }
    // Core-2 short-SE PCM16 LRU cache diagnostics forwarded from AudrenMixer
    [[nodiscard]] std::uint64_t se_cache_hits() const noexcept {
        return mixer_ ? mixer_->se_cache_hits() : 0u;
    }
    [[nodiscard]] std::uint64_t se_cache_misses() const noexcept {
        return mixer_ ? mixer_->se_cache_misses() : 0u;
    }
    [[nodiscard]] std::uint64_t se_cache_evictions() const noexcept {
        return mixer_ ? mixer_->se_cache_evictions() : 0u;
    }
    [[nodiscard]] std::uint64_t se_cache_bypassed() const noexcept {
        return mixer_ ? mixer_->se_cache_bypassed() : 0u;
    }
    [[nodiscard]] std::size_t se_cache_bytes() const noexcept {
        return mixer_ ? mixer_->se_cache_bytes() : 0u;
    }
    [[nodiscard]] std::size_t se_cache_entries() const noexcept {
        return mixer_ ? mixer_->se_cache_entries() : 0u;
    }

private:
    enum class TrackKind : std::uint8_t { Bgm = 0, Bgs = 1, Me = 2, Se = 3 };

    struct VoiceEntry {
        mv::AudioHandle handle = 0u;
        std::string url;
        TrackKind kind = TrackKind::Se;
        int logical_ch = -2; // -2=unbound, -1=dedicated HW Voice 0 (BGM), 0..49=pooled logical
        bool active = false;
        bool loop = false;
        float volume = 1.0f;      // [0, 1] raw MV gain
        float pitch = 1.0f;       // [0.25, 4.0]
        float pan = 0.0f;
        float fade_gain = 1.0f;   // [0, 1]
        float fade_target = 1.0f;
        float fade_rate = 0.0f;   // gain/sec (0 = idle)
        bool stop_on_fade_zero = false;
        double last_pos_sec = 0.0;
    };

    static TrackKind classify_url(std::string_view url) noexcept;
    static audio::ChannelBus bus_for_kind(TrackKind kind) noexcept;
    int acquire_channel(TrackKind kind, mv::AudioHandle owner);
    void release_channel(VoiceEntry& v);
    void apply_effective_volume(const VoiceEntry& v);
    void queue_finished(mv::AudioHandle h);
    void erase_queued_finished(mv::AudioHandle h);

    audio::AudrenMixer* mixer_ = nullptr;
    const vfs::RpgmvVfs* vfs_ = nullptr;
    std::shared_ptr<std::atomic<bool>> alive_flag_;
    std::shared_ptr<std::atomic<std::uint64_t>> open_failures_;
    mv::AudioHandle next_handle_ = 1u;
    float master_volume_ = 1.0f;
    std::uint64_t play_count_ = 0u;
    mv::AudioHandle bgm_hw0_owner_ = 0u;
    std::array<mv::AudioHandle, audio::AudrenMixer::kLogicalChannels> ch_owners_{};
    int se_rr_cursor_ = 3; // 0..1 BGS, 2 ME, 3..22 SE pool (23 pooled HW slots)
    FlatMap<mv::AudioHandle, VoiceEntry> voices_;
    std::vector<mv::AudioHandle> evicted_finished_;
};

} // namespace winter::app
