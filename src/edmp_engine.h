#pragma once

#include "audio_source_plugin.h"
#include "config.h"
#include "ipc_audio_receiver.h"
#include "wwise_api.h"
#include "wwise_recon.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>

namespace edmp {

enum class SourcePluginArgOrder : std::uint8_t {
    CompanyFirst = 0,  // (company_id=247, plugin_id=1)
    PluginFirst = 1,   // (plugin_id=1, company_id=247)
};

[[nodiscard]] const char* SourcePluginArgOrderToString(SourcePluginArgOrder order) noexcept;

struct TelemetrySnapshot {
    bool initialized = false;
    bool ipc_connected = false;
    bool debug_tone_enabled = false;
    bool listener_bound = false;
    bool aux_send_enabled = false;
    std::uint32_t aux_bus_id = 0u;
    float aux_send_gain = 0.5f;
    bool auto_env_reverb_enabled = true;
    float auto_env_reverb_scale = 0.20f;
    std::uint32_t auto_env_active_bus_id = 0u;
    float auto_env_active_gain = 0.0f;
    float volume = 0.85f;
    RoutingMode routing_mode = RoutingMode::Direct;
    SourcePluginArgOrder source_arg_order = SourcePluginArgOrder::PluginFirst;
    wwise::AkPlayingID playing_id = wwise::AK_INVALID_PLAYING_ID;
    wwise::AkGameObjectID bound_listener_id = wwise::AK_INVALID_GAME_OBJECT;

    std::uint64_t create_plugin_calls = 0u;
    std::uint64_t create_param_calls = 0u;
    std::uint64_t param_init_calls = 0u;
    std::uint64_t get_plugin_info_calls = 0u;
    std::uint64_t term_calls = 0u;
    std::uint64_t init_calls = 0u;
    std::uint64_t execute_calls = 0u;
    std::uint64_t frames_read = 0u;
    std::uint64_t underruns = 0u;
    float last_peak_abs = 0.0f;
    AudioRenderState render_state = AudioRenderState::Idle;
    std::uint32_t output_sample_rate = 0u;

    bool ring_valid = false;
    std::uint32_t ring_available_frames = 0u;
    std::uint64_t ring_write_idx = 0u;
    std::uint64_t ring_read_idx = 0u;
    std::uint32_t ring_flags = 0u;
    std::uint32_t ring_producer_sample_rate = 0u;
};

// Coordinates EDMP plugin registration, in-memory SoundBank Bus routing,
// listener binding, fail-open fallback to PlaySourcePlugin, and clean shutdown teardown.
class EdmpEngine {
public:
    static constexpr wwise::AkGameObjectID kEdmpGameObjectId = 0x45444D5000000001ULL;
    // Verified from Elite Dangerous 4.5.0.0 Init.bnk (0x50c63a23, BKHD v135)
    static constexpr std::uint32_t kDefaultMusicBusId = 0xEDF036D6u;      // "Music"
    static constexpr std::uint32_t kDefaultGalNetBusId = 0xD4FC004Au;     // "Voice_Ship"
    static constexpr std::uint32_t kDefaultCockpitBusId = 0x80C77EB0u;    // "CockpitAmbience"
    static constexpr std::uint32_t kDefaultRadioAtcBusId = 0x221E43E2u;   // "Voice_ATC"
    static constexpr std::uint32_t kDefaultAudioLogsBusId = 0xE3752475u;  // "Voice_Logs"
    static constexpr std::uint32_t kDefaultStationPaBusId = 0xB0CB904Du;  // "Voice_Starport"
    static constexpr std::uint32_t kDefaultSuitHelmetBusId = 0xC9043C6Fu; // "Voice_Suit"

    EdmpEngine() = default;
    ~EdmpEngine();

    EdmpEngine(const EdmpEngine&) = delete;
    EdmpEngine& operator=(const EdmpEngine&) = delete;

    // Initializes shared memory receiver, registers IAkSourcePlugin, and starts routing.
    bool Initialize(const WwiseApi& api, const Config& cfg);

    // Switches routing mode at runtime (Cockpit / GalNet / Music / Direct).
    // Automatically fails open to Direct (PlaySourcePlugin) if BKHD/Bus ID is unverified or bank load fails.
    bool SetRoutingMode(RoutingMode mode);

    // Binds the EDMP game object to an active Wwise listener (idempotent unless force == true).
    // If listener_id == AK_INVALID_GAME_OBJECT, falls back to ResetListenersToDefault when available.
    bool BindListener(wwise::AkGameObjectID listener_id, bool force = false);

    // Stops and restarts the active voice cleanly.
    bool RestartVoice();

    // Stops active playback and starts Direct PlaySourcePlugin with an explicit (arg1, arg2) order.
    bool StartDirectWithArgOrder(SourcePluginArgOrder order);

    // Force-rebinds the listener (explicit or default) and restarts the active voice.
    bool RebindAndRestartVoice(wwise::AkGameObjectID listener_id = wwise::AK_INVALID_GAME_OBJECT);

    // Experimental fail-open AuxBus send via SetGameObjectAuxSendValues.
    // On error or missing API, clears aux send cleanly and preserves Direct playback.
    bool SetExperimentalAuxSend(bool enabled, std::uint32_t aux_bus_id, float gain);

