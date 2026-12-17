#include "source_auditor.h"
#include "test_check.h"

#include <cmath>
#include <cstdint>
#include <iostream>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace {

struct MockWwiseState {
    std::map<std::pair<edmp::wwise::AkGameObjectID, edmp::wwise::AkGameObjectID>, float> volumes;
    std::map<edmp::wwise::AkGameObjectID, edmp::wwise::AkTransform> single_pos;
    struct MultiPosCall {
        std::vector<edmp::wwise::AkTransform> positions;
        edmp::wwise::MultiPositionType type = edmp::wwise::MultiPositionType_SingleSource;
    };
    std::map<edmp::wwise::AkGameObjectID, MultiPosCall> multi_pos;
    std::vector<edmp::wwise::AkPlayingID> stopped_playing_ids;
    std::vector<std::string> log_lines;
    edmp::wwise::AkPlayingID next_playing_id = 700u;
    int set_vol_calls = 0;
    int set_pos_calls = 0;
    int set_multi_pos_calls = 0;
};

MockWwiseState* g_mock = nullptr;

edmp::wwise::AKRESULT MockSetOutputBusVolume(edmp::wwise::AkGameObjectID emitter,
                                             edmp::wwise::AkGameObjectID listener,
                                             edmp::wwise::AkReal32 vol) {
    ++g_mock->set_vol_calls;
    g_mock->volumes[{emitter, listener}] = vol;
    return edmp::wwise::AK_Success;
}

edmp::wwise::AKRESULT MockSetPosition(edmp::wwise::AkGameObjectID go,
                                      const edmp::wwise::AkTransform& tf) {
    ++g_mock->set_pos_calls;
    g_mock->single_pos[go] = tf;
    return edmp::wwise::AK_Success;
}

edmp::wwise::AKRESULT MockSetMultiplePositions(edmp::wwise::AkGameObjectID go,
                                               const edmp::wwise::AkTransform* positions,
                                               edmp::wwise::AkUInt16 count,
                                               edmp::wwise::MultiPositionType type) {
    ++g_mock->set_multi_pos_calls;
    MockWwiseState::MultiPosCall call{};
    call.type = type;
    call.positions.assign(positions, positions + count);
    g_mock->multi_pos[go] = std::move(call);
    return edmp::wwise::AK_Success;
}

edmp::wwise::AkPlayingID MockPostEventById(edmp::wwise::AkUniqueID /*event_id*/,
                                           edmp::wwise::AkGameObjectID /*go*/,
                                           edmp::wwise::AkUInt32 /*flags*/,
                                           edmp::wwise::AkCallbackFunc /*cb*/, void* /*cookie*/,
                                           edmp::wwise::AkUInt32 /*ext_count*/,
                                           edmp::wwise::AkExternalSourceInfo* /*ext*/,
                                           edmp::wwise::AkPlayingID /*pid*/) {
    return g_mock->next_playing_id++;
}

void MockStopPlayingId(edmp::wwise::AkPlayingID pid, edmp::wwise::AkTimeMs /*dur*/,
                       edmp::wwise::AkCurveInterpolation /*curve*/) {
    g_mock->stopped_playing_ids.push_back(pid);
}

void MockLogLine(const std::string& line) { g_mock->log_lines.push_back(line); }

edmp::AuditorWwiseOps MakeMockOps() {
    edmp::AuditorWwiseOps ops{};
    ops.set_output_bus_volume = &MockSetOutputBusVolume;
    ops.set_position = &MockSetPosition;
    ops.set_multiple_positions = &MockSetMultiplePositions;
    ops.post_event_by_id = &MockPostEventById;
    ops.stop_playing_id = &MockStopPlayingId;
    ops.log_line = &MockLogLine;
    return ops;
}

bool Approx(float a, float b, float eps = 1e-3f) { return std::fabs(a - b) <= eps; }

