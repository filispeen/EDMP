#include "config.h"
#include "edmp_engine.h"
#include "hijack_manager.h"
#include "test_check.h"

#include <cmath>
#include <cstdint>
#include <iostream>
#include <map>
#include <utility>
#include <set>
#include <vector>

namespace {

bool Approx(float a, float b, float eps = 1e-4f) noexcept {
    return std::fabs(a - b) <= eps;
}

struct StopCall {
    edmp::wwise::AkPlayingID playing_id = 0u;
    edmp::wwise::AkTimeMs fade_ms = 0;
    edmp::wwise::AkCurveInterpolation curve = edmp::wwise::AkCurveInterpolation_Linear;
};

struct ObsOccCall {
    edmp::wwise::AkGameObjectID emitter = 0u;
    edmp::wwise::AkGameObjectID listener = 0u;
    float obs = 0.0f;
    float occ = 0.0f;
};

struct MockHijackDispatchState {
    std::map<std::pair<edmp::wwise::AkGameObjectID, edmp::wwise::AkGameObjectID>, float> last_vol;
    std::map<edmp::wwise::AkGameObjectID, std::uint32_t> vol_call_counts;
    std::map<edmp::wwise::AkGameObjectID, edmp::wwise::AkTransform> last_pos;
    std::map<edmp::wwise::AkGameObjectID, std::uint16_t> last_multi_pos_count;
    std::map<edmp::wwise::AkGameObjectID, std::vector<edmp::wwise::AkAuxSendValue>> last_aux;
    std::map<edmp::wwise::AkGameObjectID, std::vector<edmp::wwise::AkGameObjectID>> last_listeners;
    std::vector<ObsOccCall> obs_occ_calls;
    std::vector<StopCall> stop_calls;
    std::vector<std::size_t> stopped_slots;
    edmp::wwise::AkPlayingID next_shadow_pid = 9000u;
    bool fail_start_shadow = false;
    std::uint32_t active_changed_calls = 0u;

