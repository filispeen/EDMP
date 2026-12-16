#include "ipc_audio_receiver.h"
#include "ipc_control_server.h"

#include "test_check.h"
#include <atomic>
#include <chrono>
#include <cmath>
#include <iostream>
#include <limits>
#include <string>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#endif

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
        R"({"type":"now_playing","title":"Blue Danube","artist":"Johann Strauss II","album":"Frontier Classics","duration_ms":594000,"position_ms":12345,"state":"playing","volume":0.625,"ignored_secret":"never_stored"})";
    EDMP_CHECK(server.HandleIncomingLine(msg1));
    EDMP_CHECK(server.LatestMetadata().volume.has_value());
    EDMP_CHECK(std::fabs(*server.LatestMetadata().volume - 0.625f) < 1e-4f);

    // Omitting volume preserves the previously synchronized volume
    const char* msg2 = R"({"type":"state_changed","state":"paused","position_ms":45000})";
    EDMP_CHECK(server.HandleIncomingLine(msg2));
    EDMP_CHECK(server.LatestMetadata().volume.has_value());
    EDMP_CHECK(std::fabs(*server.LatestMetadata().volume - 0.625f) < 1e-4f);

    // state_changed with explicit integer or out-of-range volume updates & clamps to [0, 1]
    const char* msg3 = R"({"type":"state_changed","state":"playing","position_ms":46000,"volume":1})";
    EDMP_CHECK(server.HandleIncomingLine(msg3));
    EDMP_CHECK(server.LatestMetadata().volume.has_value());
    EDMP_CHECK(std::fabs(*server.LatestMetadata().volume - 1.0f) < 1e-4f);

    const char* msg4 = R"({"type":"state_changed","state":"paused","position_ms":45000,"volume":2.5})";
    EDMP_CHECK(server.HandleIncomingLine(msg4));
    EDMP_CHECK(server.LatestMetadata().volume.has_value());
    EDMP_CHECK(std::fabs(*server.LatestMetadata().volume - 1.0f) < 1e-4f);

    const char* msg5 = R"({"type":"state_changed","state":"paused","position_ms":45000,"volume":0.35})";
    EDMP_CHECK(server.HandleIncomingLine(msg5));

    const auto latest = server.LatestMetadata();
    EDMP_CHECK(latest.title == "Blue Danube");
    EDMP_CHECK(latest.state == edmp::PlaybackState::Paused);
    EDMP_CHECK(latest.position_ms == 45000u);
    EDMP_CHECK(latest.volume.has_value());
    EDMP_CHECK(std::fabs(*latest.volume - 0.35f) < 1e-4f);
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
    // Malformed negative / non-numeric primitives in unknown fields must be rejected
    EDMP_CHECK(!edmp::ParseControlMessageLine(R"({"type":"now_playing","extra":-abc})").has_value());
    EDMP_CHECK(!edmp::ParseControlMessageLine(R"({"type":"now_playing","extra":-})").has_value());
    EDMP_CHECK(!edmp::ParseControlMessageLine(R"({"type":"now_playing","extra":--5})").has_value());
    // Valid negative number in unknown field is skipped cleanly
    EDMP_CHECK(edmp::ParseControlMessageLine(R"({"type":"now_playing","extra":-42.5,"title":"OK"})").has_value());
    // Negative volume is safely ignored as a negative primitive without corrupting metadata
    const auto neg_vol = edmp::ParseControlMessageLine(R"({"type":"state_changed","state":"playing","volume":-0.5})");
    EDMP_CHECK(neg_vol.has_value());
    EDMP_CHECK(!neg_vol->metadata.volume.has_value());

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

    // Non-finite volume values must never emit "nan" or "inf" into JSON
    edmp::ControlCommand c_nan{edmp::ControlCommandType::SetVolume, 0,
                               std::numeric_limits<float>::quiet_NaN(), {}};
    EDMP_CHECK(edmp::SerializeControlCommand(c_nan) == "{\"cmd\":\"set_volume\",\"value\":0.000}\n");

    edmp::ControlCommand c_inf{edmp::ControlCommandType::SetVolume, 0,
                               std::numeric_limits<float>::infinity(), {}};
    EDMP_CHECK(edmp::SerializeControlCommand(c_inf) == "{\"cmd\":\"set_volume\",\"value\":0.000}\n");

    edmp::ControlCommand c_hi{edmp::ControlCommandType::SetVolume, 0, 2.5f, {}};
    EDMP_CHECK(edmp::SerializeControlCommand(c_hi) == "{\"cmd\":\"set_volume\",\"value\":1.000}\n");

    edmp::ControlCommand c4{edmp::ControlCommandType::StatusUpdate, 0, 0.0f, "cockpit"};
    EDMP_CHECK(edmp::SerializeControlCommand(c4) == "{\"type\":\"edmp_status\",\"bus\":\"cockpit\"}\n");

    edmp::IpcControlServer server;
    for (int i = 0; i < 100; ++i) {
        server.EnqueueCommand(c1);
    }
    EDMP_CHECK(server.PendingOutgoingCount() <= 64u);
}

