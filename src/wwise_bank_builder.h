#pragma once

#include "edmp/wwise_abi.h"

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

namespace edmp {

// Exact Wwise GetIDFromString hash (lowercase ASCII + FNV-1-32 multiply-then-XOR).
[[nodiscard]] constexpr std::uint32_t WwiseFnv1_32(std::string_view name) noexcept {
    std::uint32_t h = 0x811C9DC5u;
    for (char ch : name) {
        const unsigned char c = static_cast<unsigned char>(ch);
        const std::uint8_t lower =
            (c >= 'A' && c <= 'Z') ? static_cast<std::uint8_t>(c + ('a' - 'A')) : c;
        h *= 0x01000193u;
        h ^= lower;
    }
    return h;
}

// Wwise 2019.2 (BKHD v135) AkPropID for ulAttenuationID in CAkSound NodeInitialParams::PropBundle.
inline constexpr std::uint8_t kAkPropIdAttenuationId = 0x46u;

struct AttenuationPoint {
    float x = 0.0f;  // distance in meters (>= 0, monotonically non-decreasing)
    float y = 0.0f;  // value (Volume: 0.0..-1.0; LPF/Spread: 0..100)
    std::uint32_t interp = wwise::AkCurveInterpolation_Linear;
};

struct AttenuationCurve {
    std::uint8_t scaling = 0u;  // 2 = dB/log (Volume), 0 = linear (LPF/Spread)
    std::vector<AttenuationPoint> points;
};

struct AttenuationParams {
    // Primary VolumeDry curve (required non-empty when spatial_3d && enable_attenuation).
    AttenuationCurve volume_dry{
        2u,
        {
            {0.0f, 0.0f, wwise::AkCurveInterpolation_Linear},
            {1.5f, 0.0f, wwise::AkCurveInterpolation_Log1},
            {35.0f, -1.0f, wwise::AkCurveInterpolation_Linear},
        },
    };
    // Optional curves (empty points = unused, curveToUse slot = -1).
    AttenuationCurve aux_game_def{2u, {}};
    AttenuationCurve lpf{0u, {}};
    AttenuationCurve spread{0u, {}};
};

struct BankBuildParams {
    // Must be verified from live Stage 1 recon (0 = rejected).
    std::uint32_t bank_generator_version = 0u;
    std::uint32_t bank_id = WwiseFnv1_32("EDMP_Runtime_Bank");
    std::uint32_t override_bus_id = 0u;

    std::uint32_t plugin_company_id = wwise::EDMP_WWISE_COMPANY_ID;
    std::uint32_t plugin_id = wwise::EDMP_WWISE_PLUGIN_ID;

    std::uint32_t fx_custom_id = WwiseFnv1_32("EDMP_Stream_FX");
    std::uint32_t sound_id = WwiseFnv1_32("EDMP_Stream_Sound");
    std::uint32_t play_action_id = WwiseFnv1_32("EDMP_Action_Play");
    std::uint32_t stop_action_id = WwiseFnv1_32("EDMP_Action_Stop");
    std::uint32_t play_event_id = WwiseFnv1_32("EDMP_Play_Music");
    std::uint32_t stop_event_id = WwiseFnv1_32("EDMP_Stop_Music");
    bool enable_game_aux_sends = true;
    // Optional 8-byte EdmpVoiceParamBlock payload passed to EdmpSourcePluginParam::Init
    // (omitted / uSize=0 when param_bus_slot == 0 and channel_mode == VoiceChannelMode::Stereo).
    std::uint32_t param_bus_slot = 0u;
    VoiceChannelMode channel_mode = VoiceChannelMode::Stereo;

    // 3D spatialization & CAkAttenuation (0x0E) options for BKHD v135.
    // When spatial_3d == false, BuildRoutingSoundBank emits the exact legacy 2D bank.
    bool spatial_3d = false;
    bool spatial_orientation = true;  // uBits3D = 0x0a (Pos+Orient) vs 0x08 (None) when attenuation enabled
    bool enable_attenuation = true;
    std::uint32_t attenuation_id = 0u;
    AttenuationParams attenuation{};
};

struct BankValidationSummary {
    bool valid = false;
    bool has_attenuation = false;
    bool has_spatial_3d = false;
    std::uint32_t bank_generator_version = 0u;
    std::uint32_t bank_id = 0u;
    std::uint32_t hirc_object_count = 0u;
    std::uint32_t bkhd_chunk_size = 0u;
    std::uint32_t hirc_chunk_size = 0u;
};

// Builds a minimal in-memory Wwise SoundBank (.bnk) containing BKHD + HIRC
// (optional CAkAttenuation 0x0E, CAkFxCustom 0x11, CAkSound 0x02, Play/Stop Actions 0x03, Play/Stop Events 0x04).
// Returns empty vector if required IDs, BKHD version, or 3D attenuation parameters are invalid.
[[nodiscard]] std::vector<std::uint8_t> BuildRoutingSoundBank(const BankBuildParams& params);

// Offline structural validator for generated BKHD + HIRC SoundBanks (including 3D CAkSound & CAkAttenuation).
[[nodiscard]] BankValidationSummary ValidateSoundBankStructure(
    const std::vector<std::uint8_t>& bank_bytes) noexcept;

// Offline structural validator for a single HIRC CAkAttenuation (0x0E) section payload (starting at u32 obj_id).
[[nodiscard]] bool ValidateAttenuationPayload(const std::uint8_t* payload,
                                              std::size_t size) noexcept;

// Offline structural validator for a BKHD v135 CAkSound (0x02) tail starting at PositioningParams (uBitsPos).
[[nodiscard]] bool ValidateSoundPositioningTail(const std::uint8_t* tail, std::size_t size,
                                                bool& out_is_spatial_3d) noexcept;

}  // namespace edmp
