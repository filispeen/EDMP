#pragma once

#include "audio_ring_buffer.h"
#include "edmp/wwise_abi.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace edmp {

// Maps a linear UI slider value in [0.0, 1.0] to a perceptual amplitude gain using a cubic taper
// (v^3): 1.0 -> 0 dB, 0.5 -> -18 dB, 0.1 -> -60 dB, 0.01 -> -120 dB, 0.0 -> exact silence.
// Pure multiplication with zero transcendental calls so it is unconditionally RT-safe.
[[nodiscard]] inline float PerceptualVolumeToGain(float slider_volume) noexcept {
    if (!std::isfinite(slider_volume)) {
        return 0.0f;
    }
    const float v = std::clamp(slider_volume, 0.0f, 1.0f);
    return v * v * v;
}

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

// Single-reader RT broadcast cache owned exclusively by Wwise's single audio render thread.
// Allows multiple simultaneous bus voices (e.g. Cockpit + Music + Suit) to share a single
// SPSC ring pop per Wwise render tick with zero locks and zero heap allocations.
struct RtBroadcastCache {
    static constexpr std::uint32_t kMaxFrames = 4096u;
    static constexpr std::uint32_t kSurroundChannelCount = 10u;
    static constexpr std::uint32_t kMaxHaasBuffer = 8192u;
    static_assert((kMaxHaasBuffer & (kMaxHaasBuffer - 1u)) == 0u,
                  "kMaxHaasBuffer must be a power of two");

    LinearStereoResampler resampler{};
    std::uint32_t last_generation = 0u;
    float last_l = 0.0f;
    float last_r = 0.0f;
    std::uint32_t fade_remaining = 0u;
    double tone_phase = 0.0;
    float current_duck_gain = 1.0f;
    float current_lpf_cutoff_hz = 20000.0f;
    float lpf_l1 = 0.0f;
    float lpf_l2 = 0.0f;
    float lpf_r1 = 0.0f;
    float lpf_r2 = 0.0f;

    // 5.1 / 7.1 / 9.1 surround upmix filter & Haas delay state (RT-safe, statically embedded)
    float c_hpf_prev_in = 0.0f;
    float c_hpf_prev_out = 0.0f;
    float rl_lpf_z1 = 0.0f;
    float rr_lpf_z1 = 0.0f;
    float sl_lpf_z1 = 0.0f;
    float sr_lpf_z1 = 0.0f;
    float fwl_lpf_z1 = 0.0f;
    float fwr_lpf_z1 = 0.0f;
    double lfe_z1 = 0.0;
    double lfe_z2 = 0.0;
    std::uint32_t haas_write_idx = 0u;
    float haas_rl[kMaxHaasBuffer]{};
    float haas_rr[kMaxHaasBuffer]{};

    std::uint32_t applied_reset_epoch = 0u;
    std::uint64_t served_mask = 0ULL;
    std::uint32_t cached_frames = 0u;
    bool surround_computed_this_tick = false;
    float cached_l[kMaxFrames]{};
    float cached_r[kMaxFrames]{};
    // 0=FL, 1=FR, 2=C, 3=RL, 4=RR, 5=LFE, 6=SL, 7=SR, 8=FWL, 9=FWR
    float cached_surround[kSurroundChannelCount][kMaxFrames]{};

    void Reset() noexcept {
        resampler.Reset();
        last_l = 0.0f;
        last_r = 0.0f;
        fade_remaining = 0u;
        tone_phase = 0.0;
        current_duck_gain = 1.0f;
        current_lpf_cutoff_hz = 20000.0f;
        lpf_l1 = 0.0f;
        lpf_l2 = 0.0f;
        lpf_r1 = 0.0f;
        lpf_r2 = 0.0f;
        c_hpf_prev_in = 0.0f;
        c_hpf_prev_out = 0.0f;
        rl_lpf_z1 = 0.0f;
        rr_lpf_z1 = 0.0f;
        sl_lpf_z1 = 0.0f;
        sr_lpf_z1 = 0.0f;
        fwl_lpf_z1 = 0.0f;
        fwr_lpf_z1 = 0.0f;
        lfe_z1 = 0.0;
        lfe_z2 = 0.0;
        haas_write_idx = 0u;
        std::memset(haas_rl, 0, sizeof(haas_rl));
        std::memset(haas_rr, 0, sizeof(haas_rr));
        served_mask = 0ULL;
        cached_frames = 0u;
        surround_computed_this_tick = false;
    }
};

// Shared atomic runtime state read/written by EdmpSourcePlugin::Execute() without locks.
struct AudioEngineSharedState {
    static constexpr std::size_t kBusSlotCount = 8u;
    static constexpr std::size_t kHijackBusSlot = 7u;
    static constexpr std::uint32_t kMaxVoiceSlots = 64u;

