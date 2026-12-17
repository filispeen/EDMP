#include "audio_ring_buffer.h"
#include "audio_source_plugin.h"
#include "test_check.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <thread>
#include <vector>

namespace {

constexpr double kTwoPi = 6.28318530717958647692;

void BindRing(edmp::AudioEngineSharedState& state, edmp::OwnedSpscAudioRing& owned,
              std::uint32_t sample_rate) {
    owned.Header()->flags.store(edmp::ipc::kAudioFlagActive, std::memory_order_release);
    owned.Header()->producer_sample_rate.store(sample_rate, std::memory_order_release);
    state.ring_header.store(owned.Header(), std::memory_order_release);
    state.ring_samples.store(
        reinterpret_cast<float*>(reinterpret_cast<std::uint8_t*>(owned.Header()) +
                                 sizeof(edmp::ipc::AudioRingHeader)),
        std::memory_order_release);
    state.volume.store(1.0f, std::memory_order_release);
    state.current_time_ms.store(1000u, std::memory_order_release);
}

void InitVoice(edmp::EdmpSourcePlugin& voice, std::uint32_t bus_slot,
               edmp::VoiceChannelMode mode, std::uint32_t sample_rate) {
    edmp::EdmpVoiceParamBlock blk{};
    blk.bus_slot = bus_slot;
    blk.channel_mode = static_cast<std::uint8_t>(mode);
    edmp::EdmpSourcePluginParam param;
    EDMP_CHECK(param.Init(nullptr, &blk, sizeof(blk)) == edmp::wwise::AK_Success);

    edmp::wwise::AkAudioFormat fmt{};
    fmt.uSampleRate = sample_rate;
    EDMP_CHECK(voice.Init(nullptr, nullptr, &param, fmt) == edmp::wwise::AK_Success);
}

edmp::wwise::AkAudioBuffer MakeMonoBuffer(std::vector<float>& storage, std::uint32_t frames) {
    storage.assign(frames, 99.0f);
    edmp::wwise::AkAudioBuffer buf{};
    buf.pData = storage.data();
    buf.channelConfig.SetStandard(edmp::wwise::AK_SPEAKER_SETUP_MONO);
    buf.uMaxFrames = static_cast<edmp::wwise::AkUInt16>(frames);
    return buf;
}

edmp::wwise::AkAudioBuffer MakeStereoBuffer(std::vector<float>& storage, std::uint32_t frames) {
    storage.assign(static_cast<std::size_t>(frames) * 2u, 99.0f);
    edmp::wwise::AkAudioBuffer buf{};
    buf.pData = storage.data();
    buf.channelConfig.SetStandard(edmp::wwise::AK_SPEAKER_SETUP_STEREO);
    buf.uMaxFrames = static_cast<edmp::wwise::AkUInt16>(frames);
    return buf;
}

void TestSixSurroundPlusDuplicateVoicesSinglePop() {
    edmp::AudioEngineSharedState state{};
    edmp::OwnedSpscAudioRing owned(48000u, 4096u);
    auto ring = owned.View();
    BindRing(state, owned, 48000u);
    state.bus_target_gain[3].store(0.80f, std::memory_order_release);

    edmp::EdmpSourcePlugin v_fl(&state), v_fr(&state), v_c(&state), v_rl(&state), v_rr(&state),
        v_lfe(&state), v_dup_a(&state), v_dup_b(&state), v_mono_r(&state), v_mono_sum(&state);

    InitVoice(v_fl, 3u, edmp::VoiceChannelMode::SurroundFL, 48000u);
    InitVoice(v_fr, 3u, edmp::VoiceChannelMode::SurroundFR, 48000u);
    InitVoice(v_c, 3u, edmp::VoiceChannelMode::SurroundC, 48000u);
    InitVoice(v_rl, 3u, edmp::VoiceChannelMode::SurroundRL, 48000u);
    InitVoice(v_rr, 3u, edmp::VoiceChannelMode::SurroundRR, 48000u);
    InitVoice(v_lfe, 3u, edmp::VoiceChannelMode::SurroundLFE, 48000u);
    // Two identical instances of the same event (same bus_slot & channel_mode)
    InitVoice(v_dup_a, 3u, edmp::VoiceChannelMode::MonoL, 48000u);
    InitVoice(v_dup_b, 3u, edmp::VoiceChannelMode::MonoL, 48000u);
    InitVoice(v_mono_r, 3u, edmp::VoiceChannelMode::MonoR, 48000u);
    InitVoice(v_mono_sum, 3u, edmp::VoiceChannelMode::MonoSum, 48000u);

    // Push 2 ticks worth of stereo PCM (512 frames): L = +0.6, R = -0.2
    std::vector<float> pcm(512u * 2u);
    for (std::size_t i = 0u; i < 512u; ++i) {
        pcm[i * 2u] = 0.6f;
        pcm[i * 2u + 1u] = -0.2f;
    }
    EDMP_CHECK(ring.PushInterleaved(pcm.data(), 512u, 1000u) == 512u);

    std::vector<float> s_fl, s_fr, s_c, s_rl, s_rr, s_lfe, s_da, s_db, s_mr, s_ms;
    auto b_fl = MakeMonoBuffer(s_fl, 256u);
    auto b_fr = MakeMonoBuffer(s_fr, 256u);
    auto b_c = MakeMonoBuffer(s_c, 256u);
    auto b_rl = MakeMonoBuffer(s_rl, 256u);
    auto b_rr = MakeMonoBuffer(s_rr, 256u);
    auto b_lfe = MakeMonoBuffer(s_lfe, 256u);
    auto b_da = MakeMonoBuffer(s_da, 256u);
    auto b_db = MakeMonoBuffer(s_db, 256u);
    auto b_mr = MakeMonoBuffer(s_mr, 256u);
    auto b_ms = MakeMonoBuffer(s_ms, 256u);

    // Execute all 10 voices in a single Wwise tick: must pop SPSC ring exactly ONCE (256 frames)
    v_dup_a.Execute(&b_da);
    EDMP_CHECK(!state.rt_cache.surround_computed_this_tick);  // lazy: not computed yet for MonoL
    v_fl.Execute(&b_fl);
    EDMP_CHECK(state.rt_cache.surround_computed_this_tick);   // computed on first Surround* voice
    v_fr.Execute(&b_fr);
    v_c.Execute(&b_c);
    v_rl.Execute(&b_rl);
    v_rr.Execute(&b_rr);
    v_lfe.Execute(&b_lfe);
    v_dup_b.Execute(&b_db);
    v_mono_r.Execute(&b_mr);
    v_mono_sum.Execute(&b_ms);

    EDMP_CHECK(state.frames_read.load() == 256u);
    EDMP_CHECK(ring.AvailableToRead() == 256u);  // second tick still untouched in ring

    // Verify MonoL, MonoR, MonoSum, FL, FR math with bus_target_gain[3] == 0.80
    EDMP_CHECK(std::fabs(s_da[0] - (0.6f * 0.80f)) < 1e-4f);
    EDMP_CHECK(std::fabs(s_db[0] - (0.6f * 0.80f)) < 1e-4f);
    EDMP_CHECK(std::fabs(s_mr[0] - (-0.2f * 0.80f)) < 1e-4f);
    EDMP_CHECK(std::fabs(s_ms[0] - (0.2f * 0.80f)) < 1e-4f);
    const float expected_fl = (0.78f * 0.6f - 0.18f * (-0.2f)) * 0.80f;
    const float expected_fr = (0.78f * (-0.2f) - 0.18f * 0.6f) * 0.80f;
    EDMP_CHECK(std::fabs(s_fl[0] - expected_fl) < 1e-4f);
    EDMP_CHECK(std::fabs(s_fr[0] - expected_fr) < 1e-4f);
}

void TestMismatchedMaxFramesNoDoublePop() {
    edmp::AudioEngineSharedState state{};
    edmp::OwnedSpscAudioRing owned(48000u, 4096u);
    auto ring = owned.View();
    BindRing(state, owned, 48000u);

    edmp::EdmpSourcePlugin v1(&state), v2(&state), v3(&state);
    InitVoice(v1, 0u, edmp::VoiceChannelMode::Stereo, 48000u);
    InitVoice(v2, 0u, edmp::VoiceChannelMode::MonoL, 48000u);
    InitVoice(v3, 0u, edmp::VoiceChannelMode::SurroundFL, 48000u);

    // Push 1024 frames of ramp into ring
    std::vector<float> pcm(1024u * 2u);
    for (std::uint32_t i = 0u; i < 1024u; ++i) {
        const float v = static_cast<float>(i + 1u) / 2048.0f;
        pcm[i * 2u] = v;
        pcm[i * 2u + 1u] = 0.0f;
    }
    EDMP_CHECK(ring.PushInterleaved(pcm.data(), 1024u, 1000u) == 1024u);

    // Voice 1 requests 512 frames -> pumps 512 frames from ring
    std::vector<float> s1, s2, s3;
    auto b1 = MakeStereoBuffer(s1, 512u);
    auto b2 = MakeMonoBuffer(s2, 256u);
    auto b3 = MakeMonoBuffer(s3, 1024u);

    v1.Execute(&b1);
    EDMP_CHECK(state.frames_read.load() == 512u);
    EDMP_CHECK(ring.AvailableToRead() == 512u);

    // Voice 2 requests 256 frames -> reads prefix [0..256), NO second pop!
    v2.Execute(&b2);
    EDMP_CHECK(state.frames_read.load() == 512u);
    EDMP_CHECK(ring.AvailableToRead() == 512u);
    EDMP_CHECK(b2.uValidFrames == 256u);
    EDMP_CHECK(std::fabs(s2[0] - (1.0f / 2048.0f)) < 1e-5f);
    EDMP_CHECK(std::fabs(s2[255] - (256.0f / 2048.0f)) < 1e-5f);

    // Voice 3 requests 1024 frames -> reads [0..512) and zero-pads [512..1024), NO second pop!
    v3.Execute(&b3);
    EDMP_CHECK(state.frames_read.load() == 512u);
    EDMP_CHECK(ring.AvailableToRead() == 512u);
    EDMP_CHECK(b3.uValidFrames == 1024u);
    EDMP_CHECK(std::fabs(s3[511] - (0.78f * (512.0f / 2048.0f))) < 1e-5f);
    for (std::uint32_t i = 512u; i < 1024u; ++i) {
        EDMP_CHECK(s3[i] == 0.0f);
    }
}

void TestMidTickResetDoesNotDoublePopOrClearCache() {
    edmp::AudioEngineSharedState state{};
    edmp::OwnedSpscAudioRing owned(48000u, 4096u);
    auto ring = owned.View();
    BindRing(state, owned, 48000u);

    edmp::EdmpSourcePlugin v0(&state), v1(&state);
    InitVoice(v0, 0u, edmp::VoiceChannelMode::MonoL, 48000u);
    InitVoice(v1, 1u, edmp::VoiceChannelMode::MonoL, 48000u);

    // Push 2 blocks of 256 frames: block A = 0.5, block B = -0.5
    std::vector<float> pcm(512u * 2u);
    for (std::size_t i = 0u; i < 256u; ++i) {
        pcm[i * 2u] = 0.5f;
        pcm[i * 2u + 1u] = 0.5f;
    }
    for (std::size_t i = 256u; i < 512u; ++i) {
        pcm[i * 2u] = -0.5f;
        pcm[i * 2u + 1u] = -0.5f;
    }
    EDMP_CHECK(ring.PushInterleaved(pcm.data(), 512u, 1000u) == 512u);

    std::vector<float> s0, s1;
    auto b0 = MakeMonoBuffer(s0, 256u);
    auto b1 = MakeMonoBuffer(s1, 256u);

    // v0 pumps block A (0.5)
    v0.Execute(&b0);
    EDMP_CHECK(state.frames_read.load() == 256u);
    EDMP_CHECK(std::fabs(s0[0] - 0.5f) < 1e-5f);

    // Mid-tick Reset() on v0 must NOT reset rt_cache or clear v0's served_mask bit
    EDMP_CHECK(v0.Reset() == edmp::wwise::AK_Success);

    // v1 executes in the same tick -> must still read block A (0.5) with zero extra pop
    v1.Execute(&b1);
    EDMP_CHECK(state.frames_read.load() == 256u);
    EDMP_CHECK(ring.AvailableToRead() == 256u);
    EDMP_CHECK(std::fabs(s1[0] - 0.5f) < 1e-5f);
}

void TestHaasDelayAcrossSampleRates(std::uint32_t sample_rate) {
    edmp::AudioEngineSharedState state{};
    edmp::OwnedSpscAudioRing owned(sample_rate, 16384u);
    auto ring = owned.View();
    BindRing(state, owned, sample_rate);

    edmp::EdmpSourcePlugin v_fl(&state), v_rl(&state), v_rr(&state);
    InitVoice(v_fl, 0u, edmp::VoiceChannelMode::SurroundFL, sample_rate);
    InitVoice(v_rl, 0u, edmp::VoiceChannelMode::SurroundRL, sample_rate);
    InitVoice(v_rr, 0u, edmp::VoiceChannelMode::SurroundRR, sample_rate);

    // Push pure side impulse (L = +1.0, R = -1.0 at sample 0, zeros thereafter)
    const std::uint32_t total_frames = 8192u;
    std::vector<float> pcm(total_frames * 2u, 0.0f);
    pcm[0] = 1.0f;
    pcm[1] = -1.0f;
    EDMP_CHECK(ring.PushInterleaved(pcm.data(), total_frames, 1000u) == total_frames);

    std::vector<float> all_fl, all_rl, all_rr;
    all_fl.reserve(total_frames);
    all_rl.reserve(total_frames);
    all_rr.reserve(total_frames);

    std::vector<float> s_fl, s_rl, s_rr;
    for (std::uint32_t off = 0u; off < total_frames; off += 1024u) {
        auto b_fl = MakeMonoBuffer(s_fl, 1024u);
        auto b_rl = MakeMonoBuffer(s_rl, 1024u);
        auto b_rr = MakeMonoBuffer(s_rr, 1024u);
        v_fl.Execute(&b_fl);
        v_rl.Execute(&b_rl);
        v_rr.Execute(&b_rr);
        all_fl.insert(all_fl.end(), s_fl.begin(), s_fl.end());
        all_rl.insert(all_rl.end(), s_rl.begin(), s_rl.end());
        all_rr.insert(all_rr.end(), s_rr.begin(), s_rr.end());
    }

    auto find_first_nonzero = [](const std::vector<float>& v) -> std::int32_t {
        for (std::size_t i = 0u; i < v.size(); ++i) {
            if (std::fabs(v[i]) > 1e-6f) {
                return static_cast<std::int32_t>(i);
            }
        }
        return -1;
    };

    const std::int32_t idx_fl = find_first_nonzero(all_fl);
    const std::int32_t idx_rl = find_first_nonzero(all_rl);
    const std::int32_t idx_rr = find_first_nonzero(all_rr);

    const std::int32_t expected_rl = static_cast<std::int32_t>(
        std::clamp<long long>(std::llround(0.0110 * static_cast<double>(sample_rate)), 1LL, 8191LL));
    const std::int32_t expected_rr = static_cast<std::int32_t>(
        std::clamp<long long>(std::llround(0.0155 * static_cast<double>(sample_rate)), 1LL, 8191LL));

    EDMP_CHECK(idx_fl == 0);
    EDMP_CHECK(idx_rl == expected_rl);
    EDMP_CHECK(idx_rr == expected_rr);
    EDMP_CHECK(all_rl[static_cast<std::size_t>(idx_rl)] > 0.0f);
    EDMP_CHECK(all_rr[static_cast<std::size_t>(idx_rr)] < 0.0f);

    // Verify finite, <= 1.0, and zero denormals across all outputs
    for (std::size_t i = 0u; i < total_frames; ++i) {
        for (float v : {all_fl[i], all_rl[i], all_rr[i]}) {
            EDMP_CHECK(std::isfinite(v));
            EDMP_CHECK(std::fabs(v) <= 1.0f);
            EDMP_CHECK(v == 0.0f || std::fabs(v) >= 1e-20f);
        }
    }
}

void TestLfeAndCenterFrequencyResponse() {
    auto measure_steady_peak = [](edmp::VoiceChannelMode mode, double freq_hz) -> float {
        edmp::AudioEngineSharedState state{};
        edmp::OwnedSpscAudioRing owned(48000u, 8192u);
        auto ring = owned.View();
        BindRing(state, owned, 48000u);

        edmp::EdmpSourcePlugin voice(&state);
        InitVoice(voice, 0u, mode, 48000u);

        double phase = 0.0;
        const double inc = (kTwoPi * freq_hz) / 48000.0;
        float steady_peak = 0.0f;
        std::vector<float> s;
        for (int blk = 0; blk < 24; ++blk) {
            std::vector<float> pcm(512u * 2u);
            for (std::uint32_t i = 0u; i < 512u; ++i) {
                const float x = (freq_hz <= 0.0) ? 0.8f : (static_cast<float>(std::sin(phase)) * 0.8f);
                pcm[i * 2u] = x;
                pcm[i * 2u + 1u] = x;
                phase += inc;
            }
            EDMP_CHECK(ring.PushInterleaved(pcm.data(), 512u, 1000u) == 512u);
            auto buf = MakeMonoBuffer(s, 512u);
            voice.Execute(&buf);
            if (blk >= 16) {
                for (float v : s) {
                    steady_peak = std::max(steady_peak, std::fabs(v));
                }
            }
        }
        return steady_peak;
    };

    // LFE 95 Hz 2-pole Butterworth LPF: 50 Hz passes strongly, 1 kHz strongly attenuated
    const float lfe_50 = measure_steady_peak(edmp::VoiceChannelMode::SurroundLFE, 50.0);
    const float lfe_1k = measure_steady_peak(edmp::VoiceChannelMode::SurroundLFE, 1000.0);
    EDMP_CHECK(lfe_50 > 0.40f);
    EDMP_CHECK(lfe_1k < lfe_50 * 0.05f);

    // Center 120 Hz 1-pole HPF: DC & 30 Hz attenuated relative to 1 kHz
    const float c_dc = measure_steady_peak(edmp::VoiceChannelMode::SurroundC, 0.0);
    const float c_30 = measure_steady_peak(edmp::VoiceChannelMode::SurroundC, 30.0);
    const float c_1k = measure_steady_peak(edmp::VoiceChannelMode::SurroundC, 1000.0);
    EDMP_CHECK(c_1k > 0.35f);
    EDMP_CHECK(c_dc < 0.01f);
    EDMP_CHECK(c_30 < c_1k * 0.35f);

    // Rear RL 7 kHz 1-pole LPF on side channel (L=+x, R=-x): 1 kHz passes strongly, 18 kHz attenuated
    auto measure_side_peak = [](edmp::VoiceChannelMode mode, double freq_hz) -> float {
        edmp::AudioEngineSharedState state{};
        edmp::OwnedSpscAudioRing owned(48000u, 8192u);
        auto ring = owned.View();
        BindRing(state, owned, 48000u);

        edmp::EdmpSourcePlugin voice(&state);
        InitVoice(voice, 0u, mode, 48000u);

        double phase = 0.0;
        const double inc = (kTwoPi * freq_hz) / 48000.0;
        float steady_peak = 0.0f;
        std::vector<float> s;
        for (int blk = 0; blk < 16; ++blk) {
            std::vector<float> pcm(512u * 2u);
            for (std::uint32_t i = 0u; i < 512u; ++i) {
                const float x = static_cast<float>(std::sin(phase)) * 0.8f;
                pcm[i * 2u] = x;
                pcm[i * 2u + 1u] = -x;
                phase += inc;
            }
            EDMP_CHECK(ring.PushInterleaved(pcm.data(), 512u, 1000u) == 512u);
            auto buf = MakeMonoBuffer(s, 512u);
            voice.Execute(&buf);
            if (blk >= 8) {
                for (float v : s) {
                    steady_peak = std::max(steady_peak, std::fabs(v));
                }
            }
        }
        return steady_peak;
    };
    const float rl_1k = measure_side_peak(edmp::VoiceChannelMode::SurroundRL, 1000.0);
    const float rl_18k = measure_side_peak(edmp::VoiceChannelMode::SurroundRL, 18000.0);
    EDMP_CHECK(rl_1k > 0.25f);
    EDMP_CHECK(rl_18k < rl_1k * 0.65f);
}

void TestRtThreadGuard() {
    edmp::AudioEngineSharedState state{};
    edmp::OwnedSpscAudioRing owned(48000u, 2048u);
    auto ring = owned.View();
    BindRing(state, owned, 48000u);

    edmp::EdmpSourcePlugin v0(&state), v1(&state);
    InitVoice(v0, 0u, edmp::VoiceChannelMode::MonoL, 48000u);
    InitVoice(v1, 0u, edmp::VoiceChannelMode::MonoR, 48000u);

    std::vector<float> pcm(512u * 2u, 0.7f);
    EDMP_CHECK(ring.PushInterleaved(pcm.data(), 512u, 1000u) == 512u);

    // Main thread latches rt_thread_id on first Execute()
    std::vector<float> s0;
    auto b0 = MakeMonoBuffer(s0, 256u);
    v0.Execute(&b0);
    EDMP_CHECK(state.rt_thread_id.load() != 0u);
    EDMP_CHECK(state.unexpected_rt_thread_calls.load() == 0u);
    EDMP_CHECK(state.frames_read.load() == 256u);
    EDMP_CHECK(ring.AvailableToRead() == 256u);

    // Foreign thread calling Execute() must NOT touch SPSC ring or rt_cache, must output silence
    bool foreign_ok = false;
    std::thread foreign([&] {
        std::vector<float> sf;
        auto bf = MakeMonoBuffer(sf, 256u);
        v1.Execute(&bf);
        bool all_zero = (bf.eState == edmp::wwise::AK_DataReady && bf.uValidFrames == 256u);
        for (float v : sf) {
            if (v != 0.0f) {
                all_zero = false;
                break;
            }
        }
        foreign_ok = all_zero;
    });
    foreign.join();

    EDMP_CHECK(foreign_ok);
    EDMP_CHECK(state.unexpected_rt_thread_calls.load() == 1u);
    EDMP_CHECK(state.frames_read.load() == 256u);
    EDMP_CHECK(ring.AvailableToRead() == 256u);

    // After rt_reset_epoch increments, a new thread can cleanly take ownership
    state.rt_reset_epoch.fetch_add(1u, std::memory_order_acq_rel);
    bool relatch_ok = false;
    std::thread new_rt([&] {
        std::vector<float> sn;
        auto bn = MakeMonoBuffer(sn, 256u);
        v1.Execute(&bn);
        relatch_ok = (bn.eState == edmp::wwise::AK_DataReady && std::fabs(sn[0] - 0.7f) < 1e-4f);
    });
    new_rt.join();
    EDMP_CHECK(relatch_ok);
    EDMP_CHECK(state.unexpected_rt_thread_calls.load() == 1u);
    EDMP_CHECK(state.frames_read.load() == 512u);

    // Dropping active_voice_slots to 0 via Term() automatically bumps rt_reset_epoch,
    // resets rt_cache, and allows a fresh thread to take RT ownership cleanly.
    const std::uint32_t epoch_before_zero = state.rt_reset_epoch.load();
    EDMP_CHECK(v0.Term(nullptr) == edmp::wwise::AK_Success);
    EDMP_CHECK(state.rt_reset_epoch.load() == epoch_before_zero);  // v1 still active
    EDMP_CHECK(v1.Term(nullptr) == edmp::wwise::AK_Success);
    EDMP_CHECK(state.active_voice_slots.load() == 0ULL);
    EDMP_CHECK(state.rt_reset_epoch.load() == epoch_before_zero + 1u);

    edmp::EdmpSourcePlugin v_fresh(&state);
    InitVoice(v_fresh, 0u, edmp::VoiceChannelMode::MonoL, 48000u);
    EDMP_CHECK(ring.PushInterleaved(pcm.data(), 256u, 1000u) == 256u);
    bool zero_reset_ok = false;
    std::thread fresh_rt([&] {
        std::vector<float> sf;
        auto bf = MakeMonoBuffer(sf, 256u);
        v_fresh.Execute(&bf);
        zero_reset_ok = (bf.eState == edmp::wwise::AK_DataReady && std::fabs(sf[0] - 0.7f) < 1e-4f);
    });
    fresh_rt.join();
    EDMP_CHECK(zero_reset_ok);
    EDMP_CHECK(state.unexpected_rt_thread_calls.load() == 1u);
}

void TestTenSurroundVoicesSinglePopAndDspBounds() {
    auto state = std::make_unique<edmp::AudioEngineSharedState>();
    edmp::OwnedSpscAudioRing owned(48000u, 8192u);
    auto ring = owned.View();
    BindRing(*state, owned, 48000u);

    constexpr edmp::VoiceChannelMode kModes[10] = {
        edmp::VoiceChannelMode::SurroundFL,  edmp::VoiceChannelMode::SurroundFR,
        edmp::VoiceChannelMode::SurroundC,   edmp::VoiceChannelMode::SurroundRL,
        edmp::VoiceChannelMode::SurroundRR,  edmp::VoiceChannelMode::SurroundLFE,
        edmp::VoiceChannelMode::SurroundSL,  edmp::VoiceChannelMode::SurroundSR,
        edmp::VoiceChannelMode::SurroundFWL, edmp::VoiceChannelMode::SurroundFWR,
    };

    std::vector<std::unique_ptr<edmp::EdmpSourcePlugin>> voices;
    voices.reserve(10u);
    for (std::size_t i = 0u; i < 10u; ++i) {
        auto v = std::make_unique<edmp::EdmpSourcePlugin>(state.get());
        InitVoice(*v, 2u, kModes[i], 48000u);
        voices.push_back(std::move(v));
    }

    // Push 2 blocks of asymmetric stereo audio so Haas delays and LPF settle and all channels are excited.
    constexpr std::uint32_t kBlock = 1024u;
    std::vector<float> pcm(kBlock * 2u);
    for (std::uint32_t tick = 0u; tick < 2u; ++tick) {
        for (std::uint32_t i = 0u; i < kBlock; ++i) {
            const double t = static_cast<double>(tick * kBlock + i) / 48000.0;
            pcm[i * 2u] = static_cast<float>(0.65 * std::sin(2.0 * 3.141592653589793 * 440.0 * t));
            pcm[i * 2u + 1u] =
                static_cast<float>(0.55 * std::sin(2.0 * 3.141592653589793 * 880.0 * t + 0.7));
        }
        EDMP_CHECK(ring.PushInterleaved(pcm.data(), kBlock, 1000u) == kBlock);

        const std::uint64_t read_before = owned.Header()->read_pos.load();
        const std::uint64_t frames_before = state->frames_read.load();

        std::array<float, 10> peaks{};
        for (std::size_t i = 0u; i < 10u; ++i) {
            std::vector<float> out;
            auto buf = MakeMonoBuffer(out, kBlock);
            voices[i]->Execute(&buf);
            EDMP_CHECK(buf.eState == edmp::wwise::AK_DataReady);
            EDMP_CHECK(buf.uValidFrames == kBlock);
            float pk = 0.0f;
            for (float s : out) {
                EDMP_CHECK(std::isfinite(s));
                pk = std::max(pk, std::fabs(s));
            }
            EDMP_CHECK(pk <= 1.0f);
            peaks[i] = pk;
        }

        // Exactly 1 SPSC pop of kBlock frames for all 10 surround voices combined!
        EDMP_CHECK(owned.Header()->read_pos.load() - read_before == kBlock);
        EDMP_CHECK(state->frames_read.load() - frames_before == kBlock);

        if (tick == 1u) {
            // SL(6), SR(7), FWL(8), FWR(9) must all be non-zero, finite, and <= 1.0f
            EDMP_CHECK(peaks[6] > 0.05f && peaks[6] <= 1.0f);
            EDMP_CHECK(peaks[7] > 0.05f && peaks[7] <= 1.0f);
            EDMP_CHECK(peaks[8] > 0.05f && peaks[8] <= 1.0f);
            EDMP_CHECK(peaks[9] > 0.05f && peaks[9] <= 1.0f);
        }
    }

    // Also verify 384 kHz Haas index clamping with asymmetric L/R (non-zero side signal)
    auto state_384 = std::make_unique<edmp::AudioEngineSharedState>();
    edmp::OwnedSpscAudioRing owned_384(384000u, 8192u);
    auto ring_384 = owned_384.View();
    BindRing(*state_384, owned_384, 384000u);
    edmp::EdmpSourcePlugin v_sl(state_384.get()), v_fwl(state_384.get());
    InitVoice(v_sl, 2u, edmp::VoiceChannelMode::SurroundSL, 384000u);
    InitVoice(v_fwl, 2u, edmp::VoiceChannelMode::SurroundFWL, 384000u);
    std::vector<float> pcm_384(2048u * 2u);
    for (std::uint32_t i = 0u; i < 2048u; ++i) {
        pcm_384[i * 2u] = 0.5f;
        pcm_384[i * 2u + 1u] = -0.5f;
    }
    EDMP_CHECK(ring_384.PushInterleaved(pcm_384.data(), 2048u, 1000u) == 2048u);
    std::vector<float> out_sl, out_fwl;
    auto b_sl = MakeMonoBuffer(out_sl, 2048u);
    auto b_fwl = MakeMonoBuffer(out_fwl, 2048u);
    v_sl.Execute(&b_sl);
    v_fwl.Execute(&b_fwl);
    float pk_sl = 0.0f, pk_fwl = 0.0f;
    for (float s : out_sl) {
        EDMP_CHECK(std::isfinite(s) && std::fabs(s) <= 1.0f);
        pk_sl = std::max(pk_sl, std::fabs(s));
    }
    for (float s : out_fwl) {
        EDMP_CHECK(std::isfinite(s) && std::fabs(s) <= 1.0f);
        pk_fwl = std::max(pk_fwl, std::fabs(s));
    }
    EDMP_CHECK(pk_sl > 0.05f && pk_fwl > 0.05f);
}

}  // namespace

int main() {
    TestSixSurroundPlusDuplicateVoicesSinglePop();
    TestTenSurroundVoicesSinglePopAndDspBounds();
    TestMismatchedMaxFramesNoDoublePop();
    TestMidTickResetDoesNotDoublePopOrClearCache();
    TestHaasDelayAcrossSampleRates(48000u);
    TestHaasDelayAcrossSampleRates(192000u);
    TestHaasDelayAcrossSampleRates(384000u);
    TestLfeAndCenterFrequencyResponse();
    TestRtThreadGuard();

    std::cout << "[PASS] Stage 9 tests (RtBroadcastCache v2: 6-speaker surround, mismatched max_frames, mid-tick Reset, Haas 48k/192k/384k, LFE/C filters, RT thread guard)\n";
    return 0;
}
