#include "audio_source.h"

#include <atomic>

namespace edmp {

namespace {

bool IsValidRingParams(std::uint32_t sample_rate, std::uint32_t capacity_frames) noexcept {
    if (capacity_frames == 0u || (capacity_frames & (capacity_frames - 1u)) != 0u ||
        capacity_frames > (1u << 20u)) {
        return false;
    }
    if (sample_rate < 8000u || sample_rate > 384000u) {
        return false;
    }
    return true;
}

bool CheckRingProducerAlive(const SpscAudioRingView& view, std::uint64_t now_ms,
                            std::uint32_t timeout_ms) noexcept {
    if (!view.IsValid()) {
        return false;
    }
    const auto* hdr = view.Header();
    const std::uint32_t flags = hdr->flags.load(std::memory_order_acquire);
    if ((flags & ipc::kAudioFlagActive) == 0u || (flags & ipc::kAudioFlagPaused) != 0u) {
        return false;
    }
    const std::uint64_t last_hb = hdr->producer_heartbeat_ms.load(std::memory_order_acquire);
    if (last_hb == 0u) {
        return false;
    }
    if (now_ms <= last_hb) {
        return true;
    }
    return (now_ms - last_hb) <= timeout_ms;
}

void ResetRingHeaderStream(const SpscAudioRingView& view) noexcept {
    if (!view.IsValid()) {
        return;
    }
    auto* hdr = view.Header();
    hdr->flags.store(0u, std::memory_order_release);
    hdr->producer_heartbeat_ms.store(0u, std::memory_order_release);
    hdr->stream_generation.fetch_add(1u, std::memory_order_release);
}

}  // namespace

bool InProcessAudioSource::Open(std::uint32_t default_sample_rate, std::uint32_t capacity_frames) {
    Close();
    if (!IsValidRingParams(default_sample_rate, capacity_frames)) {
        return false;
    }
    ring_ = std::make_unique<OwnedSpscAudioRing>(default_sample_rate, capacity_frames);
    return ring_ && ring_->View().IsValid();
}

void InProcessAudioSource::Close() noexcept { ring_.reset(); }

bool InProcessAudioSource::IsOpen() const noexcept { return ring_ != nullptr && ring_->View().IsValid(); }

SpscAudioRingView InProcessAudioSource::View() const noexcept {
    return ring_ ? ring_->View() : SpscAudioRingView{};
}

void InProcessAudioSource::SignalStreamReset() noexcept { ResetRingHeaderStream(View()); }

bool InProcessAudioSource::IsProducerAlive(std::uint64_t now_ms,
                                           std::uint32_t timeout_ms) const noexcept {
    return CheckRingProducerAlive(View(), now_ms, timeout_ms);
}

bool IpcAudioSourceAdapter::Open(std::uint32_t default_sample_rate, std::uint32_t capacity_frames) {
    return receiver_.Open(default_sample_rate, capacity_frames);
}

void IpcAudioSourceAdapter::Close() noexcept { receiver_.Close(); }

bool IpcAudioSourceAdapter::IsOpen() const noexcept { return receiver_.IsOpen(); }

SpscAudioRingView IpcAudioSourceAdapter::View() const noexcept { return receiver_.View(); }

void IpcAudioSourceAdapter::SignalStreamReset() noexcept { ResetRingHeaderStream(receiver_.View()); }

bool IpcAudioSourceAdapter::IsProducerAlive(std::uint64_t now_ms,
                                            std::uint32_t timeout_ms) const noexcept {
    return receiver_.IsProducerAlive(now_ms, timeout_ms);
}

}  // namespace edmp
