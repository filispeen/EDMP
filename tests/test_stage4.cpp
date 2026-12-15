#include "ipc_control_server.h"

#include <cassert>
#include <iostream>
#include <string>

namespace {

void TestValidNowPlayingAndStateChanged() {
    edmp::IpcControlServer server;
    int cb_calls = 0;
    server.Start([&](const edmp::TrackMetadata& meta) {
        ++cb_calls;
        if (cb_calls == 1) {
            assert(meta.title == "Blue Danube");
            assert(meta.artist == "Johann Strauss II");
            assert(meta.album == "Frontier Classics");
            assert(meta.duration_ms == 594000u);
            assert(meta.position_ms == 12345u);
            assert(meta.state == edmp::PlaybackState::Playing);
        } else if (cb_calls == 2) {
            assert(meta.title == "Blue Danube");  // preserved across state_changed
            assert(meta.state == edmp::PlaybackState::Paused);
            assert(meta.position_ms == 45000u);
        }
    });

    // Extra unknown fields (e.g. accidental private fields) must be ignored cleanly
    const char* msg1 =
        R"({"type":"now_playing","title":"Blue Danube","artist":"Johann Strauss II","album":"Frontier Classics","duration_ms":594000,"position_ms":12345,"state":"playing","ignored_secret":"never_stored"})";
    assert(server.HandleIncomingLine(msg1));

    const char* msg2 = R"({"type":"state_changed","state":"paused","position_ms":45000})";
    assert(server.HandleIncomingLine(msg2));

    const auto latest = server.LatestMetadata();
    assert(latest.title == "Blue Danube");
    assert(latest.state == edmp::PlaybackState::Paused);
    assert(latest.position_ms == 45000u);
    server.Stop();
}

void TestMalformedAndOversizedRejection() {
    // Malformed JSON
    assert(!edmp::ParseControlMessageLine("").has_value());
    assert(!edmp::ParseControlMessageLine("not json").has_value());
    assert(!edmp::ParseControlMessageLine(R"({"type":"now_playing","title":"unterminated)").has_value());
    // Unknown message type
    assert(!edmp::ParseControlMessageLine(R"({"type":"unknown_msg"})").has_value());
    // Nested objects rejected
    assert(!edmp::ParseControlMessageLine(R"({"type":"now_playing","nested":{"a":1}})").has_value());

    // Oversized line (> 4096 bytes) rejected
    std::string huge = R"({"type":"now_playing","title":")";
    huge.append(edmp::ipc::kMaxControlLineBytes + 64u, 'A');
    huge += R"("})";
    assert(!edmp::ParseControlMessageLine(huge).has_value());
}

void TestCommandSerializationAndQueueCap() {
    edmp::ControlCommand c1{edmp::ControlCommandType::PlayPause, 0, 0.0f, {}};
    assert(edmp::SerializeControlCommand(c1) == "{\"cmd\":\"play_pause\"}\n");

    edmp::ControlCommand c2{edmp::ControlCommandType::SeekMs, 90500u, 0.0f, {}};
    assert(edmp::SerializeControlCommand(c2) == "{\"cmd\":\"seek_ms\",\"value\":90500}\n");

    edmp::ControlCommand c3{edmp::ControlCommandType::SetVolume, 0, 0.75f, {}};
    assert(edmp::SerializeControlCommand(c3) == "{\"cmd\":\"set_volume\",\"value\":0.750}\n");

    edmp::ControlCommand c4{edmp::ControlCommandType::StatusUpdate, 0, 0.0f, "cockpit"};
    assert(edmp::SerializeControlCommand(c4) == "{\"type\":\"edmp_status\",\"bus\":\"cockpit\"}\n");

    edmp::IpcControlServer server;
    for (int i = 0; i < 100; ++i) {
        server.EnqueueCommand(c1);
    }
    assert(server.PendingOutgoingCount() <= 64u);
}

}  // namespace

int main() {
    TestValidNowPlayingAndStateChanged();
    TestMalformedAndOversizedRejection();
    TestCommandSerializationAndQueueCap();
    std::cout << "[PASS] Stage 4 EDMP tests (JSON-lines control parser, oversized/malformed rejection, queue cap)\n";
    return 0;
}
