#include "edmp_engine.h"
#include "wwise_bank_builder.h"
#include "wwise_recon.h"

#include "test_check.h"
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <vector>

namespace {

// Mock Wwise state for offline EdmpEngine tests
struct MockWwiseState {
    int register_plugin_calls = 0;
    int play_source_calls = 0;
    int stop_source_calls = 0;
    int load_bank_calls = 0;
    int unload_bank_calls = 0;
    int post_event_calls = 0;
    int stop_playing_calls = 0;
    int register_go_calls = 0;
    int unregister_go_calls = 0;
    int set_listeners_calls = 0;
    int reset_listeners_calls = 0;
    int set_aux_calls = 0;
    edmp::wwise::AkUInt32 last_aux_count = 0u;
    edmp::wwise::AkAuxBusID last_aux_bus = 0u;
    edmp::wwise::AKRESULT next_aux_result = edmp::wwise::AK_Success;
    edmp::wwise::AkGameObjectID last_bound_emitter = 0u;
    edmp::wwise::AkGameObjectID last_bound_listener = edmp::wwise::AK_INVALID_GAME_OBJECT;
    edmp::wwise::AKRESULT next_load_bank_result = edmp::wwise::AK_Success;
    edmp::wwise::AkPlayingID next_playing_id = 100u;
    edmp::wwise::AkUInt32 last_play_arg1 = 0u;
    edmp::wwise::AkUInt32 last_play_arg2 = 0u;
    edmp::wwise::AkUInt32 last_stop_arg1 = 0u;
    edmp::wwise::AkUInt32 last_stop_arg2 = 0u;
    std::vector<edmp::wwise::AkBankID> seen_bank_ids;
};

MockWwiseState g_mock{};

edmp::wwise::AKRESULT MockRegisterPlugin(edmp::wwise::AkPluginType, edmp::wwise::AkUInt32,
                                         edmp::wwise::AkUInt32,
                                         edmp::wwise::AkCreatePluginCallback,
                                         edmp::wwise::AkCreateParamCallback,
                                         edmp::wwise::AkGetDeviceListCallbackFunc) {
    ++g_mock.register_plugin_calls;
    return edmp::wwise::AK_Success;
}

edmp::wwise::AkPlayingID MockPlaySourcePlugin(edmp::wwise::AkUInt32 arg1,
                                              edmp::wwise::AkUInt32 arg2,
                                              edmp::wwise::AkGameObjectID) {
    ++g_mock.play_source_calls;
    g_mock.last_play_arg1 = arg1;
    g_mock.last_play_arg2 = arg2;
    return ++g_mock.next_playing_id;
}

edmp::wwise::AKRESULT MockStopSourcePlugin(edmp::wwise::AkUInt32 arg1, edmp::wwise::AkUInt32 arg2,
                                           edmp::wwise::AkPlayingID) {
    ++g_mock.stop_source_calls;
    g_mock.last_stop_arg1 = arg1;
    g_mock.last_stop_arg2 = arg2;
    return edmp::wwise::AK_Success;
}

edmp::wwise::AKRESULT MockLoadBankCopy(const void* data, edmp::wwise::AkUInt32 size,
                                       edmp::wwise::AkBankID& out_id) {
    ++g_mock.load_bank_calls;
    if (const auto hdr = edmp::ParseBkhdHeader(data, size); hdr.has_value()) {
        g_mock.seen_bank_ids.push_back(hdr->bank_id);
    }
    if (g_mock.next_load_bank_result == edmp::wwise::AK_Success) {
        out_id = 0xCAFEBABEu;
    }
    return g_mock.next_load_bank_result;
}

edmp::wwise::AKRESULT MockUnloadBank(edmp::wwise::AkBankID, const void*) {
    ++g_mock.unload_bank_calls;
    return edmp::wwise::AK_Success;
}

edmp::wwise::AkPlayingID MockPostEvent(edmp::wwise::AkUniqueID, edmp::wwise::AkGameObjectID,
                                       edmp::wwise::AkUInt32, edmp::wwise::AkCallbackFunc, void*,
                                       edmp::wwise::AkUInt32, edmp::wwise::AkExternalSourceInfo*,
                                       edmp::wwise::AkPlayingID) {
    ++g_mock.post_event_calls;
    return ++g_mock.next_playing_id;
}

void MockStopPlayingID(edmp::wwise::AkPlayingID, edmp::wwise::AkTimeMs,
                       edmp::wwise::AkCurveInterpolation) {
    ++g_mock.stop_playing_calls;
}

edmp::wwise::AKRESULT MockRegisterGameObj(edmp::wwise::AkGameObjectID, const char*) {
    ++g_mock.register_go_calls;
    return edmp::wwise::AK_Success;
}

edmp::wwise::AKRESULT MockUnregisterGameObj(edmp::wwise::AkGameObjectID) {
    ++g_mock.unregister_go_calls;
    return edmp::wwise::AK_Success;
}

edmp::wwise::AKRESULT MockSetListeners(edmp::wwise::AkGameObjectID emitter,
                                       const edmp::wwise::AkGameObjectID* listeners,
                                       edmp::wwise::AkUInt32 count) {
    ++g_mock.set_listeners_calls;
    g_mock.last_bound_emitter = emitter;
    g_mock.last_bound_listener =
        (listeners && count > 0u) ? listeners[0] : edmp::wwise::AK_INVALID_GAME_OBJECT;
    return edmp::wwise::AK_Success;
}

edmp::wwise::AKRESULT MockResetListenersToDefault(edmp::wwise::AkGameObjectID emitter) {
    ++g_mock.reset_listeners_calls;
    g_mock.last_bound_emitter = emitter;
    return edmp::wwise::AK_Success;
}

edmp::wwise::AKRESULT MockSetGameObjectAuxSendValues(edmp::wwise::AkGameObjectID,
                                                     edmp::wwise::AkAuxSendValue* sends,
                                                     edmp::wwise::AkUInt32 count) {
    ++g_mock.set_aux_calls;
    g_mock.last_aux_count = count;
    g_mock.last_aux_bus = (sends && count > 0u) ? sends[0].auxBusID : 0u;
    return (count > 0u) ? g_mock.next_aux_result : edmp::wwise::AK_Success;
}

edmp::WwiseApi MakeMockApi() {
    edmp::WwiseApi api{};
    api.RegisterPlugin = &MockRegisterPlugin;
    api.PlaySourcePlugin = &MockPlaySourcePlugin;
    api.StopSourcePlugin = &MockStopSourcePlugin;
    api.LoadBankMemoryCopy = &MockLoadBankCopy;
    api.UnloadBankById = &MockUnloadBank;
    api.PostEventById = &MockPostEvent;
    api.StopPlayingID = &MockStopPlayingID;
    api.RegisterGameObjAnsi = &MockRegisterGameObj;
    api.UnregisterGameObj = &MockUnregisterGameObj;
    api.SetListeners = &MockSetListeners;
    api.ResetListenersToDefault = &MockResetListenersToDefault;
    api.SetGameObjectAuxSendValues = &MockSetGameObjectAuxSendValues;
    return api;
}

void TestWwiseAbiFormatAndPluginInfo() {
    // Verify Wwise 2019.2-2021.1 AkAudioFormat bitfield layout (uBlockAlign = 10 bits, AK_NONINTERLEAVED = 1)
    edmp::wwise::AkAudioFormat fmt{};
    edmp::wwise::AkChannelConfig stereo{};
    stereo.SetStandard(edmp::wwise::AK_SPEAKER_SETUP_STEREO);
    fmt.SetAll(48000u, stereo, 32u, 4u, edmp::wwise::AK_FLOAT, edmp::wwise::AK_NONINTERLEAVED);

    std::uint32_t raw_flags = 0u;
    std::memcpy(&raw_flags, reinterpret_cast<const std::uint8_t*>(&fmt) + 8, sizeof(raw_flags));
    EDMP_CHECK((raw_flags & 0x3Fu) == 32u);                // uBitsPerSample (bits 0..5)
    EDMP_CHECK(((raw_flags >> 6u) & 0x3FFu) == 4u);        // uBlockAlign (bits 6..15)
    EDMP_CHECK(((raw_flags >> 16u) & 0x3u) == 1u);         // uTypeID == AK_FLOAT (bits 16..17)
    EDMP_CHECK(((raw_flags >> 18u) & 0x1u) == 1u);         // uInterleaveID == AK_NONINTERLEAVED (bit 18)

    // Verify IAkSourcePlugin / IAkPluginParam polymorphic dispatch matches updated Wwise vtables
    edmp::AudioEngineSharedState state{};
    edmp::EdmpSourcePlugin plugin(&state);
    edmp::wwise::IAkPlugin* base = &plugin;
    edmp::wwise::AkPluginInfo info{};
    EDMP_CHECK(base->GetPluginInfo(info) == edmp::wwise::AK_Success);
    EDMP_CHECK(info.eType == edmp::wwise::AkPluginTypeSource);
    EDMP_CHECK(info.uBuildVersion == edmp::wwise::AK_WWISESDK_VERSION_COMBINED);
    EDMP_CHECK(info.bIsInPlace);
    EDMP_CHECK(!info.bCanChangeRate);
    EDMP_CHECK(!info.bReserved);
    EDMP_CHECK(!base->SupportMediaRelocation());
    EDMP_CHECK(base->RelocateMedia(nullptr, nullptr) == edmp::wwise::AK_NotImplemented);

    edmp::wwise::IAkSourcePlugin* src = &plugin;
    edmp::wwise::AkUInt32 skip_frames = 1024u;
    EDMP_CHECK(src->Seek(0u) == edmp::wwise::AK_Success);
    EDMP_CHECK(src->TimeSkip(skip_frames) == edmp::wwise::AK_NotImplemented);

    edmp::EdmpSourcePluginParam param{};
    edmp::wwise::IAkRTPCSubscriber* rtpc = &param;
    EDMP_CHECK(rtpc->SetParam(0u, nullptr, 0u) == edmp::wwise::AK_Success);
}

void TestFnv1MatchesPythonScript() {
    // Reference values verified directly with scripts/wwise_fnv1.py
    EDMP_CHECK(edmp::WwiseFnv1_32("Master_Audio_Bus") == 0x8E9EFDA3u);
    EDMP_CHECK(edmp::WwiseFnv1_32("EDMP_Play_Music") == 0xEC177752u);
    EDMP_CHECK(edmp::WwiseFnv1_32("EDMP_Stop_Music") == 0x2FF18CD8u);
    EDMP_CHECK(edmp::WwiseFnv1_32("EDMP_Stream_Sound") == 0xC3C425B8u);
    // Case-insensitivity check
    EDMP_CHECK(edmp::WwiseFnv1_32("master_audio_bus") == 0x8E9EFDA3u);
}

void TestSoundBankBuilder() {
    // Unverified BKHD version -> must reject (empty output)
    edmp::BankBuildParams bad{};
    bad.bank_generator_version = 0u;
    bad.override_bus_id = 0x11223344u;
    EDMP_CHECK(edmp::BuildRoutingSoundBank(bad).empty());

    // Valid params
    edmp::BankBuildParams good{};
    good.bank_generator_version = 135u;
    good.override_bus_id = 0x8E9EFDA3u;
    const auto bytes = edmp::BuildRoutingSoundBank(good);
    EDMP_CHECK(!bytes.empty());

    const auto summary = edmp::ValidateSoundBankStructure(bytes);
    EDMP_CHECK(summary.valid);
    EDMP_CHECK(summary.bank_generator_version == 135u);
    EDMP_CHECK(summary.bank_id == good.bank_id);
    EDMP_CHECK(summary.bkhd_chunk_size == 20u);
    EDMP_CHECK(summary.hirc_object_count == 6u);

    auto read_u32 = [&](std::size_t off) -> std::uint32_t {
        return static_cast<std::uint32_t>(bytes[off]) |
               (static_cast<std::uint32_t>(bytes[off + 1u]) << 8u) |
               (static_cast<std::uint32_t>(bytes[off + 2u]) << 16u) |
               (static_cast<std::uint32_t>(bytes[off + 3u]) << 24u);
    };
    const std::size_t obj0 = 8u + summary.bkhd_chunk_size + 12u;
    EDMP_CHECK(bytes[obj0] == 0x11u);                   // CAkFxCustom first
    EDMP_CHECK(read_u32(obj0 + 1u) == 19u);            // sec_size = ulID(4) + payload(15)
    EDMP_CHECK(read_u32(obj0 + 5u) == good.fx_custom_id);
    const std::size_t obj1 = obj0 + 5u + read_u32(obj0 + 1u);
    EDMP_CHECK(bytes[obj1] == 0x02u);                   // CAkSound second
    EDMP_CHECK(read_u32(obj1 + 5u) == good.sound_id);
    // CAkSound AkBankSourceData: ulID(4) + ulPluginID(4) + StreamType(1) -> ulSourceID at +9
    EDMP_CHECK(read_u32(obj1 + 5u + 9u) == good.fx_custom_id);
}

void TestEngineRoutingAndFailOpen() {
    g_mock = MockWwiseState{};
    edmp::WwiseRecon::ResetCapturedListener();
    const auto api = MakeMockApi();

    // Case 1: Bank load fails with AK_WrongBankVersion -> automatic fail-open to Direct
    g_mock.next_load_bank_result = edmp::wwise::AK_WrongBankVersion;
    edmp::Config cfg{};
    cfg.ipc_enabled = false;
    cfg.routing_mode = edmp::RoutingMode::Cockpit;
    cfg.bank_generator_version = 135u;
    cfg.cockpit_bus_id = 0x12345678u;
    cfg.music_bus_id = 0x87654321u;

    edmp::EdmpEngine engine;
    EDMP_CHECK(engine.Initialize(api, cfg));
    EDMP_CHECK(g_mock.register_plugin_calls == 1);
    EDMP_CHECK(g_mock.load_bank_calls == 1);
    EDMP_CHECK(g_mock.play_source_calls == 1);
    EDMP_CHECK(engine.ActiveRoutingMode() == edmp::RoutingMode::Direct);
    EDMP_CHECK(!engine.IsListenerBound());

    // Deferred listener binding: first bind succeeds, second with same listener is idempotent
    constexpr edmp::wwise::AkGameObjectID kListenerA = 0x1001ULL;
    EDMP_CHECK(engine.BindListener(kListenerA, /*force=*/false));
    EDMP_CHECK(engine.IsListenerBound());
    EDMP_CHECK(engine.BoundListenerId() == kListenerA);
    EDMP_CHECK(g_mock.set_listeners_calls == 1);
    EDMP_CHECK(g_mock.last_bound_emitter == edmp::EdmpEngine::kEdmpGameObjectId);
    EDMP_CHECK(g_mock.last_bound_listener == kListenerA);

    EDMP_CHECK(engine.BindListener(kListenerA, /*force=*/false));
    EDMP_CHECK(g_mock.set_listeners_calls == 1);  // idempotent

    // RebindAndRestartVoice forces re-bind and restarts active voice cleanly
    EDMP_CHECK(engine.RebindAndRestartVoice(kListenerA));
    EDMP_CHECK(g_mock.set_listeners_calls == 2);
    EDMP_CHECK(g_mock.stop_source_calls == 1);
    EDMP_CHECK(g_mock.play_source_calls == 2);

    // Fallback to ResetListenersToDefault when no explicit listener ID is known
    EDMP_CHECK(engine.BindListener(edmp::wwise::AK_INVALID_GAME_OBJECT, /*force=*/true));
    EDMP_CHECK(g_mock.reset_listeners_calls == 1);

    // Case 2: Bank load succeeds -> routes to Music bus via LoadBankMemoryCopy + PostEvent
    g_mock.next_load_bank_result = edmp::wwise::AK_Success;
    EDMP_CHECK(engine.SetRoutingMode(edmp::RoutingMode::Music));
    EDMP_CHECK(engine.ActiveRoutingMode() == edmp::RoutingMode::Music);
    EDMP_CHECK(g_mock.stop_source_calls == 2);
    EDMP_CHECK(g_mock.post_event_calls == 1);
    EDMP_CHECK(engine.LoadedBankId() == 0xCAFEBABEu);

    // Experimental AuxBus send: success then fail-open on Wwise error
    g_mock.next_aux_result = edmp::wwise::AK_Success;
    EDMP_CHECK(engine.SetExperimentalAuxSend(true, 0x31e1f146u, 0.65f));
    EDMP_CHECK(g_mock.last_aux_bus == 0x31e1f146u);
    EDMP_CHECK(engine.GetTelemetrySnapshot(false).aux_send_enabled);

    g_mock.next_aux_result = edmp::wwise::AK_IDNotFound;
    EDMP_CHECK(!engine.SetExperimentalAuxSend(true, 0x78be7a6bu, 0.5f));
    EDMP_CHECK(!engine.GetTelemetrySnapshot(false).aux_send_enabled);
    EDMP_CHECK(g_mock.last_aux_count == 0u);  // fail-open cleared aux sends

    // Clean teardown stops PlayingID, unloads bank, unregisters GameObject, resets listener state
    engine.Shutdown();
    EDMP_CHECK(g_mock.stop_playing_calls == 1);
    EDMP_CHECK(g_mock.unload_bank_calls == 1);
    EDMP_CHECK(g_mock.unregister_go_calls == 1);
    EDMP_CHECK(!engine.IsInitialized());
    EDMP_CHECK(!engine.IsListenerBound());
}

void TestSourcePluginArgOrderAndObservedGameEvent() {
    // 1. Observed game PostEvent gate (ignores EDMP's own gameObj and AK_INVALID_PLAYING_ID)
    edmp::WwiseRecon::ResetObservedGameEvent();
    EDMP_CHECK(!edmp::WwiseRecon::HasObservedGameEvent());

    edmp::WwiseRecon::RecordObservedPostEvent(edmp::EdmpEngine::kEdmpGameObjectId, 1u);
    EDMP_CHECK(!edmp::WwiseRecon::HasObservedGameEvent());

    edmp::WwiseRecon::RecordObservedPostEvent(0x10000001ULL, edmp::wwise::AK_INVALID_PLAYING_ID);
    EDMP_CHECK(!edmp::WwiseRecon::HasObservedGameEvent());

    edmp::WwiseRecon::RecordObservedPostEvent(0x10000001ULL, 2u);
    EDMP_CHECK(edmp::WwiseRecon::HasObservedGameEvent());

    edmp::WwiseRecon::ResetObservedGameEvent();
    EDMP_CHECK(!edmp::WwiseRecon::HasObservedGameEvent());

    // 2. EdmpEngine explicit (plugin, company) [default] vs (company, plugin) order
    g_mock = MockWwiseState{};
    const auto api = MakeMockApi();
    edmp::Config cfg{};
    cfg.ipc_enabled = false;
    cfg.routing_mode = edmp::RoutingMode::Direct;

    edmp::EdmpEngine engine;
    EDMP_CHECK(!engine.StartDirectWithArgOrder(edmp::SourcePluginArgOrder::CompanyFirst));

    EDMP_CHECK(engine.Initialize(api, cfg));
    EDMP_CHECK(g_mock.play_source_calls == 1);
    EDMP_CHECK(g_mock.last_play_arg1 == edmp::wwise::EDMP_WWISE_PLUGIN_ID);
    EDMP_CHECK(g_mock.last_play_arg2 == edmp::wwise::EDMP_WWISE_COMPANY_ID);
    EDMP_CHECK(engine.ActiveSourcePluginArgOrder() == edmp::SourcePluginArgOrder::PluginFirst);
    EDMP_CHECK(engine.GetTelemetrySnapshot(false).source_arg_order ==
               edmp::SourcePluginArgOrder::PluginFirst);

    // Switch to CompanyFirst (247, 1): must stop old voice with (1, 247) first
    EDMP_CHECK(engine.StartDirectWithArgOrder(edmp::SourcePluginArgOrder::CompanyFirst));
    EDMP_CHECK(g_mock.stop_source_calls == 1);
    EDMP_CHECK(g_mock.last_stop_arg1 == edmp::wwise::EDMP_WWISE_PLUGIN_ID);
    EDMP_CHECK(g_mock.last_stop_arg2 == edmp::wwise::EDMP_WWISE_COMPANY_ID);
    EDMP_CHECK(g_mock.play_source_calls == 2);
    EDMP_CHECK(g_mock.last_play_arg1 == edmp::wwise::EDMP_WWISE_COMPANY_ID);
    EDMP_CHECK(g_mock.last_play_arg2 == edmp::wwise::EDMP_WWISE_PLUGIN_ID);
    EDMP_CHECK(engine.ActiveSourcePluginArgOrder() == edmp::SourcePluginArgOrder::CompanyFirst);
    EDMP_CHECK(engine.GetTelemetrySnapshot(false).source_arg_order ==
               edmp::SourcePluginArgOrder::CompanyFirst);

    // RestartVoice preserves active CompanyFirst order
    EDMP_CHECK(engine.RestartVoice());
    EDMP_CHECK(g_mock.stop_source_calls == 2);
    EDMP_CHECK(g_mock.last_stop_arg1 == edmp::wwise::EDMP_WWISE_COMPANY_ID);
    EDMP_CHECK(g_mock.last_stop_arg2 == edmp::wwise::EDMP_WWISE_PLUGIN_ID);
    EDMP_CHECK(g_mock.play_source_calls == 3);
    EDMP_CHECK(g_mock.last_play_arg1 == edmp::wwise::EDMP_WWISE_COMPANY_ID);
    EDMP_CHECK(g_mock.last_play_arg2 == edmp::wwise::EDMP_WWISE_PLUGIN_ID);

    // Switch back to PluginFirst (1, 247)
    EDMP_CHECK(engine.StartDirectWithArgOrder(edmp::SourcePluginArgOrder::PluginFirst));
    EDMP_CHECK(g_mock.stop_source_calls == 3);
    EDMP_CHECK(g_mock.last_stop_arg1 == edmp::wwise::EDMP_WWISE_COMPANY_ID);
    EDMP_CHECK(g_mock.last_stop_arg2 == edmp::wwise::EDMP_WWISE_PLUGIN_ID);
    EDMP_CHECK(g_mock.play_source_calls == 4);
    EDMP_CHECK(g_mock.last_play_arg1 == edmp::wwise::EDMP_WWISE_PLUGIN_ID);
    EDMP_CHECK(g_mock.last_play_arg2 == edmp::wwise::EDMP_WWISE_COMPANY_ID);

    engine.Shutdown();
    EDMP_CHECK(g_mock.stop_source_calls == 4);
    EDMP_CHECK(g_mock.last_stop_arg1 == edmp::wwise::EDMP_WWISE_PLUGIN_ID);
    EDMP_CHECK(g_mock.last_stop_arg2 == edmp::wwise::EDMP_WWISE_COMPANY_ID);
    EDMP_CHECK(engine.ActiveSourcePluginArgOrder() == edmp::SourcePluginArgOrder::PluginFirst);
}

void TestLiveInitBusAutoRouting() {
    g_mock = MockWwiseState{};
    edmp::WwiseRecon::ResetCapturedBankGeneratorVersion();
    edmp::WwiseRecon::ResetCapturedBusIds();

    const auto api = MakeMockApi();
    edmp::Config cfg{};
    cfg.ipc_enabled = false;
    cfg.routing_mode = edmp::RoutingMode::Direct;

    edmp::EdmpEngine engine;
    EDMP_CHECK(engine.Initialize(api, cfg));
    EDMP_CHECK(engine.ActiveRoutingMode() == edmp::RoutingMode::Direct);

    // Without live Init.bnk version or captured Bus IDs, switching to Music fails open to Direct
    EDMP_CHECK(engine.SetRoutingMode(edmp::RoutingMode::Music));
    EDMP_CHECK(engine.ActiveRoutingMode() == edmp::RoutingMode::Direct);
    EDMP_CHECK(g_mock.load_bank_calls == 0);

    // Simulate live Init.bnk discovery (version 135 + verified ED Bus IDs)
    edmp::WwiseRecon::RecordCapturedBankGeneratorVersion(135u);
    edmp::WwiseRecon::RecordCapturedBusId(edmp::EdmpEngine::kDefaultMusicBusId);
    edmp::WwiseRecon::RecordCapturedBusId(edmp::EdmpEngine::kDefaultGalNetBusId);
    edmp::WwiseRecon::RecordCapturedBusId(edmp::EdmpEngine::kDefaultCockpitBusId);

    EDMP_CHECK(engine.SetRoutingMode(edmp::RoutingMode::Music));
    EDMP_CHECK(engine.ActiveRoutingMode() == edmp::RoutingMode::Music);
    EDMP_CHECK(engine.SetRoutingMode(edmp::RoutingMode::GalNet));
    EDMP_CHECK(engine.ActiveRoutingMode() == edmp::RoutingMode::GalNet);
    EDMP_CHECK(engine.SetRoutingMode(edmp::RoutingMode::Cockpit));
    EDMP_CHECK(engine.ActiveRoutingMode() == edmp::RoutingMode::Cockpit);

    EDMP_CHECK(g_mock.load_bank_calls == 3);
    EDMP_CHECK(g_mock.post_event_calls == 3);
    EDMP_CHECK(g_mock.seen_bank_ids.size() == 3u);
    EDMP_CHECK(g_mock.seen_bank_ids[0] != g_mock.seen_bank_ids[1]);
    EDMP_CHECK(g_mock.seen_bank_ids[1] != g_mock.seen_bank_ids[2]);
    EDMP_CHECK(g_mock.seen_bank_ids[0] != g_mock.seen_bank_ids[2]);

    engine.Shutdown();
    edmp::WwiseRecon::ResetCapturedBankGeneratorVersion();
    edmp::WwiseRecon::ResetCapturedBusIds();
}

void TestBidirectionalVolumeSync() {
    g_mock = MockWwiseState{};
    const auto api = MakeMockApi();
    edmp::Config cfg{};
    cfg.ipc_enabled = false;
    cfg.volume = 0.85f;

    edmp::EdmpEngine engine;
    EDMP_CHECK(engine.Initialize(api, cfg));
    EDMP_CHECK(std::fabs(engine.GetTelemetrySnapshot(true).volume - 0.85f) < 1e-4f);

    // 1. Initial remote sync overrides EDMP default to match ytm-rs
    EDMP_CHECK(engine.SyncRemoteVolume(0.42f, 1000u));
    EDMP_CHECK(std::fabs(engine.GetTelemetrySnapshot(true).volume - 0.42f) < 1e-4f);

    // 2. Repeated identical remote ticks are ignored
    EDMP_CHECK(!engine.SyncRemoteVolume(0.42f, 1250u));

    // 3. Local EDMP slider edit sets volume and blocks stale remote values inside 300ms grace window
    engine.SetVolumeLocal(0.75f, 2000u);
    EDMP_CHECK(std::fabs(engine.GetTelemetrySnapshot(true).volume - 0.75f) < 1e-4f);
    EDMP_CHECK(!engine.SyncRemoteVolume(0.45f, 2100u));
    EDMP_CHECK(std::fabs(engine.GetTelemetrySnapshot(true).volume - 0.75f) < 1e-4f);

    // 4. Remote change after 300ms grace window updates EDMP slider
    EDMP_CHECK(engine.SyncRemoteVolume(0.30f, 2400u));
    EDMP_CHECK(std::fabs(engine.GetTelemetrySnapshot(true).volume - 0.30f) < 1e-4f);

    // 5. ResetRemoteVolumeSync allows re-syncing the same value on reconnect
    engine.SetVolumeLocal(0.60f, 3000u);
    engine.ResetRemoteVolumeSync();
    EDMP_CHECK(engine.SyncRemoteVolume(0.30f, 4000u));
    EDMP_CHECK(std::fabs(engine.GetTelemetrySnapshot(true).volume - 0.30f) < 1e-4f);

    engine.Shutdown();
}

}  // namespace

int main() {
    TestWwiseAbiFormatAndPluginInfo();
    TestFnv1MatchesPythonScript();
    TestSoundBankBuilder();
    TestEngineRoutingAndFailOpen();
    TestSourcePluginArgOrderAndObservedGameEvent();
    TestLiveInitBusAutoRouting();
    TestBidirectionalVolumeSync();
    std::cout << "[PASS] Stage 3 tests (Wwise ABI layout, FNV-1-32, BKHD+HIRC builder, listener binding, EdmpEngine routing & fail-open)\n";
    return 0;
}
