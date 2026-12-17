#include "cockpit_spatial.h"
#include "config.h"
#include "edmp_engine.h"
#include "test_check.h"
#include "wwise_bank_builder.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace {

constexpr float kEps = 1e-3f;

bool Approx(float a, float b, float eps = kEps) noexcept {
    return std::fabs(a - b) <= eps;
}

// Mock Wwise runtime capturing GameObj registrations, bank loads/unloads,
// PostEvent/StopPlayingID, SetPosition, and SetGameObjectAuxSendValues.
struct MockSpatialWwise {
    std::set<edmp::wwise::AkGameObjectID> registered_gos;
    std::set<edmp::wwise::AkGameObjectID> listener_bound_gos;
    std::map<edmp::wwise::AkBankID, edmp::BankValidationSummary> loaded_banks;
    std::set<std::uint32_t> loaded_hirc_bank_ids;
    std::map<edmp::wwise::AkPlayingID, edmp::wwise::AkGameObjectID> active_playing;
    std::map<edmp::wwise::AkGameObjectID, edmp::wwise::AkTransform> last_positions;
    std::map<edmp::wwise::AkGameObjectID, std::uint32_t> position_call_counts;
    std::map<edmp::wwise::AkGameObjectID, std::vector<edmp::wwise::AkAuxSendValue>> last_aux;
    std::map<edmp::wwise::AkGameObjectID, std::uint32_t> aux_call_counts;
    edmp::wwise::AkBankID next_bank_id = 0x90000001u;
    edmp::wwise::AkPlayingID next_playing_id = 500u;
    bool fail_all_3d_banks = false;
    bool fail_spatial_post_event = false;
    std::uint32_t load_bank_calls = 0u;
    std::uint32_t unload_bank_calls = 0u;

    void Reset() { *this = MockSpatialWwise{}; }
};

MockSpatialWwise g_mock;

edmp::wwise::AKRESULT MockRegisterPlugin(edmp::wwise::AkPluginType, edmp::wwise::AkUInt32,
                                         edmp::wwise::AkUInt32,
                                         edmp::wwise::AkCreatePluginCallback,
                                         edmp::wwise::AkCreateParamCallback,
                                         edmp::wwise::AKRESULT (*)(edmp::wwise::AkUInt32&, edmp::wwise::AkDeviceDescription*)) {
    return edmp::wwise::AK_Success;
}

edmp::wwise::AKRESULT MockRegisterGameObjAnsi(edmp::wwise::AkGameObjectID id, const char*) {
    g_mock.registered_gos.insert(id);
    return edmp::wwise::AK_Success;
}

edmp::wwise::AKRESULT MockUnregisterGameObj(edmp::wwise::AkGameObjectID id) {
    g_mock.registered_gos.erase(id);
    return edmp::wwise::AK_Success;
}

edmp::wwise::AKRESULT MockSetListeners(edmp::wwise::AkGameObjectID emitter,
                                       const edmp::wwise::AkGameObjectID*, edmp::wwise::AkUInt32) {
    g_mock.listener_bound_gos.insert(emitter);
    return edmp::wwise::AK_Success;
}

edmp::wwise::AkPlayingID MockPlaySourcePlugin(edmp::wwise::AkUInt32, edmp::wwise::AkUInt32,
                                              edmp::wwise::AkGameObjectID go) {
    const auto pid = g_mock.next_playing_id++;
    g_mock.active_playing[pid] = go;
    return pid;
}

edmp::wwise::AKRESULT MockStopSourcePlugin(edmp::wwise::AkUInt32, edmp::wwise::AkUInt32,
                                           edmp::wwise::AkPlayingID pid) {
    g_mock.active_playing.erase(pid);
    return edmp::wwise::AK_Success;
}

edmp::wwise::AKRESULT MockLoadBankMemoryCopy(const void* data, edmp::wwise::AkUInt32 size,
                                             edmp::wwise::AkBankID& out_bank_id) {
    ++g_mock.load_bank_calls;
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    const std::vector<std::uint8_t> vec(bytes, bytes + size);
    const auto summary = edmp::ValidateSoundBankStructure(vec);
    if (!summary.valid) {
        return edmp::wwise::AK_InvalidFile;
    }
    if (g_mock.fail_all_3d_banks && summary.has_spatial_3d) {
        return edmp::wwise::AK_Fail;
    }
    if (g_mock.loaded_hirc_bank_ids.count(summary.bank_id) != 0u) {
        return edmp::wwise::AK_BankAlreadyLoaded;
    }
    g_mock.loaded_hirc_bank_ids.insert(summary.bank_id);
    out_bank_id = g_mock.next_bank_id++;
    g_mock.loaded_banks[out_bank_id] = summary;
    return edmp::wwise::AK_Success;
}

edmp::wwise::AKRESULT MockUnloadBankById(edmp::wwise::AkBankID bank_id, const void*) {
    ++g_mock.unload_bank_calls;
    const auto it = g_mock.loaded_banks.find(bank_id);
    if (it != g_mock.loaded_banks.end()) {
        g_mock.loaded_hirc_bank_ids.erase(it->second.bank_id);
        g_mock.loaded_banks.erase(it);
    }
    return edmp::wwise::AK_Success;
}

edmp::wwise::AkPlayingID MockPostEventById(edmp::wwise::AkUniqueID, edmp::wwise::AkGameObjectID go,
                                           edmp::wwise::AkUInt32, edmp::wwise::AkCallbackFunc, void*,
                                           edmp::wwise::AkUInt32, edmp::wwise::AkExternalSourceInfo*,
                                           edmp::wwise::AkPlayingID) {
    if (g_mock.fail_spatial_post_event &&
        (go == edmp::kEdmpCockpitLeftGo || go == edmp::kEdmpCockpitRightGo ||
         go == edmp::kEdmpSurroundFlGo)) {
        return edmp::wwise::AK_INVALID_PLAYING_ID;
    }
    const auto pid = g_mock.next_playing_id++;
    g_mock.active_playing[pid] = go;
    return pid;
}

void MockStopPlayingID(edmp::wwise::AkPlayingID pid, edmp::wwise::AkTimeMs,
                       edmp::wwise::AkCurveInterpolation) {
    g_mock.active_playing.erase(pid);
}

edmp::wwise::AKRESULT MockSetPosition(edmp::wwise::AkGameObjectID go,
                                      const edmp::wwise::AkTransform& tf) {
    g_mock.last_positions[go] = tf;
    g_mock.position_call_counts[go]++;
    return edmp::wwise::AK_Success;
}

edmp::wwise::AKRESULT MockSetAuxSends(edmp::wwise::AkGameObjectID go,
                                      edmp::wwise::AkAuxSendValue* sends,
                                      edmp::wwise::AkUInt32 count) {
    g_mock.aux_call_counts[go]++;
    if (!sends || count == 0u) {
        g_mock.last_aux[go].clear();
    } else {
        g_mock.last_aux[go].assign(sends, sends + count);
    }
    return edmp::wwise::AK_Success;
}

