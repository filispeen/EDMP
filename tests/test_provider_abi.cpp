#include "audio_ring_buffer.h"
#include "audio_source.h"
#include "audio_source_plugin.h"
#include "edmp/ipc_protocol.h"
#include "edmp/provider_abi.h"
#include "media_provider.h"
#include "test_check.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <type_traits>
#include <vector>

namespace {

// Compile-time ABI layout assertions for all 15 public structs in include/edmp/provider_abi.h
#define EDMP_ASSERT_ABI_HEADER(StructType)                                                       \
    static_assert(offsetof(StructType, struct_size) == 0, #StructType " struct_size offset");    \
    static_assert(offsetof(StructType, abi_version) == 4, #StructType " abi_version offset");    \
    static_assert(std::is_standard_layout_v<StructType>, #StructType " must be standard layout")

EDMP_ASSERT_ABI_HEADER(EdmpProviderInfo);
EDMP_ASSERT_ABI_HEADER(EdmpProviderInitConfig);
EDMP_ASSERT_ABI_HEADER(EdmpSpscRingDesc);
EDMP_ASSERT_ABI_HEADER(EdmpTrackMetadata);
EDMP_ASSERT_ABI_HEADER(EdmpPlaybackState);
EDMP_ASSERT_ABI_HEADER(EdmpQueueItem);
EDMP_ASSERT_ABI_HEADER(EdmpSearchItem);
EDMP_ASSERT_ABI_HEADER(EdmpAuthState);
EDMP_ASSERT_ABI_HEADER(EdmpLyricLine);
EDMP_ASSERT_ABI_HEADER(EdmpLyricsPayload);
EDMP_ASSERT_ABI_HEADER(EdmpArtworkPayload);
EDMP_ASSERT_ABI_HEADER(EdmpSettingDesc);
EDMP_ASSERT_ABI_HEADER(EdmpCommand);
EDMP_ASSERT_ABI_HEADER(EdmpHostCallbacks);
EDMP_ASSERT_ABI_HEADER(EdmpProviderVTable);

static_assert(sizeof(EdmpPlaybackState) == 40, "EdmpPlaybackState must be 40 bytes");
static_assert(offsetof(EdmpPlaybackState, position_ms) == 8, "position_ms offset");
static_assert(offsetof(EdmpPlaybackState, duration_ms) == 16, "duration_ms offset");
static_assert(offsetof(EdmpPlaybackState, is_playing) == 24, "is_playing offset");
static_assert(offsetof(EdmpPlaybackState, repeat_mode) == 25, "repeat_mode offset");
static_assert(offsetof(EdmpPlaybackState, shuffle) == 26, "shuffle offset");
static_assert(offsetof(EdmpPlaybackState, like_status) == 27, "like_status offset");
static_assert(offsetof(EdmpPlaybackState, volume) == 28, "volume offset");
static_assert(offsetof(EdmpPlaybackState, generation) == 32, "generation offset");

static_assert(sizeof(edmp::ipc::AudioRingHeader) == 192, "AudioRingHeader must be 192 bytes");
static_assert(offsetof(edmp::ipc::AudioRingHeader, magic) == 0, "magic offset");
static_assert(offsetof(edmp::ipc::AudioRingHeader, flags) == 20, "flags offset");
static_assert(offsetof(edmp::ipc::AudioRingHeader, write_pos) == 64, "write_pos offset");
static_assert(offsetof(edmp::ipc::AudioRingHeader, producer_heartbeat_ms) == 72, "hb offset");
static_assert(offsetof(edmp::ipc::AudioRingHeader, stream_generation) == 80, "gen offset");
static_assert(offsetof(edmp::ipc::AudioRingHeader, producer_sample_rate) == 84, "rate offset");
static_assert(offsetof(edmp::ipc::AudioRingHeader, read_pos) == 128, "read_pos offset");
static_assert(offsetof(edmp::ipc::AudioRingHeader, underrun_count) == 136, "underrun offset");
static_assert(offsetof(edmp::ipc::AudioRingHeader, overrun_count) == 144, "overrun offset");

// Verify OwnedSpscAudioRing is non-copyable
static_assert(!std::is_copy_constructible_v<edmp::OwnedSpscAudioRing>,
              "OwnedSpscAudioRing must not be copy constructible");
static_assert(!std::is_copy_assignable_v<edmp::OwnedSpscAudioRing>,
              "OwnedSpscAudioRing must not be copy assignable");

// Verify C++ ProviderCapabilities matches C-ABI EDMP_CAP_* bit-for-bit
static_assert(edmp::ProviderCapabilities::SupportsSeek == EDMP_CAP_SUPPORTS_SEEK);
static_assert(edmp::ProviderCapabilities::SupportsQueueEdit == EDMP_CAP_SUPPORTS_QUEUE_EDIT);
static_assert(edmp::ProviderCapabilities::SupportsSearch == EDMP_CAP_SUPPORTS_SEARCH);
static_assert(edmp::ProviderCapabilities::SupportsLibrary == EDMP_CAP_SUPPORTS_LIBRARY);
static_assert(edmp::ProviderCapabilities::SupportsLyrics == EDMP_CAP_SUPPORTS_LYRICS);
static_assert(edmp::ProviderCapabilities::SupportsArtwork == EDMP_CAP_SUPPORTS_ARTWORK);
static_assert(edmp::ProviderCapabilities::SupportsLikes == EDMP_CAP_SUPPORTS_LIKES);
static_assert(edmp::ProviderCapabilities::SupportsSponsorBlock == EDMP_CAP_SUPPORTS_SPONSORBLOCK);
static_assert(edmp::ProviderCapabilities::SupportsEq == EDMP_CAP_SUPPORTS_EQ);
static_assert(edmp::ProviderCapabilities::SupportsOfflineCache == EDMP_CAP_SUPPORTS_OFFLINE_CACHE);
static_assert(edmp::ProviderCapabilities::SupportsConnectDevice == EDMP_CAP_SUPPORTS_CONNECT_DEVICE);

void TestInProcessAudioSourceAndInactiveGenReset() {
    edmp::InProcessAudioSource src;
    EDMP_CHECK(!src.IsOpen());
    EDMP_CHECK(!src.Open(48000u, 1000u));  // non-power-of-two rejected
    EDMP_CHECK(!src.Open(1000u, 1024u));   // invalid sample rate rejected
    EDMP_CHECK(src.Open(48000u, 4096u));
    EDMP_CHECK(src.IsOpen());

    auto ring = src.View();
    EDMP_CHECK(ring.IsValid());
    auto* hdr = ring.Header();
    EDMP_CHECK(hdr != nullptr);
    EDMP_CHECK(ring.Samples() != nullptr);

    edmp::AudioEngineSharedState shared{};
    shared.ring_header.store(hdr, std::memory_order_release);
    shared.ring_samples.store(ring.Samples(), std::memory_order_release);
    shared.volume.store(1.0f, std::memory_order_relaxed);
    shared.bus_target_gain[0].store(1.0f, std::memory_order_relaxed);
    shared.ipc_volume_controlled.store(false, std::memory_order_relaxed);
    shared.current_time_ms.store(1000u, std::memory_order_relaxed);

    edmp::EdmpSourcePlugin plugin(&shared);
    edmp::wwise::AkAudioFormat fmt{};
    fmt.uSampleRate = 48000u;
    EDMP_CHECK(plugin.Init(nullptr, nullptr, nullptr, fmt) == edmp::wwise::AK_Success);

    constexpr std::uint32_t kFrames = 256u;
    std::vector<float> out_buf(kFrames * 2u, 0.0f);
    edmp::wwise::AkAudioBuffer ab{};
    ab.pData = out_buf.data();
    ab.channelConfig.SetStandard(edmp::wwise::AK_SPEAKER_SETUP_STEREO);
    ab.uValidFrames = 0u;
    ab.uMaxFrames = static_cast<std::uint16_t>(kFrames);

    auto run_tick = [&](std::uint64_t now_ms) {
        shared.current_time_ms.store(now_ms, std::memory_order_relaxed);
        std::fill(out_buf.begin(), out_buf.end(), 0.0f);
        ab.uValidFrames = 0u;
        plugin.Execute(&ab);
    };

    // 1. Active stream from provider A (constant 0.25f)
    std::vector<float> pcm_a(kFrames * 2u, 0.25f);
    hdr->producer_sample_rate.store(48000u, std::memory_order_relaxed);
    EDMP_CHECK(ring.PushInterleaved(pcm_a.data(), kFrames, 1000u) == kFrames);
    hdr->flags.fetch_or(edmp::ipc::kAudioFlagActive, std::memory_order_release);
    EDMP_CHECK(src.IsProducerAlive(1050u, 250u));

    run_tick(1050u);
    EDMP_CHECK(shared.last_render_state.load() ==
               static_cast<std::uint32_t>(edmp::AudioRenderState::PlayingPcm));
    EDMP_CHECK(std::fabs(out_buf[0] - 0.25f) < 1e-4f);

    // 2. Provider switch begins: registry sets Paused via fetch_or
    hdr->flags.fetch_or(edmp::ipc::kAudioFlagPaused, std::memory_order_release);
    EDMP_CHECK(!src.IsProducerAlive(1060u, 250u));
    run_tick(1060u);
    EDMP_CHECK(shared.last_render_state.load() ==
               static_cast<std::uint32_t>(edmp::AudioRenderState::RingPaused));

    // 3. Old producer detached -> SignalStreamReset clears flags (including Paused) and increments gen
    const std::uint32_t gen_before = hdr->stream_generation.load(std::memory_order_acquire);
    src.SignalStreamReset();
    EDMP_CHECK(hdr->flags.load(std::memory_order_acquire) == 0u);
    EDMP_CHECK(hdr->producer_heartbeat_ms.load(std::memory_order_acquire) == 0u);
    EDMP_CHECK(hdr->stream_generation.load(std::memory_order_acquire) == gen_before + 1u);

    // Push stale residual samples? None, and an inactive tick should sync cache.last_generation
    run_tick(1080u);
    EDMP_CHECK(shared.last_render_state.load() ==
               static_cast<std::uint32_t>(edmp::AudioRenderState::RingInactive));

    // 4. New provider B attaches, pushes opening frames (0.75f), sets Active via fetch_or
    std::vector<float> pcm_b(kFrames * 2u, 0.75f);
    hdr->producer_sample_rate.store(48000u, std::memory_order_relaxed);
    EDMP_CHECK(ring.PushInterleaved(pcm_b.data(), kFrames, 1100u) == kFrames);
    hdr->flags.fetch_or(edmp::ipc::kAudioFlagActive, std::memory_order_release);

    // First active tick MUST play opening frames immediately (NOT GenReset / FlushConsumer, NOT RingPaused)
    run_tick(1100u);
    EDMP_CHECK(shared.last_render_state.load() ==
               static_cast<std::uint32_t>(edmp::AudioRenderState::PlayingPcm));
    EDMP_CHECK(std::fabs(out_buf[0] - 0.75f) < 1e-4f);
    EDMP_CHECK(std::fabs(out_buf[kFrames] - 0.75f) < 1e-4f);

    plugin.Term(nullptr);
    src.Close();
    EDMP_CHECK(!src.IsOpen());
}

}  // namespace

int main() {
    TestInProcessAudioSourceAndInactiveGenReset();
    std::cout << "[PASS] Stage 13 (Phase 5.1a): provider C-ABI v1 layout & inactive GenReset sync\n";
    return 0;
}