    void Reset() { *this = MockHijackDispatchState{}; }
};

MockHijackDispatchState g_mock;

edmp::wwise::AKRESULT MockSetPosition(edmp::wwise::AkGameObjectID go,
                                      const edmp::wwise::AkTransform& tf) {
    g_mock.last_pos[go] = tf;
    return edmp::wwise::AK_Success;
}

edmp::wwise::AKRESULT MockSetMultiplePositions(edmp::wwise::AkGameObjectID go,
                                               const edmp::wwise::AkTransform*,
                                               edmp::wwise::AkUInt16 count,
                                               edmp::wwise::MultiPositionType) {
    g_mock.last_multi_pos_count[go] = count;
    return edmp::wwise::AK_Success;
}

edmp::wwise::AKRESULT MockSetObsOcc(edmp::wwise::AkGameObjectID go,
                                    edmp::wwise::AkGameObjectID listener, float obs, float occ) {
    g_mock.obs_occ_calls.push_back({go, listener, obs, occ});
    return edmp::wwise::AK_Success;
}

edmp::wwise::AKRESULT MockSetAux(edmp::wwise::AkGameObjectID go, edmp::wwise::AkAuxSendValue* sends,
                                 edmp::wwise::AkUInt32 count) {
    std::vector<edmp::wwise::AkAuxSendValue> v;
    if (sends && count > 0u) {
        v.assign(sends, sends + count);
    }
    g_mock.last_aux[go] = std::move(v);
    return edmp::wwise::AK_Success;
}

edmp::wwise::AKRESULT MockSetOutputBusVol(edmp::wwise::AkGameObjectID emitter,
                                          edmp::wwise::AkGameObjectID listener, float vol) {
    g_mock.last_vol[{emitter, listener}] = vol;
    ++g_mock.vol_call_counts[emitter];
    return edmp::wwise::AK_Success;
}

edmp::wwise::AKRESULT MockSetListeners(edmp::wwise::AkGameObjectID emitter,
                                       const edmp::wwise::AkGameObjectID* listeners,
                                       edmp::wwise::AkUInt32 count) {
    std::vector<edmp::wwise::AkGameObjectID> v;
    if (listeners && count > 0u) {
        v.assign(listeners, listeners + count);
    }
    g_mock.last_listeners[emitter] = std::move(v);
    return edmp::wwise::AK_Success;
}

void MockStopPlayingId(edmp::wwise::AkPlayingID pid, edmp::wwise::AkTimeMs fade_ms,
                       edmp::wwise::AkCurveInterpolation curve) {
    g_mock.stop_calls.push_back({pid, fade_ms, curve});
}

edmp::HijackOrigDispatch MakeMockDispatch() {
    edmp::HijackOrigDispatch d{};
    d.set_position = &MockSetPosition;
    d.set_multiple_positions = &MockSetMultiplePositions;
    d.set_obstruction_occlusion = &MockSetObsOcc;
    d.set_aux_send_values = &MockSetAux;
    d.set_output_bus_volume = &MockSetOutputBusVol;
    d.set_listeners = &MockSetListeners;
    d.stop_playing_id = &MockStopPlayingId;
    d.start_shadow_voice = [](edmp::wwise::AkGameObjectID, std::size_t,
                              const edmp::HijackRule&) -> edmp::wwise::AkPlayingID {
        if (g_mock.fail_start_shadow) {
            return edmp::wwise::AK_INVALID_PLAYING_ID;
        }
        return g_mock.next_shadow_pid++;
    };
    d.on_shadow_stopped = [](edmp::wwise::AkGameObjectID, std::size_t slot_idx, bool) {
        g_mock.stopped_slots.push_back(slot_idx);
    };
    d.on_active_hijacks_changed = []() { ++g_mock.active_changed_calls; };
    return d;
}

void TestAutoHijackBarJukeboxAndMirroring() {
    g_mock.Reset();
    edmp::HijackManager mgr(MakeMockDispatch());

    const edmp::wwise::AkGameObjectID default_lis = 0x1ULL;
    const edmp::wwise::AkGameObjectID extra_lis = 0x2ULL;
    const edmp::wwise::AkGameObjectID orig_go = 0x20f9d6cccc0ULL;

    mgr.OnSetDefaultListeners(&default_lis, 1u);
    mgr.OnSetListeners(orig_go, &extra_lis, 1u);

    // Pre-existing state before PostEvent
    edmp::wwise::AkTransform init_tf{};
    init_tf.position = {10.0f, 2.0f, -5.0f};
    mgr.OnSetPosition(orig_go, init_tf);
    mgr.OnSetObstructionOcclusion(orig_go, default_lis, 0.25f, 0.40f);
    edmp::wwise::AkAuxSendValue aux{};
    aux.listenerID = default_lis;
    aux.auxBusID = 0x78be7a6bu;
    aux.fControlValue = 1.0f;
    mgr.OnSetAuxSendValues(orig_go, &aux, 1u);
    EDMP_CHECK(!mgr.OnSetOutputBusVolume(orig_go, default_lis, 0.90f));

    // PostEvent for bar jukebox 0xa64a30a2 -> auto-hijacks!
    EDMP_CHECK(mgr.OnPostEvent(orig_go, edmp::kDefaultBarJukeboxEventId, 1234u, 1000u));
    EDMP_CHECK(mgr.IsHijacked(orig_go));
    EDMP_CHECK(mgr.ActiveCount() == 1u);
    EDMP_CHECK(mgr.ShouldDuckSuitHelmet());

    edmp::wwise::AkGameObjectID shadow_go = edmp::wwise::AK_INVALID_GAME_OBJECT;
    EDMP_CHECK(mgr.TryGetShadowGo(orig_go, shadow_go));
    EDMP_CHECK(shadow_go == edmp::kEdmpHijackShadowBaseGo);
    EDMP_CHECK(edmp::wwise::IsEdmpOwnGameObject(shadow_go));

    // origGo must be muted across BOTH default_lis and extra_lis
    EDMP_CHECK(Approx(g_mock.last_vol[{orig_go, default_lis}], 0.0f));
    EDMP_CHECK(Approx(g_mock.last_vol[{orig_go, extra_lis}], 0.0f));

    // shadowGo received mirrored initial position, obs/occ, and aux
    EDMP_CHECK(Approx(g_mock.last_pos[shadow_go].position.X, 10.0f));
    EDMP_CHECK(g_mock.last_aux[shadow_go].size() == 1u);
    EDMP_CHECK(g_mock.last_aux[shadow_go][0].auxBusID == 0x78be7a6bu);
    EDMP_CHECK(!g_mock.obs_occ_calls.empty());
    EDMP_CHECK(g_mock.obs_occ_calls.back().emitter == shadow_go);
    EDMP_CHECK(Approx(g_mock.obs_occ_calls.back().occ, 0.40f));

    // Live updates while hijacked mirror immediately to shadowGo
    edmp::wwise::AkTransform moved_tf{};
    moved_tf.position = {12.5f, 2.0f, -3.0f};
    mgr.OnSetPosition(orig_go, moved_tf);
    EDMP_CHECK(Approx(g_mock.last_pos[shadow_go].position.X, 12.5f));

    mgr.OnSetObstructionOcclusion(orig_go, default_lis, 0.10f, 0.80f);
    EDMP_CHECK(g_mock.obs_occ_calls.back().emitter == shadow_go);
    EDMP_CHECK(Approx(g_mock.obs_occ_calls.back().occ, 0.80f));

    // Game attempts to unmute origGo via SetGameObjectOutputBusVolume(origGo, 0x1, 0.75f):
    // must be intercepted (returns true -> hook passes 0.0f), and cachedVol becomes 0.75f!
    EDMP_CHECK(mgr.OnSetOutputBusVolume(orig_go, default_lis, 0.75f));

    // ManualRelease restores EXACTLY 0.75f on default_lis and 1.0f on extra_lis, and fades out shadowGo (150ms)
    EDMP_CHECK(mgr.ManualRelease(orig_go, 2000u));
    EDMP_CHECK(!mgr.IsHijacked(orig_go));
    EDMP_CHECK(mgr.ActiveCount() == 0u);
    EDMP_CHECK(!mgr.ShouldDuckSuitHelmet());
    EDMP_CHECK(Approx(g_mock.last_vol[{orig_go, default_lis}], 0.75f));
    EDMP_CHECK(Approx(g_mock.last_vol[{orig_go, extra_lis}], 1.0f));
    EDMP_CHECK(g_mock.stop_calls.size() == 1u);
    EDMP_CHECK(g_mock.stop_calls[0].fade_ms == 150);
    EDMP_CHECK(g_mock.stop_calls[0].curve == edmp::wwise::AkCurveInterpolation_Linear);
}

void TestUnregister0x4c0SlotReuseAnd150msFadePoolReturn() {
    g_mock.Reset();
    edmp::HijackManager mgr(MakeMockDispatch());

    const edmp::wwise::AkGameObjectID lis = 0x1ULL;
    const edmp::wwise::AkGameObjectID slot_addr = 0x20f9d6cccc0ULL;
    mgr.OnSetDefaultListeners(&lis, 1u);

    EDMP_CHECK(mgr.OnPostEvent(slot_addr, edmp::kDefaultBarJukeboxEventId, 100u, 1000u));
    edmp::wwise::AkGameObjectID shadow0 = 0u;
    EDMP_CHECK(mgr.TryGetShadowGo(slot_addr, shadow0));
    EDMP_CHECK(shadow0 == edmp::HijackShadowGoForSlot(0u));

    const std::uint32_t vol_calls_before_unreg = g_mock.vol_call_counts[slot_addr];
    mgr.OnUnregisterGameObj(slot_addr, 1500u);

    // Binding cleared immediately; 150ms fade-out issued; NO volume call on unregistered origGo
    EDMP_CHECK(!mgr.IsHijacked(slot_addr));
    EDMP_CHECK(mgr.ActiveCount() == 0u);
    EDMP_CHECK(g_mock.vol_call_counts[slot_addr] == vol_calls_before_unreg);
    EDMP_CHECK(g_mock.stop_calls.size() == 1u);
    EDMP_CHECK(g_mock.stop_calls[0].fade_ms == 150);

    // Reusing the exact same 0x4c0 address under an unrelated EventID must NOT be hijacked
    EDMP_CHECK(!mgr.OnPostEvent(slot_addr, 0x11223344u, 101u, 1550u));
    EDMP_CHECK(!mgr.IsHijacked(slot_addr));

    // Before 150ms elapsed (at 1600ms), slot 0 is still FadingOut, so a new hijack must take slot 1
    mgr.Tick(1600u);
    EDMP_CHECK(g_mock.stopped_slots.empty());

    const edmp::wwise::AkGameObjectID second_go = 0x20fa2641d00ULL;
    EDMP_CHECK(mgr.OnPostEvent(second_go, edmp::kDefaultBarJukeboxEventId, 102u, 1600u));
    edmp::wwise::AkGameObjectID shadow1 = 0u;
    EDMP_CHECK(mgr.TryGetShadowGo(second_go, shadow1));
    EDMP_CHECK(shadow1 == edmp::HijackShadowGoForSlot(1u));

    // Once >= 150ms elapsed (1500 + 150 = 1650ms), slot 0 returns to Free and notifies callback
    mgr.Tick(1650u);
    EDMP_CHECK(g_mock.stopped_slots.size() == 1u);
    EDMP_CHECK(g_mock.stopped_slots[0] == 0u);

    // ExecuteActionOnEvent(Stop) releases second_go cleanly
    mgr.OnExecuteActionOnEvent(second_go, edmp::kDefaultBarJukeboxEventId,
                               edmp::wwise::AkActionOnEventType_Stop, 1700u);
    EDMP_CHECK(!mgr.IsHijacked(second_go));
    EDMP_CHECK(Approx(g_mock.last_vol[{second_go, lis}], 1.0f));
}

void TestUnregisterAllAndDisableAllRollback() {
    g_mock.Reset();
    edmp::HijackManager mgr(MakeMockDispatch());

    const edmp::wwise::AkGameObjectID lis = 0x1ULL;
    mgr.OnSetDefaultListeners(&lis, 1u);

    const edmp::wwise::AkGameObjectID go_a = 0x1000ULL;
    const edmp::wwise::AkGameObjectID go_b = 0x2000ULL;
    EDMP_CHECK(mgr.OnPostEvent(go_a, edmp::kDefaultBarJukeboxEventId, 1u, 100u));
    EDMP_CHECK(mgr.OnPostEvent(go_b, edmp::kDefaultBarJukeboxEventId, 2u, 100u));
    EDMP_CHECK(mgr.ActiveCount() == 2u);

    const std::uint32_t va = g_mock.vol_call_counts[go_a];
    const std::uint32_t vb = g_mock.vol_call_counts[go_b];
    mgr.OnUnregisterAllGameObj(200u);
    EDMP_CHECK(mgr.ActiveCount() == 0u);
    // Must NOT call set_output_bus_volume on already-unregistered objects
    EDMP_CHECK(g_mock.vol_call_counts[go_a] == va);
    EDMP_CHECK(g_mock.vol_call_counts[go_b] == vb);
    EDMP_CHECK(g_mock.stop_calls.size() == 2u);

    // Advance past 150ms fade-out so slots return to Free
    mgr.Tick(400u);
    EDMP_CHECK(g_mock.stopped_slots.size() == 2u);

    // Now test DisableAll(immediate=true) restores cachedVol and stops with 0ms fade
    EDMP_CHECK(!mgr.OnSetOutputBusVolume(go_a, lis, 0.60f));
    EDMP_CHECK(mgr.OnPostEvent(go_a, edmp::kDefaultBarJukeboxEventId, 3u, 500u));
    EDMP_CHECK(Approx(g_mock.last_vol[{go_a, lis}], 0.0f));
    mgr.DisableAll(/*immediate=*/true, 600u);
    EDMP_CHECK(mgr.ActiveCount() == 0u);
    EDMP_CHECK(Approx(g_mock.last_vol[{go_a, lis}], 0.60f));
    EDMP_CHECK(g_mock.stop_calls.back().fade_ms == 0);
}

void TestPoolExhaustion32SlotsAndFailOpen() {
    g_mock.Reset();
    edmp::HijackManager mgr(MakeMockDispatch());

    const edmp::wwise::AkGameObjectID lis = 0x1ULL;
    mgr.OnSetDefaultListeners(&lis, 1u);

    for (std::size_t i = 0u; i < edmp::kEdmpHijackShadowPoolSize; ++i) {
        const edmp::wwise::AkGameObjectID go = 0x50000ULL + i * 0x4c0ULL;
        EDMP_CHECK(mgr.OnPostEvent(go, edmp::kDefaultBarJukeboxEventId,
                                   static_cast<edmp::wwise::AkPlayingID>(i + 1u), 1000u));
    }
    EDMP_CHECK(mgr.ActiveCount() == edmp::kEdmpHijackShadowPoolSize);

    // 33rd hijack must fail open safely (origGo NOT muted!)
    const edmp::wwise::AkGameObjectID go33 = 0x99999ULL;
    EDMP_CHECK(!mgr.OnPostEvent(go33, edmp::kDefaultBarJukeboxEventId, 999u, 1000u));
    EDMP_CHECK(!mgr.IsHijacked(go33));
    EDMP_CHECK(g_mock.vol_call_counts[go33] == 0u);

    mgr.DisableAll(/*immediate=*/true, 1100u);
    EDMP_CHECK(mgr.ActiveCount() == 0u);

    // Fail-open when start_shadow_voice returns AK_INVALID_PLAYING_ID
    g_mock.fail_start_shadow = true;
    EDMP_CHECK(!mgr.OnSetOutputBusVolume(go33, lis, 0.82f));
    EDMP_CHECK(!mgr.OnPostEvent(go33, edmp::kDefaultBarJukeboxEventId, 1000u, 1200u));
    EDMP_CHECK(!mgr.IsHijacked(go33));
    EDMP_CHECK(mgr.ActiveCount() == 0u);
    EDMP_CHECK(Approx(g_mock.last_vol[{go33, lis}], 0.82f));
}

void TestHijackRulesJsonParsing() {
    // Valid JSON with hex and decimal event IDs + round-trip
    const char* valid_json = R"({
        "rules": [
            {
                "event_id": "0xa64a30a2",
                "label": "Concourse Bar",
                "enabled": true,
                "max_distance_m": 40.5,
                "duck_suit_helmet": true
            },
            {
                "event_id": 305419896,
                "label": "Lounge Radio",
                "enabled": false,
                "max_distance_m": 18.0,
                "duck_suit_helmet": false
            }
        ]
    })";
    const auto cfg = edmp::HijackRulesConfig::ParseJson(valid_json);
    EDMP_CHECK(cfg.rules.size() == 2u);
    EDMP_CHECK(cfg.rules[0].event_id == 0xa64a30a2u);
    EDMP_CHECK(cfg.rules[0].label == "Concourse Bar");
    EDMP_CHECK(cfg.rules[0].enabled);
    EDMP_CHECK(Approx(cfg.rules[0].max_distance_m, 40.5f));
    EDMP_CHECK(cfg.rules[0].duck_suit_helmet);
    EDMP_CHECK(cfg.rules[1].event_id == 0x12345678u);
    EDMP_CHECK(!cfg.rules[1].enabled);
    EDMP_CHECK(!cfg.rules[1].duck_suit_helmet);

    // Round-trip SerializeJson -> ParseJson
    const auto rt = edmp::HijackRulesConfig::ParseJson(cfg.SerializeJson());
    EDMP_CHECK(rt.rules.size() == 2u);
    EDMP_CHECK(rt.rules[0].event_id == 0xa64a30a2u);
    EDMP_CHECK(rt.rules[1].event_id == 0x12345678u);

    // Empty / malformed JSON falls back cleanly to built-in default rule 0xa64a30a2
    for (const char* bad : {"", "   ", "{bad json", "{\"rules\": []}", "{\"rules\": [{}]}", "{\"rules\":[{\"event_id\":\"0x11111111\"}]} trailing_junk"}) {
        const auto def = edmp::HijackRulesConfig::ParseJson(bad);
        EDMP_CHECK(def.rules.size() == 1u);
        EDMP_CHECK(def.rules[0].event_id == edmp::kDefaultBarJukeboxEventId);
        EDMP_CHECK(def.rules[0].enabled);
        EDMP_CHECK(def.rules[0].duck_suit_helmet);
    }
}