void TestSoloMultiListenerAndGameOverwriteProtection() {
    MockWwiseState mock{};
    g_mock = &mock;

    edmp::SourceAuditor auditor(MakeMockOps());
    constexpr edmp::wwise::AkGameObjectID kLis1 = 0x1ULL;
    constexpr edmp::wwise::AkGameObjectID kLis2 = 0x2ULL;
    constexpr edmp::wwise::AkGameObjectID kGoA = 0x2167AEA0080ULL;
    constexpr edmp::wwise::AkGameObjectID kGoB = 0x2167AEA0540ULL;
    constexpr edmp::wwise::AkGameObjectID kGoC = 0x2167AEA0A00ULL;
    constexpr edmp::wwise::AkGameObjectID kEdmpOwn = 0x45444D5000000001ULL;

    const edmp::wwise::AkGameObjectID def_lis[2] = {kLis1, kLis2};
    auditor.Registry().OnSetDefaultListeners(def_lis, 2u);
    auditor.Registry().OnRegisterGameObj(kGoA, "bar_jukebox", 100u);
    auditor.Registry().OnRegisterGameObj(kGoB, "pa_speaker", 100u);
    auditor.Registry().OnRegisterGameObj(kGoC, "npc_chatter", 100u);
    auditor.Registry().OnRegisterGameObj(kEdmpOwn, "edmp_music", 100u);

    // EDMP own GameObject must never be registered
    EDMP_CHECK(auditor.Registry().Size() == 3u);

    // Per-(emitter, listener) initial volumes
    EDMP_CHECK(Approx(auditor.InterceptOutputBusVolume(kGoA, kLis1, 0.80f, 110u), 0.80f));
    EDMP_CHECK(Approx(auditor.InterceptOutputBusVolume(kGoA, kLis2, 0.40f, 110u), 0.40f));
    EDMP_CHECK(Approx(auditor.InterceptOutputBusVolume(kGoB, kLis1, 0.65f, 110u), 0.65f));
    EDMP_CHECK(Approx(auditor.InterceptOutputBusVolume(kGoB, kLis2, 0.30f, 110u), 0.30f));
    EDMP_CHECK(Approx(auditor.InterceptOutputBusVolume(kGoC, kLis1, 0.50f, 110u), 0.50f));
    EDMP_CHECK(Approx(auditor.InterceptOutputBusVolume(kGoC, kLis2, 0.25f, 110u), 0.25f));

    // Solo kGoA -> B and C muted across BOTH listeners, A keeps its per-listener volumes
    EDMP_CHECK(auditor.ToggleSolo(kGoA, 200u));
    EDMP_CHECK(Approx(mock.volumes[{kGoA, kLis1}], 0.80f));
    EDMP_CHECK(Approx(mock.volumes[{kGoA, kLis2}], 0.40f));
    EDMP_CHECK(Approx(mock.volumes[{kGoB, kLis1}], 0.0f));
    EDMP_CHECK(Approx(mock.volumes[{kGoB, kLis2}], 0.0f));
    EDMP_CHECK(Approx(mock.volumes[{kGoC, kLis1}], 0.0f));
    EDMP_CHECK(Approx(mock.volumes[{kGoC, kLis2}], 0.0f));
    // EDMP own object must never be touched
    EDMP_CHECK(mock.volumes.find({kEdmpOwn, kLis1}) == mock.volumes.end());
    EDMP_CHECK(Approx(auditor.InterceptOutputBusVolume(kEdmpOwn, kLis1, 0.90f, 210u), 0.90f));

    // Game attempts to unmute kGoB on kLis1 to 0.95f during active Solo ->
    // interceptor caches 0.95f but forwards 0.0f!
    EDMP_CHECK(Approx(auditor.InterceptOutputBusVolume(kGoB, kLis1, 0.95f, 250u), 0.0f));

    // ResetAll restores exact per-(emitter, listener) cached volumes, including updated 0.95f!
    auditor.ResetAll();
    EDMP_CHECK(!auditor.HasActiveOverrides());
    EDMP_CHECK(Approx(mock.volumes[{kGoA, kLis1}], 0.80f));
    EDMP_CHECK(Approx(mock.volumes[{kGoA, kLis2}], 0.40f));
    EDMP_CHECK(Approx(mock.volumes[{kGoB, kLis1}], 0.95f));
    EDMP_CHECK(Approx(mock.volumes[{kGoB, kLis2}], 0.30f));
    EDMP_CHECK(Approx(mock.volumes[{kGoC, kLis1}], 0.50f));
    EDMP_CHECK(Approx(mock.volumes[{kGoC, kLis2}], 0.25f));
}

