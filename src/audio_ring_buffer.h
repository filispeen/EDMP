#pragma once

#include "edmp/audio_ring_abi.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <vector>

namespace edmp {

// Lock-free SPSC stereo float32 ring buffer view over Shared Memory or local storage.
// Consumer methods are strictly real-time safe: zero allocations, zero locks, zero syscalls.
class SpscAudioRingView {
public:
    SpscAudioRingView() = default;

    SpscAudioRingView(ipc::AudioRingHeader* header, float* samples) noexcept
        : header_(header), samples_(samples) {}

    [[nodiscard]] bool IsValid() const noexcept {
        return header_ != nullptr && samples_ != nullptr &&
               header_->magic == ipc::kAudioRingMagic &&
               header_->version == ipc::kAudioRingVersion &&
               header_->channels == ipc::kDefaultChannels && header_->capacity_frames > 0 &&
               (header_->capacity_frames & (header_->capacity_frames - 1u)) == 0u;
    }

    static void InitializeHeader(ipc::AudioRingHeader* hdr,
                                 std::uint32_t sample_rate = 48000u,
                                 std::uint32_t capacity_frames = ipc::kDefaultCapacityFrames) noexcept {
        if (!hdr) {
            return;
        }
        std::memset(static_cast<void*>(hdr), 0, sizeof(ipc::AudioRingHeader));
        hdr->magic = ipc::kAudioRingMagic;
        hdr->version = ipc::kAudioRingVersion;
        hdr->sample_rate = sample_rate;
        hdr->channels = ipc::kDefaultChannels;
        hdr->capacity_frames = capacity_frames;
        hdr->flags.store(0u, std::memory_order_relaxed);
        hdr->write_pos.store(0u, std::memory_order_relaxed);
        hdr->producer_heartbeat_ms.store(0u, std::memory_order_relaxed);
        hdr->stream_generation.store(0u, std::memory_order_relaxed);
        hdr->producer_sample_rate.store(sample_rate, std::memory_order_relaxed);
        hdr->read_pos.store(0u, std::memory_order_relaxed);
        hdr->underrun_count.store(0u, std::memory_order_relaxed);
        hdr->overrun_count.store(0u, std::memory_order_relaxed);
    }

    [[nodiscard]] std::uint32_t CapacityFrames() const noexcept {
        return IsValid() ? header_->capacity_frames : 0u;
    }

    [[nodiscard]] std::uint32_t AvailableToRead() const noexcept {
        if (!IsValid()) {
            return 0u;
        }
        const std::uint64_t w = header_->write_pos.load(std::memory_order_acquire);
        const std::uint64_t r = header_->read_pos.load(std::memory_order_relaxed);
        if (w <= r) {
            return 0u;
        }
        const std::uint64_t diff = w - r;
        return static_cast<std::uint32_t>(
            std::min<std::uint64_t>(diff, static_cast<std::uint64_t>(header_->capacity_frames)));
    }

    // Producer side: writes interleaved stereo float32 frames. Drops excess frames on overflow.
    std::uint32_t PushInterleaved(const float* interleaved_stereo, std::uint32_t frame_count,
                                  std::uint64_t now_ms) noexcept {
        if (!IsValid() || !interleaved_stereo || frame_count == 0u) {
            return 0u;
        }
        const std::uint32_t cap = header_->capacity_frames;
        const std::uint32_t mask = cap - 1u;

        const std::uint64_t w = header_->write_pos.load(std::memory_order_relaxed);
        const std::uint64_t r = header_->read_pos.load(std::memory_order_acquire);
        const std::uint64_t used = (w >= r) ? (w - r) : 0u;
        const std::uint32_t free_frames =
            (used >= cap) ? 0u : static_cast<std::uint32_t>(cap - used);

        const std::uint32_t to_write = std::min(frame_count, free_frames);
        if (to_write < frame_count) {
            header_->overrun_count.fetch_add(frame_count - to_write, std::memory_order_relaxed);
        }

        if (to_write > 0u) {
            const std::uint32_t start = static_cast<std::uint32_t>(w) & mask;
            const std::uint32_t first_part = std::min(to_write, cap - start);
            std::memcpy(samples_ + static_cast<std::size_t>(start) * 2u, interleaved_stereo,
                        static_cast<std::size_t>(first_part) * 2u * sizeof(float));

            const std::uint32_t second_part = to_write - first_part;
            if (second_part > 0u) {
                std::memcpy(samples_, interleaved_stereo + static_cast<std::size_t>(first_part) * 2u,
                            static_cast<std::size_t>(second_part) * 2u * sizeof(float));
            }
            header_->write_pos.store(w + to_write, std::memory_order_release);
        }

        header_->producer_heartbeat_ms.store(now_ms, std::memory_order_release);
        return to_write;
    }