void TestFadingOutImmediateDisableAndAbaGuard() {
    g_mock.Reset();
    edmp::HijackManager mgr(MakeMockDispatch());
    const edmp::wwise::AkGameObjectID lis = 0x1ULL;
    mgr.OnSetDefaultListeners(&lis, 1u);

    const edmp::wwise::AkGameObjectID go = 0x20f9d6cccc0ULL;
    EDMP_CHECK(mgr.OnPostEvent(go, edmp::kDefaultBarJukeboxEventId, 501u, 1000u));
    const edmp::wwise::AkPlayingID first_pid = g_mock.next_shadow_pid - 1u;

    // Clear explicit listeners while hijacked -> must forward (shadowGo, nullptr, 0)
    edmp::wwise::AkGameObjectID shadow_go = edmp::wwise::AK_INVALID_GAME_OBJECT;
    EDMP_CHECK(mgr.TryGetShadowGo(go, shadow_go));
    EDMP_CHECK(g_mock.last_listeners[shadow_go].size() == 1u);
    mgr.OnSetListeners(go, nullptr, 0u);
    EDMP_CHECK(g_mock.last_listeners[shadow_go].empty());

    // Enter FadingOut via OnUnregisterGameObj (150ms fade), then immediately DisableAll(true)
    mgr.OnUnregisterGameObj(go, 1100u);
    EDMP_CHECK(g_mock.stop_calls.size() == 1u);
    EDMP_CHECK(g_mock.stop_calls[0].playing_id == first_pid);
    EDMP_CHECK(g_mock.stop_calls[0].fade_ms == edmp::kHijackFadeOutMs);

    mgr.DisableAll(/*immediate=*/true, 1120u);
    // Must issue 0ms stop on the FadingOut voice and notify immediate shadow stop
    EDMP_CHECK(g_mock.stop_calls.size() == 2u);
    EDMP_CHECK(g_mock.stop_calls[1].playing_id == first_pid);
    EDMP_CHECK(g_mock.stop_calls[1].fade_ms == 0);
    EDMP_CHECK(g_mock.stopped_slots.size() == 1u);

    // ABA guard + stop_orphan when stop_playing_id is null
    g_mock.Reset();
    auto dispatch = MakeMockDispatch();
    dispatch.stop_playing_id = nullptr;
    bool nested_triggered = false;
    dispatch.start_shadow_voice = [&](edmp::wwise::AkGameObjectID, std::size_t,
                                      const edmp::HijackRule&) -> edmp::wwise::AkPlayingID {
        if (!nested_triggered) {
            nested_triggered = true;
            // Concurrently unregister, immediately free, and re-hijack the same origGo
            mgr.OnUnregisterGameObj(go, 2000u);
            mgr.DisableAll(/*immediate=*/true, 2001u);
            EDMP_CHECK(mgr.OnPostEvent(go, edmp::kDefaultBarJukeboxEventId, 602u, 2002u));
            return 9999u;  // stale orphan PID from superseded first hijack
        }
        return 7777u;  // legitimate PID for the second hijack
    };
    mgr.SetDispatch(std::move(dispatch));
    // Outer OnPostEvent must see generation mismatch and return false (even with null stop_playing_id)
    EDMP_CHECK(!mgr.OnPostEvent(go, edmp::kDefaultBarJukeboxEventId, 601u, 1999u));
    // And the second hijack must still be active!
    EDMP_CHECK(mgr.IsHijacked(go));
    EDMP_CHECK(mgr.ActiveCount() == 1u);
}


