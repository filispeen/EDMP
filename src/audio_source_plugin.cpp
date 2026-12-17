#include "audio_source_plugin.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <new>

namespace edmp {
namespace {

constexpr double kTwoPi = 6.28318530717958647692;
constexpr double kSqrt2 = 1.41421356237309504880;
constexpr double kTestToneHz = 440.0;
constexpr float kTestToneAmplitude = 0.2f;
constexpr std::uint32_t kMinValidSampleRate = 8000u;
constexpr std::uint32_t kMaxValidSampleRate = 384000u;

AudioEngineSharedState g_shared_audio_state{};

std::uint32_t CurrentThreadIdU32() noexcept {
#ifdef _WIN32
    const std::uint32_t tid = static_cast<std::uint32_t>(::GetCurrentThreadId());
    return (tid != 0u) ? tid : 1u;
#else
    static std::atomic<std::uint32_t> next_tid{1u};
    thread_local const std::uint32_t tl_tid = []() noexcept {
        std::uint32_t id = next_tid.fetch_add(1u, std::memory_order_relaxed);
        while (id == 0u) {
            id = next_tid.fetch_add(1u, std::memory_order_relaxed);
        }
        return id;
    }();
    return tl_tid;
#endif
}

float FlushDenorm(float v) noexcept {
    return (!std::isfinite(v) || std::fabs(v) < 1e-20f) ? 0.0f : v;
}

double FlushDenormDouble(double v) noexcept {
    return (!std::isfinite(v) || std::fabs(v) < 1e-20) ? 0.0 : v;
}

float SanitizeSample(float v) noexcept {
    if (!std::isfinite(v) || std::fabs(v) < 1e-20f) {
        return 0.0f;
    }
    return std::clamp(v, -1.0f, 1.0f);
}

void ZeroAllChannels(wwise::AkAudioBuffer* io_pBuffer, std::uint32_t frames) noexcept {
    const std::uint32_t num_ch = io_pBuffer->NumChannels();
    for (std::uint32_t ch = 0u; ch < num_ch; ++ch) {
        if (float* dst = io_pBuffer->GetChannel(ch)) {
            std::memset(dst, 0, static_cast<std::size_t>(frames) * sizeof(float));
        }
    }
}

bool IsSurroundChannelMode(VoiceChannelMode mode) noexcept {
    const auto raw = static_cast<std::uint8_t>(mode);
    return raw >= static_cast<std::uint8_t>(VoiceChannelMode::SurroundFL) &&
           raw <= static_cast<std::uint8_t>(VoiceChannelMode::SurroundFWR);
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
        const std::uint64_t prev =
            state_->active_voice_slots.fetch_and(clear_mask, std::memory_order_acq_rel);
        voice_slot_ = kInvalidVoiceSlot;
        if ((prev & clear_mask) == 0ULL) {
            state_->rt_reset_epoch.fetch_add(1u, std::memory_order_acq_rel);
        }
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

    const float volume =
        PerceptualVolumeToGain(state_->volume.load(std::memory_order_relaxed));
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
        if (inactive_reason == AudioRenderState::RingInactive ||
            inactive_reason == AudioRenderState::NoHeartbeat) {
            const std::uint32_t gen = hdr->stream_generation.load(std::memory_order_acquire);
            if (gen != cache.last_generation) {
                cache.last_generation = gen;
                cache.resampler.Reset();
                ring.FlushConsumer();
            }
        }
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

void EdmpSourcePlugin::ComputeSurroundMatrixTick(RtBroadcastCache& cache, std::uint32_t frames,
                                                 std::uint32_t sample_rate) noexcept {
    const std::uint32_t n = std::min(frames, RtBroadcastCache::kMaxFrames);
    if (n == 0u) {
        return;
    }

    const std::uint32_t clamped_sr =
        (sample_rate >= kMinValidSampleRate && sample_rate <= kMaxValidSampleRate) ? sample_rate
                                                                                   : 48000u;
    const double sr_d = static_cast<double>(clamped_sr);
    const float sr_f = static_cast<float>(clamped_sr);

    // 1-pole HPF at 120 Hz for Center channel
    const float a_hpf =
        static_cast<float>(1.0 / (1.0 + (kTwoPi * 120.0) / sr_d));

    // Haas delay lengths clamped safely within [1, kMaxHaasBuffer - 1] (<= 8191 @ 384 kHz)
    constexpr std::uint32_t kHaasMask = RtBroadcastCache::kMaxHaasBuffer - 1u;
    const auto compute_delay = [sr_d](double seconds) noexcept -> std::uint32_t {
        const long long raw = std::llround(seconds * sr_d);
        const long long clamped =
            std::clamp<long long>(raw, 1LL, static_cast<long long>(kHaasMask));
        return static_cast<std::uint32_t>(clamped);
    };
    const std::uint32_t delay_rl = compute_delay(0.0110);
    const std::uint32_t delay_rr = compute_delay(0.0155);
    const std::uint32_t delay_sl = compute_delay(0.0065);
    const std::uint32_t delay_sr = compute_delay(0.0085);
    const std::uint32_t delay_fwl = compute_delay(0.0035);
    const std::uint32_t delay_fwr = compute_delay(0.0048);

    // 1-pole LPFs: 7 kHz (RL/RR), 10 kHz (SL/SR), 12 kHz (FWL/FWR)
    const float alpha_7k = std::clamp(
        1.0f - std::exp((-static_cast<float>(kTwoPi) * 7000.0f) / sr_f), 0.001f, 0.999f);
    const float alpha_10k = std::clamp(
        1.0f - std::exp((-static_cast<float>(kTwoPi) * 10000.0f) / sr_f), 0.001f, 0.999f);
    const float alpha_12k = std::clamp(
        1.0f - std::exp((-static_cast<float>(kTwoPi) * 12000.0f) / sr_f), 0.001f, 0.999f);

    // 2-pole Butterworth biquad LPF at 95 Hz (Direct Form II Transposed) for LFE
    const double fc_lfe = std::min(95.0, 0.45 * sr_d);
    const double w0 = (kTwoPi * fc_lfe) / sr_d;
    const double cos_w0 = std::cos(w0);
    const double sin_w0 = std::sin(w0);
    const double alpha_lfe = sin_w0 / kSqrt2;
    const double a0 = 1.0 + alpha_lfe;
    const double lfe_b0 = ((1.0 - cos_w0) * 0.5) / a0;
    const double lfe_b1 = (1.0 - cos_w0) / a0;
    const double lfe_b2 = lfe_b0;
    const double lfe_a1 = (-2.0 * cos_w0) / a0;
    const double lfe_a2 = (1.0 - alpha_lfe) / a0;

    float* fl = cache.cached_surround[0];
    float* fr = cache.cached_surround[1];
    float* c = cache.cached_surround[2];
    float* rl = cache.cached_surround[3];
    float* rr = cache.cached_surround[4];
    float* lfe = cache.cached_surround[5];
    float* sl = cache.cached_surround[6];
    float* sr = cache.cached_surround[7];
    float* fwl = cache.cached_surround[8];
    float* fwr = cache.cached_surround[9];

    for (std::uint32_t i = 0u; i < n; ++i) {
        const float l = cache.cached_l[i];
        const float r = cache.cached_r[i];
        const float mid = 0.5f * (l + r);
        const float side = 0.5f * (l - r);

        // FL / FR
        fl[i] = SanitizeSample(0.78f * l - 0.18f * r);
        fr[i] = SanitizeSample(0.78f * r - 0.18f * l);

        // C: 1-pole HPF 120 Hz on 0.55 * M
        const float c_in = 0.55f * mid;
        const float c_out = FlushDenorm(a_hpf * (cache.c_hpf_prev_out + c_in - cache.c_hpf_prev_in));
        cache.c_hpf_prev_in = FlushDenorm(c_in);
        cache.c_hpf_prev_out = c_out;
        c[i] = SanitizeSample(c_out);

        // Shared Haas delay ring (reused for RL/RR, SL/SR, FWL/FWR with zero extra 64 KB buffers)
        const std::uint32_t w_idx = cache.haas_write_idx & kHaasMask;
        cache.haas_rl[w_idx] = 0.42f * side;
        cache.haas_rr[w_idx] = -0.42f * side;
        const float delayed_rl = cache.haas_rl[(w_idx - delay_rl) & kHaasMask];
        const float delayed_rr = cache.haas_rr[(w_idx - delay_rr) & kHaasMask];
        const float delayed_sl = cache.haas_rl[(w_idx - delay_sl) & kHaasMask];
        const float delayed_sr = cache.haas_rr[(w_idx - delay_sr) & kHaasMask];
        const float delayed_fwl = cache.haas_rl[(w_idx - delay_fwl) & kHaasMask];
        const float delayed_fwr = cache.haas_rr[(w_idx - delay_fwr) & kHaasMask];
        cache.haas_write_idx = (w_idx + 1u) & kHaasMask;

        // RL / RR: Haas 11.0 / 15.5 ms + 1-pole LPF 7 kHz
        cache.rl_lpf_z1 = FlushDenorm(cache.rl_lpf_z1 + alpha_7k * (delayed_rl - cache.rl_lpf_z1));
        cache.rr_lpf_z1 = FlushDenorm(cache.rr_lpf_z1 + alpha_7k * (delayed_rr - cache.rr_lpf_z1));
        rl[i] = SanitizeSample(cache.rl_lpf_z1);
        rr[i] = SanitizeSample(cache.rr_lpf_z1);

        // SL / SR: Haas 6.5 / 8.5 ms + 1-pole LPF 10 kHz
        const float sl_in = 0.28f * l - 0.12f * r + 0.65f * delayed_sl;
        const float sr_in = 0.28f * r - 0.12f * l + 0.65f * delayed_sr;
        cache.sl_lpf_z1 = FlushDenorm(cache.sl_lpf_z1 + alpha_10k * (sl_in - cache.sl_lpf_z1));
        cache.sr_lpf_z1 = FlushDenorm(cache.sr_lpf_z1 + alpha_10k * (sr_in - cache.sr_lpf_z1));
        sl[i] = SanitizeSample(cache.sl_lpf_z1);
        sr[i] = SanitizeSample(cache.sr_lpf_z1);

        // FWL / FWR: Haas 3.5 / 4.8 ms + 1-pole LPF 12 kHz
        const float fwl_in = 0.45f * l - 0.25f * r + 0.30f * delayed_fwl;
        const float fwr_in = 0.45f * r - 0.25f * l + 0.30f * delayed_fwr;
        cache.fwl_lpf_z1 = FlushDenorm(cache.fwl_lpf_z1 + alpha_12k * (fwl_in - cache.fwl_lpf_z1));
        cache.fwr_lpf_z1 = FlushDenorm(cache.fwr_lpf_z1 + alpha_12k * (fwr_in - cache.fwr_lpf_z1));
        fwl[i] = SanitizeSample(cache.fwl_lpf_z1);
        fwr[i] = SanitizeSample(cache.fwr_lpf_z1);

        // LFE: 2-pole Butterworth LPF 95 Hz (DF2T, double-precision state) on 0.65 * M
        const double lfe_in = 0.65 * static_cast<double>(mid);
        const double lfe_out = lfe_b0 * lfe_in + cache.lfe_z1;
        cache.lfe_z1 = FlushDenormDouble(lfe_b1 * lfe_in - lfe_a1 * lfe_out + cache.lfe_z2);
        cache.lfe_z2 = FlushDenormDouble(lfe_b2 * lfe_in - lfe_a2 * lfe_out);
        lfe[i] = SanitizeSample(static_cast<float>(lfe_out));
    }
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

    if (voice_slot_ >= AudioEngineSharedState::kMaxVoiceSlots) {
        ZeroAllChannels(io_pBuffer, max_frames);
        io_pBuffer->uValidFrames = static_cast<wwise::AkUInt16>(max_frames);
        io_pBuffer->eState = wwise::AK_DataReady;
        return;
    }

    // RT thread guard: latch first Execute() thread per rt_reset_epoch via lock-free CAS.
    // Any foreign thread skips rt_cache and the SPSC ring and outputs clean silence.
    std::uint32_t reset_epoch = state_->rt_reset_epoch.load(std::memory_order_acquire);
    const std::uint32_t cur_tid = CurrentThreadIdU32();
    std::uint64_t owner = state_->rt_thread_owner.load(std::memory_order_acquire);
    for (;;) {
        const std::uint32_t owner_epoch = static_cast<std::uint32_t>(owner >> 32u);
        const std::uint32_t owner_tid = static_cast<std::uint32_t>(owner & 0xFFFFFFFFu);
        if (owner_tid != 0u) {
            const std::int32_t epoch_diff = static_cast<std::int32_t>(owner_epoch - reset_epoch);
            if (epoch_diff > 0) {
                // rt_reset_epoch advanced while we were preempted; never roll owner backwards.
                reset_epoch = state_->rt_reset_epoch.load(std::memory_order_acquire);
                owner = state_->rt_thread_owner.load(std::memory_order_acquire);
                continue;
            }
            if (epoch_diff == 0) {
                if (owner_tid != cur_tid) {
                    state_->unexpected_rt_thread_calls.fetch_add(1u, std::memory_order_relaxed);
                    ZeroAllChannels(io_pBuffer, max_frames);
                    io_pBuffer->uValidFrames = static_cast<wwise::AkUInt16>(max_frames);
                    io_pBuffer->eState = wwise::AK_DataReady;
                    return;
                }
                break;
            }
        }
        const std::uint64_t desired_owner =
            (static_cast<std::uint64_t>(reset_epoch) << 32u) | static_cast<std::uint64_t>(cur_tid);
        if (state_->rt_thread_owner.compare_exchange_weak(
                owner, desired_owner, std::memory_order_acq_rel, std::memory_order_acquire)) {
            state_->rt_thread_id.store(cur_tid, std::memory_order_release);
            break;
        }
    }

    ZeroExtraChannels(io_pBuffer, max_frames);

    const std::uint32_t frames = std::min(max_frames, RtBroadcastCache::kMaxFrames);
    RtBroadcastCache& cache = state_->rt_cache;

    if (reset_epoch != cache.applied_reset_epoch) {
        cache.Reset();
        cache.applied_reset_epoch = reset_epoch;
    }

    const std::uint64_t slot_bit = 1ULL << voice_slot_;
    const bool need_pump = (cache.served_mask == 0ULL) || ((cache.served_mask & slot_bit) != 0ULL);
    if (need_pump) {
        cache.served_mask = 0ULL;
        cache.surround_computed_this_tick = false;
        PumpSharedTick(cache, frames);
        cache.cached_frames = frames;
    }
    cache.served_mask |= slot_bit;

    const std::uint32_t avail_frames = std::min(frames, cache.cached_frames);

    // Lazily compute 5.1 surround upmix once per tick when the first Surround* voice executes.
    const bool is_surround = IsSurroundChannelMode(channel_mode_);
    if (is_surround && !cache.surround_computed_this_tick) {
        ComputeSurroundMatrixTick(cache, cache.cached_frames, output_sample_rate_);
        cache.surround_computed_this_tick = true;
    }

    // Apply per-bus gain with smooth exponential crossfade ramping (~250 ms to 95%)
    // so multi-bus volume changes and Cockpit <-> Suit transitions are click-free.
    const float target_bus = LoadClampedBusTargetGain(state_, bus_slot_);
    const bool steady = (std::fabs(target_bus - current_bus_gain_) < 1e-5f);
    const float sr =
        static_cast<float>(output_sample_rate_ > 0u ? output_sample_rate_ : 48000u);
    const float ramp_coeff = steady ? 0.0f : (1.0f - std::exp(-1.0f / (0.085f * sr)));

    if (channel_mode_ == VoiceChannelMode::Stereo) {
        if (steady) {
            current_bus_gain_ = target_bus;
            if (current_bus_gain_ <= 0.0f) {
                std::memset(out_l, 0, static_cast<std::size_t>(avail_frames) * sizeof(float));
                if (out_r) {
                    std::memset(out_r, 0, static_cast<std::size_t>(avail_frames) * sizeof(float));
                }
            } else if (current_bus_gain_ >= 0.9999f) {
                if (out_r) {
                    std::memcpy(out_l, cache.cached_l,
                                static_cast<std::size_t>(avail_frames) * sizeof(float));
                    std::memcpy(out_r, cache.cached_r,
                                static_cast<std::size_t>(avail_frames) * sizeof(float));
                } else {
                    for (std::uint32_t i = 0u; i < avail_frames; ++i) {
                        out_l[i] = 0.5f * (cache.cached_l[i] + cache.cached_r[i]);
                    }
                }
            } else {
                const float g = current_bus_gain_;
                if (out_r) {
                    for (std::uint32_t i = 0u; i < avail_frames; ++i) {
                        out_l[i] = cache.cached_l[i] * g;
                        out_r[i] = cache.cached_r[i] * g;
                    }
                } else {
                    for (std::uint32_t i = 0u; i < avail_frames; ++i) {
                        out_l[i] = 0.5f * (cache.cached_l[i] + cache.cached_r[i]) * g;
                    }
                }
            }
        } else {
            for (std::uint32_t i = 0u; i < avail_frames; ++i) {
                current_bus_gain_ += (target_bus - current_bus_gain_) * ramp_coeff;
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

        if (avail_frames < max_frames) {
            const std::size_t tail =
                static_cast<std::size_t>(max_frames - avail_frames) * sizeof(float);
            std::memset(out_l + avail_frames, 0, tail);
            if (out_r) {
                std::memset(out_r + avail_frames, 0, tail);
            }
        }
    } else {
        // Mono modes (MonoL, MonoR, MonoSum, SurroundFL..SurroundFWR): write channel 0, zero out_r if present.
        const float* mono_src = nullptr;
        bool mono_sum = false;
        switch (channel_mode_) {
            case VoiceChannelMode::MonoL:
                mono_src = cache.cached_l;
                break;
            case VoiceChannelMode::MonoR:
                mono_src = cache.cached_r;
                break;
            case VoiceChannelMode::MonoSum:
                mono_sum = true;
                break;
            case VoiceChannelMode::SurroundFL:
                mono_src = cache.cached_surround[0];
                break;
            case VoiceChannelMode::SurroundFR:
                mono_src = cache.cached_surround[1];
                break;
            case VoiceChannelMode::SurroundC:
                mono_src = cache.cached_surround[2];
                break;
            case VoiceChannelMode::SurroundRL:
                mono_src = cache.cached_surround[3];
                break;
            case VoiceChannelMode::SurroundRR:
                mono_src = cache.cached_surround[4];
                break;
            case VoiceChannelMode::SurroundLFE:
                mono_src = cache.cached_surround[5];
                break;
            case VoiceChannelMode::SurroundSL:
                mono_src = cache.cached_surround[6];
                break;
            case VoiceChannelMode::SurroundSR:
                mono_src = cache.cached_surround[7];
                break;
            case VoiceChannelMode::SurroundFWL:
                mono_src = cache.cached_surround[8];
                break;
            case VoiceChannelMode::SurroundFWR:
                mono_src = cache.cached_surround[9];
                break;
            case VoiceChannelMode::Stereo:
            default:
                mono_sum = true;
                break;
        }

        if (steady) {
            current_bus_gain_ = target_bus;
            if (current_bus_gain_ <= 0.0f) {
                std::memset(out_l, 0, static_cast<std::size_t>(avail_frames) * sizeof(float));
            } else if (current_bus_gain_ >= 0.9999f) {
                if (mono_sum) {
                    for (std::uint32_t i = 0u; i < avail_frames; ++i) {
                        out_l[i] = 0.5f * (cache.cached_l[i] + cache.cached_r[i]);
                    }
                } else {
                    std::memcpy(out_l, mono_src,
                                static_cast<std::size_t>(avail_frames) * sizeof(float));
                }
            } else {
                const float g = current_bus_gain_;
                if (mono_sum) {
                    for (std::uint32_t i = 0u; i < avail_frames; ++i) {
                        out_l[i] = 0.5f * (cache.cached_l[i] + cache.cached_r[i]) * g;
                    }
                } else {
                    for (std::uint32_t i = 0u; i < avail_frames; ++i) {
                        out_l[i] = mono_src[i] * g;
                    }
                }
            }
        } else {
            for (std::uint32_t i = 0u; i < avail_frames; ++i) {
                current_bus_gain_ += (target_bus - current_bus_gain_) * ramp_coeff;
                if (std::fabs(target_bus - current_bus_gain_) < 1e-5f) {
                    current_bus_gain_ = target_bus;
                }
                const float sample =
                    mono_sum ? (0.5f * (cache.cached_l[i] + cache.cached_r[i])) : mono_src[i];
                out_l[i] = sample * current_bus_gain_;
            }
        }

        if (avail_frames < max_frames) {
            std::memset(out_l + avail_frames, 0,
                        static_cast<std::size_t>(max_frames - avail_frames) * sizeof(float));
        }
        if (out_r) {
            std::memset(out_r, 0, static_cast<std::size_t>(max_frames) * sizeof(float));
        }
    }

    SanitizeBuffer(out_l, (channel_mode_ == VoiceChannelMode::Stereo) ? out_r : nullptr,
                   avail_frames);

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
