#pragma once

#include "audio_source.h"
#include "audio_source_plugin.h"
#include "cockpit_spatial.h"
#include "config.h"
#include "audio_source.h"
#include "wwise_api.h"
#include "wwise_bank_builder.h"
#include "hijack_manager.h"
#include "source_auditor.h"
#include "wwise_recon.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string_view>
#include <vector>

namespace edmp {

enum class PlayerContext : std::uint8_t {
    MainMenu = 0,
    InShip = 1,
    OnFoot = 2,
    OnFootStation = 3,
};

[[nodiscard]] const char* PlayerContextToString(PlayerContext ctx) noexcept;

// Parses Elite Dangerous Status.json Flags/Flags2 fields into PlayerContext.
[[nodiscard]] PlayerContext ParseEliteStatusJsonContext(std::string_view json_text) noexcept;

// Computes a listener-relative 3D emitter AkTransform using Wwise's left-handed basis.
[[nodiscard]] wwise::AkTransform ComputeListenerRelativeTransform(
    const wwise::AkTransform& listener, float offset_x, float offset_y, float offset_z) noexcept;

struct TelemetrySnapshot {
    bool initialized = false;
    bool ipc_connected = false;
    bool debug_tone_enabled = false;
    bool listener_bound = false;
    bool aux_send_enabled = false;
    std::uint32_t aux_bus_id = 0u;
    float aux_send_gain = 0.5f;
    bool auto_env_reverb_enabled = true;
    float auto_env_reverb_scale = 0.15f;
    std::uint32_t auto_env_active_bus_id = 0u;
    float auto_env_active_gain = 0.0f;
    std::uint32_t auto_env_active_count = 0u;
    CapturedAuxSend auto_env_active_sends[4]{};
    bool vacuum_filter_enabled = true;
    bool covas_ducking_enabled = true;
    float covas_ducking_gain = 0.45f;
    bool spatial_3d_enabled = false;
    float emitter_offset_x = 0.0f;
    float emitter_offset_y = 0.25f;
    float emitter_offset_z = 0.80f;
    CockpitSpatialMode cockpit_spatial_mode = CockpitSpatialMode::Off;
    CockpitSpatialMode active_cockpit_spatial_mode = CockpitSpatialMode::Off;
    ShipClassSetting cockpit_ship_class_setting = ShipClassSetting::Auto;
    ShipClass effective_ship_class = ShipClass::Medium;
    CockpitAnchorKind cockpit_anchor_kind = CockpitAnchorKind::None;
    wwise::AkGameObjectID cockpit_anchor_go = wwise::AK_INVALID_GAME_OBJECT;
    std::uint32_t spatial_voice_count = 0u;
    bool hijack_enabled = true;
    std::uint32_t hijack_active_count = 0u;
    wwise::AkGameObjectID hijack_first_orig_go = wwise::AK_INVALID_GAME_OBJECT;
    wwise::AkGameObjectID hijack_first_shadow_go = wwise::AK_INVALID_GAME_OBJECT;
    float active_vacuum_depth = 0.0f;
    float active_duck_gain = 1.0f;
    float active_lpf_cutoff_hz = 20000.0f;
    bool helmet_on = false;
    float volume = 0.85f;
    RoutingMode routing_mode = RoutingMode::Music;
    bool auto_context_transitions = true;
    bool game_music_muted = false;
    PlayerContext player_context = PlayerContext::MainMenu;
    std::uint32_t active_bus_count = 0u;
    bool bus_enabled[kRoutingModeCount]{};
    float bus_volume[kRoutingModeCount]{};
    float bus_reverb[kRoutingModeCount]{};
    float bus_effective_gain[kRoutingModeCount]{};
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

// Coordinates EDMP plugin registration, in-memory SoundBank multi-bus routing,
// listener binding, deferred Init.bnk startup, context-aware switching, and clean teardown.
class EdmpEngine {
public:
    static constexpr wwise::AkGameObjectID kEdmpGameObjectId = 0x45444D5000000001ULL;
    [[nodiscard]] static constexpr wwise::AkGameObjectID GameObjectIdForSlot(
        std::size_t slot) noexcept {
        return kEdmpGameObjectId + static_cast<wwise::AkGameObjectID>(slot);
    }
    // Verified from Elite Dangerous 4.5.0.0 Init.bnk (0x50c63a23, BKHD v135)
    static constexpr std::uint32_t kDefaultMusicBusId = 0xEDF036D6u;      // "Music"
    static constexpr std::uint32_t kDefaultGalNetBusId = 0xD4FC004Au;     // "Voice_Ship"
    static constexpr std::uint32_t kDefaultCockpitBusId = 0x80C77EB0u;    // "CockpitAmbience"
    static constexpr std::uint32_t kDefaultRadioAtcBusId = 0x221E43E2u;   // "Voice_ATC"
    static constexpr std::uint32_t kDefaultAudioLogsBusId = 0xE3752475u;  // "Voice_Logs"
    static constexpr std::uint32_t kDefaultStationPaBusId = 0xB0CB904Du;  // "Voice_Starport"
    static constexpr std::uint32_t kDefaultSuitHelmetBusId = 0xC9043C6Fu; // "Voice_Suit"
    // Verified station/hangar AuxBus IDs from live Odyssey recon
    static constexpr std::uint32_t kStationConcourseAuxBusId = 0x78BE7A6Bu;
    static constexpr std::uint32_t kStationHangarAuxBusIdA = 0x53E0172Fu;
    static constexpr std::uint32_t kStationHangarAuxBusIdB = 0x870D3647u;