edmp::WwiseApi MakeMockApi() {
    edmp::WwiseApi api{};
    api.RegisterPlugin = &MockRegisterPlugin;
    api.RegisterGameObjAnsi = &MockRegisterGameObjAnsi;
    api.UnregisterGameObj = &MockUnregisterGameObj;
    api.SetListeners = &MockSetListeners;
    api.PlaySourcePlugin = &MockPlaySourcePlugin;
    api.StopSourcePlugin = &MockStopSourcePlugin;
    api.LoadBankMemoryCopy = &MockLoadBankMemoryCopy;
    api.UnloadBankById = &MockUnloadBankById;
    api.PostEventById = &MockPostEventById;
    api.StopPlayingID = &MockStopPlayingID;
    api.SetPosition = &MockSetPosition;
    api.SetGameObjectAuxSendValues = &MockSetAuxSends;
    return api;
}

edmp::Config MakeSpatialConfig(edmp::CockpitSpatialMode mode) {
    edmp::Config cfg{};
    cfg.ipc_enabled = false;
    cfg.bank_generator_version = 135u;
    cfg.cockpit_bus_id = edmp::EdmpEngine::kDefaultCockpitBusId;
    cfg.bus_enabled[0] = false;  // Music off
    cfg.bus_enabled[edmp::RoutingModeIndex(edmp::RoutingMode::Cockpit)] = true;
    cfg.bus_reverb[edmp::RoutingModeIndex(edmp::RoutingMode::Cockpit)] = 0.50f;
    cfg.cockpit_spatial_mode = mode;
    cfg.cockpit_ship_class = edmp::ShipClassSetting::Auto;
    cfg.auto_env_reverb = true;
    return cfg;
}

void TestConfigRoundTrip() {
    const std::string ini = R"(
[Routing]
cockpit_spatial_mode = surround_6
cockpit_ship_class = wide
)";
    const edmp::Config parsed = edmp::ParseConfigString(ini);
    EDMP_CHECK(parsed.cockpit_spatial_mode == edmp::CockpitSpatialMode::VirtualSurround6);
    EDMP_CHECK(parsed.cockpit_ship_class == edmp::ShipClassSetting::Wide);

    const std::string ser = edmp::SerializeConfig(parsed);
    EDMP_CHECK(ser.find("cockpit_spatial_mode = surround_6") != std::string::npos);
    EDMP_CHECK(ser.find("cockpit_ship_class = wide") != std::string::npos);

    const edmp::Config roundtrip = edmp::ParseConfigString(ser);
    EDMP_CHECK(roundtrip.cockpit_spatial_mode == edmp::CockpitSpatialMode::VirtualSurround6);
    EDMP_CHECK(roundtrip.cockpit_ship_class == edmp::ShipClassSetting::Wide);

    EDMP_CHECK(edmp::ParseCockpitSpatialMode("stereo_lr") ==
               edmp::CockpitSpatialMode::CockpitStereoLR);
    EDMP_CHECK(edmp::ParseCockpitSpatialMode("5.1") == edmp::CockpitSpatialMode::VirtualSurround6);
    EDMP_CHECK(edmp::ParseCockpitSpatialMode("unknown_val") == edmp::CockpitSpatialMode::Off);
    EDMP_CHECK(edmp::ParseShipClassSetting("fighter") == edmp::ShipClassSetting::Compact);
    EDMP_CHECK(edmp::ParseShipClassSetting("bridge") == edmp::ShipClassSetting::Wide);
    EDMP_CHECK(edmp::ParseShipClassSetting("anything") == edmp::ShipClassSetting::Auto);
}

void TestShipClassifierAndJournalParser() {
    EDMP_CHECK(edmp::ClassifyEliteShip("SideWinder") == edmp::ShipClass::Compact);
    EDMP_CHECK(edmp::ClassifyEliteShip("Eagle") == edmp::ShipClass::Compact);
    EDMP_CHECK(edmp::ClassifyEliteShip("Vulture") == edmp::ShipClass::Compact);
    EDMP_CHECK(edmp::ClassifyEliteShip("Empire_Fighter") == edmp::ShipClass::Compact);
    EDMP_CHECK(edmp::ClassifyEliteShip("TestBuggy") == edmp::ShipClass::Compact);

    EDMP_CHECK(edmp::ClassifyEliteShip("CobraMkIII") == edmp::ShipClass::Medium);
    EDMP_CHECK(edmp::ClassifyEliteShip("Krait_MkII") == edmp::ShipClass::Medium);
    EDMP_CHECK(edmp::ClassifyEliteShip("Python") == edmp::ShipClass::Medium);
    EDMP_CHECK(edmp::ClassifyEliteShip("FerDeLance") == edmp::ShipClass::Medium);
    EDMP_CHECK(edmp::ClassifyEliteShip("Type8") == edmp::ShipClass::Medium);
    EDMP_CHECK(edmp::ClassifyEliteShip("") == edmp::ShipClass::Medium);

    EDMP_CHECK(edmp::ClassifyEliteShip("Anaconda") == edmp::ShipClass::Wide);
    EDMP_CHECK(edmp::ClassifyEliteShip("Cutter") == edmp::ShipClass::Wide);
    EDMP_CHECK(edmp::ClassifyEliteShip("Corvette") == edmp::ShipClass::Wide);
    EDMP_CHECK(edmp::ClassifyEliteShip("Type9") == edmp::ShipClass::Wide);
    EDMP_CHECK(edmp::ClassifyEliteShip("PantherMkII") == edmp::ShipClass::Wide);

    const std::string journal = R"(
{"timestamp":"2026-12-17T10:00:00Z","event":"LoadGame","Commander":"CMDR","Ship":"SideWinder"}
{"timestamp":"2026-12-17T10:05:00Z","event":"ShipyardSwap","ShipType":"anaconda"}
{"timestamp":"2026-12-17T10:10:00Z","event":"Loadout","Ship":"Krait_MkII"}
{"timestamp":"2026-12-17T10:15:00Z","event":"LoadGame","Commander":"CMDR","Ship":"explorationsuit_class5"}
)";
    const std::string ship = edmp::ParseEliteJournalShipName(journal);
    EDMP_CHECK(ship == "Krait_MkII");
    EDMP_CHECK(edmp::ClassifyEliteShip(ship) == edmp::ShipClass::Medium);

    EDMP_CHECK(edmp::ResolveEffectiveShipClass(edmp::ShipClassSetting::Auto,
                                               edmp::ShipClass::Wide) == edmp::ShipClass::Wide);
    EDMP_CHECK(edmp::ResolveEffectiveShipClass(edmp::ShipClassSetting::Compact,
                                               edmp::ShipClass::Wide) == edmp::ShipClass::Compact);
}