struct EngineMockWwise {
    std::set<edmp::wwise::AkGameObjectID> registered_gos;
    std::set<edmp::wwise::AkBankID> loaded_banks;
    std::map<std::pair<edmp::wwise::AkGameObjectID, edmp::wwise::AkGameObjectID>, float> last_vol;
    std::vector<StopCall> stop_calls;
    std::vector<edmp::wwise::AkGameObjectID> post_event_gos;
    edmp::wwise::AkBankID next_bank_id = 0x5000u;
    edmp::wwise::AkPlayingID next_pid = 3000u;
    bool fail_bank_loads = false;

    void Reset() { *this = EngineMockWwise{}; }
};

EngineMockWwise g_eng_mock;

edmp::wwise::AKRESULT EngRegisterPlugin(edmp::wwise::AkPluginType, edmp::wwise::AkUInt32,
                                        edmp::wwise::AkUInt32, edmp::wwise::AkCreatePluginCallback,
                                        edmp::wwise::AkCreateParamCallback, edmp::wwise::AKRESULT (*)(edmp::wwise::AkUInt32&, edmp::wwise::AkDeviceDescription*)) {
    return edmp::wwise::AK_Success;
}

edmp::wwise::AKRESULT EngRegisterGameObjAnsi(edmp::wwise::AkGameObjectID go, const char*) {
    g_eng_mock.registered_gos.insert(go);
    return edmp::wwise::AK_Success;
}

