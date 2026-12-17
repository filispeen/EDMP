#pragma once

#include "audio_ring_buffer.h"
#include "edmp/ipc_protocol.h"
#include "ipc_audio_receiver.h"

#include <cstdint>
#include <memory>

namespace edmp {

// Abstract audio ring source consumed by EdmpSourcePlugin::Execute() via AudioEngineSharedState.
class IAudioSource {
public:
    virtual ~IAudioSource() = default;

    // Initializes the SPSC ring buffer (in-process heap or legacy SHM). Non-RT thread only.
    virtual bool Open(std::uint32_t default_sample_rate = 48000u,
                      std::uint32_t capacity_frames = ipc::kDefaultCapacityFrames) = 0;

    // Releases ring resources. MUST be called only after draining active_ring_readers.
    virtual void Close() noexcept = 0;

    [[nodiscard]] virtual bool IsOpen() const noexcept = 0;
    [[nodiscard]] virtual SpscAudioRingView View() const noexcept = 0;

    // Called AFTER producer is stopped (detach_ring):
    // 1) clears flags = 0 (clears both kAudioFlagActive and kAudioFlagPaused);
    // 2) zeroes producer_heartbeat_ms = 0;
    // 3) increments stream_generation (release).
    virtual void SignalStreamReset() noexcept = 0;

    // RT-safe producer liveness check (atomic loads only).
    [[nodiscard]] virtual bool IsProducerAlive(std::uint64_t now_ms,
                                               std::uint32_t timeout_ms) const noexcept = 0;
};

// Heap-backed in-process SPSC audio ring for embedded Rust/C++ providers.
class InProcessAudioSource final : public IAudioSource {
public:
    InProcessAudioSource() = default;
    ~InProcessAudioSource() override = default;

    InProcessAudioSource(const InProcessAudioSource&) = delete;
    InProcessAudioSource& operator=(const InProcessAudioSource&) = delete;

    bool Open(std::uint32_t default_sample_rate = 48000u,
              std::uint32_t capacity_frames = ipc::kDefaultCapacityFrames) override;
    void Close() noexcept override;

    [[nodiscard]] bool IsOpen() const noexcept override;
    [[nodiscard]] SpscAudioRingView View() const noexcept override;
    void SignalStreamReset() noexcept override;
    [[nodiscard]] bool IsProducerAlive(std::uint64_t now_ms,
                                       std::uint32_t timeout_ms) const noexcept override;

private:
    std::unique_ptr<OwnedSpscAudioRing> ring_;
};

// Transitional adapter wrapping legacy Windows Shared Memory IpcAudioReceiver (Phase 5.1-5.2).
class IpcAudioSourceAdapter final : public IAudioSource {
public:
    IpcAudioSourceAdapter() = default;
    ~IpcAudioSourceAdapter() override { Close(); }

    IpcAudioSourceAdapter(const IpcAudioSourceAdapter&) = delete;
    IpcAudioSourceAdapter& operator=(const IpcAudioSourceAdapter&) = delete;

    bool Open(std::uint32_t default_sample_rate = 48000u,
              std::uint32_t capacity_frames = ipc::kDefaultCapacityFrames) override;
    void Close() noexcept override;

    [[nodiscard]] bool IsOpen() const noexcept override;
    [[nodiscard]] SpscAudioRingView View() const noexcept override;
    void SignalStreamReset() noexcept override;
    [[nodiscard]] bool IsProducerAlive(std::uint64_t now_ms,
                                       std::uint32_t timeout_ms) const noexcept override;

    [[nodiscard]] IpcAudioReceiver& Receiver() noexcept { return receiver_; }
    [[nodiscard]] const IpcAudioReceiver& Receiver() const noexcept { return receiver_; }

private:
    IpcAudioReceiver receiver_{};
};

}  // namespace edmp
