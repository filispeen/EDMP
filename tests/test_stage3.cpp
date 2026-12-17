#include "edmp_engine.h"
#include "wwise_bank_builder.h"
#include "wwise_recon.h"

#include "test_check.h"
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <unordered_map>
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
    int set_position_calls = 0;
    edmp::wwise::AkGameObjectID last_position_go = 0u;
    edmp::wwise::AkTransform last_position{};
    int set_aux_calls = 0;
    edmp::wwise::AkUInt32 last_aux_count = 0u;
    edmp::wwise::AkAuxBusID last_aux_bus = 0u;
    float last_aux_gain = 0.0f;
    edmp::wwise::AkAuxSendValue last_aux_sends[4]{};
    std::unordered_map<edmp::wwise::AkGameObjectID, float> aux_gain_by_go;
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
    int mute_bgm_calls = 0;
    bool bgm_muted = false;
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

edmp::wwise::AKRESULT MockSetPosition(edmp::wwise::AkGameObjectID emitter,
                                      const edmp::wwise::AkTransform& tf) {
    ++g_mock.set_position_calls;
    g_mock.last_position_go = emitter;
    g_mock.last_position = tf;
    return edmp::wwise::AK_Success;
}

edmp::wwise::AKRESULT MockSetGameObjectAuxSendValues(edmp::wwise::AkGameObjectID go,
                                                     edmp::wwise::AkAuxSendValue* sends,
                                                     edmp::wwise::AkUInt32 count) {
    ++g_mock.set_aux_calls;
    g_mock.last_aux_count = count;
    g_mock.last_aux_bus = (sends && count > 0u) ? sends[0].auxBusID : 0u;
    g_mock.last_aux_gain = (sends && count > 0u) ? sends[0].fControlValue : 0.0f;
    float sum = 0.0f;
    for (edmp::wwise::AkUInt32 i = 0u; i < 4u; ++i) {
        g_mock.last_aux_sends[i] =
            (sends && i < count) ? sends[i] : edmp::wwise::AkAuxSendValue{};
        if (sends && i < count) {
            sum += sends[i].fControlValue;
        }
    }
    g_mock.aux_gain_by_go[go] = sum;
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
    api.SetPosition = &MockSetPosition;
    api.SetGameObjectAuxSendValues = &MockSetGameObjectAuxSendValues;
    api.MuteBackgroundMusic = [](bool mute) {
        ++g_mock.mute_bgm_calls;
        g_mock.bgm_muted = mute;
    };
    api.GetBackgroundMusicMute = []() { return g_mock.bgm_muted; };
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
    // CAkSound NodeBaseParams -> AuxParams::byBitVector at +37 from payload start (0x06 = bOverrideGameAuxSends|bUseGameAuxSends)
    EDMP_CHECK(bytes[obj1 + 5u + 37u] == 0x06u);

    edmp::BankBuildParams no_aux = good;
    no_aux.enable_game_aux_sends = false;
    const auto dry_bytes = edmp::BuildRoutingSoundBank(no_aux);
    EDMP_CHECK(dry_bytes[obj1 + 5u + 37u] == 0x00u);

    // Verify optional 8-byte EdmpVoiceParamBlock payload in CAkFxCustom
    edmp::BankBuildParams slotted = good;
    slotted.param_bus_slot = 3u;
    const auto slotted_bytes = edmp::BuildRoutingSoundBank(slotted);
    const auto slotted_summary = edmp::ValidateSoundBankStructure(slotted_bytes);
    EDMP_CHECK(slotted_summary.valid);
    EDMP_CHECK(slotted_bytes.size() == bytes.size() + 8u);
    auto read_slotted_u32 = [&](std::size_t off) -> std::uint32_t {
        return static_cast<std::uint32_t>(slotted_bytes[off]) |
               (static_cast<std::uint32_t>(slotted_bytes[off + 1u]) << 8u) |
               (static_cast<std::uint32_t>(slotted_bytes[off + 2u]) << 16u) |
               (static_cast<std::uint32_t>(slotted_bytes[off + 3u]) << 24u);
    };
    EDMP_CHECK(read_slotted_u32(obj0 + 1u) == 27u);      // 19 + 8 bytes
    EDMP_CHECK(read_slotted_u32(obj0 + 5u + 8u) == 8u);  // uSize = 8
    EDMP_CHECK(read_slotted_u32(obj0 + 5u + 12u) == 3u); // bus_slot = 3
    EDMP_CHECK(slotted_bytes[obj0 + 5u + 16u] == 0u);    // channel_mode = Stereo

    // Non-Stereo channel_mode with bus_slot == 0 also emits 8-byte EdmpVoiceParamBlock
    edmp::BankBuildParams mono_params = good;
    mono_params.channel_mode = edmp::VoiceChannelMode::SurroundLFE;
    const auto mono_bytes = edmp::BuildRoutingSoundBank(mono_params);
    EDMP_CHECK(edmp::ValidateSoundBankStructure(mono_bytes).valid);
    EDMP_CHECK(mono_bytes.size() == bytes.size() + 8u);
    EDMP_CHECK(mono_bytes[obj0 + 5u + 16u] ==
               static_cast<std::uint8_t>(edmp::VoiceChannelMode::SurroundLFE));

    // Reject zero IDs in BuildRoutingSoundBank
    edmp::BankBuildParams zero_id = good;
    zero_id.sound_id = 0u;
    EDMP_CHECK(edmp::BuildRoutingSoundBank(zero_id).empty());

    // Guard ValidateSoundBankStructure against 32-bit unsigned overflow in bkhd_size
    {
        std::vector<std::uint8_t> overflow_bank(32u, 0u);
        overflow_bank[0] = 'B';
        overflow_bank[1] = 'K';
        overflow_bank[2] = 'H';
        overflow_bank[3] = 'D';
        // bkhd_size = 0xFFFFFFF0u -> 8u + bkhd_size + 8u would wrap to 0 in 32-bit arithmetic
        overflow_bank[4] = 0xF0u;
        overflow_bank[5] = 0xFFu;
        overflow_bank[6] = 0xFFu;
        overflow_bank[7] = 0xFFu;
        EDMP_CHECK(!edmp::ValidateSoundBankStructure(overflow_bank).valid);
    }

    // Truncated HIRC chunk must be rejected
    {
        auto truncated = bytes;
        truncated.pop_back();
        EDMP_CHECK(!edmp::ValidateSoundBankStructure(truncated).valid);
    }
}

