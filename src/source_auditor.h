#pragma once

#include "edmp/wwise_abi.h"
#include "wwise_api.h"
#include "wwise_recon.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace edmp {

// Injected original Wwise trampolines (g_orig_* only) for reentrancy-safe operation & offline tests.
struct AuditorWwiseOps {
    WwiseApi::FnPostEventById post_event_by_id = nullptr;
    WwiseApi::FnStopPlayingID stop_playing_id = nullptr;
    WwiseApi::FnExecuteActionOnEventById execute_action_on_event_by_id = nullptr;
    WwiseApi::FnStopAll stop_all = nullptr;
    WwiseApi::FnSetPosition set_position = nullptr;
    WwiseApi::FnSetMultiplePositions set_multiple_positions = nullptr;
    WwiseApi::FnSetGameObjectOutputBusVolume set_output_bus_volume = nullptr;
    WwiseApi::FnSetObjectObstructionAndOcclusion set_obstruction_occlusion = nullptr;
    void (*log_line)(const std::string& line) = nullptr;
};

struct ListenerLinkState {
    wwise::AkGameObjectID listener_id = wwise::AK_INVALID_GAME_OBJECT;
    float cached_game_vol = 1.0f;
    float cached_obs = 0.0f;
    float cached_occ = 0.0f;
    bool has_vol = false;
    bool has_obs_occ = false;
};

struct SourceRecord {
    static constexpr std::size_t kMaxRecentEvents = 4u;
    static constexpr std::size_t kMaxMultiPositions = 16u;
    static constexpr std::size_t kMaxAuxSends = 4u;
    static constexpr std::size_t kMaxListenerLinks = 4u;

    wwise::AkGameObjectID game_obj = wwise::AK_INVALID_GAME_OBJECT;
    std::string name;

    wwise::AkUniqueID last_event_id = 0u;
    wwise::AkUniqueID recent_events[kMaxRecentEvents]{};
    std::uint32_t recent_event_count = 0u;

    bool has_position = false;
    wwise::AkTransform transform{};
    bool is_multi_pos = false;
    wwise::AkTransform saved_multi_pos[kMaxMultiPositions]{};
    std::uint16_t saved_multi_pos_count = 0u;
    wwise::MultiPositionType multi_pos_type = wwise::MultiPositionType_SingleSource;

    float last_obstruction = 0.0f;
    float last_occlusion = 0.0f;

    CapturedAuxSend aux_sends[kMaxAuxSends]{};
    std::uint32_t aux_send_count = 0u;

    ListenerLinkState links[kMaxListenerLinks]{};
    std::uint32_t link_count = 0u;

    std::uint64_t first_seen_ms = 0u;
    std::uint64_t last_event_ms = 0u;
    std::uint64_t last_pos_ms = 0u;
};

enum class AuditorFilterMode : std::uint8_t {
    Nearby25m = 0,
    RecentEvents = 1,
    All = 2,
};

struct AuditorSourceItem {
    wwise::AkGameObjectID game_obj = wwise::AK_INVALID_GAME_OBJECT;
    std::string name;
    wwise::AkUniqueID last_event_id = 0u;
    std::uint32_t recent_event_count = 0u;
    wwise::AkUniqueID recent_events[SourceRecord::kMaxRecentEvents]{};
    bool has_position = false;
    wwise::AkVector position{};
    float dist_to_listener = -1.0f;
    bool is_multi_pos = false;
    std::uint16_t multi_pos_count = 0u;
    float obstruction = 0.0f;
    float occlusion = 0.0f;
    std::uint32_t aux_send_count = 0u;
    CapturedAuxSend aux_sends[SourceRecord::kMaxAuxSends]{};
    std::uint32_t listener_count = 0u;
    wwise::AkGameObjectID listeners[SourceRecord::kMaxListenerLinks]{};
    float ship_frame_yaw_delta_deg = -1.0f;
    std::uint64_t last_event_ms = 0u;
    bool is_solo = false;
    bool is_muted = false;
    bool is_brought = false;
};

struct AuditorUiSnapshot {
    bool solo_active = false;
    wwise::AkGameObjectID solo_target = wwise::AK_INVALID_GAME_OBJECT;
    std::size_t muted_count = 0u;
    bool bring_active = false;
    wwise::AkGameObjectID bring_target = wwise::AK_INVALID_GAME_OBJECT;
    bool ping_active = false;
    wwise::AkGameObjectID ping_target = wwise::AK_INVALID_GAME_OBJECT;
    float watchdog_remaining_sec = 0.0f;
    std::size_t total_registered = 0u;
    bool listener_valid = false;
    wwise::AkGameObjectID listener_id = wwise::AK_INVALID_GAME_OBJECT;
    wwise::AkTransform listener_transform{};
    std::vector<AuditorSourceItem> items;
};