    // Consumer side (RT-safe): reads up to max_frames interleaved stereo frames.
    std::uint32_t PopInterleaved(float* out_interleaved_stereo, std::uint32_t max_frames) noexcept {
        if (!IsValid() || !out_interleaved_stereo || max_frames == 0u) {
            return 0u;
        }
        const std::uint32_t cap = header_->capacity_frames;
        const std::uint32_t mask = cap - 1u;

        const std::uint64_t w = header_->write_pos.load(std::memory_order_acquire);
        std::uint64_t r = header_->read_pos.load(std::memory_order_relaxed);
        if (w <= r) {
            return 0u;
        }

        // If producer somehow raced ahead of capacity, snap forward to oldest valid frame.
        if (w - r > cap) {
            r = w - cap;
        }

        const std::uint32_t avail = static_cast<std::uint32_t>(w - r);
        const std::uint32_t to_read = std::min(max_frames, avail);

        const std::uint32_t start = static_cast<std::uint32_t>(r) & mask;
        const std::uint32_t first_part = std::min(to_read, cap - start);
        std::memcpy(out_interleaved_stereo, samples_ + static_cast<std::size_t>(start) * 2u,
                    static_cast<std::size_t>(first_part) * 2u * sizeof(float));

        const std::uint32_t second_part = to_read - first_part;
        if (second_part > 0u) {
            std::memcpy(out_interleaved_stereo + static_cast<std::size_t>(first_part) * 2u,
                        samples_, static_cast<std::size_t>(second_part) * 2u * sizeof(float));
        }

        header_->read_pos.store(r + to_read, std::memory_order_release);
        return to_read;
    }

    // Consumer side (RT-safe): snaps read cursor to latest write_pos (e.g. on seek / generation change).
    void FlushConsumer() noexcept {
        if (!IsValid()) {
            return;
        }
        const std::uint64_t w = header_->write_pos.load(std::memory_order_acquire);
        header_->read_pos.store(w, std::memory_order_release);
    }

    [[nodiscard]] ipc::AudioRingHeader* Header() const noexcept { return header_; }
    [[nodiscard]] float* Samples() const noexcept { return samples_; }

private:
    ipc::AudioRingHeader* header_ = nullptr;
    float* samples_ = nullptr;
};

// Owned heap-backed ring buffer for offline unit tests and standalone testing.
class OwnedSpscAudioRing {
public:
    explicit OwnedSpscAudioRing(std::uint32_t sample_rate = 48000u,
                                std::uint32_t capacity_frames = ipc::kDefaultCapacityFrames)
        : storage_(ipc::AudioRingTotalBytes(capacity_frames, ipc::kDefaultChannels) + 64u, 0u) {
        const std::uintptr_t raw = reinterpret_cast<std::uintptr_t>(storage_.data());
        const std::uintptr_t aligned = (raw + 63u) & ~static_cast<std::uintptr_t>(63u);
        header_ = reinterpret_cast<ipc::AudioRingHeader*>(aligned);
        samples_ = reinterpret_cast<float*>(aligned + sizeof(ipc::AudioRingHeader));
        SpscAudioRingView::InitializeHeader(header_, sample_rate, capacity_frames);
    }

