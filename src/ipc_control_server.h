#pragma once

#include "edmp/ipc_protocol.h"

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

namespace edmp {

enum class PlaybackState {
    Stopped,
    Playing,
    Paused,
};

[[nodiscard]] PlaybackState ParsePlaybackState(std::string_view s) noexcept;
[[nodiscard]] const char* PlaybackStateToString(PlaybackState state) noexcept;

// Public-only track metadata (Invariant 6: never holds tokens, cookies, auth headers, or private URLs).
struct TrackMetadata {
    std::string title;
    std::string artist;
    std::string album;
    std::uint64_t duration_ms = 0;
    std::uint64_t position_ms = 0;
    PlaybackState state = PlaybackState::Stopped;
    std::optional<float> volume;
};

enum class ControlCommandType {
    PlayPause,
    Next,
    Prev,
    SeekMs,
    SetVolume,
    StatusUpdate,
};

struct ControlCommand {
    ControlCommandType type = ControlCommandType::PlayPause;
    std::uint64_t seek_ms = 0;
    float volume = 1.0f;
    std::string active_bus;
};

struct ParsedControlMessage {
    std::string type;  // "now_playing" | "state_changed"
    TrackMetadata metadata;
};

// Parses a single JSON-line message from ytm-rs.
// Rejects lines > kMaxControlLineBytes or malformed JSON; only extracts allow-listed public metadata.
[[nodiscard]] std::optional<ParsedControlMessage> ParseControlMessageLine(
    std::string_view line);

// Serializes a ControlCommand into a newline-terminated JSON-line string.
[[nodiscard]] std::string SerializeControlCommand(const ControlCommand& cmd);

// Asynchronous Windows Named Pipe server (`\\.\pipe\EDMP_Control_v1`) running on a dedicated thread.
// Never blocks the Wwise audio thread or ImGui render thread.
class IpcControlServer {
public:
    using MetadataCallback = std::function<void(const TrackMetadata&)>;

    IpcControlServer() = default;
    ~IpcControlServer();

    IpcControlServer(const IpcControlServer&) = delete;
    IpcControlServer& operator=(const IpcControlServer&) = delete;

    bool Start(MetadataCallback on_metadata = nullptr);
    void Stop(bool process_terminating = false);

    // Enqueues an outgoing command to ytm-rs (thread-safe, non-blocking).
    void EnqueueCommand(const ControlCommand& cmd);

    // Feeds an incoming line directly (for unit tests and pipe worker).
    bool HandleIncomingLine(std::string_view line);

    [[nodiscard]] bool IsClientConnected() const noexcept {
        return client_connected_.load(std::memory_order_acquire);
    }
    [[nodiscard]] TrackMetadata LatestMetadata() const;
    void CopyLatestMetadata(TrackMetadata& out) const;
    [[nodiscard]] std::size_t PendingOutgoingCount() const;

private:
    void ServerLoop();
    std::optional<std::string> PopOutgoingLocked();

    mutable std::mutex state_mutex_;
    TrackMetadata latest_metadata_{};
    std::deque<std::string> outgoing_queue_;
    MetadataCallback on_metadata_;

    std::atomic<bool> running_{false};
    std::atomic<bool> client_connected_{false};
    void* stop_event_ = nullptr;
    void* wake_event_ = nullptr;
    std::thread worker_;
};

}  // namespace edmp