    EdmpEngine() = default;
    ~EdmpEngine();

    EdmpEngine(const EdmpEngine&) = delete;
    EdmpEngine& operator=(const EdmpEngine&) = delete;

    struct LoadedBankResult {
        bool ok = false;
        bool used_spatial_3d = false;
        wwise::AkBankID bank_id = wwise::AK_INVALID_BANK_ID;
        wwise::AKRESULT last_3d_result = wwise::AK_Success;
        wwise::AKRESULT final_result = wwise::AK_Fail;
    };

    // Initializes shared memory receiver, registers IAkSourcePlugin, and starts routing.
    bool Initialize(const WwiseApi& api, const Config& cfg);

    // Builds and loads a routing SoundBank via LoadBankMemoryCopy.
    // Fail-open contract: when params.spatial_3d == true and building or loading the 3D bank
    // returns != AK_Success, logs the AKRESULT and falls back to the 2D bank without crashing.
    [[nodiscard]] LoadedBankResult LoadRoutingBankWithFailOpen(const BankBuildParams& params);
    // Unloads a bank previously loaded via LoadRoutingBankWithFailOpen.
    bool UnloadRoutingBank(wwise::AkBankID bank_id);

    // Switches exclusively to a single routing mode.
    bool SetRoutingMode(RoutingMode mode);

    // Retries starting any enabled buses whose Init.bnk metadata wasn't ready at Initialize() time.
    bool PollDeferredRouting();

    // Enables or disables an individual bus in the multi-bus mixer.
    bool SetBusEnabled(RoutingMode mode, bool enabled);

    // Sets per-bus mix volume [0.0..1.0] (applied smoothly on the Wwise RT thread).
    void SetBusVolume(RoutingMode mode, float volume);

    // Sets per-bus reverberation wet send [0.0..1.0] for non-Direct buses.
    void SetBusReverb(RoutingMode mode, float wet);

    // Enables/disables automatic Cockpit <-> Suit crossfade transitions based on player context.
    void SetAutoContextTransitions(bool enabled);

    // Updates player context from Elite Dangerous Status.json (non-RT worker thread).
    void SyncPlayerContext(PlayerContext ctx);

