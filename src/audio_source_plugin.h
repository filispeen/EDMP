#pragma once

#include "audio_ring_buffer.h"
#include "edmp/wwise_abi.h"

#include <atomic>
#include <cstdint>

namespace edmp {

enum class AudioRenderState : std::uint32_t {
    Idle = 0,
    PlayingPcm = 1,
    DebugTone = 2,
    Muted = 3,
    NoRing = 4,
    RingInactive = 5,
    RingPaused = 6,
    NoHeartbeat = 7,
    HeartbeatTimeout = 8,
    GenReset = 9,
};

[[nodiscard]] const char* AudioRenderStateToString(AudioRenderState state) noexcept;

// Shared atomic runtime state read/written by EdmpSourcePlugin::Execute() without locks.
struct AudioEngineSharedState {
    std::atomic<float> volume{0.85f};
    std::atomic<bool> ipc_volume_controlled{false};
    std::atomic<bool> muted{false};
    std::atomic<bool> debug_test_tone{false};
    std::atomic<float> target_duck_gain{1.0f};
    std::atomic<float> target_lpf_cutoff_hz{20000.0f};
    std::atomic<std::uint32_t> disconnect_timeout_ms{250u};
    // Monotonic wall/epoch clock (ms) refreshed by control/heartbeat thread so Execute()
    // never invokes Win32 time syscalls on the Wwise audio thread.
    std::atomic<std::uint64_t> current_time_ms{0u};
    std::atomic<ipc::AudioRingHeader*> ring_header{nullptr};
    std::atomic<float*> ring_samples{nullptr};
    // Lock-free in-flight reader counter incremented/decremented around ring access in Execute()
    // so Shutdown() can drain active RT readers before UnmapViewOfFile().
    std::atomic<std::uint32_t> active_ring_readers{0u};

    // Lock-free RT telemetry counters (written exclusively via relaxed atomics on Wwise RT thread).
    std::atomic<std::uint64_t> create_plugin_calls{0u};
    std::atomic<std::uint64_t> create_param_calls{0u};
    std::atomic<std::uint64_t> param_init_calls{0u};
    std::atomic<std::uint64_t> get_plugin_info_calls{0u};
    std::atomic<std::uint64_t> term_calls{0u};
    std::atomic<std::uint64_t> init_calls{0u};
    std::atomic<std::uint64_t> execute_calls{0u};
    std::atomic<std::uint64_t> frames_read{0u};
    std::atomic<std::uint64_t> underruns{0u};
    std::atomic<float> last_peak_abs{0.0f};
    std::atomic<std::uint32_t> last_render_state{static_cast<std::uint32_t>(AudioRenderState::Idle)};
    std::atomic<std::uint32_t> output_sample_rate{0u};
};

// Global shared state accessor bound before RegisterPlugin().
AudioEngineSharedState& GetGlobalAudioState() noexcept;

class EdmpSourcePluginParam final : public wwise::IAkPluginParam {
public:
    wwise::AKRESULT SetParam(wwise::AkPluginParamID in_paramID, const void* in_pValue,
                             wwise::AkUInt32 in_uParamSize) override;
    wwise::IAkPluginParam* Clone(wwise::IAkPluginMemAlloc* in_pAllocator) override;
    wwise::AKRESULT Init(wwise::IAkPluginMemAlloc* in_pAllocator, const void* in_pParamsBlock,
                         wwise::AkUInt32 in_uBlockSize) override;
    wwise::AKRESULT Term(wwise::IAkPluginMemAlloc* in_pAllocator) override;
    wwise::AKRESULT SetParamsBlock(const void* in_pParamsBlock,
                                   wwise::AkUInt32 in_uBlockSize) override;
};

// Real-time safe Wwise IAkSourcePlugin implementation.
// Invariant 1: Execute() performs ZERO heap allocations, ZERO mutex locks, ZERO I/O, ZERO syscalls.
// Click-free linear fade-out (256 samples ~= 5.3ms @ 48kHz) on underrun/disconnect/seek.
class EdmpSourcePlugin final : public wwise::IAkSourcePlugin {
public:
    static constexpr std::uint32_t kFadeOutSamples = 256u;

    explicit EdmpSourcePlugin(AudioEngineSharedState* state = nullptr) noexcept;

    wwise::AKRESULT Term(wwise::IAkPluginMemAlloc* in_pAllocator) override;
    wwise::AKRESULT Reset() override;
    wwise::AKRESULT GetPluginInfo(wwise::AkPluginInfo& out_rPluginInfo) override;

    wwise::AKRESULT Init(wwise::IAkPluginMemAlloc* in_pAllocator,
                         wwise::IAkSourcePluginContext* in_pSourceFXContext,
                         wwise::IAkPluginParam* in_pParams,
                         wwise::AkAudioFormat& io_rFormat) override;
    wwise::AkReal32 GetDuration() const override;
    wwise::AkReal32 GetEnvelope() const override;
    wwise::AKRESULT StopLooping() override;
    wwise::AKRESULT Seek(wwise::AkUInt32 in_uPosition) override;
    wwise::AKRESULT TimeSkip(wwise::AkUInt32& io_uFrames) override;
    void Execute(wwise::AkAudioBuffer* io_pBuffer) override;

private:
    void FillFadeOutOrSilence(float* out_l, float* out_r, std::uint32_t start_idx,
                              std::uint32_t total_frames) noexcept;
    void ApplyDspEffects(float* out_l, float* out_r, std::uint32_t frames) noexcept;

    AudioEngineSharedState* state_ = nullptr;
    LinearStereoResampler resampler_{};
    std::uint32_t output_sample_rate_ = 48000u;
    std::uint32_t last_generation_ = 0u;
    float last_l_ = 0.0f;
    float last_r_ = 0.0f;
    std::uint32_t fade_remaining_ = 0u;
    double tone_phase_ = 0.0;
    float current_duck_gain_ = 1.0f;
    float current_lpf_cutoff_hz_ = 20000.0f;
    float lpf_l1_ = 0.0f;
    float lpf_l2_ = 0.0f;
    float lpf_r1_ = 0.0f;
    float lpf_r2_ = 0.0f;
};

// Wwise plugin factories passed to AK::SoundEngine::RegisterPlugin().
wwise::IAkPlugin* CreateEdmpSourcePlugin(wwise::IAkPluginMemAlloc* in_pAllocator);
wwise::IAkPluginParam* CreateEdmpSourcePluginParam(wwise::IAkPluginMemAlloc* in_pAllocator);

}  // namespace edmp
