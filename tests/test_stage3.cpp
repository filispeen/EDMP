#include "edmp_engine.h"
#include "wwise_bank_builder.h"

#include "test_check.h"
#include <cstdint>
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
    edmp::wwise::AKRESULT next_load_bank_result = edmp::wwise::AK_Success;
    edmp::wwise::AkPlayingID next_playing_id = 100u;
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

edmp::wwise::AkPlayingID MockPlaySourcePlugin(edmp::wwise::AkUInt32, edmp::wwise::AkUInt32,
                                              edmp::wwise::AkGameObjectID) {
    ++g_mock.play_source_calls;
    return ++g_mock.next_playing_id;
}

edmp::wwise::AKRESULT MockStopSourcePlugin(edmp::wwise::AkUInt32, edmp::wwise::AkUInt32,
                                           edmp::wwise::AkPlayingID) {
    ++g_mock.stop_source_calls;
    return edmp::wwise::AK_Success;
}

edmp::wwise::AKRESULT MockLoadBankCopy(const void*, edmp::wwise::AkUInt32,
                                       edmp::wwise::AkBankID& out_id) {
    ++g_mock.load_bank_calls;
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
    return api;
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
    EDMP_CHECK(summary.hirc_object_count == 5u);
}

void TestEngineRoutingAndFailOpen() {
    g_mock = MockWwiseState{};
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

    // Case 2: Bank load succeeds -> routes to Music bus via LoadBankMemoryCopy + PostEvent
    g_mock.next_load_bank_result = edmp::wwise::AK_Success;
    EDMP_CHECK(engine.SetRoutingMode(edmp::RoutingMode::Music));
    EDMP_CHECK(engine.ActiveRoutingMode() == edmp::RoutingMode::Music);
    EDMP_CHECK(g_mock.stop_source_calls == 1);
    EDMP_CHECK(g_mock.post_event_calls == 1);
    EDMP_CHECK(engine.LoadedBankId() == 0xCAFEBABEu);

    // Clean teardown stops PlayingID, unloads bank, unregisters GameObject
    engine.Shutdown();
    EDMP_CHECK(g_mock.stop_playing_calls == 1);
    EDMP_CHECK(g_mock.unload_bank_calls == 1);
    EDMP_CHECK(g_mock.unregister_go_calls == 1);
    EDMP_CHECK(!engine.IsInitialized());
}

}  // namespace

int main() {
    TestFnv1MatchesPythonScript();
    TestSoundBankBuilder();
    TestEngineRoutingAndFailOpen();
    std::cout << "[PASS] Stage 3 tests (FNV-1-32, BKHD+HIRC builder, EdmpEngine routing & fail-open)\n";
    return 0;
}
