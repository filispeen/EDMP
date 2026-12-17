#include "wwise_bank_builder.h"

#include <cstring>

namespace edmp {
namespace {

class ByteWriter {
public:
    void WriteU8(std::uint8_t v) { buf_.push_back(v); }

    void WriteU16(std::uint16_t v) {
        buf_.push_back(static_cast<std::uint8_t>(v & 0xFFu));
        buf_.push_back(static_cast<std::uint8_t>((v >> 8u) & 0xFFu));
    }

    void WriteU32(std::uint32_t v) {
        buf_.push_back(static_cast<std::uint8_t>(v & 0xFFu));
        buf_.push_back(static_cast<std::uint8_t>((v >> 8u) & 0xFFu));
        buf_.push_back(static_cast<std::uint8_t>((v >> 16u) & 0xFFu));
        buf_.push_back(static_cast<std::uint8_t>((v >> 24u) & 0xFFu));
    }

    void WriteFourCC(const char fourcc[4]) {
        for (int i = 0; i < 4; ++i) {
            buf_.push_back(static_cast<std::uint8_t>(fourcc[i]));
        }
    }

    void WriteBytes(const std::vector<std::uint8_t>& data) {
        buf_.insert(buf_.end(), data.begin(), data.end());
    }

    [[nodiscard]] const std::vector<std::uint8_t>& Data() const noexcept { return buf_; }
    [[nodiscard]] std::vector<std::uint8_t> Take() noexcept { return std::move(buf_); }

private:
    std::vector<std::uint8_t> buf_;
};

std::uint32_t ReadLe32(const std::uint8_t* p) noexcept {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8u) |
           (static_cast<std::uint32_t>(p[2]) << 16u) | (static_cast<std::uint32_t>(p[3]) << 24u);
}

void AppendHircObject(ByteWriter& hirc, std::uint8_t hirc_type, std::uint32_t object_id,
                      const std::vector<std::uint8_t>& body) {
    hirc.WriteU8(hirc_type);
    // HIRC section size covers ulID (4 bytes) + object payload
    hirc.WriteU32(static_cast<std::uint32_t>(4u + body.size()));
    hirc.WriteU32(object_id);
    hirc.WriteBytes(body);
}

// Builds minimal CAkFxCustom (type 0x11) payload matching CAkFxBase::SetInitialValues (Wwise 2019.2 v135).
std::vector<std::uint8_t> BuildFxCustomPayload(const BankBuildParams& params) {
    ByteWriter w;
    const std::uint32_t fx_id = wwise::MakeWwisePluginId(
        wwise::AkPluginTypeSource, params.plugin_company_id, params.plugin_id);
    w.WriteU32(fx_id);  // fxID (CAkEffectsMgr::AllocParams)
    const VoiceChannelMode mode =
        SanitizeVoiceChannelMode(static_cast<std::uint8_t>(params.channel_mode));
    if (params.param_bus_slot != 0u || mode != VoiceChannelMode::Stereo) {
        w.WriteU32(static_cast<std::uint32_t>(sizeof(EdmpVoiceParamBlock)));  // uSize = 8
        w.WriteU32(params.param_bus_slot);
        w.WriteU8(static_cast<std::uint8_t>(mode));
        w.WriteU8(0u);
        w.WriteU8(0u);
        w.WriteU8(0u);
    } else {
        w.WriteU32(0u);  // uSize = 0 (default slot 0 + Stereo, preserves 193-byte bank layout)
    }
    w.WriteU8(0u);      // uNumBankData = 0
    w.WriteU16(0u);     // uNumRTPC = 0
    w.WriteU8(0u);      // StateChunk::ulNumStateProps = 0
    w.WriteU8(0u);      // StateChunk::ulNumStateGroups = 0
    w.WriteU16(0u);     // uNumPropertyValues = 0
    return w.Take();
}

// Builds minimal CAkSound (type 0x02) payload referencing EDMP's IAkSourcePlugin + OverrideBusID.
// Targets Wwise 2019.2 - 2021.1 HIRC v134..141 schema.
std::vector<std::uint8_t> BuildSoundPayload(const BankBuildParams& params) {
    ByteWriter w;

    // AkBankSourceData:
    // - ulPluginID (encoded type | company | plugin)
    // - StreamType (0 = Embedded / Source Plugin)
    // - ulSourceID (CAkFxCustom object ID)
    // - uInMemoryMediaSize (0 for source plugin)
    // - uSourceBits (0)
    // - uParamSize (0 — causes SetInitialValues to resolve CAkFxCustom by ulSourceID)
    const std::uint32_t encoded_plugin_id = wwise::MakeWwisePluginId(
        wwise::AkPluginTypeSource, params.plugin_company_id, params.plugin_id);
    w.WriteU32(encoded_plugin_id);
    w.WriteU8(0u);
    w.WriteU32(params.fx_custom_id);
    w.WriteU32(0u);
    w.WriteU8(0u);
    w.WriteU32(0u);  // uParamSize (required for AkPluginTypeSource, verified in LoadSource)

    // NodeBaseParams (minimal Wwise 2019.2+ layout):
    // - NodeInitialFxParams: bIsOverrideParentFX(0), uNumFx(0)
    w.WriteU8(0u);
    w.WriteU8(0u);
    // - bOverrideAttachmentParams(0)
    w.WriteU8(0u);
    // - OverrideBusId (routes audio into target Cockpit / GalNet / Music bus!)
    w.WriteU32(params.override_bus_id);
    // - DirectParentID (0 = top-level)
    w.WriteU32(0u);
    // - byBitVector (bit 0 = bPriorityOverrideParent, bit 1 = bPriorityApplyDistFactor,
    //                bit 2 = bOverrideMidiEventsBehavior, bit 3 = bOverrideMidiNoteTracking)
    w.WriteU8(0u);
    // - NodeInitialParams: PropBundle (0 props), RangedPropBundle (0 props)
    w.WriteU8(0u);
    w.WriteU8(0u);
    // - PositioningParams: uBitsPositioning (0 = 2D / non-spatialized default)
    w.WriteU8(0u);
    // - AuxParams: byBitVector (0x06 = bOverrideGameAuxSends | bUseGameAuxSends), reflectionsAuxBus (0)
    w.WriteU8(params.enable_game_aux_sends ? 0x06u : 0x00u);
    w.WriteU32(0u);  // reflectionsAuxBus (unconditional in Wwise 2019.2 v135 SetAuxParams)
    // - AdvSettingsParams: byBitVector(0), eVirtualQueueBehavior(0), u16MaxNumInstance(0),
    //   eBelowThresholdBehavior(0), byBitVector2(0)
    w.WriteU8(0u);
    w.WriteU8(0u);
    w.WriteU16(0u);
    w.WriteU8(0u);
    w.WriteU8(0u);
    // - StateChunk: ulNumStateProps(0), ulNumStateGroups(0)
    w.WriteU8(0u);
    w.WriteU8(0u);
    // - InitialRTPC: ulNumRTPC(0)
    w.WriteU16(0u);

    return w.Take();
}

// Builds minimal CAkAction (type 0x03) payload (Play = 0x0403, Stop = 0x0103).
std::vector<std::uint8_t> BuildActionPayload(std::uint16_t action_type,
                                             std::uint32_t target_sound_id,
                                             std::uint32_t bank_id) {
    ByteWriter w;
    w.WriteU16(action_type);
    w.WriteU32(target_sound_id);
    w.WriteU8(0u);  // idExt_4 (0 = sound/actor-mixer)
    w.WriteU8(0u);  // PropBundle count = 0
    w.WriteU8(0u);  // RangedPropBundle count = 0
    if (action_type == 0x0403u) {
        // Play action specific params: byBitVector(4 = Linear), bankID
        w.WriteU8(4u);
        w.WriteU32(bank_id);
    } else {
        // Stop action specific params: byBitVector(4 = Linear), byBitVector2(0), numExcept(0)
        w.WriteU8(4u);
        w.WriteU8(0u);
        w.WriteU8(0u);
    }
    return w.Take();
}

// Builds minimal CAkEvent (type 0x04) payload referencing a single CAkAction.
std::vector<std::uint8_t> BuildEventPayload(std::uint32_t action_id) {
    ByteWriter w;
    w.WriteU8(1u);  // ulActionListSize = 1 (varint / u8 in Wwise 2019.2+)
    w.WriteU32(action_id);
    return w.Take();
}

}  // namespace

