#include "audio_source_plugin.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <new>

namespace edmp {
namespace {

constexpr double kTwoPi = 6.28318530717958647692;
constexpr double kTestToneHz = 440.0;
constexpr float kTestToneAmplitude = 0.2f;
constexpr std::uint32_t kMinValidSampleRate = 8000u;
constexpr std::uint32_t kMaxValidSampleRate = 384000u;

AudioEngineSharedState g_shared_audio_state{};

float SanitizeSample(float v) noexcept {
    if (!std::isfinite(v) || std::fabs(v) < 1e-20f) {
        return 0.0f;
    }
    return std::clamp(v, -1.0f, 1.0f);
}

void SanitizeBuffer(float* out_l, float* out_r, std::uint32_t frames) noexcept {
    for (std::uint32_t i = 0u; i < frames; ++i) {
        out_l[i] = SanitizeSample(out_l[i]);
        if (out_r) {
            out_r[i] = SanitizeSample(out_r[i]);
        }
    }
}

void ZeroExtraChannels(wwise::AkAudioBuffer* io_pBuffer, std::uint32_t frames) noexcept {
    const std::uint32_t num_ch = io_pBuffer->NumChannels();
    for (std::uint32_t ch = 2u; ch < num_ch; ++ch) {
        if (float* dst = io_pBuffer->GetChannel(ch)) {
            std::memset(dst, 0, static_cast<std::size_t>(frames) * sizeof(float));
        }
    }
}

float ComputePeakAbs(const float* out_l, const float* out_r, std::uint32_t frames) noexcept {
    float peak = 0.0f;
    for (std::uint32_t i = 0; i < frames; ++i) {
        const float al = std::fabs(out_l[i]);
        if (al > peak) {
            peak = al;
        }
        if (out_r) {
            const float ar = std::fabs(out_r[i]);
            if (ar > peak) {
                peak = ar;
            }
        }
    }
    return peak;
}

float LoadClampedBusTargetGain(const AudioEngineSharedState* state, std::uint32_t slot) noexcept {
    if (!state || slot >= AudioEngineSharedState::kBusSlotCount) {
        return 1.0f;
    }
    const float g = state->bus_target_gain[slot].load(std::memory_order_relaxed);
    return std::isfinite(g) ? std::clamp(g, 0.0f, 1.0f) : 0.0f;
}

}  // namespace

const char* AudioRenderStateToString(AudioRenderState state) noexcept {
    switch (state) {
        case AudioRenderState::Idle:
            return "Idle";
        case AudioRenderState::PlayingPcm:
            return "PlayingPCM";
        case AudioRenderState::DebugTone:
            return "DebugTone440Hz";
        case AudioRenderState::Muted:
            return "Muted";
        case AudioRenderState::NoRing:
            return "NoRing";
        case AudioRenderState::RingInactive:
            return "RingInactive";
        case AudioRenderState::RingPaused:
            return "RingPaused";
        case AudioRenderState::NoHeartbeat:
            return "NoHeartbeat";
        case AudioRenderState::HeartbeatTimeout:
            return "HeartbeatTimeout";
        case AudioRenderState::GenReset:
            return "GenReset";
        default:
            return "Unknown";
    }
}

AudioEngineSharedState& GetGlobalAudioState() noexcept { return g_shared_audio_state; }

wwise::IAkPluginParam* EdmpSourcePluginParam::Clone(wwise::IAkPluginMemAlloc* in_pAllocator) {
    if (!in_pAllocator) {
        return nullptr;
    }
    void* mem = in_pAllocator->Malloc(sizeof(EdmpSourcePluginParam), __FILE__, __LINE__);
    if (!mem) {
        return nullptr;
    }
    auto* cloned = new (mem) EdmpSourcePluginParam();
    cloned->bus_slot_ = bus_slot_;
    cloned->channel_mode_ = channel_mode_;
    return cloned;
}

wwise::AKRESULT EdmpSourcePluginParam::Init(wwise::IAkPluginMemAlloc*, const void* in_pParamsBlock,
                                            wwise::AkUInt32 in_uBlockSize) {
    g_shared_audio_state.param_init_calls.fetch_add(1u, std::memory_order_relaxed);
    return SetParamsBlock(in_pParamsBlock, in_uBlockSize);
}

wwise::AKRESULT EdmpSourcePluginParam::Term(wwise::IAkPluginMemAlloc* in_pAllocator) {
    if (in_pAllocator) {
        this->~EdmpSourcePluginParam();
        in_pAllocator->Free(this);
    }
    return wwise::AK_Success;
}

wwise::AKRESULT EdmpSourcePluginParam::SetParamsBlock(const void* in_pParamsBlock,
                                                      wwise::AkUInt32 in_uBlockSize) {
    if (in_pParamsBlock && in_uBlockSize >= sizeof(EdmpVoiceParamBlock)) {
        EdmpVoiceParamBlock block{};
        std::memcpy(&block, in_pParamsBlock, sizeof(block));
        bus_slot_ = (block.bus_slot < AudioEngineSharedState::kBusSlotCount) ? block.bus_slot : 0u;
        channel_mode_ = SanitizeVoiceChannelMode(block.channel_mode);
    } else if (in_pParamsBlock && in_uBlockSize >= sizeof(std::uint32_t)) {
        std::uint32_t raw_slot = 0u;
        std::memcpy(&raw_slot, in_pParamsBlock, sizeof(raw_slot));
        bus_slot_ = (raw_slot < AudioEngineSharedState::kBusSlotCount) ? raw_slot : 0u;
        channel_mode_ = VoiceChannelMode::Stereo;
    } else {
        bus_slot_ = 0u;
        channel_mode_ = VoiceChannelMode::Stereo;
    }
    return wwise::AK_Success;
}

wwise::AKRESULT EdmpSourcePluginParam::SetParam(wwise::AkPluginParamID, const void*,
                                                wwise::AkUInt32) {
    return wwise::AK_Success;
}

EdmpSourcePlugin::EdmpSourcePlugin(AudioEngineSharedState* state) noexcept
    : state_(state ? state : &g_shared_audio_state) {}

EdmpSourcePlugin::~EdmpSourcePlugin() { ReleaseVoiceSlot(); }

bool EdmpSourcePlugin::AcquireVoiceSlot() noexcept {
    if (!state_) {
        return false;
    }
    if (voice_slot_ < AudioEngineSharedState::kMaxVoiceSlots) {
        return true;
    }
    std::uint64_t mask = state_->active_voice_slots.load(std::memory_order_acquire);
    while (mask != ~0ULL) {
        const std::uint32_t bit = static_cast<std::uint32_t>(std::countr_one(mask));
        if (bit >= AudioEngineSharedState::kMaxVoiceSlots) {
            return false;
        }
        const std::uint64_t desired = mask | (1ULL << bit);
        if (state_->active_voice_slots.compare_exchange_weak(
                mask, desired, std::memory_order_acq_rel, std::memory_order_acquire)) {
            voice_slot_ = bit;
            return true;
        }
    }
    return false;
}

void EdmpSourcePlugin::ReleaseVoiceSlot() noexcept {
    if (state_ && voice_slot_ < AudioEngineSharedState::kMaxVoiceSlots) {
        const std::uint64_t clear_mask = ~(1ULL << voice_slot_);
        state_->active_voice_slots.fetch_and(clear_mask, std::memory_order_acq_rel);
        voice_slot_ = kInvalidVoiceSlot;
    }
}

wwise::AKRESULT EdmpSourcePlugin::Init(wwise::IAkPluginMemAlloc*, wwise::IAkSourcePluginContext*,
                                       wwise::IAkPluginParam* in_pParams,
                                       wwise::AkAudioFormat& io_rFormat) {
    if (!AcquireVoiceSlot()) {
        return wwise::AK_Fail;
    }

    if (io_rFormat.uSampleRate >= kMinValidSampleRate &&
        io_rFormat.uSampleRate <= kMaxValidSampleRate) {
        output_sample_rate_ = io_rFormat.uSampleRate;
    } else {
        output_sample_rate_ = 48000u;
    }
    if (in_pParams) {
        const auto* edmp_params = static_cast<const EdmpSourcePluginParam*>(in_pParams);
        const std::uint32_t slot = edmp_params->BusSlot();
        bus_slot_ = (slot < AudioEngineSharedState::kBusSlotCount) ? slot : 0u;
        channel_mode_ =
            SanitizeVoiceChannelMode(static_cast<std::uint8_t>(edmp_params->ChannelMode()));
    } else {
        bus_slot_ = 0u;
        channel_mode_ = VoiceChannelMode::Stereo;
    }

    wwise::AkChannelConfig channel_cfg{};
    if (channel_mode_ == VoiceChannelMode::Stereo) {
        channel_cfg.SetStandard(wwise::AK_SPEAKER_SETUP_STEREO);
    } else {
        channel_cfg.SetStandard(wwise::AK_SPEAKER_SETUP_MONO);
    }
    io_rFormat.SetAll(output_sample_rate_, channel_cfg, 32u, 4u, wwise::AK_FLOAT,
                      wwise::AK_NONINTERLEAVED);
    state_->init_calls.fetch_add(1u, std::memory_order_relaxed);
    state_->output_sample_rate.store(output_sample_rate_, std::memory_order_relaxed);
    Reset();
    return wwise::AK_Success;
}

wwise::AKRESULT EdmpSourcePlugin::Term(wwise::IAkPluginMemAlloc* in_pAllocator) {
    ReleaseVoiceSlot();
    if (state_) {
        state_->term_calls.fetch_add(1u, std::memory_order_relaxed);
    }
    if (in_pAllocator) {
        this->~EdmpSourcePlugin();
        in_pAllocator->Free(this);
    }
    return wwise::AK_Success;
}

wwise::AKRESULT EdmpSourcePlugin::Reset() {
    current_bus_gain_ = LoadClampedBusTargetGain(state_, bus_slot_);
    if (state_) {
        if (bus_slot_ == 0u) {
            state_->rt_cache.Reset();
        } else {
            state_->rt_cache.served_mask &= ~(1u << bus_slot_);
        }
    }
    return wwise::AK_Success;
}

wwise::AKRESULT EdmpSourcePlugin::GetPluginInfo(wwise::AkPluginInfo& out_rPluginInfo) {
    if (state_) {
        state_->get_plugin_info_calls.fetch_add(1u, std::memory_order_relaxed);
    }
    out_rPluginInfo.eType = wwise::AkPluginTypeSource;
    out_rPluginInfo.uBuildVersion = wwise::AK_WWISESDK_VERSION_COMBINED;
    out_rPluginInfo.bIsInPlace = true;
    out_rPluginInfo.bCanChangeRate = false;
    out_rPluginInfo.bReserved = false;
    return wwise::AK_Success;
}

void EdmpSourcePlugin::ApplyDspEffects(RtBroadcastCache& cache, float* out_l, float* out_r,
                                       std::uint32_t frames) noexcept {
    if (!state_ || !out_l || frames == 0u) {
        return;
    }

    float target_duck = state_->target_duck_gain.load(std::memory_order_relaxed);
    if (!std::isfinite(target_duck)) {
        target_duck = 1.0f;
    }
    target_duck = std::clamp(target_duck, 0.05f, 1.0f);

    float target_cutoff = state_->target_lpf_cutoff_hz.load(std::memory_order_relaxed);
    if (!std::isfinite(target_cutoff)) {
        target_cutoff = 20000.0f;
    }
    target_cutoff = std::clamp(target_cutoff, 250.0f, 20000.0f);

    const bool need_duck =
        (target_duck < 0.9995f) || (cache.current_duck_gain < 0.9995f);
    const bool need_lpf =
        (target_cutoff < 19500.0f) || (cache.current_lpf_cutoff_hz < 19500.0f);
    if (!need_duck && !need_lpf) {
        cache.current_duck_gain = 1.0f;
        cache.current_lpf_cutoff_hz = 20000.0f;
        return;
    }

    const float sr = static_cast<float>(output_sample_rate_ > 0u ? output_sample_rate_ : 48000u);

    if (need_duck) {
        const float attack_coeff = 1.0f - std::exp(-1.0f / (0.120f * sr));
        const float release_coeff = 1.0f - std::exp(-1.0f / (0.450f * sr));
        for (std::uint32_t i = 0u; i < frames; ++i) {
            const float coeff =
                (target_duck < cache.current_duck_gain) ? attack_coeff : release_coeff;
            cache.current_duck_gain += (target_duck - cache.current_duck_gain) * coeff;
            if (std::fabs(target_duck - cache.current_duck_gain) < 1e-5f) {
                cache.current_duck_gain = target_duck;
            }
            out_l[i] *= cache.current_duck_gain;
            if (out_r) {
                out_r[i] *= cache.current_duck_gain;
            }
        }
    }

    if (need_lpf) {
        const float block_sec = static_cast<float>(frames) / sr;
        const float smooth_k = 1.0f - std::exp(-block_sec / 0.045f);
        const float log_cur = std::log(std::max(cache.current_lpf_cutoff_hz, 250.0f));
        const float log_tgt = std::log(std::max(target_cutoff, 250.0f));
        cache.current_lpf_cutoff_hz =
            std::clamp(std::exp(log_cur + (log_tgt - log_cur) * smooth_k), 250.0f, 20000.0f);

        if (target_cutoff >= 19500.0f && cache.current_lpf_cutoff_hz >= 19500.0f) {
            cache.current_lpf_cutoff_hz = 20000.0f;
            cache.lpf_l1 = 0.0f;
            cache.lpf_l2 = 0.0f;
            cache.lpf_r1 = 0.0f;
            cache.lpf_r2 = 0.0f;
            return;
        }

        const float alpha = std::clamp(
            1.0f - std::exp((-static_cast<float>(kTwoPi) * cache.current_lpf_cutoff_hz) / sr),
            0.001f, 0.999f);
        auto flush_denorm = [](float v) noexcept -> float {
            return (!std::isfinite(v) || std::fabs(v) < 1e-20f) ? 0.0f : v;
        };
        for (std::uint32_t i = 0u; i < frames; ++i) {
            cache.lpf_l1 = flush_denorm(cache.lpf_l1 + alpha * (out_l[i] - cache.lpf_l1));
            cache.lpf_l2 = flush_denorm(cache.lpf_l2 + alpha * (cache.lpf_l1 - cache.lpf_l2));
            out_l[i] = cache.lpf_l2;
            if (out_r) {
                cache.lpf_r1 = flush_denorm(cache.lpf_r1 + alpha * (out_r[i] - cache.lpf_r1));
                cache.lpf_r2 = flush_denorm(cache.lpf_r2 + alpha * (cache.lpf_r1 - cache.lpf_r2));
                out_r[i] = cache.lpf_r2;
            }
        }
    }
}

void EdmpSourcePlugin::FillFadeOutOrSilence(RtBroadcastCache& cache, float* out_l, float* out_r,
                                            std::uint32_t start_idx,
                                            std::uint32_t total_frames) noexcept {
    if (cache.fade_remaining == 0u && (cache.last_l != 0.0f || cache.last_r != 0.0f)) {
        cache.fade_remaining = kFadeOutSamples;
    }

    for (std::uint32_t i = start_idx; i < total_frames; ++i) {
        if (cache.fade_remaining > 0u) {
            const float gain =
                static_cast<float>(cache.fade_remaining - 1u) / static_cast<float>(kFadeOutSamples);
            const float s_l = cache.last_l * gain;
            const float s_r = cache.last_r * gain;
            out_l[i] = s_l;
            if (out_r) {
                out_r[i] = s_r;
            }
            --cache.fade_remaining;
            if (cache.fade_remaining == 0u) {
                cache.last_l = 0.0f;
                cache.last_r = 0.0f;
            }
        } else {
            out_l[i] = 0.0f;
            if (out_r) {
                out_r[i] = 0.0f;
            }
        }
    }
}

void EdmpSourcePlugin::PumpSharedTick(RtBroadcastCache& cache, std::uint32_t frames) noexcept {
    float* out_l = cache.cached_l;
    float* out_r = cache.cached_r;

    float raw_volume = state_->volume.load(std::memory_order_relaxed);
    if (!std::isfinite(raw_volume)) {
        raw_volume = 0.0f;
    }
    const float volume = std::clamp(raw_volume, 0.0f, 1.0f);
    const bool muted = state_->muted.load(std::memory_order_relaxed);
    const bool test_tone = state_->debug_test_tone.load(std::memory_order_relaxed);

    if (muted) {
        FillFadeOutOrSilence(cache, out_l, out_r, 0u, frames);
        state_->last_peak_abs.store(ComputePeakAbs(out_l, out_r, frames),
                                    std::memory_order_relaxed);
        state_->last_render_state.store(static_cast<std::uint32_t>(AudioRenderState::Muted),
                                        std::memory_order_relaxed);
        return;
    }

    if (test_tone) {
        const double inc = (kTwoPi * kTestToneHz) / static_cast<double>(output_sample_rate_);
        for (std::uint32_t i = 0; i < frames; ++i) {
            const float sample =
                static_cast<float>(std::sin(cache.tone_phase)) * kTestToneAmplitude * volume;
            out_l[i] = sample;
            out_r[i] = sample;
            cache.tone_phase += inc;
            if (cache.tone_phase >= kTwoPi) {
                cache.tone_phase -= kTwoPi;
            }
        }
        ApplyDspEffects(cache, out_l, out_r, frames);
        const float peak = ComputePeakAbs(out_l, out_r, frames);
        cache.last_l = out_l[frames - 1u];
        cache.last_r = out_r[frames - 1u];
        cache.fade_remaining = 0u;
        state_->last_peak_abs.store(peak, std::memory_order_relaxed);
        state_->last_render_state.store(static_cast<std::uint32_t>(AudioRenderState::DebugTone),
                                        std::memory_order_relaxed);
        return;
    }

    struct RingReaderGuard {
        std::atomic<std::uint32_t>& counter;
        explicit RingReaderGuard(std::atomic<std::uint32_t>& c) noexcept : counter(c) {
            counter.fetch_add(1u, std::memory_order_acq_rel);
        }
        ~RingReaderGuard() noexcept { counter.fetch_sub(1u, std::memory_order_release); }
    };
    RingReaderGuard ring_guard(state_->active_ring_readers);

    auto* hdr = state_->ring_header.load(std::memory_order_acquire);
    auto* samples = state_->ring_samples.load(std::memory_order_acquire);
    SpscAudioRingView ring(hdr, samples);

    if (!ring.IsValid()) {
        FillFadeOutOrSilence(cache, out_l, out_r, 0u, frames);
        state_->last_peak_abs.store(ComputePeakAbs(out_l, out_r, frames),
                                    std::memory_order_relaxed);
        state_->last_render_state.store(static_cast<std::uint32_t>(AudioRenderState::NoRing),
                                        std::memory_order_relaxed);
        return;
    }

    // Check producer active/paused/heartbeat timeout (no syscalls — reads atomic clock).
    const std::uint32_t flags = hdr->flags.load(std::memory_order_acquire);
    const std::uint64_t now_ms = state_->current_time_ms.load(std::memory_order_relaxed);
    const std::uint64_t hb_ms = hdr->producer_heartbeat_ms.load(std::memory_order_acquire);
    const std::uint32_t timeout_ms =
        state_->disconnect_timeout_ms.load(std::memory_order_relaxed);

    const bool hb_timed_out =
        (now_ms > 0u && hb_ms > 0u && now_ms > hb_ms && (now_ms - hb_ms) > timeout_ms);
    AudioRenderState inactive_reason = AudioRenderState::PlayingPcm;
    if ((flags & ipc::kAudioFlagActive) == 0u) {
        inactive_reason = AudioRenderState::RingInactive;
    } else if ((flags & ipc::kAudioFlagPaused) != 0u) {
        inactive_reason = AudioRenderState::RingPaused;
    } else if (hb_ms == 0u) {
        inactive_reason = AudioRenderState::NoHeartbeat;
    } else if (hb_timed_out) {
        inactive_reason = AudioRenderState::HeartbeatTimeout;
    }

    if (inactive_reason != AudioRenderState::PlayingPcm) {
        FillFadeOutOrSilence(cache, out_l, out_r, 0u, frames);
        state_->last_peak_abs.store(ComputePeakAbs(out_l, out_r, frames),
                                    std::memory_order_relaxed);
        state_->last_render_state.store(static_cast<std::uint32_t>(inactive_reason),
                                        std::memory_order_relaxed);
        return;
    }

    // Detect seek / track change via stream_generation
    const std::uint32_t gen = hdr->stream_generation.load(std::memory_order_acquire);
    if (gen != cache.last_generation) {
        cache.last_generation = gen;
        cache.resampler.Reset();
        ring.FlushConsumer();
        FillFadeOutOrSilence(cache, out_l, out_r, 0u, frames);
        state_->last_peak_abs.store(ComputePeakAbs(out_l, out_r, frames),
                                    std::memory_order_relaxed);
        state_->last_render_state.store(static_cast<std::uint32_t>(AudioRenderState::GenReset),
                                        std::memory_order_relaxed);
        return;
    }

    std::uint32_t src_rate = hdr->producer_sample_rate.load(std::memory_order_relaxed);
    if (src_rate < kMinValidSampleRate || src_rate > kMaxValidSampleRate) {
        const std::uint32_t hdr_rate = hdr->sample_rate;
        src_rate = (hdr_rate >= kMinValidSampleRate && hdr_rate <= kMaxValidSampleRate)
                       ? hdr_rate
                       : output_sample_rate_;
    }

    const std::uint32_t produced =
        cache.resampler.PullPlanar(ring, out_l, out_r, frames, src_rate, output_sample_rate_);

    // Sanitize untrusted IPC PCM (NaN/Inf/denormals/clipping) and apply master volume gain.
    // Skip PCM scaling when ytm-rs already controls stream volume pre-tap.
    if (produced > 0u) {
        const float pcm_gain =
            state_->ipc_volume_controlled.load(std::memory_order_relaxed) ? 1.0f : volume;
        for (std::uint32_t i = 0; i < produced; ++i) {
            out_l[i] = SanitizeSample(out_l[i] * pcm_gain);
            out_r[i] = SanitizeSample(out_r[i] * pcm_gain);
        }
        ApplyDspEffects(cache, out_l, out_r, produced);
        SanitizeBuffer(out_l, out_r, produced);
        cache.last_l = out_l[produced - 1u];
        cache.last_r = out_r[produced - 1u];
        cache.fade_remaining = 0u;
        state_->frames_read.fetch_add(produced, std::memory_order_relaxed);
    }

    // Underrun handling: smooth linear fade-out to silence
    if (produced < frames) {
        hdr->underrun_count.fetch_add(1u, std::memory_order_relaxed);
        state_->underruns.fetch_add(1u, std::memory_order_relaxed);
        FillFadeOutOrSilence(cache, out_l, out_r, produced, frames);
    }

    state_->last_peak_abs.store(ComputePeakAbs(out_l, out_r, frames),
                                std::memory_order_relaxed);
    state_->last_render_state.store(static_cast<std::uint32_t>(AudioRenderState::PlayingPcm),
                                    std::memory_order_relaxed);
}

void EdmpSourcePlugin::Execute(wwise::AkAudioBuffer* io_pBuffer) {
    // STRICT RT-SAFETY: no heap allocs, no mutexes, no logging, no syscalls.
    if (!io_pBuffer || !io_pBuffer->LooksSane()) {
        return;
    }

    state_->execute_calls.fetch_add(1u, std::memory_order_relaxed);

    const std::uint32_t max_frames = io_pBuffer->MaxFrames();
    float* out_l = io_pBuffer->GetChannel(0u);
    float* out_r = (io_pBuffer->NumChannels() >= 2u) ? io_pBuffer->GetChannel(1u) : nullptr;
    if (!out_l) {
        io_pBuffer->uValidFrames = 0u;
        io_pBuffer->eState = wwise::AK_NoDataReady;
        state_->last_peak_abs.store(0.0f, std::memory_order_relaxed);
        return;
    }

    ZeroExtraChannels(io_pBuffer, max_frames);

    const std::uint32_t frames = std::min(max_frames, RtBroadcastCache::kMaxFrames);
    RtBroadcastCache& cache = state_->rt_cache;

    const std::uint32_t reset_epoch = state_->rt_reset_epoch.load(std::memory_order_acquire);
    if (reset_epoch != cache.applied_reset_epoch) {
        cache.Reset();
        cache.applied_reset_epoch = reset_epoch;
    }

    const std::uint32_t slot_bit = 1u << bus_slot_;
    const bool need_pump = (cache.served_mask == 0u) || ((cache.served_mask & slot_bit) != 0u) ||
                           (cache.cached_frames != frames);
    if (need_pump) {
        cache.served_mask = 0u;
        PumpSharedTick(cache, frames);
        cache.cached_frames = frames;
    }
    cache.served_mask |= slot_bit;

    // Apply per-bus gain with smooth exponential crossfade ramping (~250 ms to 95%)
    // so multi-bus volume changes and Cockpit <-> Suit transitions are click-free.
    const float target_bus = LoadClampedBusTargetGain(state_, bus_slot_);
    const bool steady = (std::fabs(target_bus - current_bus_gain_) < 1e-5f);
    if (steady) {
        current_bus_gain_ = target_bus;
        if (current_bus_gain_ <= 0.0f) {
            std::memset(out_l, 0, static_cast<std::size_t>(frames) * sizeof(float));
            if (out_r) {
                std::memset(out_r, 0, static_cast<std::size_t>(frames) * sizeof(float));
            }
        } else if (current_bus_gain_ >= 0.9999f) {
            if (out_r) {
                std::memcpy(out_l, cache.cached_l, static_cast<std::size_t>(frames) * sizeof(float));
                std::memcpy(out_r, cache.cached_r, static_cast<std::size_t>(frames) * sizeof(float));
            } else {
                for (std::uint32_t i = 0u; i < frames; ++i) {
                    out_l[i] = 0.5f * (cache.cached_l[i] + cache.cached_r[i]);
                }
            }
        } else {
            const float g = current_bus_gain_;
            if (out_r) {
                for (std::uint32_t i = 0u; i < frames; ++i) {
                    out_l[i] = cache.cached_l[i] * g;
                    out_r[i] = cache.cached_r[i] * g;
                }
            } else {
                for (std::uint32_t i = 0u; i < frames; ++i) {
                    out_l[i] = 0.5f * (cache.cached_l[i] + cache.cached_r[i]) * g;
                }
            }
        }
    } else {
        const float sr =
            static_cast<float>(output_sample_rate_ > 0u ? output_sample_rate_ : 48000u);
        const float coeff = 1.0f - std::exp(-1.0f / (0.085f * sr));
        for (std::uint32_t i = 0u; i < frames; ++i) {
            current_bus_gain_ += (target_bus - current_bus_gain_) * coeff;
            if (std::fabs(target_bus - current_bus_gain_) < 1e-5f) {
                current_bus_gain_ = target_bus;
            }
            if (out_r) {
                out_l[i] = cache.cached_l[i] * current_bus_gain_;
                out_r[i] = cache.cached_r[i] * current_bus_gain_;
            } else {
                out_l[i] = 0.5f * (cache.cached_l[i] + cache.cached_r[i]) * current_bus_gain_;
            }
        }
    }

    if (frames < max_frames) {
        const std::size_t tail = static_cast<std::size_t>(max_frames - frames) * sizeof(float);
        std::memset(out_l + frames, 0, tail);
        if (out_r) {
            std::memset(out_r + frames, 0, tail);
        }
    }

    io_pBuffer->uValidFrames = static_cast<wwise::AkUInt16>(max_frames);
    io_pBuffer->eState = wwise::AK_DataReady;
}

wwise::AkReal32 EdmpSourcePlugin::GetDuration() const {
    return 0.0f;  // Infinite streaming source
}

wwise::AkReal32 EdmpSourcePlugin::GetEnvelope() const { return 1.0f; }

wwise::AKRESULT EdmpSourcePlugin::StopLooping() { return wwise::AK_Success; }

wwise::AKRESULT EdmpSourcePlugin::Seek(wwise::AkUInt32) { return wwise::AK_Success; }

wwise::AKRESULT EdmpSourcePlugin::TimeSkip(wwise::AkUInt32&) {
    return wwise::AK_NotImplemented;
}

wwise::IAkPlugin* CreateEdmpSourcePlugin(wwise::IAkPluginMemAlloc* in_pAllocator) {
    g_shared_audio_state.create_plugin_calls.fetch_add(1u, std::memory_order_relaxed);
    if (!in_pAllocator) {
        return nullptr;
    }
    void* mem = in_pAllocator->Malloc(sizeof(EdmpSourcePlugin), __FILE__, __LINE__);
    return mem ? new (mem) EdmpSourcePlugin(&g_shared_audio_state) : nullptr;
}

wwise::IAkPluginParam* CreateEdmpSourcePluginParam(wwise::IAkPluginMemAlloc* in_pAllocator) {
    g_shared_audio_state.create_param_calls.fetch_add(1u, std::memory_order_relaxed);
    if (!in_pAllocator) {
        return nullptr;
    }
    void* mem = in_pAllocator->Malloc(sizeof(EdmpSourcePluginParam), __FILE__, __LINE__);
    return mem ? new (mem) EdmpSourcePluginParam() : nullptr;
}

}  // namespace edmp
