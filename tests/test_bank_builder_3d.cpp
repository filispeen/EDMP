#include "edmp_engine.h"
#include "test_check.h"
#include "wwise_bank_builder.h"
#include "wwise_hirc_inspector.h"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <limits>
#include <vector>

namespace {

std::uint32_t ReadLe32(const std::vector<std::uint8_t>& b, std::size_t off) {
    return static_cast<std::uint32_t>(b[off]) |
           (static_cast<std::uint32_t>(b[off + 1u]) << 8u) |
           (static_cast<std::uint32_t>(b[off + 2u]) << 16u) |
           (static_cast<std::uint32_t>(b[off + 3u]) << 24u);
}

void PushU8(std::vector<std::uint8_t>& b, std::uint8_t v) { b.push_back(v); }
void PushI8(std::vector<std::uint8_t>& b, std::int8_t v) {
    b.push_back(static_cast<std::uint8_t>(v));
}
void PushU16(std::vector<std::uint8_t>& b, std::uint16_t v) {
    b.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    b.push_back(static_cast<std::uint8_t>((v >> 8u) & 0xFFu));
}
void PushU32(std::vector<std::uint8_t>& b, std::uint32_t v) {
    b.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    b.push_back(static_cast<std::uint8_t>((v >> 8u) & 0xFFu));
    b.push_back(static_cast<std::uint8_t>((v >> 16u) & 0xFFu));
    b.push_back(static_cast<std::uint8_t>((v >> 24u) & 0xFFu));
}
void PushF32(std::vector<std::uint8_t>& b, float v) {
    std::uint32_t bits = 0u;
    std::memcpy(&bits, &v, sizeof(bits));
    PushU32(b, bits);
}

edmp::BankBuildParams MakeBase2DParams() {
    edmp::BankBuildParams p{};
    p.bank_generator_version = 135u;
    p.override_bus_id = 0x80C77EB0u;  // CockpitAmbience
    p.enable_game_aux_sends = true;
    p.param_bus_slot = 0u;
    p.channel_mode = edmp::VoiceChannelMode::Stereo;
    p.spatial_3d = false;
    return p;
}

void Test2DRegressionByteExact() {
    const auto p = MakeBase2DParams();
    const auto bytes = edmp::BuildRoutingSoundBank(p);
    // Exact legacy 2D bank size (BKHD 28B + HIRC 165B = 193B)
    EDMP_CHECK(bytes.size() == 193u);

    const auto summary = edmp::ValidateSoundBankStructure(bytes);
    EDMP_CHECK(summary.valid);
    EDMP_CHECK(!summary.has_attenuation);
    EDMP_CHECK(!summary.has_spatial_3d);
    EDMP_CHECK(summary.bank_generator_version == 135u);
    EDMP_CHECK(summary.hirc_object_count == 6u);

    // CAkSound is obj1: check PropBundle == 0, RangedPropBundle == 0, uBitsPos == 0x00, Aux == 0x06
    const std::size_t obj0 = 8u + summary.bkhd_chunk_size + 12u;
    EDMP_CHECK(bytes[obj0] == 0x11u);
    const std::size_t obj1 = obj0 + 5u + ReadLe32(bytes, obj0 + 1u);
    EDMP_CHECK(bytes[obj1] == 0x02u);
    // Payload starts at obj1 + 5; cProps at +34, cRanged at +35, uBitsPos at +36, Aux at +37
    EDMP_CHECK(bytes[obj1 + 5u + 34u] == 0x00u);
    EDMP_CHECK(bytes[obj1 + 5u + 35u] == 0x00u);
    EDMP_CHECK(bytes[obj1 + 5u + 36u] == 0x00u);
    EDMP_CHECK(bytes[obj1 + 5u + 37u] == 0x06u);
    EDMP_CHECK(ReadLe32(bytes, obj1 + 5u + 38u) == 0u);  // reflectionsAuxBus == 0
}

void Test3DBankWithAttenuationAndExactOffsets() {
    auto p = MakeBase2DParams();
    p.param_bus_slot = 3u;
    p.channel_mode = edmp::VoiceChannelMode::MonoL;
    p.spatial_3d = true;
    p.spatial_orientation = true;
    p.enable_attenuation = true;
    p.attenuation_id = 0x55AA1234u;
    p.attenuation.lpf = {
        0u,
        {
            {0.0f, 0.0f, edmp::wwise::AkCurveInterpolation_Linear},
            {20.0f, 35.0f, edmp::wwise::AkCurveInterpolation_Linear},
        },
    };
    p.attenuation.spread = {
        0u,
        {
            {0.0f, 60.0f, edmp::wwise::AkCurveInterpolation_Linear},
            {10.0f, 0.0f, edmp::wwise::AkCurveInterpolation_Linear},
        },
    };

    const auto bytes = edmp::BuildRoutingSoundBank(p);
    EDMP_CHECK(!bytes.empty());

    const auto summary = edmp::ValidateSoundBankStructure(bytes);
    EDMP_CHECK(summary.valid);
    EDMP_CHECK(summary.has_attenuation);
    EDMP_CHECK(summary.has_spatial_3d);
    EDMP_CHECK(summary.hirc_object_count == 7u);

    // Walk HIRC objects: obj0 = CAkAttenuation (0x0E), obj1 = CAkFxCustom (0x11), obj2 = CAkSound (0x02)
    const std::size_t obj0 = 8u + summary.bkhd_chunk_size + 12u;
    EDMP_CHECK(bytes[obj0] == 0x0Eu);
    EDMP_CHECK(ReadLe32(bytes, obj0 + 5u) == p.attenuation_id);

    const std::size_t obj1 = obj0 + 5u + ReadLe32(bytes, obj0 + 1u);
    EDMP_CHECK(bytes[obj1] == 0x11u);
    EDMP_CHECK(ReadLe32(bytes, obj1 + 5u) == p.fx_custom_id);

    const std::size_t obj2 = obj1 + 5u + ReadLe32(bytes, obj1 + 1u);
    EDMP_CHECK(bytes[obj2] == 0x02u);
    EDMP_CHECK(ReadLe32(bytes, obj2 + 5u) == p.sound_id);

    // Inside CAkSound payload (obj2 + 5):
    // +34: cProps == 1, +35: pID == 0x46 (AttenuationID), +36..+39: attenuation_id, +40: cRanged == 0
    // +41: uBitsPos == 0x03, +42: uBits3D == 0x0a, +43: AuxParams::byBitVector == 0x06, +44..+47: reflectionsAuxBus == 0
    const std::size_t snd = obj2 + 5u;
    EDMP_CHECK(bytes[snd + 34u] == 1u);
    EDMP_CHECK(bytes[snd + 35u] == edmp::kAkPropIdAttenuationId);
    EDMP_CHECK(ReadLe32(bytes, snd + 36u) == p.attenuation_id);
    EDMP_CHECK(bytes[snd + 40u] == 0u);
    EDMP_CHECK(bytes[snd + 41u] == 0x03u);
    EDMP_CHECK(bytes[snd + 42u] == 0x0Au);
    EDMP_CHECK(bytes[snd + 43u] == 0x06u);
    EDMP_CHECK(ReadLe32(bytes, snd + 44u) == 0u);

    // Verify Phase A HIRC inspector also parses our generated 3D bank cleanly
    const auto inspected = edmp::InspectBankMemoryFor3DSchema(bytes.data(), bytes.size());
    EDMP_CHECK(inspected.valid_bkhd_v135);
    EDMP_CHECK(inspected.sound_3d.found);
    EDMP_CHECK(inspected.sound_3d.object_id == p.sound_id);
    EDMP_CHECK(inspected.sound_3d.u_bits_positioning == 0x03u);
    EDMP_CHECK(inspected.attenuation.found);
    EDMP_CHECK(inspected.attenuation.object_id == p.attenuation_id);

    // Check spatial_orientation = false -> uBits3D == 0x08
    p.spatial_orientation = false;
    p.enable_game_aux_sends = false;
    const auto bytes_no_orient = edmp::BuildRoutingSoundBank(p);
    const auto sum_no_orient = edmp::ValidateSoundBankStructure(bytes_no_orient);
    EDMP_CHECK(sum_no_orient.valid && sum_no_orient.has_spatial_3d && sum_no_orient.has_attenuation);
    EDMP_CHECK(bytes_no_orient[snd + 41u] == 0x03u);
    EDMP_CHECK(bytes_no_orient[snd + 42u] == 0x08u);
    EDMP_CHECK(bytes_no_orient[snd + 43u] == 0x00u);
}

void TestGoldenBkhd135Dumps() {
    // 1. Real-game CAkSound3D (0x02) tails captured in Phase A (docs/deep_audit_report.md §4.2):
    //    bank=0x4fe15622 obj=0x19b96e08 (17 B, no user aux)
    const std::uint8_t sound_tail_17b[17] = {
        0x03, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    };
    bool is_3d = false;
    EDMP_CHECK(edmp::ValidateSoundPositioningTail(sound_tail_17b, sizeof(sound_tail_17b), is_3d));
    EDMP_CHECK(is_3d);

    //    bank=0x86954ea obj=0xc12189e (33 B, user aux 0x5f411cfa)
    const std::uint8_t sound_tail_33b[33] = {
        0x03, 0x0a, 0x0a, 0xfa, 0x1c, 0x41, 0x5f, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    };
    is_3d = false;
    EDMP_CHECK(edmp::ValidateSoundPositioningTail(sound_tail_33b, sizeof(sound_tail_33b), is_3d));
    EDMP_CHECK(is_3d);

    // 2. Schema-conformant CAkAttenuation (0x0E) golden fixtures matching Phase A sizes:
    //    0x01059a5a: 159 B (4 curves, 11 total points, 0 trailing bytes)
    {
        std::vector<std::uint8_t> atten_159;
        PushU32(atten_159, 0x01059A5Au);  // obj_id
        PushU8(atten_159, 0u);            // bIsConeEnabled = 0
        // curveToUse[7]: VolumeDry=0, AuxGameDef=1, AuxUserDef=-1, LPF=2, HPF=-1, Spread=3, Focus=-1
        const std::int8_t map[7] = {0, 1, -1, 2, -1, 3, -1};
        for (std::int8_t idx : map) {
            PushI8(atten_159, idx);
        }
        PushU8(atten_159, 4u);  // numCurves = 4

        auto append_curve = [&](std::uint8_t scaling, std::uint16_t pts) {
            PushU8(atten_159, scaling);
            PushU16(atten_159, pts);
            for (std::uint16_t i = 0u; i < pts; ++i) {
                PushF32(atten_159, static_cast<float>(i) * 15.0f);
                PushF32(atten_159, (scaling == 2u) ? (-0.5f * static_cast<float>(i) / pts)
                                                   : (25.0f * static_cast<float>(i)));
                PushU32(atten_159, edmp::wwise::AkCurveInterpolation_Linear);
            }
        };
        append_curve(2u, 3u);  // VolumeDry (3 pts)
        append_curve(2u, 3u);  // AuxGameDef (3 pts)
        append_curve(0u, 3u);  // LPF (3 pts)
        append_curve(0u, 2u);  // Spread (2 pts) -> total 11 pts = 159 B exact
        PushU16(atten_159, 0u);  // uNumRTPC = 0

        EDMP_CHECK(atten_159.size() == 159u);
        EDMP_CHECK(edmp::ValidateAttenuationPayload(atten_159.data(), atten_159.size()));
    }

    //    0x05e14ccf: 108 B (3 curves, 7 total points, 0 trailing bytes)
    {
        std::vector<std::uint8_t> atten_108;
        PushU32(atten_108, 0x05E14CCFu);  // obj_id
        PushU8(atten_108, 0u);            // bIsConeEnabled = 0
        const std::int8_t map[7] = {0, -1, -1, 1, -1, 2, -1};
        for (std::int8_t idx : map) {
            PushI8(atten_108, idx);
        }
        PushU8(atten_108, 3u);  // numCurves = 3

        auto append_curve = [&](std::uint8_t scaling, std::uint16_t pts) {
            PushU8(atten_108, scaling);
            PushU16(atten_108, pts);
            for (std::uint16_t i = 0u; i < pts; ++i) {
                PushF32(atten_108, static_cast<float>(i) * 10.0f);
                PushF32(atten_108, 0.0f);
                PushU32(atten_108, edmp::wwise::AkCurveInterpolation_Log1);
            }
        };
        append_curve(2u, 3u);  // VolumeDry (3 pts)
        append_curve(0u, 2u);  // LPF (2 pts)
        append_curve(0u, 2u);  // Spread (2 pts) -> total 7 pts = 108 B exact
        PushU16(atten_108, 0u);  // uNumRTPC = 0

        EDMP_CHECK(atten_108.size() == 108u);
        EDMP_CHECK(edmp::ValidateAttenuationPayload(atten_108.data(), atten_108.size()));
    }
}

void TestNegativeValidationAndTruncationSafety() {
    auto valid_3d = MakeBase2DParams();
    valid_3d.spatial_3d = true;
    valid_3d.enable_attenuation = true;
    valid_3d.attenuation_id = 0x11223344u;

    // 1. attenuation_id == 0 with enable_attenuation == true -> rejected
    {
        auto bad = valid_3d;
        bad.attenuation_id = 0u;
        EDMP_CHECK(edmp::BuildRoutingSoundBank(bad).empty());
    }

    // 2. Empty volume_dry curve -> rejected
    {
        auto bad = valid_3d;
        bad.attenuation.volume_dry.points.clear();
        EDMP_CHECK(edmp::BuildRoutingSoundBank(bad).empty());
    }

    // 3. Non-monotonic x -> rejected
    {
        auto bad = valid_3d;
        bad.attenuation.volume_dry.points = {
            {0.0f, 0.0f, edmp::wwise::AkCurveInterpolation_Linear},
            {10.0f, -0.5f, edmp::wwise::AkCurveInterpolation_Linear},
            {5.0f, -1.0f, edmp::wwise::AkCurveInterpolation_Linear},
        };
        EDMP_CHECK(edmp::BuildRoutingSoundBank(bad).empty());
    }

    // 4. NaN / Inf / negative x -> rejected
    {
        auto bad_nan = valid_3d;
        bad_nan.attenuation.volume_dry.points[1].y = std::numeric_limits<float>::quiet_NaN();
        EDMP_CHECK(edmp::BuildRoutingSoundBank(bad_nan).empty());

        auto bad_inf = valid_3d;
        bad_inf.attenuation.volume_dry.points[1].x = std::numeric_limits<float>::infinity();
        EDMP_CHECK(edmp::BuildRoutingSoundBank(bad_inf).empty());

        auto bad_neg = valid_3d;
        bad_neg.attenuation.volume_dry.points[0].x = -1.0f;
        EDMP_CHECK(edmp::BuildRoutingSoundBank(bad_neg).empty());

        auto bad_interp = valid_3d;
        bad_interp.attenuation.volume_dry.points[0].interp = 99u;
        EDMP_CHECK(edmp::BuildRoutingSoundBank(bad_interp).empty());
    }

    // 5. Truncate valid 3D bank at every prefix length -> never UB, always rejected
    const auto full_3d = edmp::BuildRoutingSoundBank(valid_3d);
    EDMP_CHECK(edmp::ValidateSoundBankStructure(full_3d).valid);
    for (std::size_t len = 0u; len < full_3d.size(); ++len) {
        std::vector<std::uint8_t> prefix(full_3d.begin(),
                                         full_3d.begin() + static_cast<std::ptrdiff_t>(len));
        EDMP_CHECK(!edmp::ValidateSoundBankStructure(prefix).valid);
    }

    // 6. Corrupt CAkAttenuation payload directly (bad curve index, trailing byte, numPts overflow)
    const std::size_t atten_start = 8u + 20u + 12u + 5u;
    const std::size_t atten_size = ReadLe32(full_3d, 8u + 20u + 12u + 1u);
    std::vector<std::uint8_t> atten_buf(
        full_3d.begin() + static_cast<std::ptrdiff_t>(atten_start),
        full_3d.begin() + static_cast<std::ptrdiff_t>(atten_start + atten_size));
    EDMP_CHECK(edmp::ValidateAttenuationPayload(atten_buf.data(), atten_buf.size()));

    // Trailing byte
    auto trailing = atten_buf;
    trailing.push_back(0x00u);
    EDMP_CHECK(!edmp::ValidateAttenuationPayload(trailing.data(), trailing.size()));

    // Out-of-range curveToUse index
    auto bad_curve_idx = atten_buf;
    bad_curve_idx[5] = 5u;  // numCurves == 1
    EDMP_CHECK(!edmp::ValidateAttenuationPayload(bad_curve_idx.data(), bad_curve_idx.size()));

    // Truncated at every prefix
    for (std::size_t len = 0u; len < atten_buf.size(); ++len) {
        EDMP_CHECK(!edmp::ValidateAttenuationPayload(atten_buf.data(), len));
    }

    // 7. Invalid eScaling rejected by both builder and payload validator
    {
        auto bad_scaling = valid_3d;
        bad_scaling.attenuation.volume_dry.scaling = 255u;
        EDMP_CHECK(edmp::BuildRoutingSoundBank(bad_scaling).empty());

        auto bad_atten_scaling = atten_buf;
        bad_atten_scaling[13] = 255u;  // curve 0 eScaling byte
        EDMP_CHECK(!edmp::ValidateAttenuationPayload(bad_atten_scaling.data(),
                                                     bad_atten_scaling.size()));
    }

    // 8. HIRC ID collisions rejected by BuildRoutingSoundBank and ValidateSoundBankStructure
    {
        auto dup_atten_sound = valid_3d;
        dup_atten_sound.attenuation_id = dup_atten_sound.sound_id;
        EDMP_CHECK(edmp::BuildRoutingSoundBank(dup_atten_sound).empty());

        auto dup_actions = valid_3d;
        dup_actions.play_action_id = dup_actions.stop_action_id;
        EDMP_CHECK(edmp::BuildRoutingSoundBank(dup_actions).empty());

        // Patch CAkFxCustom obj_id in full_3d to collide with CAkAttenuation obj_id
        auto dup_bank = full_3d;
        const std::size_t fx_obj_id_off = atten_start + atten_size + 5u;
        dup_bank[fx_obj_id_off + 0u] = full_3d[atten_start + 0u];
        dup_bank[fx_obj_id_off + 1u] = full_3d[atten_start + 1u];
        dup_bank[fx_obj_id_off + 2u] = full_3d[atten_start + 2u];
        dup_bank[fx_obj_id_off + 3u] = full_3d[atten_start + 3u];
        EDMP_CHECK(!edmp::ValidateSoundBankStructure(dup_bank).valid);
    }

    // 9. Cross-reference check: 3D CAkSound referencing missing CAkAttenuation ID -> rejected
    {
        auto mismatch_atten = full_3d;
        // Change CAkAttenuation obj_id by XORing lowest byte so CAkSound PropBundle 0x46 no longer matches
        mismatch_atten[atten_start] ^= 0x01u;
        EDMP_CHECK(!edmp::ValidateSoundBankStructure(mismatch_atten).valid);
    }

    // 10. Unknown HIRC type rejected by ValidateSoundBankStructure
    {
        auto bad_type = full_3d;
        bad_type[8u + 20u + 12u] = 0x7Fu;  // corrupt first HIRC object's type byte
        EDMP_CHECK(!edmp::ValidateSoundBankStructure(bad_type).valid);
    }

    // 11. Positioning tail rejects unsupported uBitsPos (0x63) and reserved e3DSpatializationMode (3)
    {
        std::vector<std::uint8_t> tail_bad_pos = {
            0x63, 0x0a, 0x06, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00,
        };
        bool is_3d = false;
        EDMP_CHECK(!edmp::ValidateSoundPositioningTail(tail_bad_pos.data(), tail_bad_pos.size(),
                                                       is_3d));

        std::vector<std::uint8_t> tail_bad_mode = tail_bad_pos;
        tail_bad_mode[0] = 0x03u;
        tail_bad_mode[1] = 0x0Bu;  // mode = 3 (reserved) + attenuation
        EDMP_CHECK(!edmp::ValidateSoundPositioningTail(tail_bad_mode.data(), tail_bad_mode.size(),
                                                       is_3d));
    }
}

struct FailOpenMockState {
    int load_calls = 0;
    int unload_calls = 0;
    int seen_3d_banks = 0;
    int seen_2d_banks = 0;
    bool reject_3d = true;
    std::vector<edmp::wwise::AkBankID> unloaded_ids;
};
FailOpenMockState g_failopen_mock{};

edmp::wwise::AKRESULT MockRegPlugin(edmp::wwise::AkPluginType, edmp::wwise::AkUInt32,
                                    edmp::wwise::AkUInt32, edmp::wwise::AkCreatePluginCallback,
                                    edmp::wwise::AkCreateParamCallback,
                                    edmp::wwise::AkGetDeviceListCallbackFunc) {
    return edmp::wwise::AK_Success;
}
edmp::wwise::AkPlayingID MockPlaySrc(edmp::wwise::AkUInt32, edmp::wwise::AkUInt32,
                                     edmp::wwise::AkGameObjectID) {
    return 100u;
}
edmp::wwise::AKRESULT MockStopSrc(edmp::wwise::AkUInt32, edmp::wwise::AkUInt32,
                                  edmp::wwise::AkPlayingID) {
    return edmp::wwise::AK_Success;
}
edmp::wwise::AKRESULT MockLoadBank(const void* data, edmp::wwise::AkUInt32 size,
                                   edmp::wwise::AkBankID& out_id) {
    ++g_failopen_mock.load_calls;
    const auto* bytes_ptr = static_cast<const std::uint8_t*>(data);
    std::vector<std::uint8_t> buf(bytes_ptr, bytes_ptr + size);
    const auto summary = edmp::ValidateSoundBankStructure(buf);
    if (!summary.valid) {
        return edmp::wwise::AK_InvalidFile;
    }
    if (summary.has_spatial_3d) {
        ++g_failopen_mock.seen_3d_banks;
        if (g_failopen_mock.reject_3d) {
            return edmp::wwise::AK_Fail;
        }
        out_id = 0x3D3D3D3Du;
        return edmp::wwise::AK_Success;
    }
    ++g_failopen_mock.seen_2d_banks;
    out_id = 0x2D2D2D2Du;
    return edmp::wwise::AK_Success;
}
edmp::wwise::AKRESULT MockUnloadBankById(edmp::wwise::AkBankID bank_id, const void*) {
    ++g_failopen_mock.unload_calls;
    g_failopen_mock.unloaded_ids.push_back(bank_id);
    return edmp::wwise::AK_Success;
}

void TestEdmpEngine3DFailOpenFallback() {
    g_failopen_mock = FailOpenMockState{};

    edmp::WwiseApi api{};
    api.RegisterPlugin = &MockRegPlugin;
    api.PlaySourcePlugin = &MockPlaySrc;
    api.StopSourcePlugin = &MockStopSrc;
    api.LoadBankMemoryCopy = &MockLoadBank;
    api.UnloadBankById = &MockUnloadBankById;

    edmp::Config cfg{};
    cfg.ipc_enabled = false;
    cfg.routing_mode = edmp::RoutingMode::Direct;

    auto params = MakeBase2DParams();
    params.spatial_3d = true;
    params.enable_attenuation = true;
    params.attenuation_id = 0xCAFE1234u;

    edmp::EdmpEngine engine;
    // Uninitialized engine reports AK_NotInitialized consistently on both result fields.
    const auto r_uninit = engine.LoadRoutingBankWithFailOpen(params);
    EDMP_CHECK(!r_uninit.ok);
    EDMP_CHECK(r_uninit.last_3d_result == edmp::wwise::AK_NotInitialized);
    EDMP_CHECK(r_uninit.final_result == edmp::wwise::AK_NotInitialized);

    EDMP_CHECK(engine.Initialize(api, cfg));

    // Case 1: Mock rejects 3D bank with AK_Fail -> engine automatically falls back to 2D bank
    g_failopen_mock.reject_3d = true;
    const auto r_fallback = engine.LoadRoutingBankWithFailOpen(params);
    EDMP_CHECK(r_fallback.ok);
    EDMP_CHECK(!r_fallback.used_spatial_3d);
    EDMP_CHECK(r_fallback.last_3d_result == edmp::wwise::AK_Fail);
    EDMP_CHECK(r_fallback.final_result == edmp::wwise::AK_Success);
    EDMP_CHECK(r_fallback.bank_id == 0x2D2D2D2Du);
    EDMP_CHECK(g_failopen_mock.load_calls == 2);
    EDMP_CHECK(g_failopen_mock.seen_3d_banks == 1);
    EDMP_CHECK(g_failopen_mock.seen_2d_banks == 1);

    // Case 2: Mock accepts 3D bank -> succeeds directly without 2D fallback
    g_failopen_mock.reject_3d = false;
    const auto r_3d = engine.LoadRoutingBankWithFailOpen(params);
    EDMP_CHECK(r_3d.ok);
    EDMP_CHECK(r_3d.used_spatial_3d);
    EDMP_CHECK(r_3d.last_3d_result == edmp::wwise::AK_Success);
    EDMP_CHECK(r_3d.final_result == edmp::wwise::AK_Success);
    EDMP_CHECK(r_3d.bank_id == 0x3D3D3D3Du);
    EDMP_CHECK(g_failopen_mock.load_calls == 3);
    EDMP_CHECK(g_failopen_mock.seen_3d_banks == 2);
    EDMP_CHECK(g_failopen_mock.seen_2d_banks == 1);

    // Explicit unload of fallback bank works and removes it from tracking
    EDMP_CHECK(engine.UnloadRoutingBank(r_fallback.bank_id));
    EDMP_CHECK(!engine.UnloadRoutingBank(r_fallback.bank_id));  // already unloaded
    EDMP_CHECK(g_failopen_mock.unload_calls == 1);
    EDMP_CHECK(g_failopen_mock.unloaded_ids.size() == 1u &&
               g_failopen_mock.unloaded_ids[0] == 0x2D2D2D2Du);

    // Shutdown automatically unloads remaining tracked 3D bank (zero bank leaks)
    engine.Shutdown();
    EDMP_CHECK(g_failopen_mock.unload_calls == 2);
    EDMP_CHECK(g_failopen_mock.unloaded_ids.size() == 2u &&
               g_failopen_mock.unloaded_ids[1] == 0x3D3D3D3Du);
}

}  // namespace

int main() {
    Test2DRegressionByteExact();
    Test3DBankWithAttenuationAndExactOffsets();
    TestGoldenBkhd135Dumps();
    TestNegativeValidationAndTruncationSafety();
    TestEdmpEngine3DFailOpenFallback();

    std::cout << "[PASS] Stage 10 tests (BKHD v135 3D CAkSound + CAkAttenuation builder, golden dumps, negative/truncation safety, EdmpEngine fail-open)\n";
    return 0;
}
