#include "app/MvAudrenSink.hpp"

#include "audio/AudioDecoder.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <utility>

namespace winter::app {

namespace {

bool contains_ci(std::string_view hay, std::string_view needle) noexcept {
    if (needle.empty() || hay.size() < needle.size()) return false;
    for (std::size_t i = 0u; i + needle.size() <= hay.size(); ++i) {
        bool ok = true;
        for (std::size_t j = 0u; j < needle.size(); ++j) {
            if (std::tolower(static_cast<unsigned char>(hay[i + j])) !=
                std::tolower(static_cast<unsigned char>(needle[j]))) {
                ok = false;
                break;
            }
        }
        if (ok) return true;
    }
    return false;
}

inline float clamp_gain(float v) noexcept {
    if (!std::isfinite(v) || v <= 0.0f) return 0.0f;
    return std::min(v, audio::AudrenMixer::kMaxVoiceGain);
}

inline float clamp_pitch(float p) noexcept {
    if (!std::isfinite(p) || p <= 0.0f) return 1.0f;
    return std::clamp(p, audio::AudrenMixer::kMinPitch, audio::AudrenMixer::kMaxPitch);
}

inline float clamp_pan(float p) noexcept {
    if (!std::isfinite(p)) return 0.0f;
    return std::clamp(p, -1.0f, 1.0f);
}

// Canonicalizes MV SE URLs so `audio/se/Click`, `audio/se/Click.ogg`, and `audio/se/Click.rpgmvo`
// hit the exact same Core-2 short-SE PCM16 LRU cache entry inside AudrenMixer.
std::string canonical_se_cache_key(std::string_view url) {
    std::string key = vfs::RpgmvVfs::normalize_path(url);
    if (key.size() >= 7u && key.compare(key.size() - 7u, 7u, ".rpgmvo") == 0) {
        key.resize(key.size() - 7u);
    } else if (key.size() >= 4u && key.compare(key.size() - 4u, 4u, ".ogg") == 0) {
        key.resize(key.size() - 4u);
    }
    return key;
}

} // namespace

MvAudrenSink::~MvAudrenSink() { shutdown(); }

bool MvAudrenSink::init(audio::AudrenMixer& mixer, const vfs::RpgmvVfs& vfs) {
    shutdown();
    if (!mixer.is_initialized()) return false;
    mixer_ = &mixer;
    vfs_ = &vfs;
    alive_flag_ = std::make_shared<std::atomic<bool>>(true);
    open_failures_ = std::make_shared<std::atomic<std::uint64_t>>(0u);
    next_handle_ = 1u;
    master_volume_ = 1.0f;
    play_count_ = 0u;
    bgm_hw0_owner_ = 0u;
    ch_owners_.fill(0u);
    se_rr_cursor_ = 3;
    voices_.clear();
    evicted_finished_.clear();

    // 100% original RPG Maker MV volume passthrough (zero hidden scaling).
    mixer_->set_master_volumes(100, 100, 100);
    return true;
}

void MvAudrenSink::shutdown() {
    if (alive_flag_) {
        alive_flag_->store(false, std::memory_order_release);
    }
    if (mixer_) {
        mixer_->stop_all();
    }
    voices_.clear();
    evicted_finished_.clear();
    bgm_hw0_owner_ = 0u;
    ch_owners_.fill(0u);
    se_rr_cursor_ = 3;
    mixer_ = nullptr;
    vfs_ = nullptr;
}

void MvAudrenSink::set_focus_paused(bool paused) {
    if (mixer_) mixer_->set_focus_paused(paused);
}

MvAudrenSink::TrackKind MvAudrenSink::classify_url(std::string_view url) noexcept {
    if (contains_ci(url, "audio/bgm/") || contains_ci(url, "/bgm/")) return TrackKind::Bgm;
    if (contains_ci(url, "audio/bgs/") || contains_ci(url, "/bgs/")) return TrackKind::Bgs;
    if (contains_ci(url, "audio/me/") || contains_ci(url, "/me/")) return TrackKind::Me;
    return TrackKind::Se;
}

audio::ChannelBus MvAudrenSink::bus_for_kind(TrackKind kind) noexcept {
    switch (kind) {
    case TrackKind::Bgm:
        return audio::ChannelBus::Bgm;
    case TrackKind::Bgs:
        return audio::ChannelBus::Bgm;
    case TrackKind::Me:
        return audio::ChannelBus::Voice;
    case TrackKind::Se:
        return audio::ChannelBus::Se;
    }
    return audio::ChannelBus::Se;
}

int MvAudrenSink::acquire_channel(TrackKind kind, mv::AudioHandle owner) {
    auto detach_prev = [&](mv::AudioHandle prev) {
        if (prev == 0u || prev == owner) return;
        auto it = voices_.find(prev);
        if (it != voices_.end()) {
            const bool was_active = it->second.active;
            it->second.logical_ch = -2;
            it->second.active = false;
            it->second.fade_rate = 0.0f;
            it->second.stop_on_fade_zero = false;
            if (was_active) {
                queue_finished(prev);
            }
        }
    };

    if (kind == TrackKind::Bgm) {
        detach_prev(bgm_hw0_owner_);
        bgm_hw0_owner_ = owner;
        return -1; // Dedicated HW Voice 0
    }

    if (kind == TrackKind::Bgs) {
        // Channels 0..1 reserved for BGS
        for (int ch = 0; ch <= 1; ++ch) {
            const mv::AudioHandle cur = ch_owners_[static_cast<std::size_t>(ch)];
            if (cur == owner || cur == 0u ||
                (mixer_ && !mixer_->is_channel_playing_or_loading(ch))) {
                detach_prev(cur);
                ch_owners_[static_cast<std::size_t>(ch)] = owner;
                return ch;
            }
        }
        detach_prev(ch_owners_[0]);
        ch_owners_[0] = owner;
        return 0;
    }

    if (kind == TrackKind::Me) {
        // Channel 2 reserved for ME (fanfare / voice clips)
        detach_prev(ch_owners_[2]);
        ch_owners_[2] = owner;
        return 2;
    }

    // Channels 3..22 pooled for SE (20 simultaneous slots).
    // Combined with BGS (0..1) and ME (2), 2 + 1 + 20 = 23 == (AudrenMixer::kTotalHwVoices - 1),
    // so an SE burst can NEVER evict an active looping BGS or playing ME from pooled HW voices!
    constexpr int kSeStart = 3;
    constexpr int kSeCount = audio::AudrenMixer::kTotalHwVoices - audio::AudrenMixer::kPooledHwVoiceStart - kSeStart;
    static_assert(kSeStart + kSeCount <= audio::AudrenMixer::kLogicalChannels && kSeCount >= 16);
    for (int step = 0; step < kSeCount; ++step) {
        const int ch = kSeStart + ((se_rr_cursor_ - kSeStart + step) % kSeCount);
        const mv::AudioHandle cur = ch_owners_[static_cast<std::size_t>(ch)];
        if (cur == owner || cur == 0u || (mixer_ && !mixer_->is_channel_playing_or_loading(ch))) {
            detach_prev(cur);
            ch_owners_[static_cast<std::size_t>(ch)] = owner;
            se_rr_cursor_ = kSeStart + ((ch - kSeStart + 1) % kSeCount);
            return ch;
        }
    }
    const int victim = se_rr_cursor_;
    se_rr_cursor_ = kSeStart + ((victim - kSeStart + 1) % kSeCount);
    detach_prev(ch_owners_[static_cast<std::size_t>(victim)]);
    ch_owners_[static_cast<std::size_t>(victim)] = owner;
    return victim;
}

void MvAudrenSink::release_channel(VoiceEntry& v) {
    if (v.logical_ch == -1) {
        if (bgm_hw0_owner_ == v.handle) bgm_hw0_owner_ = 0u;
    } else if (v.logical_ch >= 0 && v.logical_ch < audio::AudrenMixer::kLogicalChannels) {
        if (ch_owners_[static_cast<std::size_t>(v.logical_ch)] == v.handle) {
            ch_owners_[static_cast<std::size_t>(v.logical_ch)] = 0u;
        }
    }
    v.logical_ch = -2;
}

void MvAudrenSink::apply_effective_volume(const VoiceEntry& v) {
    if (!mixer_ || v.logical_ch < -1) return;
    const float eff = clamp_gain(v.volume * v.fade_gain * master_volume_);
    mixer_->set_channel_script_volume_float(v.logical_ch, eff);
}

void MvAudrenSink::queue_finished(mv::AudioHandle h) {
    if (h == 0u) return;
    if (std::find(evicted_finished_.begin(), evicted_finished_.end(), h) ==
        evicted_finished_.end()) {
        evicted_finished_.push_back(h);
    }
}

void MvAudrenSink::erase_queued_finished(mv::AudioHandle h) {
    if (h == 0u || evicted_finished_.empty()) return;
    std::erase(evicted_finished_, h);
}

mv::AudioHandle MvAudrenSink::create_voice(std::string_view virtual_url) {
    const mv::AudioHandle h = next_handle_++;
    if (next_handle_ == 0u) next_handle_ = 1u;
    VoiceEntry e{};
    e.handle = h;
    e.url = std::string(virtual_url);
    e.kind = classify_url(virtual_url);
    voices_.insert_or_assign(h, std::move(e));
    return h;
}

void MvAudrenSink::destroy_voice(mv::AudioHandle h) {
    if (h == 0u) return;
    stop(h);
    voices_.erase(h);
}

void MvAudrenSink::play(mv::AudioHandle h, bool loop, double offset_sec, float volume, float pitch,
                        float pan) {
    auto it = voices_.find(h);
    if (it == voices_.end() || !mixer_ || !vfs_ || !alive_flag_) return;

    VoiceEntry& v = it->second;
    erase_queued_finished(h);
    if (v.logical_ch >= -1) {
        // Reuse own channel if already bound to the matching track kind; otherwise release old.
        const bool same_bgm = (v.kind == TrackKind::Bgm && v.logical_ch == -1);
        const bool same_pool = (v.kind != TrackKind::Bgm && v.logical_ch >= 0);
        if (!same_bgm && !same_pool) {
            release_channel(v);
        }
    }

    const int ch = (v.logical_ch >= -1) ? v.logical_ch : acquire_channel(v.kind, h);
    v.logical_ch = ch;
    v.active = true;
    v.loop = loop;
    v.volume = clamp_gain(volume);
    v.pitch = clamp_pitch(pitch);
    v.pan = clamp_pan(pan);
    v.fade_gain = 1.0f;
    v.fade_target = 1.0f;
    v.fade_rate = 0.0f;
    v.stop_on_fade_zero = false;
    v.last_pos_sec = (std::isfinite(offset_sec) && offset_sec > 0.0) ? offset_sec : 0.0;

    const float eff_vol = clamp_gain(v.volume * v.fade_gain * master_volume_);
    const double clamped_ms = std::clamp(v.last_pos_sec * 1000.0, 0.0, 2147483000.0);
    const int seek_ms = static_cast<int>(std::llround(clamped_ms));
    const int loop_count = loop ? -1 : 0;

    // Stream factory runs strictly on Core 2 (zero main-thread PCM decoding).
    // Uses `RpgmvVfs::open_audio_stream` -> `AudioStream::open_stream` for streaming XOR + Vorbis,
    // automatically preserving 22050/32000/44100/48000 Hz, mono/stereo, and LOOPSTART/LOOPLENGTH.
    std::shared_ptr<std::atomic<bool>> alive = alive_flag_;
    std::shared_ptr<std::atomic<std::uint64_t>> fail_cnt = open_failures_;
    const vfs::RpgmvVfs* vfs_ptr = vfs_;
    std::string url_copy = v.url;
    audio::AudioStreamFactory factory = [alive, fail_cnt, vfs_ptr,
                                         url = std::move(url_copy)]() -> std::unique_ptr<audio::AudioStream> {
        if (!alive || !alive->load(std::memory_order_acquire) || !vfs_ptr) return nullptr;
        std::string err;
        auto bs = vfs_ptr->open_audio_stream(url, err);
        if (!bs) {
            if (fail_cnt) fail_cnt->fetch_add(1u, std::memory_order_relaxed);
            return nullptr;
        }
        auto st = audio::AudioStream::open_stream(std::move(bs), url);
        if (!st && fail_cnt) {
            fail_cnt->fetch_add(1u, std::memory_order_relaxed);
        }
        return st;
    };

    const std::string mixer_key =
        (v.kind == TrackKind::Se) ? canonical_se_cache_key(v.url) : v.url;
    mixer_->play_stream(ch, std::move(factory), mixer_key, bus_for_kind(v.kind), loop_count,
                        /*loop_start_ms=*/0, /*loop_end_ms=*/0, eff_vol, seek_ms, v.pitch, v.pan);
    ++play_count_;
}

void MvAudrenSink::stop(mv::AudioHandle h) {
    erase_queued_finished(h);
    auto it = voices_.find(h);
    if (it == voices_.end()) return;
    VoiceEntry& v = it->second;
    if (mixer_ && v.logical_ch >= -1) {
        if (v.logical_ch == -1) {
            if (bgm_hw0_owner_ == h) mixer_->stop_bgm(0);
        } else {
            if (ch_owners_[static_cast<std::size_t>(v.logical_ch)] == h) {
                mixer_->stop_dwave(v.logical_ch);
            }
        }
    }
    release_channel(v);
    v.active = false;
    v.fade_rate = 0.0f;
    v.stop_on_fade_zero = false;
}

void MvAudrenSink::set_params(mv::AudioHandle h, float volume, float pitch, float pan) {
    auto it = voices_.find(h);
    if (it == voices_.end()) return;
    VoiceEntry& v = it->second;
    v.volume = clamp_gain(volume);
    v.pitch = clamp_pitch(pitch);
    v.pan = clamp_pan(pan);
    if (mixer_ && v.active && v.logical_ch >= -1) {
        apply_effective_volume(v);
        mixer_->set_channel_pitch(v.logical_ch, v.pitch);
        mixer_->set_channel_pan(v.logical_ch, v.pan);
    }
}

void MvAudrenSink::fade_in(mv::AudioHandle h, float duration_sec) {
    auto it = voices_.find(h);
    if (it == voices_.end()) return;
    VoiceEntry& v = it->second;
    v.stop_on_fade_zero = false;
    v.fade_target = 1.0f;
    if (!std::isfinite(duration_sec) || duration_sec <= 1e-4f) {
        v.fade_gain = 1.0f;
        v.fade_rate = 0.0f;
    } else {
        v.fade_gain = 0.0f;
        v.fade_rate = 1.0f / duration_sec;
    }
    if (v.active) apply_effective_volume(v);
}

void MvAudrenSink::fade_out(mv::AudioHandle h, float duration_sec) {
    auto it = voices_.find(h);
    if (it == voices_.end()) return;
    VoiceEntry& v = it->second;
    if (!std::isfinite(duration_sec) || duration_sec <= 1e-4f) {
        const bool was_active = v.active;
        const bool notify_js = was_active && std::isfinite(duration_sec) && duration_sec > 0.0f;
        stop(h);
        if (notify_js) {
            queue_finished(h);
        }
        return;
    }
    v.fade_target = 0.0f;
    v.fade_rate = -(std::max(v.fade_gain, 1e-4f) / duration_sec);
    v.stop_on_fade_zero = true;
}

void MvAudrenSink::set_master_volume(float volume) {
    master_volume_ = clamp_gain(volume);
    for (const auto& [h, v] : voices_) {
        (void)h;
        if (v.active && v.logical_ch >= -1) {
            apply_effective_volume(v);
        }
    }
}

bool MvAudrenSink::is_ready(mv::AudioHandle h) const {
    return voices_.find(h) != voices_.end();
}

bool MvAudrenSink::is_playing(mv::AudioHandle h) const {
    auto it = voices_.find(h);
    if (it == voices_.end() || !it->second.active || !mixer_ || it->second.logical_ch < -1) {
        return false;
    }
    if (it->second.logical_ch == -1) {
        return mixer_->is_bgm_playing_or_loading();
    }
    return mixer_->is_channel_playing_or_loading(it->second.logical_ch);
}

double MvAudrenSink::seek_seconds(mv::AudioHandle h) const {
    auto it = voices_.find(h);
    if (it == voices_.end()) return 0.0;
    const VoiceEntry& v = it->second;
    if (mixer_ && v.active && v.logical_ch >= -1) {
        int pos_ms = 0;
        int total_ms = 0;
        bool playing = false;
        if (mixer_->get_channel_timing(v.logical_ch, pos_ms, total_ms, playing) && pos_ms >= 0) {
            return static_cast<double>(pos_ms) / 1000.0;
        }
    }
    return v.last_pos_sec;
}

void MvAudrenSink::tick(double dt_sec, std::vector<mv::AudioHandle>& out_finished) {
    out_finished.clear();
    if (!evicted_finished_.empty()) {
        out_finished.insert(out_finished.end(), evicted_finished_.begin(), evicted_finished_.end());
        evicted_finished_.clear();
    }
    if (!mixer_) return;
    const float dt = (std::isfinite(dt_sec) && dt_sec > 0.0) ? static_cast<float>(dt_sec) : 0.0f;

    std::vector<mv::AudioHandle> to_stop;
    for (auto [h, v] : voices_) {
        if (!v.active || v.logical_ch < -1) continue;

        // 1. Advance active fade_in / fade_out
        if (v.fade_rate != 0.0f && dt > 0.0f) {
            v.fade_gain += v.fade_rate * dt;
            if ((v.fade_rate > 0.0f && v.fade_gain >= v.fade_target) ||
                (v.fade_rate < 0.0f && v.fade_gain <= v.fade_target)) {
                v.fade_gain = v.fade_target;
                v.fade_rate = 0.0f;
            }
            apply_effective_volume(v);
            if (v.stop_on_fade_zero && v.fade_gain <= 1e-5f) {
                to_stop.push_back(h);
                continue;
            }
        }

        // 2. Track playback position & detect stream completion or Core-2 open failure
        //    (applies to BOTH non-looping and looping voices so a failed looping open never
        //    leaves its BGM/BGS channel slot pinned while !alive_in_mixer).
        int pos_ms = -1;
        int total_ms = 0;
        bool playing = false;
        if (mixer_->get_channel_timing(v.logical_ch, pos_ms, total_ms, playing) && pos_ms >= 0) {
            v.last_pos_sec = static_cast<double>(pos_ms) / 1000.0;
        }
        const bool alive_in_mixer = (v.logical_ch == -1)
                                        ? mixer_->is_bgm_playing_or_loading()
                                        : mixer_->is_channel_playing_or_loading(v.logical_ch);
        if (!alive_in_mixer) {
            release_channel(v);
            v.active = false;
            v.fade_rate = 0.0f;
            v.stop_on_fade_zero = false;
            out_finished.push_back(h);
        }
    }

    for (mv::AudioHandle h : to_stop) {
        stop(h);
        out_finished.push_back(h);
    }
}

} // namespace winter::app