edmp::wwise::AKRESULT EngUnregisterGameObj(edmp::wwise::AkGameObjectID go) {
    g_eng_mock.registered_gos.erase(go);
    return edmp::wwise::AK_Success;
}

edmp::wwise::AKRESULT EngLoadBankMemoryCopy(const void*, edmp::wwise::AkUInt32,
                                            edmp::wwise::AkBankID& out_id) {
    if (g_eng_mock.fail_bank_loads) {
        return edmp::wwise::AK_Fail;
    }
    out_id = g_eng_mock.next_bank_id++;
    g_eng_mock.loaded_banks.insert(out_id);
    return edmp::wwise::AK_Success;
}

edmp::wwise::AKRESULT EngUnloadBankById(edmp::wwise::AkBankID bank_id, const void*) {
    g_eng_mock.loaded_banks.erase(bank_id);
    return edmp::wwise::AK_Success;
}

edmp::wwise::AkPlayingID EngPostEventById(edmp::wwise::AkUniqueID, edmp::wwise::AkGameObjectID go,
                                          edmp::wwise::AkUInt32, edmp::wwise::AkCallbackFunc, void*,
                                          edmp::wwise::AkUInt32, edmp::wwise::AkExternalSourceInfo*,
                                          edmp::wwise::AkPlayingID) {
    g_eng_mock.post_event_gos.push_back(go);
    return g_eng_mock.next_pid++;
}