    // Mirrors live in-game environment AuxBus sends onto EDMP's GameObject in non-Direct modes.
    void SetAutoEnvReverb(bool enabled, float wet_scale);
    void SyncAutoEnvReverb(const CapturedEnvAuxState& env, std::uint64_t now_ms);

    // Stops active playback, unloads custom bank, unregisters GameObject, closes SHM.
    void Shutdown();

    void SetVolume(float volume);
    void SetIpcVolumeControlled(bool controlled) noexcept;
    void SetVolumeLocal(float volume, std::uint64_t now_ms);
    bool SyncRemoteVolume(float remote_volume, std::uint64_t now_ms);
    void ResetRemoteVolumeSync();
    void SetMuted(bool muted);
    void SetDebugTestTone(bool enabled);
    void UpdateClockTick(std::uint64_t now_ms) noexcept;

    [[nodiscard]] TelemetrySnapshot GetTelemetrySnapshot(bool ipc_connected) const noexcept;

    [[nodiscard]] bool IsInitialized() const noexcept {
        return initialized_atomic_.load(std::memory_order_acquire);
    }
    [[nodiscard]] RoutingMode ActiveRoutingMode() const noexcept {
        return static_cast<RoutingMode>(active_mode_atomic_.load(std::memory_order_acquire));
    }
    [[nodiscard]] SourcePluginArgOrder ActiveSourcePluginArgOrder() const noexcept {
        return static_cast<SourcePluginArgOrder>(
            source_arg_order_atomic_.load(std::memory_order_acquire));
    }
    [[nodiscard]] wwise::AkPlayingID ActivePlayingId() const noexcept {
        return playing_id_atomic_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool IsListenerBound() const noexcept {
        return listener_bound_atomic_.load(std::memory_order_acquire);
    }
    [[nodiscard]] wwise::AkGameObjectID BoundListenerId() const noexcept {
        return bound_listener_id_atomic_.load(std::memory_order_acquire);
    }
    [[nodiscard]] wwise::AkBankID LoadedBankId() const noexcept { return loaded_bank_id_; }
    [[nodiscard]] const IpcAudioReceiver& AudioReceiver() const noexcept { return audio_receiver_; }

private:
    wwise::AkGameObjectID TargetGameObjectLocked() const noexcept;
    std::uint32_t ResolveBusIdForMode(RoutingMode mode) const;
    std::uint32_t EffectiveBankVersionLocked() const noexcept;
    bool BindListenerLocked(wwise::AkGameObjectID listener_id, bool force);
    void StopCurrentPlaybackLocked();
    bool StartDirectPlaybackLocked();
    bool StartDirectPlaybackLocked(SourcePluginArgOrder order);
    bool StartBankRoutedPlaybackLocked(RoutingMode mode, std::uint32_t bus_id);

    mutable std::mutex mutex_;
    WwiseApi api_{};
    Config cfg_{};
    IpcAudioReceiver audio_receiver_{};

    bool initialized_ = false;
    bool plugin_registered_ = false;
    bool game_obj_registered_ = false;
    bool using_direct_source_ = false;
    RoutingMode active_mode_ = RoutingMode::Direct;
    SourcePluginArgOrder direct_arg_order_ = SourcePluginArgOrder::PluginFirst;
    wwise::AkBankID loaded_bank_id_ = wwise::AK_INVALID_BANK_ID;
    wwise::AkPlayingID playing_id_ = wwise::AK_INVALID_PLAYING_ID;
    std::uint32_t bank_generation_ = 0u;
    std::uint32_t auto_env_applied_count_ = 0u;
    CapturedAuxSend auto_env_applied_sends_[4]{};
    std::uint32_t auto_env_pending_bus_id_ = 0u;
    std::uint64_t auto_env_pending_since_ms_ = 0u;
    float auto_env_smoothed_gain_ = 0.0f;

    std::atomic<bool> initialized_atomic_{false};
    std::atomic<int> active_mode_atomic_{static_cast<int>(RoutingMode::Direct)};
    std::atomic<std::uint8_t> source_arg_order_atomic_{
        static_cast<std::uint8_t>(SourcePluginArgOrder::PluginFirst)};
    std::atomic<wwise::AkPlayingID> playing_id_atomic_{wwise::AK_INVALID_PLAYING_ID};
    std::atomic<bool> listener_bound_atomic_{false};
    std::atomic<wwise::AkGameObjectID> bound_listener_id_atomic_{wwise::AK_INVALID_GAME_OBJECT};
    std::atomic<bool> aux_send_enabled_atomic_{false};
    std::atomic<std::uint32_t> aux_bus_id_atomic_{0u};
    std::atomic<float> aux_send_gain_atomic_{0.5f};
    std::atomic<bool> auto_env_reverb_enabled_atomic_{true};
    std::atomic<float> auto_env_reverb_scale_atomic_{0.20f};
    std::atomic<std::uint32_t> auto_env_active_bus_id_atomic_{0u};
    std::atomic<float> auto_env_active_gain_atomic_{0.0f};

    mutable std::mutex volume_sync_mutex_;
    std::optional<float> last_remote_volume_;
    std::uint64_t last_local_volume_edit_ms_ = 0u;
};

}  // namespace edmp