void TestStereoLrLayouts() {
    const auto compact = edmp::GetCockpitStereoLrLayout(edmp::ShipClass::Compact);
    EDMP_CHECK(compact[0].game_obj == edmp::kEdmpCockpitLeftGo);
    EDMP_CHECK(compact[1].game_obj == edmp::kEdmpCockpitRightGo);
    EDMP_CHECK(compact[0].channel_mode == edmp::VoiceChannelMode::MonoL);
    EDMP_CHECK(compact[1].channel_mode == edmp::VoiceChannelMode::MonoR);
    EDMP_CHECK(compact[0].is_spatial_3d && compact[1].is_spatial_3d);
    EDMP_CHECK(Approx(compact[0].local_x, -0.65f));
    EDMP_CHECK(Approx(compact[1].local_x, 0.65f));
    EDMP_CHECK(Approx(compact[0].local_y, 0.15f));
    EDMP_CHECK(Approx(compact[0].local_z, 0.85f));
    EDMP_CHECK(Approx(compact[0].reverb_weight, 1.0f / std::sqrt(2.0f)));
    EDMP_CHECK(Approx(compact[1].reverb_weight, 1.0f / std::sqrt(2.0f)));
    EDMP_CHECK(compact[0].dir_x > 0.0f && compact[0].dir_z < 0.0f);
    EDMP_CHECK(compact[1].dir_x < 0.0f && compact[1].dir_z < 0.0f);

    const auto med = edmp::GetCockpitStereoLrLayout(edmp::ShipClass::Medium);
    EDMP_CHECK(Approx(med[0].local_x, -1.05f));
    EDMP_CHECK(Approx(med[0].local_y, 0.25f));
    EDMP_CHECK(Approx(med[0].local_z, 1.15f));

    const auto wide = edmp::GetCockpitStereoLrLayout(edmp::ShipClass::Wide);
    EDMP_CHECK(Approx(wide[0].local_x, -1.75f));
    EDMP_CHECK(Approx(wide[0].local_y, 0.45f));
    EDMP_CHECK(Approx(wide[0].local_z, 1.60f));
}

void TestVirtualSurround6Layouts() {
    const float inv_s5 = 1.0f / std::sqrt(5.0f);
    const auto med = edmp::GetVirtualSurround6Layout(edmp::ShipClass::Medium);

    EDMP_CHECK(med[0].game_obj == edmp::kEdmpSurroundFlGo);
    EDMP_CHECK(med[1].game_obj == edmp::kEdmpSurroundFrGo);
    EDMP_CHECK(med[2].game_obj == edmp::kEdmpSurroundCGo);
    EDMP_CHECK(med[3].game_obj == edmp::kEdmpSurroundRlGo);
    EDMP_CHECK(med[4].game_obj == edmp::kEdmpSurroundRrGo);
    EDMP_CHECK(med[5].game_obj == edmp::kEdmpSurroundLfeGo);

    for (std::size_t i = 0u; i < 5u; ++i) {
        EDMP_CHECK(med[i].is_spatial_3d);
        const float r = std::hypot(med[i].local_x, med[i].local_z);
        EDMP_CHECK(Approx(r, 1.6f));
    }
    EDMP_CHECK(!med[5].is_spatial_3d);
    EDMP_CHECK(Approx(med[5].reverb_weight, 0.0f));

    EDMP_CHECK(Approx(med[0].reverb_weight, 1.0f * inv_s5));
    EDMP_CHECK(Approx(med[1].reverb_weight, 1.0f * inv_s5));
    EDMP_CHECK(Approx(med[2].reverb_weight, 0.6f * inv_s5));
    EDMP_CHECK(Approx(med[3].reverb_weight, 1.2f * inv_s5));
    EDMP_CHECK(Approx(med[4].reverb_weight, 1.2f * inv_s5));

    const auto compact = edmp::GetVirtualSurround6Layout(edmp::ShipClass::Compact);
    const auto wide = edmp::GetVirtualSurround6Layout(edmp::ShipClass::Wide);
    EDMP_CHECK(Approx(std::hypot(compact[0].local_x, compact[0].local_z), 1.1f));
    EDMP_CHECK(Approx(std::hypot(wide[0].local_x, wide[0].local_z), 2.4f));
}

void TestShipFrameAnchoringDecouplesHeadTurn() {
    edmp::CockpitFrameAnchorState state{};
    edmp::wwise::AkTransform listener{};
    listener.position = {1.0f, -0.6f, -9.1f};
    listener.orientationFront = {0.0f, 0.0f, 1.0f};
    listener.orientationTop = {0.0f, 1.0f, 0.0f};

    edmp::ShipFrameCandidate cand{};
    cand.game_obj = 0x24a1adcb9c0ULL;
    cand.dist_to_listener = 0.0f;
    cand.emitter_yaw_span_deg = 0.0f;
    cand.orientation_front = {0.0f, 0.0f, 1.0f};
    const std::vector<edmp::ShipFrameCandidate> cands = {cand};

    edmp::UpdateCockpitFrameAnchor(state, listener, cands);
    EDMP_CHECK(state.valid);
    EDMP_CHECK(state.kind == edmp::CockpitAnchorKind::ShipFrame);
    EDMP_CHECK(state.locked_anchor_go == cand.game_obj);

    const auto lr = edmp::GetCockpitStereoLrLayout(edmp::ShipClass::Medium);
    const auto left_initial = edmp::ComputeSpeakerWorldTransform(state.basis, lr[0]);
    const auto right_initial = edmp::ComputeSpeakerWorldTransform(state.basis, lr[1]);
    EDMP_CHECK(Approx(left_initial.position.X, 1.0f - 1.05f));
    EDMP_CHECK(Approx(right_initial.position.X, 1.0f + 1.05f));
    EDMP_CHECK(Approx(left_initial.position.Z, -9.1f + 1.15f));

    listener.orientationFront = {1.0f, 0.0f, 0.0f};
    edmp::UpdateCockpitFrameAnchor(state, listener, cands);
    const auto left_turn90 = edmp::ComputeSpeakerWorldTransform(state.basis, lr[0]);
    EDMP_CHECK(Approx(left_turn90.position.X, left_initial.position.X));
    EDMP_CHECK(Approx(left_turn90.position.Y, left_initial.position.Y));
    EDMP_CHECK(Approx(left_turn90.position.Z, left_initial.position.Z));

    listener.orientationFront = {0.0f, 0.0f, -1.0f};
    edmp::UpdateCockpitFrameAnchor(state, listener, cands);
    const auto left_turn180 = edmp::ComputeSpeakerWorldTransform(state.basis, lr[0]);
    EDMP_CHECK(Approx(left_turn180.position.X, left_initial.position.X));
    EDMP_CHECK(Approx(left_turn180.position.Z, left_initial.position.Z));

    edmp::UpdateCockpitFrameAnchor(state, listener, {});
    EDMP_CHECK(state.kind == edmp::CockpitAnchorKind::ListenerFallback);
    EDMP_CHECK(Approx(state.basis.orientationFront.Z, -1.0f));
}