    // Binds the EDMP game object to an active Wwise listener (idempotent unless force == true).
    // If listener_id == AK_INVALID_GAME_OBJECT, falls back to ResetListenersToDefault when available.
    bool BindListener(wwise::AkGameObjectID listener_id, bool force = false);

    // Stops and restarts all active voices cleanly.
    bool RestartVoice();

    // Force-rebinds the listener (explicit or default) and restarts active voices.
    bool RebindAndRestartVoice(wwise::AkGameObjectID listener_id = wwise::AK_INVALID_GAME_OBJECT);

    // Experimental fail-open AuxBus send via SetGameObjectAuxSendValues.
    // On error or missing API, clears aux send cleanly and preserves playback.
    bool SetExperimentalAuxSend(bool enabled, std::uint32_t aux_bus_id, float gain);

    // Mirrors live in-game environment AuxBus sends onto each bus's GameObject in non-Direct modes.
    void SetAutoEnvReverb(bool enabled, float wet_scale);
    void SetAutoEnvReverbEnabled(bool enabled);
    void SyncAutoEnvReverb(const CapturedEnvAuxState& env, std::uint64_t now_ms);

    // Coordinates vacuum filter, COVAS voice ducking, and optional listener-relative 3D positioning.
    void SetDynamicEffects(bool vacuum_enabled, bool covas_ducking_enabled, float covas_ducking_gain);
    void SetSpatial3D(bool enabled, float offset_x, float offset_y, float offset_z);
    bool SetCockpitSpatialMode(CockpitSpatialMode mode);
    void SetCockpitShipClass(ShipClassSetting setting);
    void SyncShipName(std::string_view ship_name);
    void SyncGameAudioContext(const CapturedGameAudioContext& ctx, std::uint64_t now_ms);
    void SyncListenerPosition(const CapturedListenerTransformState& listener_tf);
    void SyncCockpitSpatialPositions(const CapturedListenerTransformState& listener_tf,
                                     const std::vector<ShipFrameCandidate>& candidates);

    // Returns current config merged with live runtime edits, and consumes debounced INI saves.
    [[nodiscard]] Config ExportRuntimeConfig() const;
    bool ConsumePendingConfigSave(std::uint64_t now_ms, std::uint64_t debounce_ms, Config& out_cfg);

    // Stops active playback, unloads custom banks, unregisters GameObject, closes SHM.
    void Shutdown();

    void SetVolume(float volume);
    void SetIpcVolumeControlled(bool controlled) noexcept;
    void SetVolumeLocal(float volume, std::uint64_t now_ms);
    bool SyncRemoteVolume(float remote_volume, std::uint64_t now_ms);
    void ResetRemoteVolumeSync();
    void SetMuted(bool muted);
    void SetDebugTestTone(bool enabled);
    void UpdateClockTick(std::uint64_t now_ms) noexcept;
    void SwapAudioRing(IAudioSource* new_source) noexcept;
    void SetActiveProvider(std::string_view provider_id);
    [[nodiscard]] std::uint32_t OverlayHotkey() const noexcept {
        return overlay_hotkey_atomic_.load(std::memory_order_acquire);
    }
    void SetOverlayHotkey(std::uint32_t vk);
    [[nodiscard]] UiTheme ActiveUiTheme() const noexcept {
        return static_cast<UiTheme>(ui_theme_atomic_.load(std::memory_order_acquire));
    }
    void SetUiTheme(UiTheme theme);

    // Live Source Auditor controls & overlay visibility heartbeat (for F5 close / 60s watchdog).
    void NotifyOverlayVisible(std::uint64_t monotonic_ms) noexcept;
    [[nodiscard]] AuditorUiSnapshot GetAuditorSnapshot(AuditorFilterMode filter,
                                                       std::size_t max_items = 32u) const;
    bool AuditorToggleSolo(wwise::AkGameObjectID target_go);
    bool AuditorToggleMute(wwise::AkGameObjectID target_go);
    bool AuditorBringToListener(wwise::AkGameObjectID target_go);
    bool AuditorPing(wwise::AkGameObjectID target_go, wwise::AkUniqueID event_id);
    void SetHijackEnabled(bool enabled);
    bool AuditorToggleHijack(wwise::AkGameObjectID target_go, wwise::AkUniqueID event_id);
    [[nodiscard]] bool IsEmitterHijacked(wwise::AkGameObjectID target_go) const;
    void AuditorResetAll();
    std::size_t AuditorDumpSnapshot(const char* tag);
    void AuditorArmBkhd135Dump();

