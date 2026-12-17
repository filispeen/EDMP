#include "audio_ring_buffer.h"
#include "audio_source_plugin.h"

#include <atomic>
#include "test_check.h"
#include <cmath>
#include <cstdint>
#include <limits>
#include <cstdlib>
#include <iostream>
#include <thread>
#include <vector>

namespace {

void TestRingWrapAroundAndCapacity() {
    edmp::OwnedSpscAudioRing owned(48000u, 8u);  // tiny power-of-2 capacity for wrap tests
    auto ring = owned.View();
    EDMP_CHECK(ring.IsValid());
    EDMP_CHECK(ring.CapacityFrames() == 8u);
    EDMP_CHECK(ring.AvailableToRead() == 0u);

    float in_buf[12 * 2];
    for (int i = 0; i < 12; ++i) {
        in_buf[i * 2] = static_cast<float>(i + 1);
        in_buf[i * 2 + 1] = -static_cast<float>(i + 1);
    }

    // Push 6 frames -> ok
    EDMP_CHECK(ring.PushInterleaved(in_buf, 6u, 100u) == 6u);
    EDMP_CHECK(ring.AvailableToRead() == 6u);

    // Push 5 more frames -> only 2 fit, 3 overrun
    EDMP_CHECK(ring.PushInterleaved(in_buf + 12, 5u, 101u) == 2u);
    EDMP_CHECK(owned.Header()->overrun_count.load() == 3u);

    // Pop 5 frames
    float out_buf[8 * 2]{};
    EDMP_CHECK(ring.PopInterleaved(out_buf, 5u) == 5u);
    for (int i = 0; i < 5; ++i) {
        EDMP_CHECK(out_buf[i * 2] == static_cast<float>(i + 1));
        EDMP_CHECK(out_buf[i * 2 + 1] == -static_cast<float>(i + 1));
    }

    // Push 5 frames across wrap boundary
    EDMP_CHECK(ring.PushInterleaved(in_buf, 5u, 102u) == 5u);
    EDMP_CHECK(ring.AvailableToRead() == 8u);

    EDMP_CHECK(ring.PopInterleaved(out_buf, 8u) == 8u);
    EDMP_CHECK(out_buf[0] == 6.0f);
    EDMP_CHECK(out_buf[2] == 7.0f);
    EDMP_CHECK(out_buf[4] == 8.0f);
    EDMP_CHECK(out_buf[6] == 1.0f);
    EDMP_CHECK(out_buf[14] == 5.0f);
    EDMP_CHECK(ring.AvailableToRead() == 0u);
}

void TestSpscMultithreadedStress() {
    constexpr std::uint32_t kTotalFrames = 1'050'000u;
    edmp::OwnedSpscAudioRing owned(48000u, 4096u);
    auto ring = owned.View();

    std::atomic<bool> producer_done{false};
    std::thread producer([&] {
        float batch[128 * 2];
        std::uint32_t sent = 0u;
        while (sent < kTotalFrames) {
            const std::uint32_t n = std::min<std::uint32_t>(128u, kTotalFrames - sent);
            for (std::uint32_t i = 0; i < n; ++i) {
                const float v = static_cast<float>((sent + i) & 0xFFFFu);
                batch[i * 2] = v;
                batch[i * 2 + 1] = -v;
            }
            std::uint32_t pushed = 0u;
            while (pushed < n) {
                pushed += ring.PushInterleaved(batch + pushed * 2u, n - pushed, 1000u);
                if (pushed < n) {
                    std::this_thread::yield();
                }
            }
            sent += n;
        }
        producer_done.store(true, std::memory_order_release);
    });

    float out[97 * 2];
    std::uint32_t received = 0u;
    while (received < kTotalFrames) {
        const std::uint32_t got = ring.PopInterleaved(out, 97u);
        for (std::uint32_t i = 0; i < got; ++i) {
            const float expected = static_cast<float>((received + i) & 0xFFFFu);
            EDMP_CHECK(out[i * 2] == expected);
            EDMP_CHECK(out[i * 2 + 1] == -expected);
        }
        received += got;
        if (got == 0u) {
            std::this_thread::yield();
        }
    }

    producer.join();
    EDMP_CHECK(producer_done.load());
    EDMP_CHECK(received == kTotalFrames);
}

void TestResampler44100To48000() {
    edmp::OwnedSpscAudioRing owned(44100u, 8192u);
    auto ring = owned.View();

    // Feed 4410 frames (0.1s) of linear ramp [0..1]
    std::vector<float> src(4410u * 2u);
    for (std::size_t i = 0; i < 4410u; ++i) {
        const float v = static_cast<float>(i) / 4410.0f;
        src[i * 2u] = v;
        src[i * 2u + 1u] = 1.0f - v;
    }
    EDMP_CHECK(ring.PushInterleaved(src.data(), 4410u, 500u) == 4410u);

    edmp::LinearStereoResampler resampler;
    std::vector<float> out_l(4800u, 0.0f);
    std::vector<float> out_r(4800u, 0.0f);

    const std::uint32_t got = resampler.PullPlanar(ring, out_l.data(), out_r.data(), 4790u, 44100u, 48000u);
    EDMP_CHECK(got >= 4780u);
    // Check ramp monotonicity and L+R ~= 1.0
    for (std::uint32_t i = 1; i < got; ++i) {
        EDMP_CHECK(out_l[i] >= out_l[i - 1u] - 1e-5f);
        EDMP_CHECK(std::fabs((out_l[i] + out_r[i]) - 1.0f) < 1e-4f);
    }
}

void TestSourcePluginFadeOutTelemetryAndTestTone() {
    edmp::AudioEngineSharedState state{};
    edmp::OwnedSpscAudioRing owned(48000u, 2048u);
    auto ring = owned.View();

    owned.Header()->flags.store(edmp::ipc::kAudioFlagActive, std::memory_order_release);
    owned.Header()->producer_sample_rate.store(48000u, std::memory_order_release);
    state.ring_header.store(owned.Header(), std::memory_order_release);
    state.ring_samples.store(
        reinterpret_cast<float*>(reinterpret_cast<std::uint8_t*>(owned.Header()) +
                                 sizeof(edmp::ipc::AudioRingHeader)),
        std::memory_order_release);
    state.volume.store(1.0f, std::memory_order_release);
    state.current_time_ms.store(1000u, std::memory_order_release);

    // Push 128 frames of constant 0.8f / -0.8f
    std::vector<float> dc(128u * 2u);
    for (std::size_t i = 0; i < 128u; ++i) {
        dc[i * 2u] = 0.8f;
        dc[i * 2u + 1u] = -0.8f;
    }
    ring.PushInterleaved(dc.data(), 128u, 1000u);

    edmp::EdmpSourcePlugin plugin(&state);
    edmp::wwise::AkAudioFormat fmt{};
    fmt.uSampleRate = 48000u;
    EDMP_CHECK(plugin.Init(nullptr, nullptr, nullptr, fmt) == edmp::wwise::AK_Success);
    EDMP_CHECK(state.init_calls.load() == 1u);
    EDMP_CHECK(state.output_sample_rate.load() == 48000u);

    // Prepare 512-frame planar stereo buffer
    std::vector<float> planar(512u * 2u, 0.0f);
    edmp::wwise::AkAudioBuffer buf{};
    buf.pData = planar.data();
    buf.channelConfig.SetStandard(edmp::wwise::AK_SPEAKER_SETUP_STEREO);
    buf.uMaxFrames = 512u;

    plugin.Execute(&buf);
    EDMP_CHECK(buf.eState == edmp::wwise::AK_DataReady);
    EDMP_CHECK(buf.uValidFrames == 512u);
    EDMP_CHECK(state.execute_calls.load() == 1u);
    EDMP_CHECK(state.frames_read.load() == 128u);
    EDMP_CHECK(state.underruns.load() == 1u);
    EDMP_CHECK(std::fabs(state.last_peak_abs.load() - 0.8f) < 1e-4f);
    EDMP_CHECK(state.last_render_state.load() ==
               static_cast<std::uint32_t>(edmp::AudioRenderState::PlayingPcm));

    const float* ch_l = buf.GetChannel(0u);
    const float* ch_r = buf.GetChannel(1u);
    // First 128 frames are 0.8f / -0.8f
    EDMP_CHECK(std::fabs(ch_l[0] - 0.8f) < 1e-5f);
    EDMP_CHECK(std::fabs(ch_l[127] - 0.8f) < 1e-5f);
    EDMP_CHECK(std::fabs(ch_r[127] + 0.8f) < 1e-5f);

    // Next 256 frames linearly fade down to 0.0f without sudden click
    EDMP_CHECK(ch_l[128] < 0.8f && ch_l[128] > 0.78f);
    EDMP_CHECK(ch_l[128 + 128] < 0.41f && ch_l[128 + 128] > 0.38f);
    EDMP_CHECK(ch_l[128 + 255] == 0.0f);
    EDMP_CHECK(ch_l[511] == 0.0f);
    EDMP_CHECK(owned.Header()->underrun_count.load() == 1u);

    // Heartbeat timeout (> 250ms) -> pure silence + HeartbeatTimeout telemetry
    state.current_time_ms.store(1500u, std::memory_order_release);
    plugin.Execute(&buf);
    EDMP_CHECK(ch_l[0] == 0.0f && ch_l[511] == 0.0f);
    EDMP_CHECK(state.execute_calls.load() == 2u);
    EDMP_CHECK(state.last_peak_abs.load() == 0.0f);
    EDMP_CHECK(state.last_render_state.load() ==
               static_cast<std::uint32_t>(edmp::AudioRenderState::HeartbeatTimeout));

    // Debug 440Hz test tone mode works even with empty/disconnected ring
    state.ring_header.store(nullptr, std::memory_order_release);
    state.ring_samples.store(nullptr, std::memory_order_release);
    state.debug_test_tone.store(true, std::memory_order_release);
    plugin.Execute(&buf);
    float peak = 0.0f;
    for (std::uint32_t i = 0; i < 512u; ++i) {
        peak = std::max(peak, std::fabs(ch_l[i]));
    }
    EDMP_CHECK(peak > 0.15f && peak <= 0.21f);
    EDMP_CHECK(std::fabs(state.last_peak_abs.load() - peak) < 1e-4f);
    EDMP_CHECK(state.last_render_state.load() ==
               static_cast<std::uint32_t>(edmp::AudioRenderState::DebugTone));

    // Turning off 440Hz debug tone fades out cleanly to silence (after 256-sample fade)
    state.debug_test_tone.store(false, std::memory_order_release);
    plugin.Execute(&buf);
    EDMP_CHECK(ch_l[511] == 0.0f);
    plugin.Execute(&buf);
    EDMP_CHECK(ch_l[0] == 0.0f && ch_l[511] == 0.0f);
    EDMP_CHECK(state.last_peak_abs.load() == 0.0f);
    EDMP_CHECK(state.last_render_state.load() ==
               static_cast<std::uint32_t>(edmp::AudioRenderState::NoRing));
}

void TestIpcVolumeAuthorityAndNoDoubleAttenuation() {
    edmp::AudioEngineSharedState state{};
    edmp::OwnedSpscAudioRing owned(48000u, 2048u);
    auto ring = owned.View();

    owned.Header()->flags.store(edmp::ipc::kAudioFlagActive, std::memory_order_release);
    owned.Header()->producer_sample_rate.store(48000u, std::memory_order_release);
    state.ring_header.store(owned.Header(), std::memory_order_release);
    state.ring_samples.store(
        reinterpret_cast<float*>(reinterpret_cast<std::uint8_t*>(owned.Header()) +
                                 sizeof(edmp::ipc::AudioRingHeader)),
        std::memory_order_release);
    state.volume.store(0.25f, std::memory_order_release);
    state.current_time_ms.store(1000u, std::memory_order_release);

    std::vector<float> dc(256u * 2u);
    for (std::size_t i = 0; i < 256u; ++i) {
        dc[i * 2u] = 0.8f;
        dc[i * 2u + 1u] = -0.8f;
    }

    edmp::EdmpSourcePlugin plugin(&state);
    edmp::wwise::AkAudioFormat fmt{};
    fmt.uSampleRate = 48000u;
    EDMP_CHECK(plugin.Init(nullptr, nullptr, nullptr, fmt) == edmp::wwise::AK_Success);

    std::vector<float> planar(256u * 2u, 0.0f);
    edmp::wwise::AkAudioBuffer buf{};
    buf.pData = planar.data();
    buf.channelConfig.SetStandard(edmp::wwise::AK_SPEAKER_SETUP_STEREO);
    buf.uMaxFrames = 256u;

    // 1. Standalone (ipc_volume_controlled == false): PCM attenuated by perceptual cubic curve
    // (0.25^3 = 0.015625, so 0.8 * 0.015625 = 0.0125)
    state.ipc_volume_controlled.store(false, std::memory_order_release);
    ring.PushInterleaved(dc.data(), 256u, 1000u);
    plugin.Execute(&buf);
    EDMP_CHECK(std::fabs(buf.GetChannel(0u)[0] - (0.8f * edmp::PerceptualVolumeToGain(0.25f))) <
               1e-5f);

    // Very low slider value (0.01) yields near-silent perceptual gain (~ -120 dB = 1e-6)
    state.volume.store(0.01f, std::memory_order_release);
    ring.PushInterleaved(dc.data(), 256u, 1000u);
    plugin.Execute(&buf);
    EDMP_CHECK(std::fabs(buf.GetChannel(0u)[0]) < 1e-5f);
    state.volume.store(0.25f, std::memory_order_release);

    // 2. IPC controlled (ipc_volume_controlled == true): PCM passed at unity gain (0.8)
    state.ipc_volume_controlled.store(true, std::memory_order_release);
    ring.PushInterleaved(dc.data(), 256u, 1000u);
    plugin.Execute(&buf);
    EDMP_CHECK(std::fabs(buf.GetChannel(0u)[0] - 0.8f) < 1e-4f);

    // 3. 440Hz debug tone still obeys perceptual state.volume even when ipc_volume_controlled == true
    // (0.2 * 0.25^3 = 0.003125)
    state.debug_test_tone.store(true, std::memory_order_release);
    plugin.Execute(&buf);
    float peak = 0.0f;
    for (std::uint32_t i = 0; i < 256u; ++i) {
        peak = std::max(peak, std::fabs(buf.GetChannel(0u)[i]));
    }
    EDMP_CHECK(peak > 0.0025f && peak <= 0.0035f);
}

void TestVacuumLpfAndCovasDucking() {
    edmp::AudioEngineSharedState state{};
    edmp::OwnedSpscAudioRing owned(48000u, 8192u);
    auto ring = owned.View();

    owned.Header()->flags.store(edmp::ipc::kAudioFlagActive, std::memory_order_release);
    owned.Header()->producer_sample_rate.store(48000u, std::memory_order_release);
    state.ring_header.store(owned.Header(), std::memory_order_release);
    state.ring_samples.store(
        reinterpret_cast<float*>(reinterpret_cast<std::uint8_t*>(owned.Header()) +
                                 sizeof(edmp::ipc::AudioRingHeader)),
        std::memory_order_release);
    state.volume.store(1.0f, std::memory_order_release);
    state.current_time_ms.store(1000u, std::memory_order_release);

    edmp::EdmpSourcePlugin plugin(&state);
    edmp::wwise::AkAudioFormat fmt{};
    fmt.uSampleRate = 48000u;
    EDMP_CHECK(plugin.Init(nullptr, nullptr, nullptr, fmt) == edmp::wwise::AK_Success);

    std::vector<float> planar(512u * 2u, 0.0f);
    edmp::wwise::AkAudioBuffer buf{};
    buf.pData = planar.data();
    buf.channelConfig.SetStandard(edmp::wwise::AK_SPEAKER_SETUP_STEREO);
    buf.uMaxFrames = 512u;

    auto push_sine = [&](double freq_hz, float amp, std::uint32_t frames, double& phase) {
        std::vector<float> interleaved(frames * 2u);
        const double inc = (6.28318530717958647692 * freq_hz) / 48000.0;
        for (std::uint32_t i = 0u; i < frames; ++i) {
            const float s = static_cast<float>(std::sin(phase)) * amp;
            interleaved[i * 2u] = s;
            interleaved[i * 2u + 1u] = s;
            phase += inc;
        }
        EDMP_CHECK(ring.PushInterleaved(interleaved.data(), frames, 1000u) == frames);
    };

    // 1. High-frequency (8 kHz) sine at bypass passes at full amplitude (discrete 6 samples/cycle -> ~0.433)
    double phase = 0.0;
    push_sine(8000.0, 0.5f, 512u, phase);
    plugin.Execute(&buf);
    EDMP_CHECK(state.last_peak_abs.load() > 0.40f);

    // 2. Vacuum LPF at 450 Hz strongly attenuates 8 kHz over several blocks, while passing 120 Hz
    state.target_lpf_cutoff_hz.store(450.0f, std::memory_order_relaxed);
    for (int b = 0; b < 14; ++b) {
        push_sine(8000.0, 0.5f, 512u, phase);
        plugin.Execute(&buf);
    }
    const float high_attenuated_peak = state.last_peak_abs.load();
    EDMP_CHECK(high_attenuated_peak < 0.06f);

    phase = 0.0;
    for (int b = 0; b < 8; ++b) {
        push_sine(120.0, 0.5f, 512u, phase);
        plugin.Execute(&buf);
    }
    EDMP_CHECK(state.last_peak_abs.load() > 0.35f);

    // 3. Return cutoff to 20 kHz, then engage COVAS ducking to 0.40x and release back toward 1.0x
    state.target_lpf_cutoff_hz.store(20000.0f, std::memory_order_relaxed);
    std::vector<float> dc(512u * 2u);
    for (std::size_t i = 0; i < 512u; ++i) {
        dc[i * 2u] = 0.8f;
        dc[i * 2u + 1u] = -0.8f;
    }
    for (int b = 0; b < 12; ++b) {
        EDMP_CHECK(ring.PushInterleaved(dc.data(), 512u, 1000u) == 512u);
        plugin.Execute(&buf);
    }

    state.target_duck_gain.store(0.40f, std::memory_order_relaxed);
    EDMP_CHECK(ring.PushInterleaved(dc.data(), 512u, 1000u) == 512u);
    plugin.Execute(&buf);
    const float duck_start = buf.GetChannel(0u)[0];
    const float duck_mid = buf.GetChannel(0u)[511];
    EDMP_CHECK(duck_start > duck_mid);  // smoothly attacks downwards without a sudden jump
    for (int b = 0; b < 50; ++b) {
        EDMP_CHECK(ring.PushInterleaved(dc.data(), 512u, 1000u) == 512u);
        plugin.Execute(&buf);
    }
    EDMP_CHECK(std::fabs(buf.GetChannel(0u)[511] - 0.32f) < 0.03f);

    state.target_duck_gain.store(1.0f, std::memory_order_relaxed);
    for (int b = 0; b < 45; ++b) {
        EDMP_CHECK(ring.PushInterleaved(dc.data(), 512u, 1000u) == 512u);
        plugin.Execute(&buf);
    }
    EDMP_CHECK(buf.GetChannel(0u)[511] > 0.58f);
}

}  // namespace

