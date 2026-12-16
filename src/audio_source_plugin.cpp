#include "audio_source_plugin.h"

#include <algorithm>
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
    return mem ? new (mem) EdmpSourcePluginParam() : nullptr;
}

wwise::AKRESULT EdmpSourcePluginParam::Init(wwise::IAkPluginMemAlloc*, const void*,
                                            wwise::AkUInt32) {
    g_shared_audio_state.param_init_calls.fetch_add(1u, std::memory_order_relaxed);
    return wwise::AK_Success;
}

wwise::AKRESULT EdmpSourcePluginParam::Term(wwise::IAkPluginMemAlloc* in_pAllocator) {
    if (in_pAllocator) {
        this->~EdmpSourcePluginParam();
        in_pAllocator->Free(this);
    }
    return wwise::AK_Success;
}

wwise::AKRESULT EdmpSourcePluginParam::SetParamsBlock(const void*, wwise::AkUInt32) {
    return wwise::AK_Success;
}

wwise::AKRESULT EdmpSourcePluginParam::SetParam(wwise::AkPluginParamID, const void*,
                                                wwise::AkUInt32) {
    return wwise::AK_Success;
}

EdmpSourcePlugin::EdmpSourcePlugin(AudioEngineSharedState* state) noexcept
    : state_(state ? state : &g_shared_audio_state) {}

wwise::AKRESULT EdmpSourcePlugin::Init(wwise::IAkPluginMemAlloc*, wwise::IAkSourcePluginContext*,
                                       wwise::IAkPluginParam*, wwise::AkAudioFormat& io_rFormat) {
    if (io_rFormat.uSampleRate >= kMinValidSampleRate &&
        io_rFormat.uSampleRate <= kMaxValidSampleRate) {
        output_sample_rate_ = io_rFormat.uSampleRate;
    } else {
        output_sample_rate_ = 48000u;
    }
    wwise::AkChannelConfig stereo{};
    stereo.SetStandard(wwise::AK_SPEAKER_SETUP_STEREO);
    io_rFormat.SetAll(output_sample_rate_, stereo, 32u, 4u, wwise::AK_FLOAT,
                      wwise::AK_NONINTERLEAVED);
    state_->init_calls.fetch_add(1u, std::memory_order_relaxed);
    state_->output_sample_rate.store(output_sample_rate_, std::memory_order_relaxed);
    Reset();
    return wwise::AK_Success;
}

