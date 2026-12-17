#pragma once

#include "edmp/wwise_abi.h"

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
};

struct BankValidationSummary {
    bool valid = false;
    std::uint32_t bank_generator_version = 0u;
    std::uint32_t bank_id = 0u;
    std::uint32_t hirc_object_count = 0u;
    std::uint32_t bkhd_chunk_size = 0u;
    std::uint32_t hirc_chunk_size = 0u;
};

// Builds a minimal in-memory Wwise SoundBank (.bnk) containing BKHD + HIRC
// (CAkFxCustom + CAkSound referencing EDMP's IAkSourcePlugin + OverrideBusID, Play/Stop Actions, Play/Stop Events).
// Returns empty vector if bank_generator_version == 0 or override_bus_id == 0.
[[nodiscard]] std::vector<std::uint8_t> BuildRoutingSoundBank(const BankBuildParams& params);

// Offline structural validator for generated BKHD + HIRC SoundBanks.
[[nodiscard]] BankValidationSummary ValidateSoundBankStructure(
    const std::vector<std::uint8_t>& bank_bytes) noexcept;

}  // namespace edmp