void TestFactoryAndLifecycleCounters() {
    class SimpleAlloc final : public edmp::wwise::IAkPluginMemAlloc {
    public:
        void* Malloc(std::size_t sz, const char*, edmp::wwise::AkUInt32) override {
            return std::malloc(sz);
        }
        void Free(void* p) override { std::free(p); }
        void* Malign(std::size_t sz, std::size_t, const char*, edmp::wwise::AkUInt32) override {
            return std::malloc(sz);
        }
        void* Realloc(void* p, std::size_t sz, const char*, edmp::wwise::AkUInt32) override {
            return std::realloc(p, sz);
        }
        void* ReallocAligned(void* p, std::size_t sz, std::size_t, const char*,
                             edmp::wwise::AkUInt32) override {
            return std::realloc(p, sz);
        }
    };

    auto& shared = edmp::GetGlobalAudioState();
    shared.create_plugin_calls.store(0u, std::memory_order_relaxed);
    shared.create_param_calls.store(0u, std::memory_order_relaxed);
    shared.param_init_calls.store(0u, std::memory_order_relaxed);
    shared.get_plugin_info_calls.store(0u, std::memory_order_relaxed);
    shared.term_calls.store(0u, std::memory_order_relaxed);

    SimpleAlloc alloc;
    auto* param = edmp::CreateEdmpSourcePluginParam(&alloc);
    EDMP_CHECK(param != nullptr);
    EDMP_CHECK(shared.create_param_calls.load() == 1u);
    EDMP_CHECK(param->Init(&alloc, nullptr, 0u) == edmp::wwise::AK_Success);
    EDMP_CHECK(shared.param_init_calls.load() == 1u);
    EDMP_CHECK(param->Term(&alloc) == edmp::wwise::AK_Success);

    auto* plugin = edmp::CreateEdmpSourcePlugin(&alloc);
    EDMP_CHECK(plugin != nullptr);
    EDMP_CHECK(shared.create_plugin_calls.load() == 1u);
    edmp::wwise::AkPluginInfo info{};
    EDMP_CHECK(plugin->GetPluginInfo(info) == edmp::wwise::AK_Success);
    EDMP_CHECK(info.eType == edmp::wwise::AkPluginTypeSource);
    EDMP_CHECK(shared.get_plugin_info_calls.load() == 1u);
    EDMP_CHECK(plugin->Term(&alloc) == edmp::wwise::AK_Success);
    EDMP_CHECK(shared.term_calls.load() == 1u);
}