    std::atomic<float> volume{0.85f};
    std::atomic<bool> ipc_volume_controlled{false};
    std::atomic<bool> muted{false};
    std::atomic<bool> debug_test_tone{false};
    std::atomic<float> target_duck_gain{1.0f};
    std::atomic<float> target_lpf_cutoff_hz{20000.0f};
    std::atomic<std::uint32_t> disconnect_timeout_ms{250u};
    // Per-bus target gains (0=Music, 1=GalNet, 2=Cockpit, 3=RadioAtc, 4=AudioLogs,
    // 5=StationPa, 6=SuitHelmet, 7=Hijack). Defaults to unity so standalone/hijack voices play at full scale.
    std::atomic<float> bus_target_gain[kBusSlotCount]{
        1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f,
    };
    // Incremented by EdmpEngine when all playback stops to trigger a clean RT cache reset.
    std::atomic<std::uint32_t> rt_reset_epoch{0u};
    // Lock-free 64-bit allocation bitmap for active EdmpSourcePlugin voice slots (0..63).
    std::atomic<std::uint64_t> active_voice_slots{0ULL};
    // RT thread guard: latches first Execute() thread ID per rt_reset_epoch via CAS.
    std::atomic<std::uint64_t> rt_thread_owner{0ULL};
    std::atomic<std::uint32_t> rt_thread_id{0u};
    std::atomic<std::uint64_t> unexpected_rt_thread_calls{0u};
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

    // Accessed only on Wwise's single RT audio thread (never touched by control/UI threads).
    RtBroadcastCache rt_cache{};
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

    [[nodiscard]] std::uint32_t BusSlot() const noexcept { return bus_slot_; }
    [[nodiscard]] VoiceChannelMode ChannelMode() const noexcept { return channel_mode_; }

private:
    std::uint32_t bus_slot_ = 0u;
    VoiceChannelMode channel_mode_ = VoiceChannelMode::Stereo;
};

// Real-time safe Wwise IAkSourcePlugin implementation.
// Invariant 1: Execute() performs ZERO heap allocations, ZERO mutex locks, ZERO I/O, ZERO syscalls.
// Click-free linear fade-out (256 samples ~= 5.3ms @ 48kHz) on underrun/disconnect/seek.
class EdmpSourcePlugin final : public wwise::IAkSourcePlugin {
public:
    static constexpr std::uint32_t kFadeOutSamples = 256u;
    static constexpr std::uint32_t kInvalidVoiceSlot = AudioEngineSharedState::kMaxVoiceSlots;

    explicit EdmpSourcePlugin(AudioEngineSharedState* state = nullptr) noexcept;
    ~EdmpSourcePlugin() override;

    EdmpSourcePlugin(const EdmpSourcePlugin&) = delete;
    EdmpSourcePlugin& operator=(const EdmpSourcePlugin&) = delete;
    EdmpSourcePlugin(EdmpSourcePlugin&&) = delete;
    EdmpSourcePlugin& operator=(EdmpSourcePlugin&&) = delete;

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

    [[nodiscard]] std::uint32_t BusSlot() const noexcept { return bus_slot_; }
    [[nodiscard]] std::uint32_t VoiceSlot() const noexcept { return voice_slot_; }
    [[nodiscard]] VoiceChannelMode ChannelMode() const noexcept { return channel_mode_; }

private:
    bool AcquireVoiceSlot() noexcept;
    void ReleaseVoiceSlot() noexcept;
    void FillFadeOutOrSilence(RtBroadcastCache& cache, float* out_l, float* out_r,
                              std::uint32_t start_idx, std::uint32_t total_frames) noexcept;
    void ApplyDspEffects(RtBroadcastCache& cache, float* out_l, float* out_r,
                         std::uint32_t frames) noexcept;
    void PumpSharedTick(RtBroadcastCache& cache, std::uint32_t frames) noexcept;
    static void ComputeSurroundMatrixTick(RtBroadcastCache& cache, std::uint32_t frames,
                                          std::uint32_t sample_rate) noexcept;

    AudioEngineSharedState* state_ = nullptr;
    std::uint32_t output_sample_rate_ = 48000u;
    std::uint32_t bus_slot_ = 0u;
    std::uint32_t voice_slot_ = kInvalidVoiceSlot;
    VoiceChannelMode channel_mode_ = VoiceChannelMode::Stereo;
    float current_bus_gain_ = 1.0f;
};

// Wwise plugin factories passed to AK::SoundEngine::RegisterPlugin().
wwise::IAkPlugin* CreateEdmpSourcePlugin(wwise::IAkPluginMemAlloc* in_pAllocator);
wwise::IAkPluginParam* CreateEdmpSourcePluginParam(wwise::IAkPluginMemAlloc* in_pAllocator);

}  // namespace edmp