void TestEngineRoutingAndFailOpen() {
    g_mock = MockWwiseState{};
    edmp::WwiseRecon::ResetCapturedListener();
    const auto api = MakeMockApi();

    // Case 1: Bank load fails with AK_WrongBankVersion -> preserves config & marks pending (no crash)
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
    EDMP_CHECK(g_mock.play_source_calls == 0);
    EDMP_CHECK(engine.GetTelemetrySnapshot(false).active_bus_count == 0u);
    EDMP_CHECK(engine.GetTelemetrySnapshot(false).bus_enabled[edmp::RoutingModeIndex(edmp::RoutingMode::Cockpit)]);
    EDMP_CHECK(!engine.IsListenerBound());

    // Deferred listener binding: first bind succeeds, second with same listener is idempotent
    constexpr edmp::wwise::AkGameObjectID kListenerA = 0x1001ULL;
    EDMP_CHECK(engine.BindListener(kListenerA, /*force=*/false));
    EDMP_CHECK(engine.IsListenerBound());
    EDMP_CHECK(engine.BoundListenerId() == kListenerA);
    constexpr int kExpectedOwnedGos =
        static_cast<int>(edmp::kRoutingModeCount + edmp::kTotalCockpitSpatialGameObjects +
                         edmp::kEdmpHijackShadowPoolSize);
    EDMP_CHECK(g_mock.set_listeners_calls == kExpectedOwnedGos);
    EDMP_CHECK(g_mock.last_bound_emitter == edmp::EdmpEngine::kEdmpGameObjectId);
    EDMP_CHECK(g_mock.last_bound_listener == kListenerA);

    EDMP_CHECK(engine.BindListener(kListenerA, /*force=*/false));
    EDMP_CHECK(g_mock.set_listeners_calls == kExpectedOwnedGos);  // idempotent

    // Fallback to ResetListenersToDefault when no explicit listener ID is known
    EDMP_CHECK(engine.BindListener(edmp::wwise::AK_INVALID_GAME_OBJECT, /*force=*/true));
    EDMP_CHECK(g_mock.reset_listeners_calls == kExpectedOwnedGos);

    // Case 2: Bank load succeeds -> routes to Music bus via LoadBankMemoryCopy + PostEvent
    g_mock.next_load_bank_result = edmp::wwise::AK_Success;
    EDMP_CHECK(engine.SetRoutingMode(edmp::RoutingMode::Music));
    EDMP_CHECK(engine.ActiveRoutingMode() == edmp::RoutingMode::Music);
    EDMP_CHECK(g_mock.post_event_calls == 1);
    EDMP_CHECK(engine.LoadedBankId() == 0xCAFEBABEu);
    EDMP_CHECK(g_mock.bgm_muted);  // MainMenu + Music enabled mutes in-game BGM

    // RebindAndRestartVoice forces re-bind and restarts active routed voice cleanly
    EDMP_CHECK(engine.RebindAndRestartVoice(kListenerA));
    EDMP_CHECK(g_mock.set_listeners_calls == kExpectedOwnedGos * 2);
    EDMP_CHECK(g_mock.stop_playing_calls == 1);
    EDMP_CHECK(g_mock.post_event_calls == 2);

    // Experimental AuxBus send: success then fail-open on Wwise error
    g_mock.next_aux_result = edmp::wwise::AK_Success;
    EDMP_CHECK(engine.SetExperimentalAuxSend(true, 0x31e1f146u, 0.65f));
    EDMP_CHECK(g_mock.last_aux_bus == 0x31e1f146u);
    EDMP_CHECK(engine.GetTelemetrySnapshot(false).aux_send_enabled);

    g_mock.next_aux_result = edmp::wwise::AK_IDNotFound;
    EDMP_CHECK(!engine.SetExperimentalAuxSend(true, 0x78be7a6bu, 0.5f));
    EDMP_CHECK(!engine.GetTelemetrySnapshot(false).aux_send_enabled);
    EDMP_CHECK(g_mock.last_aux_count == 0u);  // fail-open cleared aux sends

    // Clean teardown stops PlayingID, unloads bank, unmutes BGM, unregisters GameObjects
    engine.Shutdown();
    EDMP_CHECK(g_mock.stop_playing_calls == 2);
    EDMP_CHECK(g_mock.unload_bank_calls == 2);
    EDMP_CHECK(g_mock.unregister_go_calls == kExpectedOwnedGos);
    EDMP_CHECK(!g_mock.bgm_muted);
    EDMP_CHECK(!engine.IsInitialized());
    EDMP_CHECK(!engine.IsListenerBound());
}

void TestObservedGameEventAndDeferredInitStartup() {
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

    // 2. Startup before Init.bnk loads: preserves configured buses and starts them via PollDeferredRouting
    g_mock = MockWwiseState{};
    edmp::WwiseRecon::ResetCapturedBankGeneratorVersion();
    edmp::WwiseRecon::ResetCapturedBusIds();
    const auto api = MakeMockApi();

    edmp::Config cfg{};
    cfg.ipc_enabled = false;
    cfg.bank_generator_version = 0u;
    cfg.bus_enabled[edmp::RoutingModeIndex(edmp::RoutingMode::Music)] = true;
    cfg.bus_enabled[edmp::RoutingModeIndex(edmp::RoutingMode::Cockpit)] = true;
    cfg.bus_enabled[edmp::RoutingModeIndex(edmp::RoutingMode::SuitHelmet)] = true;

    edmp::EdmpEngine engine;
    EDMP_CHECK(engine.Initialize(api, cfg));
    auto snap = engine.GetTelemetrySnapshot(false);
    EDMP_CHECK(snap.active_bus_count == 0u);
    EDMP_CHECK(snap.bus_enabled[edmp::RoutingModeIndex(edmp::RoutingMode::Music)]);
    EDMP_CHECK(snap.bus_enabled[edmp::RoutingModeIndex(edmp::RoutingMode::Cockpit)]);
    EDMP_CHECK(snap.bus_enabled[edmp::RoutingModeIndex(edmp::RoutingMode::SuitHelmet)]);
    EDMP_CHECK(g_mock.load_bank_calls == 0);
    EDMP_CHECK(!engine.PollDeferredRouting());  // Init.bnk still not loaded

    // Simulate Init.bnk arriving with BKHD v135 + parent bus mapping for Music -> Master
    constexpr std::uint32_t kMasterBusId = 0x8E9EFDA3u;
    edmp::WwiseRecon::RecordCapturedBankGeneratorVersion(135u);
    edmp::WwiseRecon::RecordCapturedBusId(edmp::EdmpEngine::kDefaultMusicBusId, kMasterBusId);
    edmp::WwiseRecon::RecordCapturedBusId(edmp::EdmpEngine::kDefaultCockpitBusId, kMasterBusId);
    edmp::WwiseRecon::RecordCapturedBusId(edmp::EdmpEngine::kDefaultSuitHelmetBusId, kMasterBusId);
    EDMP_CHECK(edmp::WwiseRecon::CapturedBusParentId(edmp::EdmpEngine::kDefaultMusicBusId) ==
               kMasterBusId);

    EDMP_CHECK(engine.PollDeferredRouting());
    snap = engine.GetTelemetrySnapshot(false);
    EDMP_CHECK(snap.active_bus_count == 3u);
    EDMP_CHECK(g_mock.load_bank_calls == 3);
    EDMP_CHECK(g_mock.post_event_calls == 3);
    EDMP_CHECK(g_mock.bgm_muted);
    EDMP_CHECK(snap.game_music_muted);
    EDMP_CHECK(!engine.PollDeferredRouting());  // already started -> no-op

    engine.Shutdown();
    EDMP_CHECK(!g_mock.bgm_muted);
    edmp::WwiseRecon::ResetCapturedBankGeneratorVersion();
    edmp::WwiseRecon::ResetCapturedBusIds();
}