void TestAudioReceiverValidationAndLifecycle() {
    edmp::IpcAudioReceiver rx;
    // Reject non-power-of-two, zero, and oversized capacity
    EDMP_CHECK(!rx.Open(48000u, 0u));
    EDMP_CHECK(!rx.Open(48000u, 3000u));
    EDMP_CHECK(!rx.Open(48000u, 1u << 22));
    EDMP_CHECK(!rx.IsOpen());

    // Reject invalid sample rates
    EDMP_CHECK(!rx.Open(0u, 1024u));
    EDMP_CHECK(!rx.Open(1000u, 1024u));
    EDMP_CHECK(!rx.Open(1000000u, 1024u));
    EDMP_CHECK(!rx.IsOpen());

#ifdef _WIN32
    // Valid parameters succeed on Windows Named SHM
    EDMP_CHECK(rx.Open(48000u, 1024u));
    EDMP_CHECK(rx.IsOpen());
    EDMP_CHECK(rx.View().IsValid());
    EDMP_CHECK(rx.View().CapacityFrames() == 1024u);
    EDMP_CHECK(rx.View().Header()->sample_rate == 48000u);
    rx.Close();
    EDMP_CHECK(!rx.IsOpen());
#endif
}

void TestControlServerConcurrentEnqueueAndStop() {
    edmp::IpcControlServer server;
    std::atomic<int> cb_count{0};
    EDMP_CHECK(server.Start([&](const edmp::TrackMetadata&) {
        cb_count.fetch_add(1, std::memory_order_relaxed);
    }));

    std::atomic<bool> stop_flag{false};
    std::thread producer([&]() {
        for (int i = 0; i < 200 && !stop_flag.load(std::memory_order_acquire); ++i) {
            server.EnqueueCommand({edmp::ControlCommandType::PlayPause, 0, 0.0f, {}});
            std::this_thread::yield();
        }
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    server.Stop(false);
    stop_flag.store(true, std::memory_order_release);
    producer.join();

    // After Stop(), callback must be cleared so late lines do not invoke dangling closures
    const int before = cb_count.load(std::memory_order_acquire);
    EDMP_CHECK(server.HandleIncomingLine(R"({"type":"state_changed","state":"paused","position_ms":100})"));
    EDMP_CHECK(cb_count.load(std::memory_order_acquire) == before);

    // Calling Stop(true) when already stopped must be a safe no-op
    server.Stop(true);
}

void TestNamedPipeLowLatencyRoundtrip() {
#ifdef _WIN32
    edmp::IpcControlServer server;
    std::atomic<bool> got_metadata{false};
    EDMP_CHECK(server.Start([&](const edmp::TrackMetadata& meta) {
        if (meta.title == "Instant") {
            got_metadata.store(true, std::memory_order_release);
        }
    }));

    HANDLE client = INVALID_HANDLE_VALUE;
    for (int i = 0; i < 40; ++i) {
        ::WaitNamedPipeW(edmp::ipc::kControlPipeNameW, 25);
        client = ::CreateFileW(edmp::ipc::kControlPipeNameW, GENERIC_READ | GENERIC_WRITE, 0,
                               nullptr, OPEN_EXISTING, 0, nullptr);
        if (client != INVALID_HANDLE_VALUE) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EDMP_CHECK(client != INVALID_HANDLE_VALUE);

    for (int i = 0; i < 40 && !server.IsClientConnected(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EDMP_CHECK(server.IsClientConnected());

    // Measure outgoing command wakeup latency while ServerLoop is idle on read
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const auto t0 = std::chrono::steady_clock::now();
    server.EnqueueCommand({edmp::ControlCommandType::PlayPause, 0, 0.0f, {}});

    char buf[128]{};
    DWORD bytes_read = 0;
    EDMP_CHECK(::ReadFile(client, buf, sizeof(buf) - 1, &bytes_read, nullptr));
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
            .count();
    EDMP_CHECK(std::string(buf, bytes_read) == "{\"cmd\":\"play_pause\"}\n");
    EDMP_CHECK(elapsed_ms < 250);

    // Verify full-duplex incoming metadata while server waits on overlapped read
    const char* incoming =
        "{\"type\":\"now_playing\",\"title\":\"Instant\",\"artist\":\"Test\",\"album\":\"\","
        "\"duration_ms\":1000,\"position_ms\":50,\"state\":\"playing\"}\n";
    DWORD bytes_written = 0;
    EDMP_CHECK(::WriteFile(client, incoming, static_cast<DWORD>(std::strlen(incoming)),
                           &bytes_written, nullptr));
    for (int i = 0; i < 40 && !got_metadata.load(std::memory_order_acquire); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EDMP_CHECK(got_metadata.load(std::memory_order_acquire));
    EDMP_CHECK(server.LatestMetadata().title == "Instant");

    ::CloseHandle(client);
    server.Stop();
#endif
}

}  // namespace

int main() {
    TestValidNowPlayingAndStateChanged();
    TestMalformedAndOversizedRejection();
    TestCommandSerializationAndQueueCap();
    TestAudioReceiverValidationAndLifecycle();
    TestControlServerConcurrentEnqueueAndStop();
    TestNamedPipeLowLatencyRoundtrip();
    std::cout << "[PASS] Stage 4 EDMP tests (JSON-lines control parser, oversized/malformed rejection, queue cap, SHM bounds, concurrent stop, Named Pipe roundtrip)\n";
    return 0;
}