void TestEngineCockpitStereoLrMutualExclusionAndReverb() {
    g_mock.Reset();
    edmp::EdmpEngine engine;
    const auto api = MakeMockApi();
    const auto cfg = MakeSpatialConfig(edmp::CockpitSpatialMode::CockpitStereoLR);

    EDMP_CHECK(engine.Initialize(api, cfg));
    // All 8 spatial GameObjects registered alongside 8 base bus GameObjects
    for (auto go : edmp::kAllCockpitSpatialGameObjects) {
        EDMP_CHECK(g_mock.registered_gos.count(go) == 1u);
    }
    EDMP_CHECK(engine.BindListener(0x1ULL, true));
    for (auto go : edmp::kAllCockpitSpatialGameObjects) {
        EDMP_CHECK(g_mock.listener_bound_gos.count(go) == 1u);
    }

    // Mutual exclusion: exactly 2 spatial voices playing (L, R), base 2D Cockpit GO NOT playing
    EDMP_CHECK(g_mock.active_playing.size() == 2u);
    EDMP_CHECK(g_mock.loaded_banks.size() == 2u);
    std::set<edmp::wwise::AkGameObjectID> playing_gos;
    for (const auto& [pid, go] : g_mock.active_playing) {
        playing_gos.insert(go);
    }
    EDMP_CHECK(playing_gos.count(edmp::kEdmpCockpitLeftGo) == 1u);
    EDMP_CHECK(playing_gos.count(edmp::kEdmpCockpitRightGo) == 1u);
    EDMP_CHECK(playing_gos.count(
                   edmp::EdmpEngine::GameObjectIdForSlot(
                       edmp::RoutingModeIndex(edmp::RoutingMode::Cockpit))) == 0u);
    for (const auto& [bid, summary] : g_mock.loaded_banks) {
        EDMP_CHECK(summary.valid && summary.has_spatial_3d && summary.has_attenuation);
    }

    // Ship-frame anchoring + ship-class rescaling
    edmp::CapturedListenerTransformState lis{};
    lis.valid = true;
    lis.transform.position = {0.0f, 0.0f, 0.0f};
    lis.transform.orientationFront = {0.0f, 0.0f, 1.0f};
    lis.transform.orientationTop = {0.0f, 1.0f, 0.0f};

    edmp::ShipFrameCandidate cand{};
    cand.game_obj = 0x24a1adcb9c0ULL;
    cand.dist_to_listener = 0.0f;
    cand.emitter_yaw_span_deg = 0.0f;
    cand.orientation_front = {0.0f, 0.0f, 1.0f};
    const std::vector<edmp::ShipFrameCandidate> cands = {cand};

    engine.SyncCockpitSpatialPositions(lis, cands);
    EDMP_CHECK(Approx(g_mock.last_positions[edmp::kEdmpCockpitLeftGo].position.X, -1.05f));
    EDMP_CHECK(Approx(g_mock.last_positions[edmp::kEdmpCockpitRightGo].position.X, 1.05f));

    const auto pos_calls_before_turn = g_mock.position_call_counts[edmp::kEdmpCockpitLeftGo];
    lis.transform.orientationFront = {1.0f, 0.0f, 0.0f};  // 90 deg head turn
    engine.SyncCockpitSpatialPositions(lis, cands);
    // Speaker stays locked to ship frame (no SetPosition change needed)
    EDMP_CHECK(g_mock.position_call_counts[edmp::kEdmpCockpitLeftGo] == pos_calls_before_turn);

    // Rescale via Journal ship name -> Wide Bridge (Anaconda: +-1.75m)
    engine.SyncShipName("Anaconda");
    engine.SyncCockpitSpatialPositions(lis, cands);
    EDMP_CHECK(Approx(g_mock.last_positions[edmp::kEdmpCockpitLeftGo].position.X, -1.75f));
    EDMP_CHECK(Approx(g_mock.last_positions[edmp::kEdmpCockpitRightGo].position.X, 1.75f));

    // AutoEnvReverb scaled by 1 / sqrt(2)
    edmp::CapturedEnvAuxState env{};
    env.count = 1u;
    env.updated_ms = 5000u;
    env.sends[0] = {0x78BE7A6Bu, 1.0f};
    // Pump several ticks so crossfade reaches target 1.0
    for (std::uint64_t t = 5000u; t <= 6500u; t += 100u) {
        env.updated_ms = t;
        engine.SyncAutoEnvReverb(env, t);
    }
    EDMP_CHECK(g_mock.last_aux[edmp::kEdmpCockpitLeftGo].size() == 1u);
    EDMP_CHECK(Approx(g_mock.last_aux[edmp::kEdmpCockpitLeftGo][0].fControlValue,
                      0.50f / std::sqrt(2.0f), 0.01f));
    EDMP_CHECK(Approx(g_mock.last_aux[edmp::kEdmpCockpitRightGo][0].fControlValue,
                      0.50f / std::sqrt(2.0f), 0.01f));

    const auto snap = engine.GetTelemetrySnapshot(false);
    EDMP_CHECK(snap.active_cockpit_spatial_mode == edmp::CockpitSpatialMode::CockpitStereoLR);
    EDMP_CHECK(snap.spatial_voice_count == 2u);
    EDMP_CHECK(snap.effective_ship_class == edmp::ShipClass::Wide);
    EDMP_CHECK(snap.cockpit_anchor_kind == edmp::CockpitAnchorKind::ShipFrame);

    engine.Shutdown();
    EDMP_CHECK(g_mock.active_playing.empty());
    EDMP_CHECK(g_mock.loaded_banks.empty());
    EDMP_CHECK(g_mock.registered_gos.empty());
}