void EngStopPlayingID(edmp::wwise::AkPlayingID pid, edmp::wwise::AkTimeMs fade_ms,
                      edmp::wwise::AkCurveInterpolation curve) {
    g_eng_mock.stop_calls.push_back({pid, fade_ms, curve});
}

edmp::wwise::AKRESULT EngSetPosition(edmp::wwise::AkGameObjectID,
                                     const edmp::wwise::AkTransform&) {
    return edmp::wwise::AK_Success;
}

edmp::wwise::AKRESULT EngSetAux(edmp::wwise::AkGameObjectID, edmp::wwise::AkAuxSendValue*,
                                edmp::wwise::AkUInt32) {
    return edmp::wwise::AK_Success;
}

edmp::wwise::AKRESULT EngSetListeners(edmp::wwise::AkGameObjectID,
                                      const edmp::wwise::AkGameObjectID*, edmp::wwise::AkUInt32) {
    return edmp::wwise::AK_Success;
}

edmp::wwise::AKRESULT EngSetOutputBusVol(edmp::wwise::AkGameObjectID emitter,
                                         edmp::wwise::AkGameObjectID listener, float vol) {
    g_eng_mock.last_vol[{emitter, listener}] = vol;
    return edmp::wwise::AK_Success;
}

edmp::WwiseApi MakeEngineMockApi() {
    edmp::WwiseApi api{};
    api.RegisterPlugin = &EngRegisterPlugin;
    api.RegisterGameObjAnsi = &EngRegisterGameObjAnsi;
    api.UnregisterGameObj = &EngUnregisterGameObj;
    api.LoadBankMemoryCopy = &EngLoadBankMemoryCopy;
    api.UnloadBankById = &EngUnloadBankById;
    api.PostEventById = &EngPostEventById;
    api.StopPlayingID = &EngStopPlayingID;
    api.SetPosition = &EngSetPosition;
    api.SetGameObjectAuxSendValues = &EngSetAux;
    api.SetListeners = &EngSetListeners;
    api.SetGameObjectOutputBusVolume = &EngSetOutputBusVol;
    return api;
}