void TestBringToListenerSingleAndMultiPos() {
    MockWwiseState mock{};
    g_mock = &mock;

    edmp::SourceAuditor auditor(MakeMockOps());
    constexpr edmp::wwise::AkGameObjectID kLis = 0x1ULL;
    constexpr edmp::wwise::AkGameObjectID kSingle = 0x2167AEA0080ULL;
    constexpr edmp::wwise::AkGameObjectID kMulti = 0x2167AEA0540ULL;

    edmp::wwise::AkTransform lis_tf{};
    lis_tf.position = {10.0f, 2.0f, 5.0f};
    lis_tf.orientationFront = {0.0f, 0.0f, 1.0f};
    lis_tf.orientationTop = {0.0f, 1.0f, 0.0f};
    auditor.Registry().OnListenerTransform(kLis, lis_tf, 100u);

    edmp::wwise::AkTransform single_orig{};
    single_orig.position = {20.0f, 2.0f, 30.0f};
    auditor.Registry().OnSetPosition(kSingle, single_orig, 110u);

    edmp::wwise::AkTransform multi_orig[3]{};
    multi_orig[0].position = {12.0f, 3.0f, 8.0f};
    multi_orig[1].position = {18.0f, 3.0f, 12.0f};
    multi_orig[2].position = {25.0f, 3.0f, 15.0f};
    auditor.Registry().OnSetMultiplePositions(kMulti, multi_orig, 3u,
                                              edmp::wwise::MultiPositionType_MultiSources, 110u);

    // Bring kSingle -> moved to listener.pos + front * 1.5f = (10, 2, 6.5)
    EDMP_CHECK(auditor.BringToListener(kSingle, 200u));
    EDMP_CHECK(Approx(mock.single_pos[kSingle].position.X, 10.0f));
    EDMP_CHECK(Approx(mock.single_pos[kSingle].position.Y, 2.0f));
    EDMP_CHECK(Approx(mock.single_pos[kSingle].position.Z, 6.5f));

    // Switch Bring target kSingle -> kMulti: kSingle must be restored to (20, 2, 30), kMulti brought to (10, 2, 6.5)
    EDMP_CHECK(auditor.BringToListener(kMulti, 300u));
    EDMP_CHECK(Approx(mock.single_pos[kSingle].position.X, 20.0f));
    EDMP_CHECK(Approx(mock.single_pos[kSingle].position.Z, 30.0f));
    EDMP_CHECK(Approx(mock.single_pos[kMulti].position.X, 10.0f));
    EDMP_CHECK(Approx(mock.single_pos[kMulti].position.Z, 6.5f));

    // ResetAll restores kMulti via SetMultiplePositions with all 3 original transforms and MultiSources type!
    auditor.ResetAll();
    EDMP_CHECK(mock.multi_pos.find(kMulti) != mock.multi_pos.end());
    EDMP_CHECK(mock.multi_pos[kMulti].positions.size() == 3u);
    EDMP_CHECK(mock.multi_pos[kMulti].type == edmp::wwise::MultiPositionType_MultiSources);
    EDMP_CHECK(Approx(mock.multi_pos[kMulti].positions[0].position.X, 12.0f));
    EDMP_CHECK(Approx(mock.multi_pos[kMulti].positions[2].position.X, 25.0f));
}

void TestPoolSlotReuseAndUnregisterAll() {
    MockWwiseState mock{};
    g_mock = &mock;

    edmp::SourceAuditor auditor(MakeMockOps());
    constexpr edmp::wwise::AkGameObjectID kLis = 0x1ULL;
    constexpr edmp::wwise::AkGameObjectID kSlot = 0x2167AEA0080ULL;
    constexpr edmp::wwise::AkGameObjectID kOther = 0x2167AEA0540ULL;

    auditor.Registry().OnSetDefaultListeners(&kLis, 1u);
    auditor.Registry().OnRegisterGameObj(kSlot, "old_cockpit_obj", 100u);
    auditor.Registry().OnRegisterGameObj(kOther, "ambient", 100u);
    (void)auditor.InterceptOutputBusVolume(kOther, kLis, 0.75f, 105u);

    // Solo kSlot, then unregister kSlot (0x4c0 slot freed) -> Solo cleared & kOther restored!
    EDMP_CHECK(auditor.ToggleSolo(kSlot, 200u));
    EDMP_CHECK(Approx(mock.volumes[{kOther, kLis}], 0.0f));

    auditor.OnUnregisterGameObj(kSlot);
    EDMP_CHECK(!auditor.HasActiveOverrides());
    EDMP_CHECK(Approx(mock.volumes[{kOther, kLis}], 0.75f));

    // Re-register the same 0x4c0 slot -> Solo must NOT leak onto the new object
    auditor.Registry().OnRegisterGameObj(kSlot, "new_concourse_obj", 300u);
    EDMP_CHECK(!auditor.HasActiveOverrides());
    EDMP_CHECK(Approx(auditor.InterceptOutputBusVolume(kOther, kLis, 0.75f, 310u), 0.75f));

    // UnregisterAllGameObj resets registry and auditor cleanly
    EDMP_CHECK(auditor.ToggleMute(kSlot, 320u));
    EDMP_CHECK(auditor.HasActiveOverrides());
    auditor.OnUnregisterAllGameObj();
    EDMP_CHECK(auditor.Registry().Size() == 0u);
    EDMP_CHECK(!auditor.HasActiveOverrides());
}

