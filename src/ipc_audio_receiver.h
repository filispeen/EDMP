#pragma once

#include "audio_ring_buffer.h"
#include "edmp/ipc_protocol.h"

#include <cstdint>

namespace edmp {

// Manages the Windows Shared Memory mapping (`Local\EDMP_AudioRing_v1`) on the EDMP side.
// Owned handle is released deterministically in Close() / destructor.
class IpcAudioReceiver {
public:
    IpcAudioReceiver() = default;
    ~IpcAudioReceiver();

    IpcAudioReceiver(const IpcAudioReceiver&) = delete;
    IpcAudioReceiver& operator=(const IpcAudioReceiver&) = delete;

    // Creates or opens the Shared Memory ring buffer (non-RT thread only).
    bool Open(std::uint32_t default_sample_rate = 48000u,
              std::uint32_t capacity_frames = ipc::kDefaultCapacityFrames);

    // Unmaps view and closes handle (non-RT thread only).
    void Close() noexcept;

    [[nodiscard]] bool IsOpen() const noexcept { return view_.IsValid(); }
    [[nodiscard]] SpscAudioRingView View() const noexcept { return view_; }

    // RT-safe producer liveness check using only atomic loads.
    [[nodiscard]] bool IsProducerAlive(std::uint64_t now_ms,
                                       std::uint32_t timeout_ms) const noexcept;

private:
    void* mapping_handle_ = nullptr;
    void* mapped_view_ = nullptr;
    SpscAudioRingView view_{};
};

}  // namespace edmp