    OwnedSpscAudioRing(const OwnedSpscAudioRing&) = delete;
    OwnedSpscAudioRing& operator=(const OwnedSpscAudioRing&) = delete;

    [[nodiscard]] SpscAudioRingView View() const noexcept { return SpscAudioRingView(header_, samples_); }
    [[nodiscard]] ipc::AudioRingHeader* Header() const noexcept { return header_; }
    [[nodiscard]] float* Samples() const noexcept { return samples_; }

private:
    std::vector<std::uint8_t> storage_;
    ipc::AudioRingHeader* header_ = nullptr;
    float* samples_ = nullptr;
};

// RT-safe linear stereo resampler (zero heap allocations) for source -> Wwise rate conversion.
class LinearStereoResampler {
public:
    void Reset() noexcept {
        has_prev_ = false;
        has_curr_ = false;
        prev_l_ = prev_r_ = 0.0f;
        curr_l_ = curr_r_ = 0.0f;
        phase_ = 0.0;
    }

    // Produces up to dst_frames planar stereo samples into (out_l, out_r).
    // Returns the number of output frames actually generated before underrun.
    std::uint32_t PullPlanar(SpscAudioRingView& ring, float* out_l, float* out_r,
                             std::uint32_t dst_frames, std::uint32_t src_rate,
                             std::uint32_t dst_rate) noexcept {
        if (!out_l || !out_r || dst_frames == 0u || src_rate == 0u || dst_rate == 0u) {
            return 0u;
        }

        // Fast path: 1:1 sample rate (e.g. 48000 -> 48000)
        if (src_rate == dst_rate) {
            float scratch[512 * 2];
            std::uint32_t produced = 0u;
            while (produced < dst_frames) {
                const std::uint32_t chunk = std::min<std::uint32_t>(dst_frames - produced, 512u);
                const std::uint32_t got = ring.PopInterleaved(scratch, chunk);
                for (std::uint32_t i = 0; i < got; ++i) {
                    out_l[produced + i] = scratch[i * 2u];
                    out_r[produced + i] = scratch[i * 2u + 1u];
                }
                produced += got;
                if (got < chunk) {
                    break;
                }
            }
            if (produced > 0u) {
                prev_l_ = curr_l_ = out_l[produced - 1u];
                prev_r_ = curr_r_ = out_r[produced - 1u];
                has_prev_ = has_curr_ = true;
                phase_ = 0.0;
            }
            return produced;
        }

        const double step = std::clamp(
            static_cast<double>(src_rate) / static_cast<double>(dst_rate), 0.0625, 16.0);
        std::uint32_t produced = 0u;

        auto pull_one_src = [&](float& l, float& r) noexcept -> bool {
            float pair[2]{};
            if (ring.PopInterleaved(pair, 1u) == 1u) {
                l = pair[0];
                r = pair[1];
                return true;
            }
            return false;
        };

        if (!has_prev_) {
            if (!pull_one_src(prev_l_, prev_r_)) {
                return 0u;
            }
            has_prev_ = true;
        }
        if (!has_curr_) {
            if (!pull_one_src(curr_l_, curr_r_)) {
                return 0u;
            }
            has_curr_ = true;
        }

        while (produced < dst_frames) {
            while (phase_ >= 1.0) {
                prev_l_ = curr_l_;
                prev_r_ = curr_r_;
                phase_ -= 1.0;
                if (!pull_one_src(curr_l_, curr_r_)) {
                    has_curr_ = false;
                    return produced;
                }
            }

            const float frac = static_cast<float>(phase_);
            out_l[produced] = prev_l_ + (curr_l_ - prev_l_) * frac;
            out_r[produced] = prev_r_ + (curr_r_ - prev_r_) * frac;
            ++produced;
            phase_ += step;
        }

        return produced;
    }

private:
    bool has_prev_ = false;
    bool has_curr_ = false;
    float prev_l_ = 0.0f;
    float prev_r_ = 0.0f;
    float curr_l_ = 0.0f;
    float curr_r_ = 0.0f;
    double phase_ = 0.0;
};

}  // namespace edmp
