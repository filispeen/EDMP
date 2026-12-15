#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace edmp::ipc {

inline constexpr std::uint32_t kAudioRingMagic = 0x504D4445u;  // "EDMP" little-endian
inline constexpr std::uint32_t kAudioRingVersion = 1u;
inline constexpr std::uint32_t kDefaultChannels = 2u;
inline constexpr std::uint32_t kDefaultCapacityFrames = 16384u;  // power of two (~341ms @ 48kHz)

inline constexpr std::uint32_t kAudioFlagActive = (1u << 0);
inline constexpr std::uint32_t kAudioFlagPaused = (1u << 1);

inline constexpr const char* kAudioRingName = "Local\\EDMP_AudioRing_v1";
inline constexpr const wchar_t* kAudioRingNameW = L"Local\\EDMP_AudioRing_v1";

inline constexpr const char* kControlPipeName = "\\\\.\\pipe\\EDMP_Control_v1";
inline constexpr const wchar_t* kControlPipeNameW = L"\\\\.\\pipe\\EDMP_Control_v1";

inline constexpr std::size_t kMaxControlLineBytes = 4096u;

// Binary-compatible shared memory header shared with Rust ytm-rs (`#[repr(C)]`).
// Cache-line separated producer (offset 64) and consumer (offset 128) atomics.
struct alignas(64) AudioRingHeader {
    // Immutable / setup metadata (offset 0..63)
    std::uint32_t magic;
    std::uint32_t version;
    std::uint32_t sample_rate;
    std::uint32_t channels;
    std::uint32_t capacity_frames;
    std::atomic<std::uint32_t> flags;
    std::uint64_t reserved0;
    std::uint8_t pad0[32];

    // Producer-written atomics (offset 64..127)
    std::atomic<std::uint64_t> write_pos;
    std::atomic<std::uint64_t> producer_heartbeat_ms;
    std::atomic<std::uint32_t> stream_generation;
    std::atomic<std::uint32_t> producer_sample_rate;
    std::uint8_t pad1[40];

    // Consumer-written atomics (offset 128..191)
    std::atomic<std::uint64_t> read_pos;
    std::atomic<std::uint64_t> underrun_count;
    std::atomic<std::uint64_t> overrun_count;
    std::uint8_t pad2[40];
};

static_assert(offsetof(AudioRingHeader, magic) == 0, "magic offset");
static_assert(offsetof(AudioRingHeader, version) == 4, "version offset");
static_assert(offsetof(AudioRingHeader, sample_rate) == 8, "sample_rate offset");
static_assert(offsetof(AudioRingHeader, channels) == 12, "channels offset");
static_assert(offsetof(AudioRingHeader, capacity_frames) == 16, "capacity_frames offset");
static_assert(offsetof(AudioRingHeader, flags) == 20, "flags offset");
static_assert(offsetof(AudioRingHeader, write_pos) == 64, "write_pos offset");
static_assert(offsetof(AudioRingHeader, producer_heartbeat_ms) == 72, "heartbeat offset");
static_assert(offsetof(AudioRingHeader, stream_generation) == 80, "stream_generation offset");
static_assert(offsetof(AudioRingHeader, producer_sample_rate) == 84, "producer_sample_rate offset");
static_assert(offsetof(AudioRingHeader, read_pos) == 128, "read_pos offset");
static_assert(offsetof(AudioRingHeader, underrun_count) == 136, "underrun_count offset");
static_assert(offsetof(AudioRingHeader, overrun_count) == 144, "overrun_count offset");
static_assert(sizeof(AudioRingHeader) == 192, "AudioRingHeader must be 192 bytes");

[[nodiscard]] constexpr std::size_t AudioRingTotalBytes(
    std::uint32_t capacity_frames = kDefaultCapacityFrames,
    std::uint32_t channels = kDefaultChannels) noexcept {
    return sizeof(AudioRingHeader) +
           static_cast<std::size_t>(capacity_frames) * static_cast<std::size_t>(channels) *
               sizeof(float);
}

}  // namespace edmp::ipc