wwise::AKRESULT EdmpSourcePlugin::Term(wwise::IAkPluginMemAlloc* in_pAllocator) {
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
    resampler_.Reset();
    last_l_ = 0.0f;
    last_r_ = 0.0f;
    fade_remaining_ = 0u;
    tone_phase_ = 0.0;
    current_duck_gain_ = 1.0f;
    current_lpf_cutoff_hz_ = 20000.0f;
    lpf_l1_ = 0.0f;
    lpf_l2_ = 0.0f;
    lpf_r1_ = 0.0f;
    lpf_r2_ = 0.0f;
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

void EdmpSourcePlugin::ApplyDspEffects(float* out_l, float* out_r,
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
        (target_duck < 0.9995f) || (current_duck_gain_ < 0.9995f);
    const bool need_lpf =
        (target_cutoff < 19500.0f) || (current_lpf_cutoff_hz_ < 19500.0f);
    if (!need_duck && !need_lpf) {
        current_duck_gain_ = 1.0f;
        current_lpf_cutoff_hz_ = 20000.0f;
        return;
    }

    const float sr = static_cast<float>(output_sample_rate_ > 0u ? output_sample_rate_ : 48000u);

    if (need_duck) {
        const float attack_coeff = 1.0f - std::exp(-1.0f / (0.120f * sr));
        const float release_coeff = 1.0f - std::exp(-1.0f / (0.450f * sr));
        for (std::uint32_t i = 0u; i < frames; ++i) {
            const float coeff = (target_duck < current_duck_gain_) ? attack_coeff : release_coeff;
            current_duck_gain_ += (target_duck - current_duck_gain_) * coeff;
            if (std::fabs(target_duck - current_duck_gain_) < 1e-5f) {
                current_duck_gain_ = target_duck;
            }
            out_l[i] *= current_duck_gain_;
            if (out_r) {
                out_r[i] *= current_duck_gain_;
            }
        }
    }

    if (need_lpf) {
        const float block_sec = static_cast<float>(frames) / sr;
        const float smooth_k = 1.0f - std::exp(-block_sec / 0.045f);
        const float log_cur = std::log(std::max(current_lpf_cutoff_hz_, 250.0f));
        const float log_tgt = std::log(std::max(target_cutoff, 250.0f));
        current_lpf_cutoff_hz_ =
            std::clamp(std::exp(log_cur + (log_tgt - log_cur) * smooth_k), 250.0f, 20000.0f);

        if (target_cutoff >= 19500.0f && current_lpf_cutoff_hz_ >= 19500.0f) {
            current_lpf_cutoff_hz_ = 20000.0f;
            lpf_l1_ = 0.0f;
            lpf_l2_ = 0.0f;
            lpf_r1_ = 0.0f;
            lpf_r2_ = 0.0f;
            return;
        }

        const float alpha = std::clamp(
            1.0f - std::exp((-static_cast<float>(kTwoPi) * current_lpf_cutoff_hz_) / sr),
            0.001f, 0.999f);
        auto flush_denorm = [](float v) noexcept -> float {
            return (!std::isfinite(v) || std::fabs(v) < 1e-20f) ? 0.0f : v;
        };
        for (std::uint32_t i = 0u; i < frames; ++i) {
            lpf_l1_ = flush_denorm(lpf_l1_ + alpha * (out_l[i] - lpf_l1_));
            lpf_l2_ = flush_denorm(lpf_l2_ + alpha * (lpf_l1_ - lpf_l2_));
            out_l[i] = lpf_l2_;
            if (out_r) {
                lpf_r1_ = flush_denorm(lpf_r1_ + alpha * (out_r[i] - lpf_r1_));
                lpf_r2_ = flush_denorm(lpf_r2_ + alpha * (lpf_r1_ - lpf_r2_));
                out_r[i] = lpf_r2_;
            }
        }
    }
}

void EdmpSourcePlugin::FillFadeOutOrSilence(float* out_l, float* out_r, std::uint32_t start_idx,
                                            std::uint32_t total_frames) noexcept {
    if (fade_remaining_ == 0u && (last_l_ != 0.0f || last_r_ != 0.0f)) {
        fade_remaining_ = kFadeOutSamples;
    }

    for (std::uint32_t i = start_idx; i < total_frames; ++i) {
        if (fade_remaining_ > 0u) {
            const float gain =
                static_cast<float>(fade_remaining_ - 1u) / static_cast<float>(kFadeOutSamples);
            const float s_l = last_l_ * gain;
            const float s_r = last_r_ * gain;
            out_l[i] = s_l;
            if (out_r) {
                out_r[i] = s_r;
            }
            --fade_remaining_;
            if (fade_remaining_ == 0u) {
                last_l_ = 0.0f;
                last_r_ = 0.0f;
            }
        } else {
            out_l[i] = 0.0f;
            if (out_r) {
                out_r[i] = 0.0f;
            }
        }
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

    ZeroExtraChannels(io_pBuffer, max_frames);

    float raw_volume = state_->volume.load(std::memory_order_relaxed);
    if (!std::isfinite(raw_volume)) {
        raw_volume = 0.0f;
    }
    const float volume = std::clamp(raw_volume, 0.0f, 1.0f);
    const bool muted = state_->muted.load(std::memory_order_relaxed);
    const bool test_tone = state_->debug_test_tone.load(std::memory_order_relaxed);

    if (muted) {
        FillFadeOutOrSilence(out_l, out_r, 0u, max_frames);
        state_->last_peak_abs.store(ComputePeakAbs(out_l, out_r, max_frames),
                                    std::memory_order_relaxed);
        state_->last_render_state.store(static_cast<std::uint32_t>(AudioRenderState::Muted),
                                        std::memory_order_relaxed);
        io_pBuffer->uValidFrames = static_cast<wwise::AkUInt16>(max_frames);
        io_pBuffer->eState = wwise::AK_DataReady;
        return;
    }

    if (test_tone) {
        const double inc = (kTwoPi * kTestToneHz) / static_cast<double>(output_sample_rate_);
        for (std::uint32_t i = 0; i < max_frames; ++i) {
            const float sample =
                static_cast<float>(std::sin(tone_phase_)) * kTestToneAmplitude * volume;
            out_l[i] = sample;
            if (out_r) {
                out_r[i] = sample;
            }
            tone_phase_ += inc;
            if (tone_phase_ >= kTwoPi) {
                tone_phase_ -= kTwoPi;
            }
        }
        ApplyDspEffects(out_l, out_r, max_frames);
        const float peak = ComputePeakAbs(out_l, out_r, max_frames);
        last_l_ = out_l[max_frames - 1u];
        last_r_ = out_r ? out_r[max_frames - 1u] : last_l_;
        fade_remaining_ = 0u;
        state_->last_peak_abs.store(peak, std::memory_order_relaxed);
        state_->last_render_state.store(static_cast<std::uint32_t>(AudioRenderState::DebugTone),
                                        std::memory_order_relaxed);
        io_pBuffer->uValidFrames = static_cast<wwise::AkUInt16>(max_frames);
        io_pBuffer->eState = wwise::AK_DataReady;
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
        FillFadeOutOrSilence(out_l, out_r, 0u, max_frames);
        state_->last_peak_abs.store(ComputePeakAbs(out_l, out_r, max_frames),
                                    std::memory_order_relaxed);
        state_->last_render_state.store(static_cast<std::uint32_t>(AudioRenderState::NoRing),
                                        std::memory_order_relaxed);
        io_pBuffer->uValidFrames = static_cast<wwise::AkUInt16>(max_frames);
        io_pBuffer->eState = wwise::AK_DataReady;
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
        FillFadeOutOrSilence(out_l, out_r, 0u, max_frames);
        state_->last_peak_abs.store(ComputePeakAbs(out_l, out_r, max_frames),
                                    std::memory_order_relaxed);
        state_->last_render_state.store(static_cast<std::uint32_t>(inactive_reason),
                                        std::memory_order_relaxed);
        io_pBuffer->uValidFrames = static_cast<wwise::AkUInt16>(max_frames);
        io_pBuffer->eState = wwise::AK_DataReady;
        return;
    }

    // Detect seek / track change via stream_generation
    const std::uint32_t gen = hdr->stream_generation.load(std::memory_order_acquire);
    if (gen != last_generation_) {
        last_generation_ = gen;
        resampler_.Reset();
        ring.FlushConsumer();
        FillFadeOutOrSilence(out_l, out_r, 0u, max_frames);
        state_->last_peak_abs.store(ComputePeakAbs(out_l, out_r, max_frames),
                                    std::memory_order_relaxed);
        state_->last_render_state.store(static_cast<std::uint32_t>(AudioRenderState::GenReset),
                                        std::memory_order_relaxed);
        io_pBuffer->uValidFrames = static_cast<wwise::AkUInt16>(max_frames);
        io_pBuffer->eState = wwise::AK_DataReady;
        return;
    }

    std::uint32_t src_rate = hdr->producer_sample_rate.load(std::memory_order_relaxed);
    if (src_rate < kMinValidSampleRate || src_rate > kMaxValidSampleRate) {
        const std::uint32_t hdr_rate = hdr->sample_rate;
        src_rate = (hdr_rate >= kMinValidSampleRate && hdr_rate <= kMaxValidSampleRate)
                       ? hdr_rate
                       : output_sample_rate_;
    }

    float mono_scratch[512];
    float* target_r = out_r;
    std::uint32_t produced = 0u;

    if (target_r) {
        produced = resampler_.PullPlanar(ring, out_l, target_r, max_frames, src_rate,
                                         output_sample_rate_);
    } else {
        // Mono output buffer fallback: downmix stereo into out_l without heap allocation
        while (produced < max_frames) {
            const std::uint32_t chunk = std::min<std::uint32_t>(max_frames - produced, 512u);
            const std::uint32_t got = resampler_.PullPlanar(ring, out_l + produced, mono_scratch,
                                                            chunk, src_rate, output_sample_rate_);
            for (std::uint32_t i = 0; i < got; ++i) {
                out_l[produced + i] = 0.5f * (out_l[produced + i] + mono_scratch[i]);
            }
            produced += got;
            if (got < chunk) {
                break;
            }
        }
    }

    // Sanitize untrusted IPC PCM (NaN/Inf/denormals/clipping) and apply volume gain.
    // Skip PCM scaling when ytm-rs already controls stream volume pre-tap.
    if (produced > 0u) {
        const float pcm_gain =
            state_->ipc_volume_controlled.load(std::memory_order_relaxed) ? 1.0f : volume;
        for (std::uint32_t i = 0; i < produced; ++i) {
            out_l[i] = SanitizeSample(out_l[i] * pcm_gain);
            if (out_r) {
                out_r[i] = SanitizeSample(out_r[i] * pcm_gain);
            }
        }
        ApplyDspEffects(out_l, out_r, produced);
        SanitizeBuffer(out_l, out_r, produced);
        last_l_ = out_l[produced - 1u];
        last_r_ = out_r ? out_r[produced - 1u] : last_l_;
        fade_remaining_ = 0u;
        state_->frames_read.fetch_add(produced, std::memory_order_relaxed);
    }

    // Underrun handling: smooth linear fade-out to silence
    if (produced < max_frames) {
        hdr->underrun_count.fetch_add(1u, std::memory_order_relaxed);
        state_->underruns.fetch_add(1u, std::memory_order_relaxed);
        FillFadeOutOrSilence(out_l, out_r, produced, max_frames);
    }

    state_->last_peak_abs.store(ComputePeakAbs(out_l, out_r, max_frames),
                                std::memory_order_relaxed);
    state_->last_render_state.store(static_cast<std::uint32_t>(AudioRenderState::PlayingPcm),
                                    std::memory_order_relaxed);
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
