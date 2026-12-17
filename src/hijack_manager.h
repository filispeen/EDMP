#pragma once

#include "edmp/wwise_abi.h"
#include "wwise_api.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace edmp {

// Permanent Shadow GameObject pool reserved for Phase D HijackManager (32 slots).
// All IDs share the 0x45444D50________ EDMP prefix and satisfy IsEdmpOwnGameObject().
inline constexpr wwise::AkGameObjectID kEdmpHijackShadowBaseGo = 0x45444D5000000200ULL;
inline constexpr std::size_t kEdmpHijackShadowPoolSize = 32u;
inline constexpr wwise::AkUniqueID kDefaultBarJukeboxEventId = 0xa64a30a2u;
inline constexpr wwise::AkTimeMs kHijackFadeOutMs = 150;

[[nodiscard]] constexpr wwise::AkGameObjectID HijackShadowGoForSlot(std::size_t slot) noexcept {
    return kEdmpHijackShadowBaseGo + static_cast<wwise::AkGameObjectID>(slot);
}

static_assert(wwise::IsEdmpOwnGameObject(kEdmpHijackShadowBaseGo));
static_assert(wwise::IsEdmpOwnGameObject(kEdmpHijackShadowBaseGo + kEdmpHijackShadowPoolSize - 1u));

struct HijackRule {
    wwise::AkUniqueID event_id = 0u;
    std::string label;
    bool enabled = true;
    float max_distance_m = 32.0f;
    bool duck_suit_helmet = true;
};

struct HijackRulesConfig {
    std::vector<HijackRule> rules;

    [[nodiscard]] static HijackRulesConfig Default();
    [[nodiscard]] static HijackRulesConfig ParseJson(std::string_view json_text);
    [[nodiscard]] static HijackRulesConfig LoadFromFile(const std::filesystem::path& path);
    [[nodiscard]] std::string SerializeJson() const;
    bool SaveToFile(const std::filesystem::path& path) const;
};

// Injected original Wwise trampolines (g_orig_* ONLY) and engine callbacks.
// Guarantees zero reentrant calls into hooked Wwise functions.
struct HijackOrigDispatch {
    WwiseApi::FnSetPosition set_position = nullptr;
    WwiseApi::FnSetMultiplePositions set_multiple_positions = nullptr;
    WwiseApi::FnSetObjectObstructionAndOcclusion set_obstruction_occlusion = nullptr;
    WwiseApi::FnSetGameObjectAuxSendValues set_aux_send_values = nullptr;
    WwiseApi::FnSetGameObjectOutputBusVolume set_output_bus_volume = nullptr;
    WwiseApi::FnSetListeners set_listeners = nullptr;
    WwiseApi::FnPostEventById post_event_by_id = nullptr;
    WwiseApi::FnStopPlayingID stop_playing_id = nullptr;

    // Optional engine callback invoked outside HijackManager's lock to load a 3D CAkSound
    // bank and post it on `shadow_go`. Returning AK_INVALID_PLAYING_ID triggers fail-open
    // rollback (unmutes origGo and frees the shadow slot).
    std::function<wwise::AkPlayingID(wwise::AkGameObjectID shadow_go, std::size_t slot_index,
                                     const HijackRule& rule)>
        start_shadow_voice;

    // Optional callback invoked when a shadow slot finishes fading out (or stops immediately)
    // so the engine can safely unload its 3D routing bank.
    std::function<void(wwise::AkGameObjectID shadow_go, std::size_t slot_index, bool immediate)>
        on_shadow_stopped;

    // Optional callback invoked when the count of active hijacks (or SuitHelmet duck state) changes.
    std::function<void()> on_active_hijacks_changed;

    void (*log_line)(const std::string& line) = nullptr;
};