void TestEngineVirtualSurround6AndLfeDryContract() {
    g_mock.Reset();
    edmp::EdmpEngine engine;
    const auto api = MakeMockApi();
    const auto cfg = MakeSpatialConfig(edmp::CockpitSpatialMode::VirtualSurround6);

    EDMP_CHECK(engine.Initialize(api, cfg));
    EDMP_CHECK(g_mock.active_playing.size() == 6u);
    EDMP_CHECK(g_mock.loaded_banks.size() == 6u);

    // Count 3D vs 2D banks: exactly 5 spatial 3D satellites + 1 2D Mono LFE
    std::size_t count_3d = 0u;
    std::size_t count_2d = 0u;
    for (const auto& [bid, summary] : g_mock.loaded_banks) {
        EDMP_CHECK(summary.valid);
        if (summary.has_spatial_3d) {
            EDMP_CHECK(summary.has_attenuation);
            ++count_3d;
        } else {
            EDMP_CHECK(!summary.has_attenuation);
            ++count_2d;
        }
    }
    EDMP_CHECK(count_3d == 5u);
    EDMP_CHECK(count_2d == 1u);

    // Sync positions: 5 satellites receive SetPosition, LFE NEVER receives SetPosition
    edmp::CapturedListenerTransformState lis{};
    lis.valid = true;
    lis.transform.orientationFront = {0.0f, 0.0f, 1.0f};
    lis.transform.orientationTop = {0.0f, 1.0f, 0.0f};
    engine.SyncCockpitSpatialPositions(lis, {});
    EDMP_CHECK(g_mock.position_call_counts[edmp::kEdmpSurroundFlGo] == 1u);
    EDMP_CHECK(g_mock.position_call_counts[edmp::kEdmpSurroundFrGo] == 1u);
    EDMP_CHECK(g_mock.position_call_counts[edmp::kEdmpSurroundCGo] == 1u);
    EDMP_CHECK(g_mock.position_call_counts[edmp::kEdmpSurroundRlGo] == 1u);
    EDMP_CHECK(g_mock.position_call_counts[edmp::kEdmpSurroundRrGo] == 1u);
    EDMP_CHECK(g_mock.position_call_counts[edmp::kEdmpSurroundLfeGo] == 0u);

    // AutoEnvReverb: 5 satellites scaled by {1.0, 1.0, 0.6, 1.2, 1.2} / sqrt(5), LFE stays 100% dry
    edmp::CapturedEnvAuxState env{};
    env.count = 1u;
    env.sends[0] = {0x78BE7A6Bu, 1.0f};
    for (std::uint64_t t = 1000u; t <= 2500u; t += 100u) {
        env.updated_ms = t;
        engine.SyncAutoEnvReverb(env, t);
    }
    const float inv_s5 = 1.0f / std::sqrt(5.0f);
    EDMP_CHECK(Approx(g_mock.last_aux[edmp::kEdmpSurroundFlGo][0].fControlValue,
                      0.50f * 1.0f * inv_s5, 0.01f));
    EDMP_CHECK(Approx(g_mock.last_aux[edmp::kEdmpSurroundFrGo][0].fControlValue,
                      0.50f * 1.0f * inv_s5, 0.01f));
    EDMP_CHECK(Approx(g_mock.last_aux[edmp::kEdmpSurroundCGo][0].fControlValue,
                      0.50f * 0.6f * inv_s5, 0.01f));
    EDMP_CHECK(Approx(g_mock.last_aux[edmp::kEdmpSurroundRlGo][0].fControlValue,
                      0.50f * 1.2f * inv_s5, 0.01f));
    EDMP_CHECK(Approx(g_mock.last_aux[edmp::kEdmpSurroundRrGo][0].fControlValue,
                      0.50f * 1.2f * inv_s5, 0.01f));
    EDMP_CHECK(g_mock.aux_call_counts[edmp::kEdmpSurroundLfeGo] == 0u);

    // Switch back to Off -> 6 spatial voices stop & unload, base 2D Cockpit voice starts
    EDMP_CHECK(engine.SetCockpitSpatialMode(edmp::CockpitSpatialMode::Off));
    EDMP_CHECK(g_mock.active_playing.size() == 1u);
    EDMP_CHECK(g_mock.loaded_banks.size() == 1u);
    EDMP_CHECK(g_mock.active_playing.begin()->second ==
               edmp::EdmpEngine::GameObjectIdForSlot(
                   edmp::RoutingModeIndex(edmp::RoutingMode::Cockpit)));

    engine.Shutdown();
    EDMP_CHECK(g_mock.loaded_banks.empty());
    EDMP_CHECK(g_mock.active_playing.empty());
}

void TestEngineSpatialFailOpenFallbackTo2DCockpit() {
    g_mock.Reset();
    g_mock.fail_spatial_post_event = true;

    edmp::EdmpEngine engine;
    const auto api = MakeMockApi();
    const auto cfg = MakeSpatialConfig(edmp::CockpitSpatialMode::CockpitStereoLR);

    EDMP_CHECK(engine.Initialize(api, cfg));
    // Spatial start failed -> rolled back cleanly and fell back to base 2D Cockpit voice!
    EDMP_CHECK(g_mock.active_playing.size() == 1u);
    EDMP_CHECK(g_mock.loaded_banks.size() == 1u);
    EDMP_CHECK(g_mock.active_playing.begin()->second ==
               edmp::EdmpEngine::GameObjectIdForSlot(
                   edmp::RoutingModeIndex(edmp::RoutingMode::Cockpit)));
    const auto snap = engine.GetTelemetrySnapshot(false);
    EDMP_CHECK(snap.active_cockpit_spatial_mode == edmp::CockpitSpatialMode::Off);
    EDMP_CHECK(snap.spatial_voice_count == 0u);

    engine.Shutdown();
    EDMP_CHECK(g_mock.loaded_banks.empty());
    EDMP_CHECK(g_mock.active_playing.empty());
}


void TestEngineSpatialPlusSuitHelmetNoBankIdCollision() {
    g_mock.Reset();
    edmp::EdmpEngine engine;
    const auto api = MakeMockApi();
    auto cfg = MakeSpatialConfig(edmp::CockpitSpatialMode::VirtualSurround6);
    cfg.music_bus_id = edmp::EdmpEngine::kDefaultMusicBusId;

    EDMP_CHECK(engine.Initialize(api, cfg));
    EDMP_CHECK(g_mock.active_playing.size() == 6u);
    // Start a 2D bus immediately after 6 spatial Cockpit voices: must not collide on bank_id/HIRC IDs.
    EDMP_CHECK(engine.SetBusEnabled(edmp::RoutingMode::Music, true));
    EDMP_CHECK(g_mock.active_playing.size() == 7u);
    EDMP_CHECK(g_mock.loaded_banks.size() == 7u);
    EDMP_CHECK(g_mock.loaded_hirc_bank_ids.size() == 7u);

    engine.Shutdown();
    EDMP_CHECK(g_mock.loaded_banks.empty());
    EDMP_CHECK(g_mock.loaded_hirc_bank_ids.empty());
}

void TestEngineFailAll3DBanksFallsBackToSingle2DCockpit() {
    g_mock.Reset();
    g_mock.fail_all_3d_banks = true;

    edmp::EdmpEngine engine;
    const auto api = MakeMockApi();
    const auto cfg = MakeSpatialConfig(edmp::CockpitSpatialMode::VirtualSurround6);

    EDMP_CHECK(engine.Initialize(api, cfg));
    // Must roll back to 1 single base 2D Stereo Cockpit voice (never 6 stacked 2D Mono voices)
    EDMP_CHECK(g_mock.active_playing.size() == 1u);
    EDMP_CHECK(g_mock.loaded_banks.size() == 1u);
    EDMP_CHECK(g_mock.active_playing.begin()->second ==
               edmp::EdmpEngine::GameObjectIdForSlot(
                   edmp::RoutingModeIndex(edmp::RoutingMode::Cockpit)));
    const auto snap = engine.GetTelemetrySnapshot(false);
    EDMP_CHECK(snap.active_cockpit_spatial_mode == edmp::CockpitSpatialMode::Off);
    EDMP_CHECK(snap.spatial_voice_count == 0u);

    engine.Shutdown();
    EDMP_CHECK(g_mock.loaded_banks.empty());
    EDMP_CHECK(g_mock.active_playing.empty());
}

