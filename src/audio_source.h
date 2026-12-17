#pragma once

#include "audio_ring_buffer.h"
#include "edmp/audio_ring_abi.h"

#include <cstdint>
#include <memory>

namespace edmp {

// Abstract audio ring source consumed by EdmpSourcePlugin (Wwise RT thread).
// All concrete sources expose an identical 192-byte AudioRingHeader + interleaved f32 buffer.
class IAudioSource {
public:
    virtual ~IAudioSource() = default;

    virtual bool Open(std::uint32_t default_sample_rate = 48000u,
                      std::uint32_t capacity_frames = ipc::kDefaultCapacityFrames) = 0;
    virtual void Close() noexcept = 0;

    [[nodiscard]] virtual bool IsOpen() const noexcept = 0;
    [[nodiscard]] virtual SpscAudioRingView View() const noexcept = 0;

    // Resets stream flags and advances stream_generation so Wwise flushes stale audio.
    // Must ONLY be called when no producer is actively writing to the ring.
    virtual void SignalStreamReset() noexcept = 0;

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

}  // namespace edmp