struct ActiveHijackInfo {
    std::size_t slot_index = 0u;
    wwise::AkGameObjectID orig_go = wwise::AK_INVALID_GAME_OBJECT;
    wwise::AkGameObjectID shadow_go = wwise::AK_INVALID_GAME_OBJECT;
    wwise::AkUniqueID event_id = 0u;
    std::string label;
    bool duck_suit_helmet = true;
};

// Phase D: Shadow GameObject Mirroring manager.
// Thread-safe via std::shared_mutex; NEVER called from Wwise's RT audio thread.
// All Wwise API mutations execute outside locks via g_orig_* trampolines.
class HijackManager {
public:
    static constexpr std::size_t kMaxCachedMultiPositions = 16u;
    static constexpr std::size_t kMaxCachedAuxSends = 4u;
    static constexpr std::size_t kMaxCachedListeners = 8u;
    static constexpr std::size_t kMaxOrigCacheEntries = 4096u;

    HijackManager();
    explicit HijackManager(HijackOrigDispatch dispatch);

    void SetDispatch(HijackOrigDispatch dispatch);
    void SetRules(HijackRulesConfig rules);
    [[nodiscard]] HijackRulesConfig GetRules() const;

    void SetEnabled(bool enabled, std::uint64_t now_ms);
    [[nodiscard]] bool IsEnabled() const noexcept {
        return enabled_.load(std::memory_order_acquire);
    }

    // Listener tracking (so newly hijacked objects can be muted across all effective listeners).
    void OnSetDefaultListeners(const wwise::AkGameObjectID* listener_ids, wwise::AkUInt32 count);
    void OnAddDefaultListener(wwise::AkGameObjectID listener_id);
    void OnSetListeners(wwise::AkGameObjectID orig_go, const wwise::AkGameObjectID* listener_ids,
                        wwise::AkUInt32 count);
    void OnAddListener(wwise::AkGameObjectID orig_go, wwise::AkGameObjectID listener_id);

    // Core Wwise hook handlers (called from Hook_*; never call hooked api.*).
    bool OnPostEvent(wwise::AkGameObjectID orig_go, wwise::AkUniqueID event_id,
                     wwise::AkPlayingID orig_playing_id, std::uint64_t now_ms);
    void OnSetPosition(wwise::AkGameObjectID orig_go, const wwise::AkTransform& tf);
    void OnSetMultiplePositions(wwise::AkGameObjectID orig_go, const wwise::AkTransform* positions,
                                wwise::AkUInt16 count, wwise::MultiPositionType multi_pos_type);
    void OnSetObstructionOcclusion(wwise::AkGameObjectID orig_go,
                                   wwise::AkGameObjectID listener_id, float obs, float occ);
    void OnSetAuxSendValues(wwise::AkGameObjectID orig_go, const wwise::AkAuxSendValue* sends,
                            wwise::AkUInt32 count);
    // Returns true if orig_go is hijacked (caller must substitute 0.0f into g_orig_set_output_bus_volume).
    [[nodiscard]] bool OnSetOutputBusVolume(wwise::AkGameObjectID orig_go,
                                            wwise::AkGameObjectID listener_id, float vol);
    void OnExecuteActionOnEvent(wwise::AkGameObjectID orig_go, wwise::AkUniqueID event_id,
                                wwise::AkActionOnEventType action, std::uint64_t now_ms);
    void OnUnregisterGameObj(wwise::AkGameObjectID orig_go, std::uint64_t now_ms);
    void OnUnregisterAllGameObj(std::uint64_t now_ms);

    // Control / UI actions.
    bool ManualHijack(wwise::AkGameObjectID orig_go, wwise::AkUniqueID event_id,
                      std::uint64_t now_ms);
    bool ManualRelease(wwise::AkGameObjectID orig_go, std::uint64_t now_ms);
    void DisableAll(bool immediate, std::uint64_t now_ms);
    void Tick(std::uint64_t now_ms);