void TestVirtualSurround71And91ConfigAndLayouts() {
    // Config parsing aliases & serialization round-trip
    EDMP_CHECK(edmp::ParseCockpitSpatialMode("surround_7_1") == edmp::CockpitSpatialMode::VirtualSurround71);
    EDMP_CHECK(edmp::ParseCockpitSpatialMode("7.1") == edmp::CockpitSpatialMode::VirtualSurround71);
    EDMP_CHECK(edmp::ParseCockpitSpatialMode("8") == edmp::CockpitSpatialMode::VirtualSurround71);
    EDMP_CHECK(edmp::ParseCockpitSpatialMode("surround_9_1") == edmp::CockpitSpatialMode::VirtualSurround91);
    EDMP_CHECK(edmp::ParseCockpitSpatialMode("9.1") == edmp::CockpitSpatialMode::VirtualSurround91);
    EDMP_CHECK(edmp::ParseCockpitSpatialMode("10") == edmp::CockpitSpatialMode::VirtualSurround91);

    edmp::Config cfg{};
    cfg.cockpit_spatial_mode = edmp::CockpitSpatialMode::VirtualSurround71;
    const edmp::Config rt71 = edmp::ParseConfigString(edmp::SerializeConfig(cfg));
    EDMP_CHECK(rt71.cockpit_spatial_mode == edmp::CockpitSpatialMode::VirtualSurround71);

    cfg.cockpit_spatial_mode = edmp::CockpitSpatialMode::VirtualSurround91;
    const edmp::Config rt91 = edmp::ParseConfigString(edmp::SerializeConfig(cfg));
    EDMP_CHECK(rt91.cockpit_spatial_mode == edmp::CockpitSpatialMode::VirtualSurround91);

    // 7.1 layout geometry & 1/sqrt(7) scaling
    const auto l71 = edmp::GetVirtualSurround71Layout(edmp::ShipClass::Medium);
    EDMP_CHECK(l71.size() == 8u);
    const float inv_s7 = 1.0f / std::sqrt(7.0f);
    std::size_t n3d_71 = 0u;
    for (const auto& sp : l71) {
        if (sp.channel_mode == edmp::VoiceChannelMode::SurroundLFE) {
            EDMP_CHECK(!sp.is_spatial_3d);
            EDMP_CHECK(Approx(sp.reverb_weight, 0.0f));
        } else {
            EDMP_CHECK(sp.is_spatial_3d);
            ++n3d_71;
            const float r = std::sqrt(sp.local_x * sp.local_x + sp.local_z * sp.local_z);
            EDMP_CHECK(Approx(r, 1.6f, 0.01f));
        }
    }
    EDMP_CHECK(n3d_71 == 7u);
    // SL at -90 deg -> x = -1.6, z = 0; SR at +90 deg -> x = +1.6, z = 0
    EDMP_CHECK(l71[3].channel_mode == edmp::VoiceChannelMode::SurroundSL);
    EDMP_CHECK(Approx(l71[3].local_x, -1.6f, 0.01f) && Approx(l71[3].local_z, 0.0f, 0.01f));
    EDMP_CHECK(Approx(l71[3].reverb_weight, 1.1f * inv_s7, 1e-4f));
    EDMP_CHECK(l71[4].channel_mode == edmp::VoiceChannelMode::SurroundSR);
    EDMP_CHECK(Approx(l71[4].local_x, 1.6f, 0.01f) && Approx(l71[4].local_z, 0.0f, 0.01f));

    // 9.1 layout geometry & 1/sqrt(9) scaling
    const auto l91 = edmp::GetVirtualSurround91Layout(edmp::ShipClass::Medium);
    EDMP_CHECK(l91.size() == 10u);
    const float inv_s9 = 1.0f / 3.0f;
    std::size_t n3d_91 = 0u;
    for (const auto& sp : l91) {
        if (sp.channel_mode == edmp::VoiceChannelMode::SurroundLFE) {
            EDMP_CHECK(!sp.is_spatial_3d);
            EDMP_CHECK(Approx(sp.reverb_weight, 0.0f));
        } else {
            EDMP_CHECK(sp.is_spatial_3d);
            ++n3d_91;
        }
    }
    EDMP_CHECK(n3d_91 == 9u);
    // FWL / FWR at +/-60 deg, Y = +0.55 m; SL / SR at +/-95 deg; radius = 1.6 m
    for (const auto& sp : l91) {
        if (sp.is_spatial_3d) {
            const float r = std::sqrt(sp.local_x * sp.local_x + sp.local_z * sp.local_z);
            EDMP_CHECK(Approx(r, 1.6f, 0.01f));
        }
    }
    EDMP_CHECK(l91[3].channel_mode == edmp::VoiceChannelMode::SurroundFWL);
    EDMP_CHECK(Approx(l91[3].local_x, -1.6f * std::sin(60.0f * 3.14159265f / 180.0f), 0.01f));
    EDMP_CHECK(Approx(l91[3].local_z, 1.6f * std::cos(60.0f * 3.14159265f / 180.0f), 0.01f));
    EDMP_CHECK(Approx(l91[3].local_y, 0.55f, 1e-4f));
    EDMP_CHECK(Approx(l91[3].reverb_weight, 0.9f * inv_s9, 1e-4f));
    EDMP_CHECK(l91[4].channel_mode == edmp::VoiceChannelMode::SurroundFWR);
    EDMP_CHECK(Approx(l91[4].local_x, 1.6f * std::sin(60.0f * 3.14159265f / 180.0f), 0.01f));
    EDMP_CHECK(Approx(l91[4].local_y, 0.55f, 1e-4f));
    EDMP_CHECK(l91[5].channel_mode == edmp::VoiceChannelMode::SurroundSL);
    EDMP_CHECK(Approx(l91[5].local_x, -1.6f * std::sin(95.0f * 3.14159265f / 180.0f), 0.01f));
    EDMP_CHECK(Approx(l91[5].local_z, 1.6f * std::cos(95.0f * 3.14159265f / 180.0f), 0.01f));
    EDMP_CHECK(l91[6].channel_mode == edmp::VoiceChannelMode::SurroundSR);
    EDMP_CHECK(Approx(l91[6].local_x, 1.6f * std::sin(95.0f * 3.14159265f / 180.0f), 0.01f));

    // Unified FillCockpitSpatialLayout
    std::array<edmp::CockpitSpeakerSpec, edmp::kMaxSpatialCockpitSpeakers> filled{};
    EDMP_CHECK(edmp::FillCockpitSpatialLayout(edmp::CockpitSpatialMode::Off, edmp::ShipClass::Medium, filled) == 0u);
    EDMP_CHECK(edmp::FillCockpitSpatialLayout(edmp::CockpitSpatialMode::CockpitStereoLR, edmp::ShipClass::Medium, filled) == 2u);
    EDMP_CHECK(edmp::FillCockpitSpatialLayout(edmp::CockpitSpatialMode::VirtualSurround6, edmp::ShipClass::Medium, filled) == 6u);
    EDMP_CHECK(edmp::FillCockpitSpatialLayout(edmp::CockpitSpatialMode::VirtualSurround71, edmp::ShipClass::Medium, filled) == 8u);
    EDMP_CHECK(edmp::FillCockpitSpatialLayout(edmp::CockpitSpatialMode::VirtualSurround91, edmp::ShipClass::Medium, filled) == 10u);
}