// Thread-safe (shared_mutex) registry of live non-EDMP Wwise GameObjects.
class SourceRegistry {
public:
    static constexpr std::size_t kMaxEntries = 4096u;
    static constexpr std::size_t kMaxDefaultListeners = 4u;

    void OnRegisterGameObj(wwise::AkGameObjectID game_obj, const char* name, std::uint64_t now_ms);
    void OnUnregisterGameObj(wwise::AkGameObjectID game_obj);
    void OnUnregisterAllGameObj();

    void OnPostEvent(wwise::AkGameObjectID game_obj, wwise::AkUniqueID event_id,
                     std::uint64_t now_ms);
    void OnSetDefaultListeners(const wwise::AkGameObjectID* listener_ids, wwise::AkUInt32 count);
    void OnAddDefaultListener(wwise::AkGameObjectID listener_id);
    void OnSetListeners(wwise::AkGameObjectID emitter_id,
                        const wwise::AkGameObjectID* listener_ids, wwise::AkUInt32 count);
    void OnAddListener(wwise::AkGameObjectID emitter_id, wwise::AkGameObjectID listener_id);

    void OnListenerTransform(wwise::AkGameObjectID listener_id, const wwise::AkTransform& tf,
                             std::uint64_t now_ms);
    void OnSetPosition(wwise::AkGameObjectID game_obj, const wwise::AkTransform& tf,
                       std::uint64_t now_ms);
    void OnSetMultiplePositions(wwise::AkGameObjectID game_obj,
                                const wwise::AkTransform* positions, wwise::AkUInt16 count,
                                wwise::MultiPositionType multi_pos_type, std::uint64_t now_ms);

    void OnSetOutputBusVolume(wwise::AkGameObjectID emitter_id, wwise::AkGameObjectID listener_id,
                              float vol, std::uint64_t now_ms);
    void OnSetObstructionOcclusion(wwise::AkGameObjectID emitter_id,
                                   wwise::AkGameObjectID listener_id, float obs, float occ,
                                   std::uint64_t now_ms);
    void OnSetAuxSendValues(wwise::AkGameObjectID game_obj, const wwise::AkAuxSendValue* sends,
                            wwise::AkUInt32 count, std::uint64_t now_ms);

    [[nodiscard]] bool TryGetRecord(wwise::AkGameObjectID game_obj, SourceRecord& out) const;
    [[nodiscard]] std::vector<SourceRecord> SnapshotAll() const;
    [[nodiscard]] std::vector<wwise::AkGameObjectID> GetDefaultListeners() const;
    [[nodiscard]] bool GetListenerTransform(wwise::AkGameObjectID& out_listener_id,
                                            wwise::AkTransform& out_tf) const;
    [[nodiscard]] std::size_t Size() const;

    // Computes all effective listeners for a record (explicit links + default listeners + active listener).
    static std::vector<wwise::AkGameObjectID> CollectEffectiveListeners(
        const SourceRecord& rec, const std::vector<wwise::AkGameObjectID>& default_listeners,
        wwise::AkGameObjectID active_listener_id);

    // Finds cached game volume for (rec, listener_id), defaulting to 1.0f if never observed.
    static float CachedGameVolumeFor(const SourceRecord& rec,
                                     wwise::AkGameObjectID listener_id) noexcept;

private:
    SourceRecord& EnsureRecordLocked(wwise::AkGameObjectID game_obj, std::uint64_t now_ms);
    static ListenerLinkState* FindOrInsertLink(SourceRecord& rec,
                                               wwise::AkGameObjectID listener_id) noexcept;

    mutable std::shared_mutex mutex_;
    std::unordered_map<wwise::AkGameObjectID, SourceRecord> records_;
    wwise::AkGameObjectID default_listeners_[kMaxDefaultListeners]{};
    std::uint32_t default_listener_count_ = 0u;
    bool listener_tf_valid_ = false;
    wwise::AkGameObjectID active_listener_id_ = wwise::AK_INVALID_GAME_OBJECT;
    wwise::AkTransform listener_tf_{};
};

// Interactive Live Source Auditor: Solo, Mute, Bring-to-Listener, Ping 5s, Watchdog, Snapshot.
// All Wwise mutations go exclusively through injected AuditorWwiseOps (g_orig_* trampolines).
class SourceAuditor {
public:
    static constexpr std::uint64_t kWatchdogTimeoutMs = 60000u;
    static constexpr std::uint64_t kPingDurationMs = 5000u;
    static constexpr float kBringDistanceMeters = 1.5f;

    SourceAuditor() = default;
    explicit SourceAuditor(AuditorWwiseOps ops) : ops_(ops) {}

    void SetOps(const AuditorWwiseOps& ops);
    [[nodiscard]] SourceRegistry& Registry() noexcept { return registry_; }
    [[nodiscard]] const SourceRegistry& Registry() const noexcept { return registry_; }