void TestEdmpEngineHijackEndToEndAndSuitHelmetCrossfade() {
    g_eng_mock.Reset();
    edmp::Config cfg{};
    cfg.ipc_enabled = false;
    cfg.bank_generator_version = 135u;
    cfg.music_bus_id = edmp::EdmpEngine::kDefaultMusicBusId;
    cfg.cockpit_bus_id = edmp::EdmpEngine::kDefaultCockpitBusId;
    cfg.auto_context_transitions = true;
    cfg.hijack_enabled = true;
    cfg.hijack_rules_path.clear();  // use built-in Default() rule (0xa64a30a2)
    cfg.bus_enabled[edmp::RoutingModeIndex(edmp::RoutingMode::Music)] = false;
    cfg.bus_enabled[edmp::RoutingModeIndex(edmp::RoutingMode::SuitHelmet)] = true;

    edmp::EdmpEngine engine;
    EDMP_CHECK(engine.Initialize(MakeEngineMockApi(), cfg));
    // All 32 permanent shadowGo slots must be registered at Initialize()
    for (std::size_t i = 0u; i < edmp::kEdmpHijackShadowPoolSize; ++i) {
        EDMP_CHECK(g_eng_mock.registered_gos.count(edmp::HijackShadowGoForSlot(i)) == 1u);
    }

    engine.SyncPlayerContext(edmp::PlayerContext::OnFoot);
    const std::size_t suit_idx = edmp::RoutingModeIndex(edmp::RoutingMode::SuitHelmet);
    EDMP_CHECK(edmp::GetGlobalAudioState().bus_target_gain[suit_idx].load() > 0.5f);

    const edmp::wwise::AkGameObjectID lis = 0x1ULL;
    const edmp::wwise::AkGameObjectID bar_go = 0x20f9d6cccc0ULL;
    edmp::WwiseRecon::Hijack().OnSetDefaultListeners(&lis, 1u);
    EDMP_CHECK(!edmp::WwiseRecon::Hijack().OnSetOutputBusVolume(bar_go, lis, 0.90f));
    const std::size_t banks_before = g_eng_mock.loaded_banks.size();

    // Post bar jukebox event -> loads 3D bank on shadowGo, mutes bar_go, ducks SuitHelmet to 0.0f
    EDMP_CHECK(edmp::WwiseRecon::Hijack().OnPostEvent(
        bar_go, edmp::kDefaultBarJukeboxEventId, 111u, 1000u));
    EDMP_CHECK(g_eng_mock.loaded_banks.size() == banks_before + 1u);
    EDMP_CHECK(Approx(g_eng_mock.last_vol[{bar_go, lis}], 0.0f));
    EDMP_CHECK(Approx(edmp::GetGlobalAudioState().bus_target_gain[suit_idx].load(), 0.0f));
    EDMP_CHECK(engine.IsEmitterHijacked(bar_go));

    const auto snap = engine.GetTelemetrySnapshot(false);
    EDMP_CHECK(snap.hijack_enabled);
    EDMP_CHECK(snap.hijack_active_count == 1u);
    EDMP_CHECK(snap.hijack_first_orig_go == bar_go);
    EDMP_CHECK(snap.hijack_first_shadow_go == edmp::HijackShadowGoForSlot(0u));

    // Unregister bar_go -> 150 ms fade-out, SuitHelmet immediately restores, bank unloads at +150ms
    edmp::WwiseRecon::Hijack().OnUnregisterGameObj(bar_go, 2000u);
    EDMP_CHECK(!engine.IsEmitterHijacked(bar_go));
    EDMP_CHECK(edmp::GetGlobalAudioState().bus_target_gain[suit_idx].load() > 0.5f);
    EDMP_CHECK(g_eng_mock.stop_calls.size() == 1u);
    EDMP_CHECK(g_eng_mock.stop_calls[0].fade_ms == edmp::kHijackFadeOutMs);
    edmp::WwiseRecon::Hijack().Tick(2100u);
    EDMP_CHECK(g_eng_mock.loaded_banks.size() == banks_before + 1u);
    edmp::WwiseRecon::Hijack().Tick(2150u);
    EDMP_CHECK(g_eng_mock.loaded_banks.size() == banks_before);

    // Shutdown must leave 0 leaked banks and 0 leaked GameObjects
    engine.Shutdown();
    EDMP_CHECK(g_eng_mock.loaded_banks.empty());
    EDMP_CHECK(g_eng_mock.registered_gos.empty());
}