void TestEngineVirtualSurround71AndLiveSwitchTo91() {
    g_mock.Reset();
    edmp::EdmpEngine engine;
    const auto api = MakeMockApi();
    const auto cfg = MakeSpatialConfig(edmp::CockpitSpatialMode::VirtualSurround71);

    EDMP_CHECK(engine.Initialize(api, cfg));
    EDMP_CHECK(g_mock.active_playing.size() == 8u);
    EDMP_CHECK(g_mock.loaded_banks.size() == 8u);
    EDMP_CHECK(g_mock.loaded_hirc_bank_ids.size() == 8u);

    auto count_3d_2d = [&]() {
        std::size_t n3d = 0u, n2d = 0u;
        for (const auto& [bid, summary] : g_mock.loaded_banks) {
            EDMP_CHECK(summary.valid);
            if (summary.has_spatial_3d) {
                ++n3d;
            } else {
                ++n2d;
            }
        }
        return std::pair<std::size_t, std::size_t>{n3d, n2d};
    };

    const auto [n3d_71, n2d_71] = count_3d_2d();
    EDMP_CHECK(n3d_71 == 7u && n2d_71 == 1u);

    // Live switch from 7.1 -> 9.1
    EDMP_CHECK(engine.SetCockpitSpatialMode(edmp::CockpitSpatialMode::VirtualSurround91));
    EDMP_CHECK(g_mock.active_playing.size() == 10u);
    EDMP_CHECK(g_mock.loaded_banks.size() == 10u);
    EDMP_CHECK(g_mock.loaded_hirc_bank_ids.size() == 10u);
    const auto [n3d_91, n2d_91] = count_3d_2d();
    EDMP_CHECK(n3d_91 == 9u && n2d_91 == 1u);

    // Sync positions: 9 satellites get SetPosition, LFE never gets SetPosition
    edmp::CapturedListenerTransformState lis{};
    lis.valid = true;
    lis.transform.orientationFront = {0.0f, 0.0f, 1.0f};
    lis.transform.orientationTop = {0.0f, 1.0f, 0.0f};
    engine.SyncCockpitSpatialPositions(lis, {});
    EDMP_CHECK(g_mock.position_call_counts[edmp::kEdmpSurroundSlGo] >= 1u);
    EDMP_CHECK(g_mock.position_call_counts[edmp::kEdmpSurroundSrGo] >= 1u);
    EDMP_CHECK(g_mock.position_call_counts[edmp::kEdmpSurroundFwlGo] >= 1u);
    EDMP_CHECK(g_mock.position_call_counts[edmp::kEdmpSurroundFwrGo] >= 1u);
    EDMP_CHECK(g_mock.position_call_counts[edmp::kEdmpSurroundLfeGo] == 0u);

    // Clean shutdown with zero leaks
    engine.Shutdown();
    EDMP_CHECK(g_mock.loaded_banks.empty());
    EDMP_CHECK(g_mock.loaded_hirc_bank_ids.empty());
    EDMP_CHECK(g_mock.active_playing.empty());
    EDMP_CHECK(g_mock.registered_gos.empty());
}

void TestShipFrameAnchorRejectsSkewedAndCalibratesOffset() {
    edmp::wwise::AkTransform listener{};
    listener.position = {0.0f, 0.0f, 0.0f};
    listener.orientationFront = {0.0f, 0.0f, 1.0f};
    listener.orientationTop = {0.0f, 1.0f, 0.0f};

    constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;

    // 1. A nearby emitter skewed 35 deg left must be rejected -> ListenerFallback (exact L/R symmetry)
    edmp::ShipFrameCandidate skewed_left{};
    skewed_left.game_obj = 0x1111ULL;
    skewed_left.dist_to_listener = 0.4f;
    skewed_left.emitter_yaw_span_deg = 0.0f;
    skewed_left.orientation_front = {-std::sin(35.0f * kDegToRad), 0.0f,
                                     std::cos(35.0f * kDegToRad)};

    edmp::CockpitFrameAnchorState state{};
    edmp::UpdateCockpitFrameAnchor(state, listener, {skewed_left});
    EDMP_CHECK(state.valid);
    EDMP_CHECK(state.kind == edmp::CockpitAnchorKind::ListenerFallback);
    const auto lr = edmp::GetCockpitStereoLrLayout(edmp::ShipClass::Medium);
    const auto l_fb = edmp::ComputeSpeakerWorldTransform(state.basis, lr[0]);
    const auto r_fb = edmp::ComputeSpeakerWorldTransform(state.basis, lr[1]);
    EDMP_CHECK(Approx(l_fb.position.X, -1.05f));
    EDMP_CHECK(Approx(r_fb.position.X, 1.05f));
    EDMP_CHECK(Approx(l_fb.position.Z, r_fb.position.Z));

    // 2. Closer 35-deg skewed emitter vs farther 0-deg aligned emitter -> picks aligned emitter
    edmp::ShipFrameCandidate aligned_far{};
    aligned_far.game_obj = 0x2222ULL;
    aligned_far.dist_to_listener = 2.0f;
    aligned_far.emitter_yaw_span_deg = 0.0f;
    aligned_far.orientation_front = {0.0f, 0.0f, 1.0f};

    state = edmp::CockpitFrameAnchorState{};
    edmp::UpdateCockpitFrameAnchor(state, listener, {skewed_left, aligned_far});
    EDMP_CHECK(state.kind == edmp::CockpitAnchorKind::ShipFrame);
    EDMP_CHECK(state.locked_anchor_go == aligned_far.game_obj);

    // 3. Slightly offset emitter (10 deg left, |Dot|=0.985 >= 0.96) is calibrated to 0 deg at lock
    edmp::ShipFrameCandidate slight_left{};
    slight_left.game_obj = 0x3333ULL;
    slight_left.dist_to_listener = 1.0f;
    slight_left.emitter_yaw_span_deg = 0.0f;
    slight_left.orientation_front = {-std::sin(10.0f * kDegToRad), 0.0f,
                                     std::cos(10.0f * kDegToRad)};

    state = edmp::CockpitFrameAnchorState{};
    edmp::UpdateCockpitFrameAnchor(state, listener, {slight_left});
    EDMP_CHECK(state.kind == edmp::CockpitAnchorKind::ShipFrame);
    EDMP_CHECK(state.locked_anchor_go == slight_left.game_obj);
    const auto l_cal = edmp::ComputeSpeakerWorldTransform(state.basis, lr[0]);
    const auto r_cal = edmp::ComputeSpeakerWorldTransform(state.basis, lr[1]);
    EDMP_CHECK(Approx(l_cal.position.X, -1.05f, 2e-3f));
    EDMP_CHECK(Approx(r_cal.position.X, 1.05f, 2e-3f));
    EDMP_CHECK(Approx(l_cal.position.Z, 1.15f, 2e-3f));
    EDMP_CHECK(Approx(r_cal.position.Z, 1.15f, 2e-3f));

    // Head turn 90 deg keeps calibrated speakers locked to ship frame
    listener.orientationFront = {1.0f, 0.0f, 0.0f};
    edmp::UpdateCockpitFrameAnchor(state, listener, {slight_left});
    const auto l_head90 = edmp::ComputeSpeakerWorldTransform(state.basis, lr[0]);
    EDMP_CHECK(Approx(l_head90.position.X, l_cal.position.X, 2e-3f));
    EDMP_CHECK(Approx(l_head90.position.Z, l_cal.position.Z, 2e-3f));

    // Ship turns +90 deg right -> calibrated forward rotates +90 deg to (+1, 0, 0)
    slight_left.orientation_front = {std::cos(10.0f * kDegToRad), 0.0f,
                                     std::sin(10.0f * kDegToRad)};
    edmp::UpdateCockpitFrameAnchor(state, listener, {slight_left});
    EDMP_CHECK(Approx(state.basis.orientationFront.X, 1.0f, 2e-3f));
    EDMP_CHECK(Approx(state.basis.orientationFront.Z, 0.0f, 2e-3f));
}