std::vector<std::uint8_t> BuildRoutingSoundBank(const BankBuildParams& params) {
    if (params.bank_generator_version == 0u || params.override_bus_id == 0u ||
        params.bank_id == 0u || params.fx_custom_id == 0u || params.sound_id == 0u ||
        params.play_action_id == 0u || params.stop_action_id == 0u ||
        params.play_event_id == 0u || params.stop_event_id == 0u) {
        return {};
    }

    // 1. BKHD chunk (20-byte body)
    ByteWriter bkhd_body;
    bkhd_body.WriteU32(params.bank_generator_version);
    bkhd_body.WriteU32(params.bank_id);
    bkhd_body.WriteU32(0u);   // dwLanguageID
    bkhd_body.WriteU16(16u);  // uAlignment
    bkhd_body.WriteU16(0u);   // bDeviceAllocated
    bkhd_body.WriteU32(0u);   // dwProjectID

    // 2. HIRC chunk (6 objects: CAkFxCustom, CAkSound, Play Action, Stop Action, Play Event, Stop Event)
    ByteWriter hirc_body;
    hirc_body.WriteU32(6u);

    AppendHircObject(hirc_body, 0x11u, params.fx_custom_id, BuildFxCustomPayload(params));
    AppendHircObject(hirc_body, 0x02u, params.sound_id, BuildSoundPayload(params));
    AppendHircObject(hirc_body, 0x03u, params.play_action_id,
                     BuildActionPayload(0x0403u, params.sound_id, params.bank_id));
    AppendHircObject(hirc_body, 0x03u, params.stop_action_id,
                     BuildActionPayload(0x0103u, params.sound_id, params.bank_id));
    AppendHircObject(hirc_body, 0x04u, params.play_event_id,
                     BuildEventPayload(params.play_action_id));
    AppendHircObject(hirc_body, 0x04u, params.stop_event_id,
                     BuildEventPayload(params.stop_action_id));

    // Assemble complete SoundBank
    ByteWriter out;
    out.WriteFourCC("BKHD");
    out.WriteU32(static_cast<std::uint32_t>(bkhd_body.Data().size()));
    out.WriteBytes(bkhd_body.Data());

    out.WriteFourCC("HIRC");
    out.WriteU32(static_cast<std::uint32_t>(hirc_body.Data().size()));
    out.WriteBytes(hirc_body.Data());

    return out.Take();
}