void TestWatchdogAndPingAutoStopAndSnapshot() {
    MockWwiseState mock{};
    g_mock = &mock;

    edmp::SourceAuditor auditor(MakeMockOps());
    constexpr edmp::wwise::AkGameObjectID kLis = 0x1ULL;
    constexpr edmp::wwise::AkGameObjectID kGo = 0x2167AEA0080ULL;

    auditor.Registry().OnSetDefaultListeners(&kLis, 1u);
    edmp::wwise::AkTransform lis_tf{};
    lis_tf.position = {1.0f, 2.0f, 3.0f};
    lis_tf.orientationFront = {0.0f, 0.0f, 1.0f};
    lis_tf.orientationTop = {0.0f, 1.0f, 0.0f};
    auditor.Registry().OnListenerTransform(kLis, lis_tf, 1000u);

    auditor.Registry().OnRegisterGameObj(kGo, "bar_speaker", 1000u);
    auditor.Registry().OnPostEvent(kGo, 0xDEADBEEFu, 1000u);
    edmp::wwise::AkTransform go_tf{};
    go_tf.position = {1.0f, 2.0f, 5.0f};
    auditor.Registry().OnSetPosition(kGo, go_tf, 1000u);

    // 1. Ping starts at t=1000, auto-stops at t=6000 (5s)
    EDMP_CHECK(auditor.Ping(kGo, 0xDEADBEEFu, 1000u));
    auditor.TickWatchdog(5999u, true);
    EDMP_CHECK(mock.stopped_playing_ids.empty());
    auditor.TickWatchdog(6000u, true);
    EDMP_CHECK(mock.stopped_playing_ids.size() == 1u);
    EDMP_CHECK(mock.stopped_playing_ids[0] == 700u);

    // 2. Watchdog 60s timeout triggers ResetAll even while overlay_visible == true
    EDMP_CHECK(auditor.ToggleMute(kGo, 10000u));
    EDMP_CHECK(auditor.HasActiveOverrides());
    auditor.TickWatchdog(69999u, true);
    EDMP_CHECK(auditor.HasActiveOverrides());
    auditor.TickWatchdog(70000u, true);
    EDMP_CHECK(!auditor.HasActiveOverrides());
    EDMP_CHECK(Approx(mock.volumes[{kGo, kLis}], 1.0f));

    // 3. Overlay close (F5 -> overlay_visible == false) triggers immediate ResetAll
    EDMP_CHECK(auditor.ToggleMute(kGo, 80000u));
    EDMP_CHECK(auditor.HasActiveOverrides());
    auditor.TickWatchdog(80100u, false);
    EDMP_CHECK(!auditor.HasActiveOverrides());

    // 4. Spatial snapshot dump logs header + emitter line
    const std::size_t dumped = auditor.DumpSpatialSnapshotToLog("bar_test", "On Foot", 90000u);
    EDMP_CHECK(dumped == 1u);
    EDMP_CHECK(mock.log_lines.size() == 2u);
    EDMP_CHECK(mock.log_lines[0].find("SPATIAL_SNAPSHOT") != std::string::npos);
    EDMP_CHECK(mock.log_lines[1].find("deadbeef") != std::string::npos);
}

}  // namespace

int main() {
    TestSoloMultiListenerAndGameOverwriteProtection();
    TestBringToListenerSingleAndMultiPos();
    TestPoolSlotReuseAndUnregisterAll();
    TestWatchdogAndPingAutoStopAndSnapshot();
    std::cout << "[PASS] source_auditor\n";
    return 0;
}