    // Hook interceptors (called from Wwise hooks; never call hooked api.*).
    [[nodiscard]] float InterceptOutputBusVolume(wwise::AkGameObjectID emitter_id,
                                                 wwise::AkGameObjectID listener_id, float game_vol,
                                                 std::uint64_t now_ms);
    [[nodiscard]] bool InterceptSetPosition(wwise::AkGameObjectID game_obj,
                                            const wwise::AkTransform& game_tf,
                                            std::uint64_t now_ms,
                                            wwise::AkTransform& out_effective_tf);
    [[nodiscard]] bool InterceptSetMultiplePositions(wwise::AkGameObjectID game_obj,
                                                     const wwise::AkTransform* positions,
                                                     wwise::AkUInt16 count,
                                                     wwise::MultiPositionType multi_pos_type,
                                                     std::uint64_t now_ms,
                                                     wwise::AkTransform& out_brought_tf);
    void OnUnregisterGameObj(wwise::AkGameObjectID game_obj);
    void OnUnregisterAllGameObj();
    // Fast-path enforcement for newly spawned emitters while Solo is active.
    void EnforceSoloOnEmitter(wwise::AkGameObjectID game_obj);

    // Auditor actions (callable from UI / Engine control thread).
    bool ToggleSolo(wwise::AkGameObjectID target_go, std::uint64_t now_ms);
    bool ToggleMute(wwise::AkGameObjectID target_go, std::uint64_t now_ms);
    bool BringToListener(wwise::AkGameObjectID target_go, std::uint64_t now_ms);
    bool Ping(wwise::AkGameObjectID target_go, wwise::AkUniqueID event_id, std::uint64_t now_ms);
    void ResetAll();

    // Watchdog tick (called from EdmpEngine control thread, independent of OnImGuiEx).
    void TickWatchdog(std::uint64_t now_ms, bool overlay_visible);
    void TouchInteraction(std::uint64_t now_ms);

    // Hypothesis 2 & 4: logs synchronized listener + top-15 nearest emitters snapshot.
    std::size_t DumpSpatialSnapshotToLog(const char* tag, const char* player_ctx_str,
                                         std::uint64_t now_ms) const;

    [[nodiscard]] AuditorUiSnapshot BuildUiSnapshot(std::uint64_t now_ms, AuditorFilterMode filter,
                                                    std::size_t max_items = 32u) const;
    [[nodiscard]] bool HasActiveOverrides() const noexcept;

private:
    struct VolumeOp {
        wwise::AkGameObjectID emitter = wwise::AK_INVALID_GAME_OBJECT;
        wwise::AkGameObjectID listener = wwise::AK_INVALID_GAME_OBJECT;
        float volume = 1.0f;
    };

    struct RestorePosOp {
        bool valid = false;
        wwise::AkGameObjectID game_obj = wwise::AK_INVALID_GAME_OBJECT;
        bool is_multi_pos = false;
        wwise::AkTransform single_pos{};
        wwise::AkTransform multi_pos[SourceRecord::kMaxMultiPositions]{};
        std::uint16_t multi_pos_count = 0u;
        wwise::MultiPositionType multi_pos_type = wwise::MultiPositionType_SingleSource;
    };

    struct StopPingOp {
        bool valid = false;
        wwise::AkPlayingID playing_id = wwise::AK_INVALID_PLAYING_ID;
        wwise::AkUniqueID event_id = 0u;
        wwise::AkGameObjectID game_obj = wwise::AK_INVALID_GAME_OBJECT;
    };

    static wwise::AkTransform ComputeBringTransform(const wwise::AkTransform& listener) noexcept;
    void ExecuteVolumeOps(const AuditorWwiseOps& ops, const std::vector<VolumeOp>& vol_ops) const;
    void ExecuteRestorePosOp(const AuditorWwiseOps& ops, const RestorePosOp& pos_op) const;
    void ExecuteStopPingOp(const AuditorWwiseOps& ops, const StopPingOp& ping_op) const;

    SourceRegistry registry_;
    mutable std::mutex state_mutex_;
    AuditorWwiseOps ops_{};

    bool solo_active_ = false;
    std::atomic<bool> solo_active_atomic_{false};
    wwise::AkGameObjectID solo_target_ = wwise::AK_INVALID_GAME_OBJECT;
    std::unordered_set<wwise::AkGameObjectID> muted_targets_;

    bool bring_active_ = false;
    wwise::AkGameObjectID bring_target_ = wwise::AK_INVALID_GAME_OBJECT;
    RestorePosOp saved_bring_pos_{};

    bool ping_active_ = false;
    wwise::AkPlayingID ping_playing_id_ = wwise::AK_INVALID_PLAYING_ID;
    wwise::AkUniqueID ping_event_id_ = 0u;
    wwise::AkGameObjectID ping_target_go_ = wwise::AK_INVALID_GAME_OBJECT;
    std::uint64_t ping_deadline_ms_ = 0u;

    std::uint64_t last_interaction_ms_ = 0u;
};

}  // namespace edmp