void TestSpatialLoudnessNormalizationAcrossModes() {
    EDMP_CHECK(Approx(edmp::CockpitSpatialLoudnessTrim(edmp::CockpitSpatialMode::Off), 1.0f));
    EDMP_CHECK(
        Approx(edmp::CockpitSpatialLoudnessTrim(edmp::CockpitSpatialMode::CockpitStereoLR), 1.0f));
    EDMP_CHECK(
        Approx(edmp::CockpitSpatialLoudnessTrim(edmp::CockpitSpatialMode::VirtualSurround6), 0.80f));
    EDMP_CHECK(Approx(edmp::CockpitSpatialLoudnessTrim(edmp::CockpitSpatialMode::VirtualSurround71),
                      0.70f));
    EDMP_CHECK(Approx(edmp::CockpitSpatialLoudnessTrim(edmp::CockpitSpatialMode::VirtualSurround91),
                      0.60f));

    g_mock.Reset();
    edmp::EdmpEngine engine;
    const auto api = MakeMockApi();
    auto cfg = MakeSpatialConfig(edmp::CockpitSpatialMode::Off);
    cfg.auto_context_transitions = false;
    const std::size_t cockpit_slot = edmp::RoutingModeIndex(edmp::RoutingMode::Cockpit);
    cfg.bus_volume[cockpit_slot] = 1.0f;

    EDMP_CHECK(engine.Initialize(api, cfg));
    const float g_off =
        edmp::GetGlobalAudioState().bus_target_gain[cockpit_slot].load(std::memory_order_acquire);
    EDMP_CHECK(Approx(g_off, 1.0f, 1e-4f));

    EDMP_CHECK(engine.SetCockpitSpatialMode(edmp::CockpitSpatialMode::CockpitStereoLR));
    const float g_lr =
        edmp::GetGlobalAudioState().bus_target_gain[cockpit_slot].load(std::memory_order_acquire);
    EDMP_CHECK(Approx(g_lr, 1.0f, 1e-4f));

    EDMP_CHECK(engine.SetCockpitSpatialMode(edmp::CockpitSpatialMode::VirtualSurround6));
    const float g_51 =
        edmp::GetGlobalAudioState().bus_target_gain[cockpit_slot].load(std::memory_order_acquire);
    EDMP_CHECK(Approx(g_51, 0.80f, 1e-4f));

    EDMP_CHECK(engine.SetCockpitSpatialMode(edmp::CockpitSpatialMode::VirtualSurround71));
    const float g_71 =
        edmp::GetGlobalAudioState().bus_target_gain[cockpit_slot].load(std::memory_order_acquire);
    EDMP_CHECK(Approx(g_71, 0.70f, 1e-4f));

    EDMP_CHECK(engine.SetCockpitSpatialMode(edmp::CockpitSpatialMode::VirtualSurround91));
    const float g_91 =
        edmp::GetGlobalAudioState().bus_target_gain[cockpit_slot].load(std::memory_order_acquire);
    EDMP_CHECK(Approx(g_91, 0.60f, 1e-4f));
    EDMP_CHECK(g_91 < g_71 && g_71 < g_51 && g_51 < g_lr);

    EDMP_CHECK(engine.SetCockpitSpatialMode(edmp::CockpitSpatialMode::Off));
    const float g_restored =
        edmp::GetGlobalAudioState().bus_target_gain[cockpit_slot].load(std::memory_order_acquire);
    EDMP_CHECK(Approx(g_restored, 1.0f, 1e-4f));

    engine.Shutdown();
}

}  // namespace

int main() {
    TestConfigRoundTrip();
    TestShipClassifierAndJournalParser();
    TestStereoLrLayouts();
    TestVirtualSurround6Layouts();
    TestShipFrameAnchoringDecouplesHeadTurn();
    TestEngineCockpitStereoLrMutualExclusionAndReverb();
    TestEngineVirtualSurround6AndLfeDryContract();
    TestEngineSpatialFailOpenFallbackTo2DCockpit();
    TestEngineSpatialPlusSuitHelmetNoBankIdCollision();
    TestEngineFailAll3DBanksFallsBackToSingle2DCockpit();
    TestVirtualSurround71And91ConfigAndLayouts();
    TestEngineVirtualSurround71AndLiveSwitchTo91();
    TestShipFrameAnchorRejectsSkewedAndCalibratesOffset();
    TestSpatialLoudnessNormalizationAcrossModes();
    std::cout << "[PASS] stage11_cockpit_spatial\n";
    return 0;
}