void TestLiveInitBusAutoRouting() {
    g_mock = MockWwiseState{};
    edmp::WwiseRecon::ResetCapturedBankGeneratorVersion();
    edmp::WwiseRecon::ResetCapturedBusIds();

    const auto api = MakeMockApi();
    edmp::Config cfg{};
    cfg.ipc_enabled = false;
    cfg.routing_mode = edmp::RoutingMode::Music;

    edmp::EdmpEngine engine;
    EDMP_CHECK(engine.Initialize(api, cfg));
    EDMP_CHECK(engine.ActiveRoutingMode() == edmp::RoutingMode::Music);

    // Without live Init.bnk version or captured Bus IDs, switching to Music stays pending
    EDMP_CHECK(!engine.SetRoutingMode(edmp::RoutingMode::Music));
    EDMP_CHECK(engine.ActiveRoutingMode() == edmp::RoutingMode::Music);
    EDMP_CHECK(g_mock.load_bank_calls == 0);

    // Simulate live Init.bnk discovery (version 135 + verified ED Bus IDs)
    edmp::WwiseRecon::RecordCapturedBankGeneratorVersion(135u);
    edmp::WwiseRecon::RecordCapturedBusId(edmp::EdmpEngine::kDefaultMusicBusId);
    edmp::WwiseRecon::RecordCapturedBusId(edmp::EdmpEngine::kDefaultGalNetBusId);
    edmp::WwiseRecon::RecordCapturedBusId(edmp::EdmpEngine::kDefaultCockpitBusId);
    edmp::WwiseRecon::RecordCapturedBusId(edmp::EdmpEngine::kDefaultRadioAtcBusId);
    edmp::WwiseRecon::RecordCapturedBusId(edmp::EdmpEngine::kDefaultAudioLogsBusId);
    edmp::WwiseRecon::RecordCapturedBusId(edmp::EdmpEngine::kDefaultStationPaBusId);
    edmp::WwiseRecon::RecordCapturedBusId(edmp::EdmpEngine::kDefaultSuitHelmetBusId);

    EDMP_CHECK(engine.SetRoutingMode(edmp::RoutingMode::Music));
    EDMP_CHECK(engine.ActiveRoutingMode() == edmp::RoutingMode::Music);
    EDMP_CHECK(engine.SetRoutingMode(edmp::RoutingMode::GalNet));
    EDMP_CHECK(engine.ActiveRoutingMode() == edmp::RoutingMode::GalNet);
    EDMP_CHECK(engine.SetRoutingMode(edmp::RoutingMode::Cockpit));
    EDMP_CHECK(engine.ActiveRoutingMode() == edmp::RoutingMode::Cockpit);
    EDMP_CHECK(engine.SetRoutingMode(edmp::RoutingMode::RadioAtc));
    EDMP_CHECK(engine.ActiveRoutingMode() == edmp::RoutingMode::RadioAtc);
    EDMP_CHECK(engine.SetRoutingMode(edmp::RoutingMode::AudioLogs));
    EDMP_CHECK(engine.ActiveRoutingMode() == edmp::RoutingMode::AudioLogs);
    EDMP_CHECK(engine.SetRoutingMode(edmp::RoutingMode::StationPa));
    EDMP_CHECK(engine.ActiveRoutingMode() == edmp::RoutingMode::StationPa);
    EDMP_CHECK(engine.SetRoutingMode(edmp::RoutingMode::SuitHelmet));
    EDMP_CHECK(engine.ActiveRoutingMode() == edmp::RoutingMode::SuitHelmet);

    EDMP_CHECK(g_mock.load_bank_calls == 7);
    EDMP_CHECK(g_mock.post_event_calls == 7);
    EDMP_CHECK(g_mock.seen_bank_ids.size() == 7u);
    EDMP_CHECK(g_mock.seen_bank_ids[0] != g_mock.seen_bank_ids[1]);
    EDMP_CHECK(g_mock.seen_bank_ids[1] != g_mock.seen_bank_ids[2]);
    EDMP_CHECK(g_mock.seen_bank_ids[0] != g_mock.seen_bank_ids[6]);

    // Test AutoEnvReverb mirroring: multi-bus blending, energy-conserving crossfade, Music/Direct dry, manual override
    edmp::CapturedEnvAuxState env{};
    env.count = 2u;
    env.sends[0] = {0x78BE7A6Bu, 0.60f};
    env.sends[1] = {0x53E0172Fu, 0.40f};
    env.updated_ms = 5000u;

    // Starting at SuitHelmet with wet scale 0.20 -> targets 0.12 + 0.08 (slewed smoothly from 0)
    engine.SetAutoEnvReverb(true, 0.20f);
    engine.SyncAutoEnvReverb(env, 5025u);
    EDMP_CHECK(g_mock.set_aux_calls == 1);
    EDMP_CHECK(g_mock.last_aux_count == 2u);
    EDMP_CHECK(g_mock.last_aux_sends[0].auxBusID == 0x78BE7A6Bu);
    EDMP_CHECK(g_mock.last_aux_sends[1].auxBusID == 0x53E0172Fu);
    EDMP_CHECK(g_mock.last_aux_sends[0].fControlValue + g_mock.last_aux_sends[1].fControlValue <
               0.05f);  // slewed, did not jump to 0.20 in one tick

    // Drive ticks (25ms each for 1000ms) until both buses reach targets (0.12 + 0.08 = 0.20)
    std::uint64_t t_ms = 5025u;
    for (int i = 0; i < 40; ++i) {
        t_ms += 25u;
        env.updated_ms = t_ms;
        engine.SyncAutoEnvReverb(env, t_ms);
    }
    EDMP_CHECK(g_mock.last_aux_count == 2u);
    EDMP_CHECK(std::fabs(g_mock.last_aux_sends[0].fControlValue - 0.12f) < 0.01f);
    EDMP_CHECK(std::fabs(g_mock.last_aux_sends[1].fControlValue - 0.08f) < 0.01f);
    auto auto_snap = engine.GetTelemetrySnapshot(false);
    EDMP_CHECK(auto_snap.auto_env_active_count == 2u);
    EDMP_CHECK(auto_snap.auto_env_active_bus_id == 0x78BE7A6Bu);
    EDMP_CHECK(std::fabs(auto_snap.auto_env_active_gain - 0.20f) < 0.01f);

    // Smooth room-to-room crossfade without wet spike: transition to 0x64F359CC@1.00
    env.count = 1u;
    env.sends[0] = {0x64F359CCu, 1.00f};
    env.sends[1] = {};
    bool saw_simultaneous_crossfade = false;
    for (int i = 0; i < 40; ++i) {
        t_ms += 25u;
        env.updated_ms = t_ms;
        engine.SyncAutoEnvReverb(env, t_ms);
        float wet_sum = 0.0f;
        for (edmp::wwise::AkUInt32 j = 0u; j < g_mock.last_aux_count && j < 4u; ++j) {
            wet_sum += g_mock.last_aux_sends[j].fControlValue;
        }
        EDMP_CHECK(wet_sum <= 0.2005f);  // strict energy conservation on every tick
        if (i == 3 && g_mock.last_aux_count >= 2u) {
            saw_simultaneous_crossfade = true;
        }
    }
    EDMP_CHECK(saw_simultaneous_crossfade);
    EDMP_CHECK(g_mock.last_aux_count == 1u);
    EDMP_CHECK(g_mock.last_aux_bus == 0x64F359CCu);
    EDMP_CHECK(std::fabs(g_mock.last_aux_gain - 0.20f) < 0.01f);
    EDMP_CHECK(engine.GetTelemetrySnapshot(false).auto_env_active_bus_id == 0x64F359CCu);

    // Stale (> 3000ms) clears auto env send
    engine.SyncAutoEnvReverb(env, t_ms + 3500u);
    EDMP_CHECK(g_mock.last_aux_count == 0u);
    EDMP_CHECK(engine.GetTelemetrySnapshot(false).auto_env_active_bus_id == 0u);
    EDMP_CHECK(engine.GetTelemetrySnapshot(false).auto_env_active_count == 0u);

    // Re-apply then switch to Music -> Music clears auto env send and stays dry
    t_ms += 3600u;
    env.updated_ms = t_ms;
    engine.SyncAutoEnvReverb(env, t_ms + 100u);
    EDMP_CHECK(engine.GetTelemetrySnapshot(false).auto_env_active_bus_id == 0x64F359CCu);
    EDMP_CHECK(engine.SetRoutingMode(edmp::RoutingMode::Music));
    EDMP_CHECK(g_mock.last_aux_count == 0u);
    engine.SyncAutoEnvReverb(env, t_ms + 150u);
    EDMP_CHECK(engine.GetTelemetrySnapshot(false).auto_env_active_bus_id == 0u);

    // Switch to Cockpit, apply, then switch back to Music -> Music clears auto env send
    EDMP_CHECK(engine.SetRoutingMode(edmp::RoutingMode::Cockpit));
    t_ms += 200u;
    env.updated_ms = t_ms;
    engine.SyncAutoEnvReverb(env, t_ms);
    EDMP_CHECK(engine.GetTelemetrySnapshot(false).auto_env_active_bus_id == 0x64F359CCu);
    EDMP_CHECK(engine.SetRoutingMode(edmp::RoutingMode::Music));
    EDMP_CHECK(g_mock.last_aux_count == 0u);
    EDMP_CHECK(engine.GetTelemetrySnapshot(false).auto_env_active_bus_id == 0u);

    // Manual override blocks auto env reverb until manual override is disabled
    EDMP_CHECK(engine.SetRoutingMode(edmp::RoutingMode::Cockpit));
    EDMP_CHECK(engine.SetExperimentalAuxSend(true, 0x31E1F146u, 0.50f));
    const int aux_calls_after_manual = g_mock.set_aux_calls;
    engine.SyncAutoEnvReverb(env, t_ms + 50u);
    EDMP_CHECK(g_mock.set_aux_calls == aux_calls_after_manual);
    EDMP_CHECK(g_mock.last_aux_bus == 0x31E1F146u);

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

void TestListenerRelative3DAndDynamicDspAndConfigSave() {
    // 1. Pure left-handed Wwise basis transform with rotated listener
    edmp::wwise::AkTransform listener{};
    listener.position = {100.0f, 20.0f, -50.0f};
    listener.orientationFront = {1.0f, 0.0f, 0.0f};  // facing +X
    listener.orientationTop = {0.0f, 1.0f, 0.0f};    // up +Y -> right = (0,1,0)x(1,0,0) = (0,0,-1)
    const edmp::wwise::AkTransform rel =
        edmp::ComputeListenerRelativeTransform(listener, 1.0f, 0.5f, 2.0f);
    EDMP_CHECK(std::fabs(rel.position.X - 102.0f) < 1e-4f);
    EDMP_CHECK(std::fabs(rel.position.Y - 20.5f) < 1e-4f);
    EDMP_CHECK(std::fabs(rel.position.Z + 51.0f) < 1e-4f);
    EDMP_CHECK(std::fabs(rel.orientationFront.X + 1.0f) < 1e-4f);
    EDMP_CHECK(std::fabs(rel.orientationFront.Z) < 1e-4f);

    // 2. Engine DSP coordination, 3D listener sync, and debounced INI save
    g_mock = MockWwiseState{};
    edmp::WwiseRecon::ResetCapturedBankGeneratorVersion();
    edmp::WwiseRecon::ResetCapturedBusIds();
    edmp::WwiseRecon::ResetCapturedListenerTransform();
    edmp::WwiseRecon::RecordCapturedBankGeneratorVersion(135u);
    edmp::WwiseRecon::RecordCapturedBusId(edmp::EdmpEngine::kDefaultCockpitBusId);

    edmp::WwiseRecon::RecordCapturedBusId(edmp::EdmpEngine::kDefaultMusicBusId);
    const auto api = MakeMockApi();
    edmp::Config cfg{};
    cfg.ipc_enabled = false;
    cfg.routing_mode = edmp::RoutingMode::Music;

    edmp::EdmpEngine engine;
    EDMP_CHECK(engine.Initialize(api, cfg));

    // Music mode stays dry of vacuum/COVAS DSP
    edmp::CapturedGameAudioContext ctx{};
    ctx.vacuum_state_active = true;
    ctx.helmet_on = true;
    ctx.last_voice_activity_ms = 9500u;
    engine.SyncGameAudioContext(ctx, 10000u);
    auto snap = engine.GetTelemetrySnapshot(false);
    EDMP_CHECK(std::fabs(snap.active_lpf_cutoff_hz - 20000.0f) < 1.0f);
    EDMP_CHECK(std::fabs(snap.active_duck_gain - 1.0f) < 1e-4f);

    // Enter ship + switch to Cockpit -> vacuum LPF (450 Hz) + COVAS ducking + reduced env reverb engage
    engine.SyncPlayerContext(edmp::PlayerContext::InShip);
    EDMP_CHECK(engine.SetRoutingMode(edmp::RoutingMode::Cockpit));
    engine.SyncGameAudioContext(ctx, 10000u);
    snap = engine.GetTelemetrySnapshot(false);
    EDMP_CHECK(std::fabs(snap.active_vacuum_depth - 1.0f) < 1e-4f);
    EDMP_CHECK(std::fabs(snap.active_lpf_cutoff_hz - 450.0f) < 5.0f);
    EDMP_CHECK(snap.active_duck_gain < 0.35f);
    EDMP_CHECK(snap.helmet_on);

    edmp::CapturedEnvAuxState env{};
    env.count = 1u;
    env.sends[0] = {0x78BE7A6Bu, 1.0f};
    env.updated_ms = 10000u;
    engine.SetAutoEnvReverb(true, 0.25f);
    for (int i = 0; i < 6; ++i) {
        engine.SyncAutoEnvReverb(env, 10010u + static_cast<std::uint64_t>(i) * 25u);
    }
    // 0.25 * (1 - 0.8 * 1.0) * 0.5 = 0.025 max wet during vacuum + helmet
    EDMP_CHECK(g_mock.last_aux_gain <= 0.03f);

    // Intact pressurized cockpit in space (cockpit_atmosphere=1.0 + inside_vacuum=1.0) must stay clean
    edmp::CapturedGameAudioContext intact_space{};
    intact_space.has_atmosphere_rtpc = true;
    intact_space.saw_pressurized_atmosphere = true;
    intact_space.cockpit_atmosphere_rtpc = 1.0f;
    intact_space.has_vacuum_rtpc = true;
    intact_space.vacuum_rtpc = 1.0f;
    engine.SyncGameAudioContext(intact_space, 11000u);
    snap = engine.GetTelemetrySnapshot(true);
    EDMP_CHECK(std::fabs(snap.active_vacuum_depth) < 1e-4f);
    EDMP_CHECK(snap.active_lpf_cutoff_hz > 19900.0f);

    // Canopy breach (cockpit_atmosphere drops to 0.0) engages 450 Hz LPF
    intact_space.cockpit_atmosphere_rtpc = 0.0f;
    engine.SyncGameAudioContext(intact_space, 11500u);
    snap = engine.GetTelemetrySnapshot(true);
    EDMP_CHECK(std::fabs(snap.active_vacuum_depth - 1.0f) < 1e-4f);
    EDMP_CHECK(snap.active_lpf_cutoff_hz < 500.0f);

    // Past covas_ducking_hold_ms (1800ms) -> COVAS releases while vacuum stays (0.65)
    engine.SyncGameAudioContext(ctx, 12000u);
    snap = engine.GetTelemetrySnapshot(false);
    EDMP_CHECK(std::fabs(snap.active_duck_gain - 0.65f) < 0.02f);

    // 3D cockpit listener positioning + dedup + snap-back on disable
    engine.SetSpatial3D(true, 0.0f, 0.25f, 0.80f);
    edmp::CapturedListenerTransformState ltf{};
    ltf.transform = listener;
    ltf.updated_ms = 12100u;
    ltf.valid = true;
    engine.SyncListenerPosition(ltf);
    EDMP_CHECK(g_mock.set_position_calls == 1);
    EDMP_CHECK(std::fabs(g_mock.last_position.position.X - 100.80f) < 1e-3f);
    EDMP_CHECK(std::fabs(g_mock.last_position.position.Y - 20.25f) < 1e-3f);
    engine.SyncListenerPosition(ltf);
    EDMP_CHECK(g_mock.set_position_calls == 1);  // unchanged -> deduped

    engine.SetSpatial3D(false, 0.0f, 0.25f, 0.80f);
    engine.SyncListenerPosition(ltf);
    EDMP_CHECK(g_mock.set_position_calls == 2);  // snapped back to listener
    EDMP_CHECK(std::fabs(g_mock.last_position.position.X - 100.0f) < 1e-3f);

    // In non-Direct routed mode with 3D disabled, moving listener keeps EDMP emitter co-located
    ltf.transform.position.X = 110.0f;
    engine.SyncListenerPosition(ltf);
    EDMP_CHECK(g_mock.set_position_calls == 3);
    EDMP_CHECK(std::fabs(g_mock.last_position.position.X - 110.0f) < 1e-3f);
    engine.SyncListenerPosition(ltf);
    EDMP_CHECK(g_mock.set_position_calls == 3);  // stationary -> deduped

    // Debounced INI config save
    edmp::Config out_cfg{};
    EDMP_CHECK(!engine.ConsumePendingConfigSave(5000u, 750u, out_cfg));
    EDMP_CHECK(!engine.ConsumePendingConfigSave(5500u, 750u, out_cfg));
    EDMP_CHECK(engine.ConsumePendingConfigSave(5800u, 750u, out_cfg));
    EDMP_CHECK(!out_cfg.spatial_3d_enabled);
    EDMP_CHECK(out_cfg.routing_mode == edmp::RoutingMode::Cockpit);
    EDMP_CHECK(!engine.ConsumePendingConfigSave(6000u, 750u, out_cfg));

    engine.SetVolumeLocal(0.55f, 6100u);
    EDMP_CHECK(engine.ConsumePendingConfigSave(0u, 0u, out_cfg));
    EDMP_CHECK(std::fabs(out_cfg.volume - 0.55f) < 1e-4f);

    engine.Shutdown();
    edmp::WwiseRecon::ResetCapturedBankGeneratorVersion();
    edmp::WwiseRecon::ResetCapturedBusIds();
    edmp::WwiseRecon::ResetCapturedListenerTransform();
}

void TestMultiBusMixerAndContextTransitions() {
    // 1. Elite Dangerous Status.json Flags/Flags2 parser (MainMenu / InShip / OnFoot / OnFootStation)
    EDMP_CHECK(edmp::ParseEliteStatusJsonContext(R"({"Flags":16777216,"Flags2":0})") ==
               edmp::PlayerContext::InShip);
    EDMP_CHECK(edmp::ParseEliteStatusJsonContext(R"({"Flags":67108864,"Flags2":0})") ==
               edmp::PlayerContext::InShip);
    EDMP_CHECK(edmp::ParseEliteStatusJsonContext(R"({"Flags":0,"Flags2":1})") ==
               edmp::PlayerContext::OnFoot);
    EDMP_CHECK(edmp::ParseEliteStatusJsonContext(R"({"Flags":0,"Flags2":8})") ==
               edmp::PlayerContext::OnFootStation);
    EDMP_CHECK(edmp::ParseEliteStatusJsonContext(R"({"Flags":0,"Flags2":2048})") ==
               edmp::PlayerContext::OnFootStation);
    EDMP_CHECK(edmp::ParseEliteStatusJsonContext(R"({"Flags":0,"Flags2":4096})") ==
               edmp::PlayerContext::OnFootStation);
    EDMP_CHECK(edmp::ParseEliteStatusJsonContext(R"({"Flags":0,"Flags2":0})") ==
               edmp::PlayerContext::MainMenu);
    EDMP_CHECK(edmp::ParseEliteStatusJsonContext("not json") == edmp::PlayerContext::MainMenu);

    // 2. Exclusive 4-context routing + in-game music muting + station/elevator PA routing
    g_mock = MockWwiseState{};
    edmp::WwiseRecon::ResetCapturedBankGeneratorVersion();
    edmp::WwiseRecon::ResetCapturedBusIds();
    edmp::WwiseRecon::RecordCapturedBankGeneratorVersion(135u);
    edmp::WwiseRecon::RecordCapturedBusId(edmp::EdmpEngine::kDefaultMusicBusId, 0x8E9EFDA3u);
    edmp::WwiseRecon::RecordCapturedBusId(edmp::EdmpEngine::kDefaultGalNetBusId);
    edmp::WwiseRecon::RecordCapturedBusId(edmp::EdmpEngine::kDefaultCockpitBusId);
    edmp::WwiseRecon::RecordCapturedBusId(edmp::EdmpEngine::kDefaultStationPaBusId);
    edmp::WwiseRecon::RecordCapturedBusId(edmp::EdmpEngine::kDefaultSuitHelmetBusId);

    const auto api = MakeMockApi();
    edmp::Config cfg{};
    cfg.ipc_enabled = false;
    cfg.routing_mode = edmp::RoutingMode::Music;

    edmp::EdmpEngine engine;
    EDMP_CHECK(engine.Initialize(api, cfg));
    EDMP_CHECK(engine.GetTelemetrySnapshot(false).bus_enabled[edmp::RoutingModeIndex(edmp::RoutingMode::Music)]);
    EDMP_CHECK(engine.GetTelemetrySnapshot(false).active_bus_count == 1u);
    EDMP_CHECK(g_mock.bgm_muted);

    // Enable Cockpit, SuitHelmet, and Music simultaneously
    EDMP_CHECK(engine.SetBusEnabled(edmp::RoutingMode::Cockpit, true));
    EDMP_CHECK(engine.SetBusEnabled(edmp::RoutingMode::SuitHelmet, true));
    engine.SetBusVolume(edmp::RoutingMode::Cockpit, 0.65f);
    engine.SetBusVolume(edmp::RoutingMode::SuitHelmet, 0.80f);
    engine.SetBusVolume(edmp::RoutingMode::Music, 0.40f);
    engine.SetBusVolume(edmp::RoutingMode::StationPa, 0.55f);

    const float g_cockpit = edmp::PerceptualVolumeToGain(0.65f);
    const float g_suit = edmp::PerceptualVolumeToGain(0.80f);
    const float g_music = edmp::PerceptualVolumeToGain(0.40f);
    const float g_station = edmp::PerceptualVolumeToGain(0.55f);

    // Context 1: MainMenu -> ONLY Music plays, Cockpit & Suit muted, in-game BGM muted
    auto snap = engine.GetTelemetrySnapshot(false);
    EDMP_CHECK(snap.player_context == edmp::PlayerContext::MainMenu);
    EDMP_CHECK(snap.active_bus_count == 3u);
    EDMP_CHECK(snap.game_music_muted);
    EDMP_CHECK(g_mock.bgm_muted);
    EDMP_CHECK(std::fabs(snap.bus_effective_gain[edmp::RoutingModeIndex(edmp::RoutingMode::Music)] - g_music) < 1e-5f);
    EDMP_CHECK(snap.bus_effective_gain[edmp::RoutingModeIndex(edmp::RoutingMode::Cockpit)] == 0.0f);
    EDMP_CHECK(snap.bus_effective_gain[edmp::RoutingModeIndex(edmp::RoutingMode::SuitHelmet)] == 0.0f);

    // Context 2: InShip -> ONLY Cockpit plays, Music & Suit muted, in-game BGM unmuted
    engine.SyncPlayerContext(edmp::PlayerContext::InShip);
    snap = engine.GetTelemetrySnapshot(false);
    EDMP_CHECK(snap.player_context == edmp::PlayerContext::InShip);
    EDMP_CHECK(!snap.game_music_muted);
    EDMP_CHECK(!g_mock.bgm_muted);
    EDMP_CHECK(std::fabs(snap.bus_effective_gain[edmp::RoutingModeIndex(edmp::RoutingMode::Cockpit)] - g_cockpit) < 1e-5f);
    EDMP_CHECK(snap.bus_effective_gain[edmp::RoutingModeIndex(edmp::RoutingMode::Music)] == 0.0f);
    EDMP_CHECK(snap.bus_effective_gain[edmp::RoutingModeIndex(edmp::RoutingMode::SuitHelmet)] == 0.0f);

    // Context 3: OnFoot (planet/outside) -> ONLY SuitHelmet plays, Music & Cockpit muted
    engine.SyncPlayerContext(edmp::PlayerContext::OnFoot);
    snap = engine.GetTelemetrySnapshot(false);
    EDMP_CHECK(snap.player_context == edmp::PlayerContext::OnFoot);
    EDMP_CHECK(snap.bus_effective_gain[edmp::RoutingModeIndex(edmp::RoutingMode::Music)] == 0.0f);
    EDMP_CHECK(snap.bus_effective_gain[edmp::RoutingModeIndex(edmp::RoutingMode::Cockpit)] == 0.0f);
    EDMP_CHECK(std::fabs(snap.bus_effective_gain[edmp::RoutingModeIndex(edmp::RoutingMode::SuitHelmet)] - g_suit) < 1e-5f);

    // Context 4a: OnFootStation with StationPa disabled -> SuitHelmet plays
    engine.SyncPlayerContext(edmp::PlayerContext::OnFootStation);
    snap = engine.GetTelemetrySnapshot(false);
    EDMP_CHECK(snap.player_context == edmp::PlayerContext::OnFootStation);
    EDMP_CHECK(std::fabs(snap.bus_effective_gain[edmp::RoutingModeIndex(edmp::RoutingMode::SuitHelmet)] - g_suit) < 1e-5f);
    EDMP_CHECK(snap.bus_effective_gain[edmp::RoutingModeIndex(edmp::RoutingMode::StationPa)] == 0.0f);

    // Context 4b: OnFootStation with StationPa enabled -> ONLY StationPa plays, SuitHelmet muted
    EDMP_CHECK(engine.SetBusEnabled(edmp::RoutingMode::StationPa, true));
    snap = engine.GetTelemetrySnapshot(false);
    EDMP_CHECK(std::fabs(snap.bus_effective_gain[edmp::RoutingModeIndex(edmp::RoutingMode::StationPa)] - g_station) < 1e-5f);
    EDMP_CHECK(snap.bus_effective_gain[edmp::RoutingModeIndex(edmp::RoutingMode::SuitHelmet)] == 0.0f);
    EDMP_CHECK(snap.bus_effective_gain[edmp::RoutingModeIndex(edmp::RoutingMode::Music)] == 0.0f);
    EDMP_CHECK(snap.bus_effective_gain[edmp::RoutingModeIndex(edmp::RoutingMode::Cockpit)] == 0.0f);

    // Context 4c: Elevator / Station AuxBus fallback while Status.json reports plain OnFoot
    engine.SyncPlayerContext(edmp::PlayerContext::OnFoot);
    snap = engine.GetTelemetrySnapshot(false);
    EDMP_CHECK(std::fabs(snap.bus_effective_gain[edmp::RoutingModeIndex(edmp::RoutingMode::SuitHelmet)] - g_suit) < 1e-5f);
    EDMP_CHECK(snap.bus_effective_gain[edmp::RoutingModeIndex(edmp::RoutingMode::StationPa)] == 0.0f);

    edmp::CapturedEnvAuxState station_env{};
    station_env.count = 1u;
    station_env.sends[0] = {0x78BE7A6Bu, 1.0f};  // station concourse AuxBus
    station_env.updated_ms = 15000u;
    engine.SyncAutoEnvReverb(station_env, 15025u);
    snap = engine.GetTelemetrySnapshot(false);
    EDMP_CHECK(std::fabs(snap.bus_effective_gain[edmp::RoutingModeIndex(edmp::RoutingMode::StationPa)] - g_station) < 1e-5f);
    EDMP_CHECK(snap.bus_effective_gain[edmp::RoutingModeIndex(edmp::RoutingMode::SuitHelmet)] == 0.0f);

    // Stale station AuxBus restores plain OnFoot -> SuitHelmet
    engine.SyncAutoEnvReverb(station_env, 20000u);
    snap = engine.GetTelemetrySnapshot(false);
    EDMP_CHECK(std::fabs(snap.bus_effective_gain[edmp::RoutingModeIndex(edmp::RoutingMode::SuitHelmet)] - g_suit) < 1e-5f);
    EDMP_CHECK(snap.bus_effective_gain[edmp::RoutingModeIndex(edmp::RoutingMode::StationPa)] == 0.0f);

    // Return to MainMenu -> Music plays & in-game BGM mutes again
    engine.SyncPlayerContext(edmp::PlayerContext::MainMenu);
    snap = engine.GetTelemetrySnapshot(false);
    EDMP_CHECK(g_mock.bgm_muted);
    EDMP_CHECK(std::fabs(snap.bus_effective_gain[edmp::RoutingModeIndex(edmp::RoutingMode::Music)] - g_music) < 1e-5f);
    EDMP_CHECK(snap.bus_effective_gain[edmp::RoutingModeIndex(edmp::RoutingMode::StationPa)] == 0.0f);

    // Disabling auto_context_transitions restores all enabled buses simultaneously & unmutes BGM
    engine.SetAutoContextTransitions(false);
    snap = engine.GetTelemetrySnapshot(false);
    EDMP_CHECK(!g_mock.bgm_muted);
    EDMP_CHECK(std::fabs(snap.bus_effective_gain[edmp::RoutingModeIndex(edmp::RoutingMode::Music)] - g_music) < 1e-5f);
    EDMP_CHECK(std::fabs(snap.bus_effective_gain[edmp::RoutingModeIndex(edmp::RoutingMode::Cockpit)] - g_cockpit) < 1e-5f);
    EDMP_CHECK(std::fabs(snap.bus_effective_gain[edmp::RoutingModeIndex(edmp::RoutingMode::SuitHelmet)] - g_suit) < 1e-5f);
    EDMP_CHECK(std::fabs(snap.bus_effective_gain[edmp::RoutingModeIndex(edmp::RoutingMode::StationPa)] - g_station) < 1e-5f);

    // Strict context muting: ship-only buses (Cockpit, GalNet) stay muted OnFoot even when Suit/Music disabled
    engine.SetAutoContextTransitions(true);
    EDMP_CHECK(engine.SetBusEnabled(edmp::RoutingMode::StationPa, false));
    EDMP_CHECK(engine.SetBusEnabled(edmp::RoutingMode::SuitHelmet, false));
    EDMP_CHECK(engine.SetBusEnabled(edmp::RoutingMode::Music, false));
    EDMP_CHECK(engine.SetBusEnabled(edmp::RoutingMode::GalNet, true));
    engine.SetBusVolume(edmp::RoutingMode::GalNet, 0.70f);
    engine.SyncPlayerContext(edmp::PlayerContext::OnFoot);
    snap = engine.GetTelemetrySnapshot(false);
    EDMP_CHECK(snap.bus_effective_gain[edmp::RoutingModeIndex(edmp::RoutingMode::Cockpit)] == 0.0f);
    EDMP_CHECK(snap.bus_effective_gain[edmp::RoutingModeIndex(edmp::RoutingMode::GalNet)] == 0.0f);
    EDMP_CHECK(engine.SetBusEnabled(edmp::RoutingMode::GalNet, false));

    // SuitHelmet alone while InShip is also muted under auto_context_transitions
    EDMP_CHECK(engine.SetBusEnabled(edmp::RoutingMode::Cockpit, false));
    EDMP_CHECK(engine.SetBusEnabled(edmp::RoutingMode::SuitHelmet, true));
    engine.SyncPlayerContext(edmp::PlayerContext::InShip);
    snap = engine.GetTelemetrySnapshot(false);
    EDMP_CHECK(snap.bus_effective_gain[edmp::RoutingModeIndex(edmp::RoutingMode::SuitHelmet)] == 0.0f);

    // Low slider volume (0.01) stays non-zero (not standby) while being perceptually quiet (~1e-6)
    engine.SetBusVolume(edmp::RoutingMode::Cockpit, 0.01f);
    EDMP_CHECK(engine.SetBusEnabled(edmp::RoutingMode::Cockpit, true));
    snap = engine.GetTelemetrySnapshot(false);
    EDMP_CHECK(snap.bus_effective_gain[edmp::RoutingModeIndex(edmp::RoutingMode::Cockpit)] > 0.0f);
    EDMP_CHECK(snap.bus_effective_gain[edmp::RoutingModeIndex(edmp::RoutingMode::Cockpit)] < 2e-6f);
    engine.SetBusVolume(edmp::RoutingMode::Cockpit, 0.65f);

    // Independent per-bus Reverberation: re-enable SuitHelmet + Music alongside Cockpit
    EDMP_CHECK(engine.SetBusEnabled(edmp::RoutingMode::SuitHelmet, true));
    EDMP_CHECK(engine.SetBusEnabled(edmp::RoutingMode::Music, true));
    engine.SetAutoContextTransitions(false);
    engine.SetBusReverb(edmp::RoutingMode::Cockpit, 0.60f);
    engine.SetBusReverb(edmp::RoutingMode::SuitHelmet, 0.20f);
    engine.SetBusReverb(edmp::RoutingMode::Music, 0.00f);

    edmp::CapturedEnvAuxState multi_env{};
    multi_env.count = 1u;
    multi_env.sends[0] = {0x64F359CCu, 1.0f};
    std::uint64_t rev_t = 25000u;
    for (int i = 0; i < 45; ++i) {
        rev_t += 25u;
        multi_env.updated_ms = rev_t;
        engine.SyncAutoEnvReverb(multi_env, rev_t);
    }
    const auto go_cockpit =
        edmp::EdmpEngine::GameObjectIdForSlot(edmp::RoutingModeIndex(edmp::RoutingMode::Cockpit));
    const auto go_suit =
        edmp::EdmpEngine::GameObjectIdForSlot(edmp::RoutingModeIndex(edmp::RoutingMode::SuitHelmet));
    const auto go_music =
        edmp::EdmpEngine::GameObjectIdForSlot(edmp::RoutingModeIndex(edmp::RoutingMode::Music));
    EDMP_CHECK(std::fabs(g_mock.aux_gain_by_go[go_cockpit] - 0.60f) < 0.02f);
    EDMP_CHECK(std::fabs(g_mock.aux_gain_by_go[go_suit] - 0.20f) < 0.02f);
    EDMP_CHECK(g_mock.aux_gain_by_go[go_music] < 0.001f);

    // Raising Music reverb applies wet send specifically to Music's GameObject
    engine.SetBusReverb(edmp::RoutingMode::Music, 0.45f);
    rev_t += 25u;
    multi_env.updated_ms = rev_t;
    engine.SyncAutoEnvReverb(multi_env, rev_t);
    EDMP_CHECK(std::fabs(g_mock.aux_gain_by_go[go_music] - 0.45f) < 0.02f);

    engine.Shutdown();
    edmp::WwiseRecon::ResetCapturedBankGeneratorVersion();
    edmp::WwiseRecon::ResetCapturedBusIds();
}

}  // namespace

int main() {
    TestWwiseAbiFormatAndPluginInfo();
    TestFnv1MatchesPythonScript();
    TestSoundBankBuilder();
    TestEngineRoutingAndFailOpen();
    TestObservedGameEventAndDeferredInitStartup();
    TestLiveInitBusAutoRouting();
    TestBidirectionalVolumeSync();
    TestListenerRelative3DAndDynamicDspAndConfigSave();
    TestMultiBusMixerAndContextTransitions();
    std::cout << "[PASS] Stage 3 tests (Wwise ABI layout, FNV-1-32, BKHD+HIRC builder, listener binding, EdmpEngine routing & fail-open)\n";
    return 0;
}