int main() {
    TestRingWrapAroundAndCapacity();
    TestSpscMultithreadedStress();
    TestResampler44100To48000();
    TestSourcePluginFadeOutTelemetryAndTestTone();
    TestIpcVolumeAuthorityAndNoDoubleAttenuation();
    TestVacuumLpfAndCovasDucking();
    TestFactoryAndLifecycleCounters();

    // Test NaN/Inf/denormal/clipping sanitization, LPF non-poisoning, extreme sample rates,
    // resampler underrun phase continuity, rate switches, and >2-channel zeroing.
    {
        edmp::AudioEngineSharedState state{};
        edmp::OwnedSpscAudioRing owned(48000u, 2048u);
        auto ring = owned.View();

        owned.Header()->flags.store(edmp::ipc::kAudioFlagActive, std::memory_order_release);
        owned.Header()->producer_sample_rate.store(48000u, std::memory_order_release);
        state.ring_header.store(owned.Header(), std::memory_order_release);
        state.ring_samples.store(
            reinterpret_cast<float*>(reinterpret_cast<std::uint8_t*>(owned.Header()) +
                                     sizeof(edmp::ipc::AudioRingHeader)),
            std::memory_order_release);
        state.volume.store(1.0f, std::memory_order_release);
        state.target_lpf_cutoff_hz.store(450.0f, std::memory_order_release);
        state.current_time_ms.store(1000u, std::memory_order_release);

        edmp::EdmpSourcePlugin plugin(&state);
        edmp::wwise::AkAudioFormat fmt{};
        fmt.uSampleRate = 48000u;
        EDMP_CHECK(plugin.Init(nullptr, nullptr, nullptr, fmt) == edmp::wwise::AK_Success);

        // Push NaN, +Inf, -Inf, huge clip (+100.0f), and subnormal into LPF-enabled path
        std::vector<float> toxic(256u * 2u, 0.0f);
        for (std::size_t i = 0; i < 64u; ++i) {
            toxic[i * 2u] = std::numeric_limits<float>::quiet_NaN();
            toxic[i * 2u + 1u] = std::numeric_limits<float>::infinity();
        }
        for (std::size_t i = 64u; i < 128u; ++i) {
            toxic[i * 2u] = -std::numeric_limits<float>::infinity();
            toxic[i * 2u + 1u] = 1e-35f;
        }
        for (std::size_t i = 128u; i < 256u; ++i) {
            toxic[i * 2u] = 100.0f;
            toxic[i * 2u + 1u] = -100.0f;
        }
        EDMP_CHECK(ring.PushInterleaved(toxic.data(), 256u, 1000u) == 256u);

        // 4-channel buffer: channels 2 & 3 pre-filled with garbage must be zeroed
        std::vector<float> quad(256u * 4u, 99.0f);
        edmp::wwise::AkAudioBuffer buf{};
        buf.pData = quad.data();
        buf.channelConfig.SetStandard(0xFu);  // 4 channels
        buf.uMaxFrames = 256u;

        plugin.Execute(&buf);
        for (std::uint32_t i = 0u; i < 256u; ++i) {
            const float l = buf.GetChannel(0u)[i];
            const float r = buf.GetChannel(1u)[i];
            EDMP_CHECK(std::isfinite(l) && std::fabs(l) <= 1.0f);
            EDMP_CHECK(std::isfinite(r) && std::fabs(r) <= 1.0f);
            EDMP_CHECK(buf.GetChannel(2u)[i] == 0.0f);
            EDMP_CHECK(buf.GetChannel(3u)[i] == 0.0f);
        }

        // Subsequent clean DC must pass through LPF without NaN poisoning
        std::vector<float> clean(256u * 2u, 0.5f);
        for (int b = 0; b < 6; ++b) {
            EDMP_CHECK(ring.PushInterleaved(clean.data(), 256u, 1000u) == 256u);
            plugin.Execute(&buf);
        }
        EDMP_CHECK(std::isfinite(buf.GetChannel(0u)[255]));
        EDMP_CHECK(buf.GetChannel(0u)[255] > 0.35f && buf.GetChannel(0u)[255] <= 0.55f);

        // Extreme bogus producer_sample_rate (1 Hz and 999 MHz) must not stall Execute()
        owned.Header()->producer_sample_rate.store(999999999u, std::memory_order_release);
        EDMP_CHECK(ring.PushInterleaved(clean.data(), 256u, 1000u) == 256u);
        plugin.Execute(&buf);
        EDMP_CHECK(buf.uValidFrames == 256u);
        EDMP_CHECK(std::isfinite(state.last_peak_abs.load()));

        // NaN volume must not produce NaN output (reset LPF state via rt_reset_epoch to verify exact 0.0f)
        state.target_lpf_cutoff_hz.store(20000.0f, std::memory_order_release);
        state.rt_reset_epoch.fetch_add(1u, std::memory_order_release);
        EDMP_CHECK(plugin.Reset() == edmp::wwise::AK_Success);
        state.volume.store(std::numeric_limits<float>::quiet_NaN(), std::memory_order_release);
        owned.Header()->producer_sample_rate.store(48000u, std::memory_order_release);
        EDMP_CHECK(ring.PushInterleaved(clean.data(), 256u, 1000u) == 256u);
        plugin.Execute(&buf);
        EDMP_CHECK(std::isfinite(buf.GetChannel(0u)[0]) && buf.GetChannel(0u)[0] == 0.0f);
    }

    // Test resampler underrun phase continuity (no dropped source sample on underrun)
    // and dynamic sample-rate switches (44.1k -> 48k -> 96k -> 44.1k).
    {
        edmp::OwnedSpscAudioRing owned(44100u, 1024u);
        auto ring = owned.View();
        edmp::LinearStereoResampler resampler;

        // Push 4 source frames [0, 1, 2, 3], pull at 96k -> 48k (step=2.0) to force underrun mid-step
        float src_a[4 * 2] = {0.0f, 0.0f, 1.0f, 1.0f, 2.0f, 2.0f, 3.0f, 3.0f};
        EDMP_CHECK(ring.PushInterleaved(src_a, 4u, 100u) == 4u);
        float out_l[8]{}, out_r[8]{};
        const std::uint32_t g1 = resampler.PullPlanar(ring, out_l, out_r, 8u, 96000u, 48000u);
        EDMP_CHECK(g1 == 2u);  // outputs sample 0 and sample 2, then underruns seeking sample 4
        EDMP_CHECK(std::fabs(out_l[0] - 0.0f) < 1e-5f);
        EDMP_CHECK(std::fabs(out_l[1] - 2.0f) < 1e-5f);

        // Push next frames [4, 5, 6, 7]: first output MUST be 4.0 (not 5.0 or 6.0!)
        float src_b[4 * 2] = {4.0f, 4.0f, 5.0f, 5.0f, 6.0f, 6.0f, 7.0f, 7.0f};
        EDMP_CHECK(ring.PushInterleaved(src_b, 4u, 101u) == 4u);
        const std::uint32_t g2 = resampler.PullPlanar(ring, out_l, out_r, 8u, 96000u, 48000u);
        EDMP_CHECK(g2 == 2u);
        EDMP_CHECK(std::fabs(out_l[0] - 4.0f) < 1e-5f);
        EDMP_CHECK(std::fabs(out_l[1] - 6.0f) < 1e-5f);

        // Switch rate 48k -> 44.1k without crash or NaN
        EDMP_CHECK(ring.PushInterleaved(src_a, 4u, 102u) == 4u);
        const std::uint32_t g3 = resampler.PullPlanar(ring, out_l, out_r, 4u, 48000u, 48000u);
        EDMP_CHECK(g3 == 4u);
        EDMP_CHECK(ring.PushInterleaved(src_b, 4u, 103u) == 4u);
        const std::uint32_t g4 = resampler.PullPlanar(ring, out_l, out_r, 4u, 44100u, 48000u);
        EDMP_CHECK(g4 >= 3u);
        for (std::uint32_t i = 0u; i < g4; ++i) {
            EDMP_CHECK(std::isfinite(out_l[i]) && std::isfinite(out_r[i]));
        }
    }

    // Test multi-bus single-reader broadcast cache and smooth per-bus gain crossfading.
    {
        class LocalAlloc final : public edmp::wwise::IAkPluginMemAlloc {
        public:
            void* Malloc(std::size_t sz, const char*, edmp::wwise::AkUInt32) override {
                return std::malloc(sz);
            }
            void Free(void* p) override { std::free(p); }
            void* Malign(std::size_t sz, std::size_t, const char*, edmp::wwise::AkUInt32) override {
                return std::malloc(sz);
            }
            void* Realloc(void* p, std::size_t sz, const char*, edmp::wwise::AkUInt32) override {
                return std::realloc(p, sz);
            }
            void* ReallocAligned(void* p, std::size_t sz, std::size_t, const char*,
                                 edmp::wwise::AkUInt32) override {
                return std::realloc(p, sz);
            }
        };
        LocalAlloc alloc;

        edmp::EdmpSourcePluginParam param_cockpit;
        std::uint32_t slot_cockpit = 2u;
        EDMP_CHECK(param_cockpit.Init(&alloc, &slot_cockpit, sizeof(slot_cockpit)) ==
                   edmp::wwise::AK_Success);
        EDMP_CHECK(param_cockpit.BusSlot() == 2u);
        auto* cloned_cockpit = static_cast<edmp::EdmpSourcePluginParam*>(param_cockpit.Clone(&alloc));
        EDMP_CHECK(cloned_cockpit != nullptr && cloned_cockpit->BusSlot() == 2u);

        edmp::EdmpSourcePluginParam param_suit;
        std::uint32_t slot_suit = 6u;
        EDMP_CHECK(param_suit.Init(&alloc, &slot_suit, sizeof(slot_suit)) ==
                   edmp::wwise::AK_Success);
        EDMP_CHECK(param_suit.BusSlot() == 6u);

        edmp::AudioEngineSharedState state{};
        edmp::OwnedSpscAudioRing owned(48000u, 2048u);
        auto ring = owned.View();
        owned.Header()->flags.store(edmp::ipc::kAudioFlagActive, std::memory_order_release);
        owned.Header()->producer_sample_rate.store(48000u, std::memory_order_release);
        state.ring_header.store(owned.Header(), std::memory_order_release);
        state.ring_samples.store(
            reinterpret_cast<float*>(reinterpret_cast<std::uint8_t*>(owned.Header()) +
                                     sizeof(edmp::ipc::AudioRingHeader)),
            std::memory_order_release);
        state.volume.store(1.0f, std::memory_order_release);
        state.current_time_ms.store(1000u, std::memory_order_release);
        state.bus_target_gain[2].store(0.65f, std::memory_order_release);
        state.bus_target_gain[6].store(0.30f, std::memory_order_release);

        edmp::EdmpSourcePlugin voice_cockpit(&state);
        edmp::EdmpSourcePlugin voice_suit(&state);
        edmp::wwise::AkAudioFormat fmt{};
        fmt.uSampleRate = 48000u;
        EDMP_CHECK(voice_cockpit.Init(nullptr, nullptr, cloned_cockpit, fmt) ==
                   edmp::wwise::AK_Success);
        EDMP_CHECK(voice_suit.Init(nullptr, nullptr, &param_suit, fmt) == edmp::wwise::AK_Success);
        EDMP_CHECK(voice_cockpit.BusSlot() == 2u);
        EDMP_CHECK(voice_suit.BusSlot() == 6u);

        std::vector<float> dc(256u * 2u);
        for (std::size_t i = 0u; i < 256u; ++i) {
            dc[i * 2u] = 0.8f;
            dc[i * 2u + 1u] = -0.8f;
        }
        EDMP_CHECK(ring.PushInterleaved(dc.data(), 256u, 1000u) == 256u);

        std::vector<float> planar_a(256u * 2u, 0.0f);
        std::vector<float> planar_b(256u * 2u, 0.0f);
        edmp::wwise::AkAudioBuffer buf_a{};
        buf_a.pData = planar_a.data();
        buf_a.channelConfig.SetStandard(edmp::wwise::AK_SPEAKER_SETUP_STEREO);
        buf_a.uMaxFrames = 256u;
        edmp::wwise::AkAudioBuffer buf_b = buf_a;
        buf_b.pData = planar_b.data();

        // Both voices execute in the same Wwise tick: SPSC ring must be consumed only ONCE (256 frames)
        voice_cockpit.Execute(&buf_a);
        voice_suit.Execute(&buf_b);
        EDMP_CHECK(state.frames_read.load() == 256u);
        EDMP_CHECK(ring.AvailableToRead() == 0u);
        EDMP_CHECK(std::fabs(buf_a.GetChannel(0u)[0] - (0.8f * 0.65f)) < 1e-4f);
        EDMP_CHECK(std::fabs(buf_b.GetChannel(0u)[0] - (0.8f * 0.30f)) < 1e-4f);

        // Crossfade Suit -> Cockpit smoothly without step discontinuity
        state.bus_target_gain[6].store(0.0f, std::memory_order_release);
        state.bus_target_gain[2].store(0.80f, std::memory_order_release);
        EDMP_CHECK(ring.PushInterleaved(dc.data(), 256u, 1000u) == 256u);
        voice_cockpit.Execute(&buf_a);
        voice_suit.Execute(&buf_b);
        EDMP_CHECK(buf_a.GetChannel(0u)[255] > buf_a.GetChannel(0u)[0]);
        EDMP_CHECK(buf_b.GetChannel(0u)[255] < buf_b.GetChannel(0u)[0]);

        for (int tick = 0; tick < 80; ++tick) {
            EDMP_CHECK(ring.PushInterleaved(dc.data(), 256u, 1000u) == 256u);
            voice_cockpit.Execute(&buf_a);
            voice_suit.Execute(&buf_b);
        }
        EDMP_CHECK(std::fabs(buf_a.GetChannel(0u)[255] - (0.8f * 0.80f)) < 0.02f);
        EDMP_CHECK(std::fabs(buf_b.GetChannel(0u)[255]) < 0.01f);

        EDMP_CHECK(cloned_cockpit->Term(&alloc) == edmp::wwise::AK_Success);
    }

    // Stage 1 (Phase B): EdmpVoiceParamBlock (0B/4B/8B/invalid + Clone), 64-slot CAS allocation, Mono/Stereo io_rFormat.
    {
        class LocalAlloc final : public edmp::wwise::IAkPluginMemAlloc {
        public:
            void* Malloc(std::size_t sz, const char*, edmp::wwise::AkUInt32) override {
                return std::malloc(sz);
            }
            void Free(void* ptr) override { std::free(ptr); }
            void* Malign(std::size_t sz, std::size_t, const char*, edmp::wwise::AkUInt32) override {
                return std::malloc(sz);
            }
            void* Realloc(void* ptr, std::size_t sz, const char*, edmp::wwise::AkUInt32) override {
                return std::realloc(ptr, sz);
            }
            void* ReallocAligned(void* ptr, std::size_t sz, std::size_t, const char*,
                                 edmp::wwise::AkUInt32) override {
                return std::realloc(ptr, sz);
            }
        };
        LocalAlloc alloc;

        // 0-byte block -> defaults
        edmp::EdmpSourcePluginParam p0;
        EDMP_CHECK(p0.Init(&alloc, nullptr, 0u) == edmp::wwise::AK_Success);
        EDMP_CHECK(p0.BusSlot() == 0u);
        EDMP_CHECK(p0.ChannelMode() == edmp::VoiceChannelMode::Stereo);

        // 4-byte legacy block -> bus_slot only, channel_mode = Stereo
        std::uint32_t legacy_slot = 5u;
        edmp::EdmpSourcePluginParam p4;
        EDMP_CHECK(p4.Init(&alloc, &legacy_slot, sizeof(legacy_slot)) == edmp::wwise::AK_Success);
        EDMP_CHECK(p4.BusSlot() == 5u);
        EDMP_CHECK(p4.ChannelMode() == edmp::VoiceChannelMode::Stereo);

        // 8-byte EdmpVoiceParamBlock -> bus_slot + channel_mode preserved across Clone()
        edmp::EdmpVoiceParamBlock block8{};
        block8.bus_slot = 3u;
        block8.channel_mode = static_cast<std::uint8_t>(edmp::VoiceChannelMode::SurroundLFE);
        edmp::EdmpSourcePluginParam p8;
        EDMP_CHECK(p8.Init(&alloc, &block8, sizeof(block8)) == edmp::wwise::AK_Success);
        EDMP_CHECK(p8.BusSlot() == 3u);
        EDMP_CHECK(p8.ChannelMode() == edmp::VoiceChannelMode::SurroundLFE);
        auto* p8_clone = static_cast<edmp::EdmpSourcePluginParam*>(p8.Clone(&alloc));
        EDMP_CHECK(p8_clone != nullptr);
        EDMP_CHECK(p8_clone->BusSlot() == 3u);
        EDMP_CHECK(p8_clone->ChannelMode() == edmp::VoiceChannelMode::SurroundLFE);

        // Invalid channel_mode -> normalized to Stereo; out-of-range bus_slot -> 0
        edmp::EdmpVoiceParamBlock bad_block{};
        bad_block.bus_slot = 99u;
        bad_block.channel_mode = 250u;
        edmp::EdmpSourcePluginParam p_bad;
        EDMP_CHECK(p_bad.Init(&alloc, &bad_block, sizeof(bad_block)) == edmp::wwise::AK_Success);
        EDMP_CHECK(p_bad.BusSlot() == 0u);
        EDMP_CHECK(p_bad.ChannelMode() == edmp::VoiceChannelMode::Stereo);

        // io_rFormat verification: Stereo vs MonoL vs SurroundLFE
        edmp::AudioEngineSharedState state{};
        {
            edmp::EdmpSourcePlugin v_stereo(&state);
            edmp::wwise::AkAudioFormat fmt_stereo{};
            fmt_stereo.uSampleRate = 48000u;
            EDMP_CHECK(v_stereo.Init(nullptr, nullptr, &p0, fmt_stereo) == edmp::wwise::AK_Success);
            EDMP_CHECK(fmt_stereo.channelConfig.uNumChannels == 2u);
            EDMP_CHECK(fmt_stereo.channelConfig.uChannelMask == edmp::wwise::AK_SPEAKER_SETUP_STEREO);
            EDMP_CHECK(fmt_stereo.uBlockAlign == 4u);

            edmp::EdmpVoiceParamBlock mono_l_blk{};
            mono_l_blk.bus_slot = 3u;
            mono_l_blk.channel_mode = static_cast<std::uint8_t>(edmp::VoiceChannelMode::MonoL);
            edmp::EdmpSourcePluginParam p_mono_l;
            EDMP_CHECK(p_mono_l.Init(&alloc, &mono_l_blk, sizeof(mono_l_blk)) ==
                       edmp::wwise::AK_Success);

            edmp::EdmpSourcePlugin v_mono(&state);
            edmp::wwise::AkAudioFormat fmt_mono{};
            fmt_mono.uSampleRate = 48000u;
            EDMP_CHECK(v_mono.Init(nullptr, nullptr, &p_mono_l, fmt_mono) ==
                       edmp::wwise::AK_Success);
            EDMP_CHECK(fmt_mono.channelConfig.uNumChannels == 1u);
            EDMP_CHECK(fmt_mono.channelConfig.uChannelMask == edmp::wwise::AK_SPEAKER_SETUP_MONO);
            EDMP_CHECK(fmt_mono.uBlockAlign == 4u);

            edmp::EdmpSourcePlugin v_lfe(&state);
            edmp::wwise::AkAudioFormat fmt_lfe{};
            fmt_lfe.uSampleRate = 48000u;
            EDMP_CHECK(v_lfe.Init(nullptr, nullptr, p8_clone, fmt_lfe) == edmp::wwise::AK_Success);
            EDMP_CHECK(fmt_lfe.channelConfig.uNumChannels == 1u);
            EDMP_CHECK(fmt_lfe.channelConfig.uChannelMask == edmp::wwise::AK_SPEAKER_SETUP_MONO);
            EDMP_CHECK(fmt_lfe.uBlockAlign == 4u);
        }
        EDMP_CHECK(state.active_voice_slots.load() == 0ULL);

        // Dynamic 64-slot allocation: 64 voices succeed, 65th fails, freeing slot 17 allows reuse
        std::vector<edmp::EdmpSourcePlugin*> voices;
        voices.reserve(64u);
        std::uint64_t seen_slots = 0ULL;
        for (std::uint32_t i = 0u; i < 64u; ++i) {
            auto* v = new edmp::EdmpSourcePlugin(&state);
            edmp::wwise::AkAudioFormat fmt{};
            fmt.uSampleRate = 48000u;
            EDMP_CHECK(v->Init(nullptr, nullptr, nullptr, fmt) == edmp::wwise::AK_Success);
            EDMP_CHECK(v->VoiceSlot() < 64u);
            const std::uint64_t bit = 1ULL << v->VoiceSlot();
            EDMP_CHECK((seen_slots & bit) == 0ULL);
            seen_slots |= bit;
            voices.push_back(v);
        }
        EDMP_CHECK(state.active_voice_slots.load() == ~0ULL);

        edmp::EdmpSourcePlugin voice65(&state);
        edmp::wwise::AkAudioFormat fmt65{};
        fmt65.uSampleRate = 48000u;
        EDMP_CHECK(voice65.Init(nullptr, nullptr, nullptr, fmt65) == edmp::wwise::AK_Fail);
        EDMP_CHECK(voice65.VoiceSlot() == edmp::EdmpSourcePlugin::kInvalidVoiceSlot);

        // Release slot 17 (and verify double-Term is safe)
        const std::uint32_t freed_slot = voices[17]->VoiceSlot();
        EDMP_CHECK(voices[17]->Term(nullptr) == edmp::wwise::AK_Success);
        EDMP_CHECK(voices[17]->Term(nullptr) == edmp::wwise::AK_Success);
        EDMP_CHECK(voices[17]->VoiceSlot() == edmp::EdmpSourcePlugin::kInvalidVoiceSlot);

        // 65th voice now succeeds and claims the freed slot
        EDMP_CHECK(voice65.Init(nullptr, nullptr, nullptr, fmt65) == edmp::wwise::AK_Success);
        EDMP_CHECK(voice65.VoiceSlot() == freed_slot);
        EDMP_CHECK(voice65.Term(nullptr) == edmp::wwise::AK_Success);

        for (auto* v : voices) {
            delete v;
        }
        EDMP_CHECK(state.active_voice_slots.load() == 0ULL);
        EDMP_CHECK(p8_clone->Term(&alloc) == edmp::wwise::AK_Success);
    }

    std::cout << "[PASS] Stage 2 tests (SPSC ring wrap/1M+ stress, 44.1->48k resampler, NaN/Inf/clipping, underrun phase, RT fade-out, telemetry, 440Hz tone)\n";
    return 0;
}