    // Queries for UI / EdmpEngine.
    [[nodiscard]] bool IsHijacked(wwise::AkGameObjectID orig_go) const;
    [[nodiscard]] bool TryGetShadowGo(wwise::AkGameObjectID orig_go,
                                      wwise::AkGameObjectID& out_shadow_go) const;
    [[nodiscard]] std::size_t ActiveCount() const;
    [[nodiscard]] bool ShouldDuckSuitHelmet() const;
    [[nodiscard]] std::vector<ActiveHijackInfo> SnapshotActive() const;

private:
    enum class SlotState : std::uint8_t {
        Free = 0,
        Active = 1,
        FadingOut = 2,
    };

    struct ShadowSlot {
        SlotState state = SlotState::Free;
        wwise::AkGameObjectID shadow_go = wwise::AK_INVALID_GAME_OBJECT;
        wwise::AkGameObjectID orig_go = wwise::AK_INVALID_GAME_OBJECT;
        wwise::AkUniqueID event_id = 0u;
        wwise::AkPlayingID orig_playing_id = wwise::AK_INVALID_PLAYING_ID;
        wwise::AkPlayingID shadow_playing_id = wwise::AK_INVALID_PLAYING_ID;
        HijackRule rule{};
        std::uint64_t fade_start_ms = 0u;
        std::uint64_t generation = 0u;
        std::unordered_map<wwise::AkGameObjectID, float> cached_listener_vols;
    };

    struct OrigObsOcc {
        float obs = 0.0f;
        float occ = 0.0f;
    };

    struct OrigEmitterCache {
        bool has_single_pos = false;
        wwise::AkTransform single_pos{};
        bool has_multi_pos = false;
        wwise::AkTransform multi_pos[kMaxCachedMultiPositions]{};
        wwise::AkUInt16 multi_pos_count = 0u;
        wwise::MultiPositionType multi_pos_type = wwise::MultiPositionType_SingleSource;

        wwise::AkAuxSendValue aux_sends[kMaxCachedAuxSends]{};
        wwise::AkUInt32 aux_send_count = 0u;

        std::vector<wwise::AkGameObjectID> explicit_listeners;
        std::unordered_map<wwise::AkGameObjectID, float> listener_vols;
        std::unordered_map<wwise::AkGameObjectID, OrigObsOcc> listener_obs_occ;
    };

    struct VolumeOp {
        wwise::AkGameObjectID emitter = wwise::AK_INVALID_GAME_OBJECT;
        wwise::AkGameObjectID listener = wwise::AK_INVALID_GAME_OBJECT;
        float volume = 1.0f;
    };

    struct StopOp {
        wwise::AkPlayingID playing_id = wwise::AK_INVALID_PLAYING_ID;
        wwise::AkTimeMs fade_ms = kHijackFadeOutMs;
    };

    struct StoppedNotify {
        wwise::AkGameObjectID shadow_go = wwise::AK_INVALID_GAME_OBJECT;
        std::size_t slot_index = 0u;
        bool immediate = false;
    };

    bool BeginHijackInternal(wwise::AkGameObjectID orig_go, wwise::AkUniqueID event_id,
                             wwise::AkPlayingID orig_playing_id, const HijackRule& rule,
                             std::uint64_t now_ms);
    std::vector<wwise::AkGameObjectID> CollectEffectiveListenersLocked(
        wwise::AkGameObjectID orig_go) const;
    const HijackRule* FindMatchingRuleLocked(wwise::AkUniqueID event_id) const noexcept;
    void EnsureOrigCacheCapacityLocked();

    mutable std::shared_mutex mutex_;
    std::atomic<bool> enabled_{true};
    HijackOrigDispatch dispatch_{};
    HijackRulesConfig rules_{};
    std::array<ShadowSlot, kEdmpHijackShadowPoolSize> pool_{};
    std::unordered_map<wwise::AkGameObjectID, std::size_t> active_by_orig_;
    std::unordered_map<wwise::AkGameObjectID, OrigEmitterCache> orig_cache_;
    std::vector<wwise::AkGameObjectID> default_listeners_;
};

}  // namespace edmp