    [[nodiscard]] TelemetrySnapshot GetTelemetrySnapshot(bool ipc_connected) const noexcept;

    [[nodiscard]] bool IsInitialized() const noexcept {
        return initialized_atomic_.load(std::memory_order_acquire);
    }
    [[nodiscard]] RoutingMode ActiveRoutingMode() const noexcept {
        return static_cast<RoutingMode>(active_mode_atomic_.load(std::memory_order_acquire));
    }
    [[nodiscard]] bool HasPendingBusStart() const noexcept {
        return pending_bus_start_atomic_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool IsGameMusicMuted() const noexcept {
        return game_music_muted_atomic_.load(std::memory_order_acquire);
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
    [[nodiscard]] wwise::AkBankID LoadedBankId() const noexcept {
        return loaded_bank_id_atomic_.load(std::memory_order_acquire);
    }

private:
    wwise::AkGameObjectID TargetGameObjectLocked() const noexcept;
    wwise::AkGameObjectID GameObjectForSlotLocked(std::size_t slot) const noexcept;
    std::uint32_t ResolveBusIdForMode(RoutingMode mode) const;
    std::uint32_t EffectiveBankVersionLocked() const noexcept;
    bool BindListenerLocked(wwise::AkGameObjectID listener_id, bool force);
    void MarkConfigDirtyLocked() noexcept;
    void ResetAutoEnvStateLocked() noexcept;
    void ClearBusAuxSendsLocked(std::size_t slot) noexcept;
    void ClearSpatialAuxSendsLocked(std::size_t idx) noexcept;
    void ClearAllAutoEnvSendsLocked() noexcept;
    void RefreshAutoEnvTelemetryLocked() noexcept;
    bool HasSpatialReverbBusActiveLocked() const noexcept;
    bool HasReverbEligibleBusActiveLocked() const noexcept;
    PlayerContext EffectivePlayerContextLocked() const noexcept;
    void UpdateGameMusicMuteLocked(PlayerContext eff_ctx) noexcept;
    void UpdateBusGainsLocked() noexcept;
    void SyncSummaryAtomicsLocked() noexcept;
    bool UnloadRoutingBankLocked(wwise::AkBankID bank_id);
    void StopSpatialCockpitVoicesLocked();
    bool StartSpatialCockpitVoicesLocked(CockpitSpatialMode mode);
    bool StartBase2DBusVoiceLocked(RoutingMode mode);
    void SyncCockpitSpatialPositionsLocked(const CapturedListenerTransformState& listener_tf,
                                           const std::vector<ShipFrameCandidate>& candidates);
    void StopBusVoiceLocked(RoutingMode mode);
    void StopCurrentPlaybackLocked();
    LoadedBankResult LoadRoutingBankWithFailOpenLocked(const BankBuildParams& params);
    bool StartBusVoiceLocked(RoutingMode mode);
    bool RestartActiveVoicesLocked();
    wwise::AkPlayingID StartHijackShadowVoice(wwise::AkGameObjectID shadow_go,
                                              std::size_t slot_index, const HijackRule& rule);
    void OnHijackShadowStopped(wwise::AkGameObjectID shadow_go, std::size_t slot_index,
                               bool immediate);
    void OnHijackActiveChanged();

    mutable std::mutex mutex_;
    WwiseApi api_{};
    Config cfg_{};

    bool initialized_ = false;
    bool plugin_registered_ = false;
    struct SpatialVoiceSlot {
        CockpitSpeakerSpec spec{};
        wwise::AkBankID bank_id = wwise::AK_INVALID_BANK_ID;
        wwise::AkPlayingID playing_id = wwise::AK_INVALID_PLAYING_ID;
        bool used_spatial_3d = false;
        bool has_last_pos = false;
        wwise::AkTransform last_pos{};
        std::uint32_t aux_applied_count = 0u;
        CapturedAuxSend aux_applied_sends[4]{};
    };

    bool bus_game_obj_registered_[kRoutingModeCount]{};
    bool spatial_game_obj_registered_[kTotalCockpitSpatialGameObjects]{};
    bool hijack_game_obj_registered_[kEdmpHijackShadowPoolSize]{};
    wwise::AkBankID hijack_slot_banks_[kEdmpHijackShadowPoolSize]{};
    SpatialVoiceSlot spatial_voices_[kMaxSpatialCockpitSpeakers]{};
    std::size_t spatial_voice_count_ = 0u;
    CockpitSpatialMode active_spatial_mode_ = CockpitSpatialMode::Off;
    ShipClass detected_ship_class_ = ShipClass::Medium;
    std::string detected_ship_name_;
    CockpitFrameAnchorState cockpit_anchor_{};
    bool pending_bus_start_ = false;
    bool game_music_muted_ = false;
    bool station_env_aux_active_ = false;
    RoutingMode active_mode_ = RoutingMode::Music;
    wwise::AkBankID loaded_banks_[kRoutingModeCount]{};
    std::vector<wwise::AkBankID> extra_loaded_banks_;
    wwise::AkPlayingID playing_ids_[kRoutingModeCount]{};
    std::uint32_t bank_generation_ = 0u;
    std::uint32_t bus_aux_applied_count_[kRoutingModeCount]{};
    CapturedAuxSend bus_aux_applied_sends_[kRoutingModeCount][4]{};
    std::uint32_t auto_env_current_count_ = 0u;
    CapturedAuxSend auto_env_current_sends_[4]{};
    std::uint64_t auto_env_last_tick_ms_ = 0u;
    float vacuum_depth_ = 0.0f;
    bool helmet_on_ = false;
    PlayerContext status_json_context_ = PlayerContext::MainMenu;
    bool last_applied_3d_ = false;
    bool has_last_applied_pos_ = false;
    wwise::AkTransform last_applied_pos_{};
    bool config_dirty_ = false;
    bool config_dirty_has_anchor_ = false;
    std::uint64_t config_dirty_anchor_ms_ = 0u;

    std::atomic<bool> initialized_atomic_{false};
    std::atomic<bool> pending_bus_start_atomic_{false};
    std::atomic<bool> game_music_muted_atomic_{false};
    std::atomic<int> active_mode_atomic_{static_cast<int>(RoutingMode::Music)};
    std::atomic<bool> auto_context_transitions_atomic_{true};
    std::atomic<std::uint8_t> player_context_atomic_{static_cast<std::uint8_t>(PlayerContext::MainMenu)};
    std::atomic<std::uint32_t> active_bus_count_atomic_{0u};
    std::atomic<bool> bus_enabled_atomic_[kRoutingModeCount]{};
    std::atomic<float> bus_volume_atomic_[kRoutingModeCount]{
        1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f,
    };
    std::atomic<float> bus_reverb_atomic_[kRoutingModeCount]{
        0.00f, 0.15f, 0.15f, 0.15f, 0.15f, 0.15f, 0.15f,
    };
    std::atomic<float> bus_effective_gain_atomic_[kRoutingModeCount]{};
    std::atomic<wwise::AkBankID> loaded_bank_id_atomic_{wwise::AK_INVALID_BANK_ID};
    std::atomic<wwise::AkPlayingID> playing_id_atomic_{wwise::AK_INVALID_PLAYING_ID};
    std::atomic<bool> listener_bound_atomic_{false};
    std::atomic<wwise::AkGameObjectID> bound_listener_id_atomic_{wwise::AK_INVALID_GAME_OBJECT};
    std::atomic<bool> aux_send_enabled_atomic_{false};
    std::atomic<std::uint32_t> aux_bus_id_atomic_{0u};
    std::atomic<float> aux_send_gain_atomic_{0.5f};
    std::atomic<bool> auto_env_reverb_enabled_atomic_{true};
    std::atomic<float> auto_env_reverb_scale_atomic_{0.15f};
    std::atomic<std::uint32_t> auto_env_active_bus_id_atomic_{0u};
    std::atomic<float> auto_env_active_gain_atomic_{0.0f};
    std::atomic<std::uint32_t> auto_env_active_count_atomic_{0u};
    std::atomic<std::uint32_t> auto_env_active_bus_ids_atomic_[4]{};
    std::atomic<float> auto_env_active_gains_atomic_[4]{};
    std::atomic<bool> vacuum_filter_enabled_atomic_{true};
    std::atomic<bool> covas_ducking_enabled_atomic_{true};
    std::atomic<float> covas_ducking_gain_atomic_{0.45f};
    std::atomic<bool> spatial_3d_enabled_atomic_{false};
    std::atomic<float> emitter_offset_x_atomic_{0.0f};
    std::atomic<float> emitter_offset_y_atomic_{0.25f};
    std::atomic<float> emitter_offset_z_atomic_{0.80f};
    std::atomic<std::uint8_t> cockpit_spatial_mode_atomic_{
        static_cast<std::uint8_t>(CockpitSpatialMode::Off)};
    std::atomic<std::uint8_t> active_cockpit_spatial_mode_atomic_{
        static_cast<std::uint8_t>(CockpitSpatialMode::Off)};
    std::atomic<std::uint8_t> cockpit_ship_class_setting_atomic_{
        static_cast<std::uint8_t>(ShipClassSetting::Auto)};
    std::atomic<std::uint8_t> effective_ship_class_atomic_{
        static_cast<std::uint8_t>(ShipClass::Medium)};
    std::atomic<std::uint8_t> cockpit_anchor_kind_atomic_{
        static_cast<std::uint8_t>(CockpitAnchorKind::None)};
    std::atomic<wwise::AkGameObjectID> cockpit_anchor_go_atomic_{wwise::AK_INVALID_GAME_OBJECT};
    std::atomic<std::uint32_t> spatial_voice_count_atomic_{0u};
    std::atomic<bool> hijack_enabled_atomic_{true};
    std::atomic<std::uint32_t> hijack_active_count_atomic_{0u};
    std::atomic<wwise::AkGameObjectID> hijack_first_orig_go_atomic_{wwise::AK_INVALID_GAME_OBJECT};
    std::atomic<wwise::AkGameObjectID> hijack_first_shadow_go_atomic_{wwise::AK_INVALID_GAME_OBJECT};
    std::atomic<float> active_vacuum_depth_atomic_{0.0f};
    std::atomic<float> active_duck_gain_atomic_{1.0f};
    std::atomic<float> active_lpf_cutoff_hz_atomic_{20000.0f};
    std::atomic<bool> helmet_on_atomic_{false};
    std::atomic<bool> recon_enabled_atomic_{false};
    std::atomic<std::uint64_t> last_overlay_visible_ms_{0u};
    std::atomic<std::uint64_t> last_ship_frame_dump_ms_{0u};
    std::atomic<std::uint32_t> overlay_hotkey_atomic_{kDefaultOverlayHotkey};
    std::atomic<std::uint8_t> ui_theme_atomic_{static_cast<std::uint8_t>(UiTheme::YtmDark)};

    mutable std::mutex volume_sync_mutex_;
    std::optional<float> last_remote_volume_;
    std::uint64_t last_local_volume_edit_ms_ = 0u;
};

}  // namespace edmp
