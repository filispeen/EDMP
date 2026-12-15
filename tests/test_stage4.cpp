#include "ipc_control_server.h"

#include "test_check.h"
#include <iostream>
#include <string>

namespace {

void TestValidNowPlayingAndStateChanged() {
    edmp::IpcControlServer server;
    int cb_calls = 0;
    server.Start([&](const edmp::TrackMetadata& meta) {
        ++cb_calls;
        if (cb_calls == 1) {
            EDMP_CHECK(meta.title == "Blue Danube");
            EDMP_CHECK(meta.artist == "Johann Strauss II");
            EDMP_CHECK(meta.album == "Frontier Classics");
            EDMP_CHECK(meta.duration_ms == 594000u);
            EDMP_CHECK(meta.position_ms == 12345u);
            EDMP_CHECK(meta.state == edmp::PlaybackState::Playing);
        } else if (cb_calls == 2) {
            EDMP_CHECK(meta.title == "Blue Danube");  // preserved across state_changed
            EDMP_CHECK(meta.state == edmp::PlaybackState::Paused);
            EDMP_CHECK(meta.position_ms == 45000u);
        }
    });

    // Extra unknown fields (e.g. accidental private fields) must be ignored cleanly
    const char* msg1 =
        R"({"type":"now_playing","title":"Blue Danube","artist":"Johann Strauss II","album":"Frontier Classics","duration_ms":594000,"position_ms":12345,"state":"playing","ignored_secret":"never_stored"})";
    EDMP_CHECK(server.HandleIncomingLine(msg1));

    const char* msg2 = R"({"type":"state_changed","state":"paused","position_ms":45000})";
    EDMP_CHECK(server.HandleIncomingLine(msg2));

    const auto latest = server.LatestMetadata();
    EDMP_CHECK(latest.title == "Blue Danube");
    EDMP_CHECK(latest.state == edmp::PlaybackState::Paused);
    EDMP_CHECK(latest.position_ms == 45000u);
    server.Stop();
}

void TestMalformedAndOversizedRejection() {
    // Malformed JSON
    EDMP_CHECK(!edmp::ParseControlMessageLine("").has_value());
    EDMP_CHECK(!edmp::ParseControlMessageLine("not json").has_value());
    EDMP_CHECK(!edmp::ParseControlMessageLine(R"({"type":"now_playing","title":"unterminated)").has_value());
    // Unknown message type
    EDMP_CHECK(!edmp::ParseControlMessageLine(R"({"type":"unknown_msg"})").has_value());
    // Nested objects rejected
    EDMP_CHECK(!edmp::ParseControlMessageLine(R"({"type":"now_playing","nested":{"a":1}})").has_value());

    // Oversized line (> 4096 bytes) rejected
    std::string huge = R"({"type":"now_playing","title":")";
    huge.append(edmp::ipc::kMaxControlLineBytes + 64u, 'A');
    huge += R"("})";
    EDMP_CHECK(!edmp::ParseControlMessageLine(huge).has_value());
}

void TestCommandSerializationAndQueueCap() {
    edmp::ControlCommand c1{edmp::ControlCommandType::PlayPause, 0, 0.0f, {}};
    EDMP_CHECK(edmp::SerializeControlCommand(c1) == "{\"cmd\":\"play_pause\"}\n");

    edmp::ControlCommand c2{edmp::ControlCommandType::SeekMs, 90500u, 0.0f, {}};
    EDMP_CHECK(edmp::SerializeControlCommand(c2) == "{\"cmd\":\"seek_ms\",\"value\":90500}\n");

    edmp::ControlCommand c3{edmp::ControlCommandType::SetVolume, 0, 0.75f, {}};
    EDMP_CHECK(edmp::SerializeControlCommand(c3) == "{\"cmd\":\"set_volume\",\"value\":0.750}\n");

    edmp::ControlCommand c4{edmp::ControlCommandType::StatusUpdate, 0, 0.0f, "cockpit"};
    EDMP_CHECK(edmp::SerializeControlCommand(c4) == "{\"type\":\"edmp_status\",\"bus\":\"cockpit\"}\n");

    edmp::IpcControlServer server;
    for (int i = 0; i < 100; ++i) {
        server.EnqueueCommand(c1);
    }
    EDMP_CHECK(server.PendingOutgoingCount() <= 64u);
}

}  // namespace

int main() {
    TestValidNowPlayingAndStateChanged();
    TestMalformedAndOversizedRejection();
    TestCommandSerializationAndQueueCap();
    std::cout << "[PASS] Stage 4 EDMP tests (JSON-lines control parser, oversized/malformed rejection, queue cap)\n";
    return 0;
}