BankValidationSummary ValidateSoundBankStructure(
    const std::vector<std::uint8_t>& bank_bytes) noexcept {
    BankValidationSummary summary{};
    if (bank_bytes.size() < 24u) {
        return summary;
    }

    const std::uint8_t* p = bank_bytes.data();
    const std::size_t total = bank_bytes.size();

    // Parse BKHD
    if (std::memcmp(p, "BKHD", 4u) != 0) {
        return summary;
    }
    const std::uint32_t bkhd_size = ReadLe32(p + 4u);
    const std::size_t bkhd_size_sz = static_cast<std::size_t>(bkhd_size);
    if (bkhd_size < 8u || bkhd_size_sz > total - 16u) {
        return summary;
    }
    summary.bkhd_chunk_size = bkhd_size;
    summary.bank_generator_version = ReadLe32(p + 8u);
    summary.bank_id = ReadLe32(p + 12u);

    // Parse HIRC
    const std::size_t hirc_offset = 8u + bkhd_size_sz;
    if (std::memcmp(p + hirc_offset, "HIRC", 4u) != 0) {
        return summary;
    }
    const std::uint32_t hirc_size = ReadLe32(p + hirc_offset + 4u);
    const std::size_t hirc_size_sz = static_cast<std::size_t>(hirc_size);
    if (hirc_size < 4u || hirc_size_sz != total - (hirc_offset + 8u)) {
        return summary;
    }
    summary.hirc_chunk_size = hirc_size;

    const std::uint32_t obj_count = ReadLe32(p + hirc_offset + 8u);
    std::size_t cursor = hirc_offset + 12u;
    for (std::uint32_t i = 0; i < obj_count; ++i) {
        if (cursor + 5u > total) {
            return summary;
        }
        const std::uint32_t sec_size = ReadLe32(p + cursor + 1u);
        if (sec_size < 4u || cursor + 5u + sec_size > total) {
            return summary;
        }
        cursor += 5u + sec_size;
    }

    if (cursor != total) {
        return summary;
    }

    summary.hirc_object_count = obj_count;
    summary.valid = true;
    return summary;
}

}  // namespace edmp