void TestEdmpEngineHijackFailOpenOnBankLoadFailure() {
    g_eng_mock.Reset();
    edmp::Config cfg{};
    cfg.ipc_enabled = false;
    cfg.bank_generator_version = 135u;
    cfg.music_bus_id = edmp::EdmpEngine::kDefaultMusicBusId;
    cfg.auto_context_transitions = true;
    cfg.hijack_enabled = true;
    cfg.hijack_rules_path.clear();
    cfg.bus_enabled[edmp::RoutingModeIndex(edmp::RoutingMode::Music)] = false;
    cfg.bus_enabled[edmp::RoutingModeIndex(edmp::RoutingMode::SuitHelmet)] = true;

    edmp::EdmpEngine engine;
    EDMP_CHECK(engine.Initialize(MakeEngineMockApi(), cfg));
    engine.SyncPlayerContext(edmp::PlayerContext::OnFoot);
    const std::size_t suit_idx = edmp::RoutingModeIndex(edmp::RoutingMode::SuitHelmet);

    g_eng_mock.fail_bank_loads = true;
    const edmp::wwise::AkGameObjectID lis = 0x1ULL;
    const edmp::wwise::AkGameObjectID bar_go = 0x20fa2641d00ULL;
    edmp::WwiseRecon::Hijack().OnSetDefaultListeners(&lis, 1u);
    EDMP_CHECK(!edmp::WwiseRecon::Hijack().OnSetOutputBusVolume(bar_go, lis, 0.77f));

    // Must fail open: return false, restore origGo vol to 0.77f, do NOT duck SuitHelmet
    EDMP_CHECK(!edmp::WwiseRecon::Hijack().OnPostEvent(
        bar_go, edmp::kDefaultBarJukeboxEventId, 222u, 1000u));
    EDMP_CHECK(!engine.IsEmitterHijacked(bar_go));
    EDMP_CHECK(Approx(g_eng_mock.last_vol[{bar_go, lis}], 0.77f));
    EDMP_CHECK(edmp::GetGlobalAudioState().bus_target_gain[suit_idx].load() > 0.5f);
    EDMP_CHECK(engine.GetTelemetrySnapshot(false).hijack_active_count == 0u);

    engine.Shutdown();
    EDMP_CHECK(g_eng_mock.loaded_banks.empty());
    EDMP_CHECK(g_eng_mock.registered_gos.empty());
}

void TestConfigHijackEnabledRoundTrip() {
    edmp::Config cfg{};
    cfg.hijack_enabled = false;
    cfg.hijack_rules_path = "custom_hijack.json";
    const auto parsed = edmp::ParseConfigString(edmp::SerializeConfig(cfg));
    EDMP_CHECK(!parsed.hijack_enabled);
    EDMP_CHECK(parsed.hijack_rules_path == "custom_hijack.json");
}

}  // namespace

int main() {
    TestAutoHijackBarJukeboxAndMirroring();
    TestUnregister0x4c0SlotReuseAnd150msFadePoolReturn();
    TestUnregisterAllAndDisableAllRollback();
    TestPoolExhaustion32SlotsAndFailOpen();
    TestHijackRulesJsonParsing();
    TestFadingOutImmediateDisableAndAbaGuard();
    TestEdmpEngineHijackEndToEndAndSuitHelmetCrossfade();
    TestEdmpEngineHijackFailOpenOnBankLoadFailure();
    TestConfigHijackEnabledRoundTrip();
    std::cout << "[PASS] stage12_hijack_manager\n";
    return 0;
}
