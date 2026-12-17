#include "wwise_bank_builder.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace edmp {
namespace {

class ByteWriter {
public:
    void WriteU8(std::uint8_t v) { buf_.push_back(v); }

    void WriteI8(std::int8_t v) { buf_.push_back(static_cast<std::uint8_t>(v)); }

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

    void WriteF32(float v) {
        std::uint32_t bits = 0u;
        static_assert(sizeof(float) == sizeof(std::uint32_t), "float must be 32-bit");
        std::memcpy(&bits, &v, sizeof(bits));
        WriteU32(bits);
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

class SafeReader {
public:
    SafeReader(const std::uint8_t* data, std::size_t size) noexcept
        : data_(data), size_(size), pos_(0u) {}

    [[nodiscard]] std::size_t Pos() const noexcept { return pos_; }
    [[nodiscard]] std::size_t Remaining() const noexcept {
        return (pos_ <= size_) ? (size_ - pos_) : 0u;
    }

    bool ReadU8(std::uint8_t& out) noexcept {
        if (Remaining() < 1u) {
            return false;
        }
        out = data_[pos_];
        pos_ += 1u;
        return true;
    }

    bool ReadI8(std::int8_t& out) noexcept {
        std::uint8_t raw = 0u;
        if (!ReadU8(raw)) {
            return false;
        }
        out = static_cast<std::int8_t>(raw);
        return true;
    }

    bool ReadU16(std::uint16_t& out) noexcept {
        if (Remaining() < 2u) {
            return false;
        }
        out = static_cast<std::uint16_t>(
            static_cast<std::uint16_t>(data_[pos_]) |
            static_cast<std::uint16_t>(static_cast<std::uint16_t>(data_[pos_ + 1u]) << 8u));
        pos_ += 2u;
        return true;
    }

    bool ReadU32(std::uint32_t& out) noexcept {
        if (Remaining() < 4u) {
            return false;
        }
        const std::uint8_t* p = data_ + pos_;
        out = static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8u) |
              (static_cast<std::uint32_t>(p[2]) << 16u) |
              (static_cast<std::uint32_t>(p[3]) << 24u);
        pos_ += 4u;
        return true;
    }

    bool ReadF32(float& out) noexcept {
        std::uint32_t bits = 0u;
        if (!ReadU32(bits)) {
            return false;
        }
        std::memcpy(&out, &bits, sizeof(out));
        return true;
    }

    bool Skip(std::size_t count) noexcept {
        if (count > Remaining()) {
            return false;
        }
        pos_ += count;
        return true;
    }

private:
    const std::uint8_t* data_;
    std::size_t size_;
    std::size_t pos_;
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

// Wwise AkCurveScaling values: 0 = None (Linear), 2 = dB (Log), 3 = dBToLin.
bool IsValidAttenuationScaling(std::uint8_t scaling) noexcept {
    return scaling == 0u || scaling == 2u || scaling == 3u;
}

bool ValidateAttenuationCurveInput(const AttenuationCurve& curve, bool required) noexcept {
    if (curve.points.empty()) {
        return !required;
    }
    if (!IsValidAttenuationScaling(curve.scaling)) {
        return false;
    }
    if (curve.points.size() > 65535u) {
        return false;
    }
    float prev_x = -1.0f;
    for (std::size_t i = 0u; i < curve.points.size(); ++i) {
        const AttenuationPoint& pt = curve.points[i];
        if (!std::isfinite(pt.x) || !std::isfinite(pt.y) || pt.x < 0.0f) {
            return false;
        }
        if (i > 0u && pt.x < prev_x) {
            return false;
        }
        if (pt.interp > wwise::AkCurveInterpolation_Constant) {
            return false;
        }
        prev_x = pt.x;
    }
    return true;
}

// Builds HIRC CAkAttenuation (type 0x0E) body (after obj_id) matching BKHD v135 schema.
std::vector<std::uint8_t> BuildAttenuationBody(const AttenuationParams& atten) {
    ByteWriter w;
    w.WriteU8(0u);  // bIsConeEnabled = 0

    // curveToUse[7]: [VolumeDry, AuxGameDef, AuxUserDef, LPF, HPF, Spread, Focus]
    std::int8_t curve_to_use[7] = {-1, -1, -1, -1, -1, -1, -1};
    const AttenuationCurve* active_curves[4]{};
    std::uint8_t num_curves = 0u;

    auto register_curve = [&](std::size_t slot, const AttenuationCurve& curve) {
        if (!curve.points.empty() && num_curves < 4u) {
            curve_to_use[slot] = static_cast<std::int8_t>(num_curves);
            active_curves[num_curves] = &curve;
            ++num_curves;
        }
    };

    register_curve(0u, atten.volume_dry);
    register_curve(1u, atten.aux_game_def);
    register_curve(3u, atten.lpf);
    register_curve(5u, atten.spread);

    for (std::int8_t idx : curve_to_use) {
        w.WriteI8(idx);
    }
    w.WriteU8(num_curves);

    for (std::uint8_t c = 0u; c < num_curves; ++c) {
        const AttenuationCurve& curve = *active_curves[c];
        w.WriteU8(curve.scaling);
        w.WriteU16(static_cast<std::uint16_t>(curve.points.size()));
        for (const AttenuationPoint& pt : curve.points) {
            w.WriteF32(pt.x);
            w.WriteF32(pt.y);
            w.WriteU32(pt.interp);
        }
    }

    w.WriteU16(0u);  // uNumRTPC = 0
    return w.Take();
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
// Targets Wwise 2019.2 - 2021.1 HIRC v134..141 schema (verified on BKHD v135).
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

    // - NodeInitialParams: PropBundle + RangedPropBundle
    //   In BKHD v135, ulAttenuationID is stored in AkPropBundle under AkPropID 0x46.
    if (params.spatial_3d && params.enable_attenuation && params.attenuation_id != 0u) {
        w.WriteU8(1u);                       // cProps = 1
        w.WriteU8(kAkPropIdAttenuationId);   // pID[0] = AttenuationID (0x46)
        w.WriteU32(params.attenuation_id);   // pValue[0] = ulAttenuationID
    } else {
        w.WriteU8(0u);                       // cProps = 0
    }
    w.WriteU8(0u);                           // cRangedProps = 0

    // - PositioningParams:
    if (params.spatial_3d) {
        // uBitsPos = 0x03 (bit0 = bPositioningInfoOverrideParent, bit1 = bHasListenerRelativeRouting)
        w.WriteU8(0x03u);
        // uBits3D: bits 0..1 = e3DSpatializationMode (2=Position+Orientation, 0=None),
        //          bit 3 (0x08) = bEnableAttenuation
        const std::uint8_t bits_3d = static_cast<std::uint8_t>(
            (params.spatial_orientation ? 0x02u : 0x00u) |
            (params.enable_attenuation ? 0x08u : 0x00u));
        w.WriteU8(bits_3d);
    } else {
        // uBitsPositioning (0 = 2D / non-spatialized default)
        w.WriteU8(0u);
    }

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

bool ValidateSoundPositioningTailInternal(const std::uint8_t* tail, std::size_t size,
                                          bool& out_is_spatial_3d,
                                          bool& out_attenuation_enabled) noexcept {
    out_is_spatial_3d = false;
    out_attenuation_enabled = false;
    if (!tail || size == 0u) {
        return false;
    }
    SafeReader r(tail, size);

    std::uint8_t bits_pos = 0u;
    if (!r.ReadU8(bits_pos)) {
        return false;
    }

    // PositioningParams (BKHD v135):
    // 0x00 = 2D / non-spatialized; 0x03 = emitter-driven 3D (override parent + listener-relative).
    // Higher bits (e.g. bits 5..6 automation path type) change the binary tail layout and are rejected.
    if (bits_pos == 0x03u) {
        std::uint8_t bits_3d = 0u;
        if (!r.ReadU8(bits_3d)) {
            return false;
        }
        // bits 0..1 = e3DSpatializationMode (0=None, 1=PositionOnly, 2=Position+Orientation; 3=reserved)
        // bit 3 (0x08) = bEnableAttenuation; all other bits must be 0 for direct emitter-driven 3D.
        if ((bits_3d & 0x03u) == 0x03u || (bits_3d & 0xF4u) != 0u) {
            return false;
        }
        out_is_spatial_3d = true;
        out_attenuation_enabled = ((bits_3d & 0x08u) != 0u);
    } else if (bits_pos != 0u) {
        return false;
    }

    // AuxParams: u8 byBitVector; bit3 (0x08) -> 4 x u32 aAux[4]; unconditional u32 reflectionsAuxBus
    std::uint8_t aux_bits = 0u;
    if (!r.ReadU8(aux_bits)) {
        return false;
    }
    if ((aux_bits & 0x08u) != 0u) {
        if (!r.Skip(16u)) {
            return false;
        }
    }
    std::uint32_t reflections_aux_bus = 0u;
    if (!r.ReadU32(reflections_aux_bus)) {
        return false;
    }
    (void)reflections_aux_bus;

    // AdvSettingsParams (6 B) + StateChunk (2 B: 0 props, 0 groups) + InitialRTPC (u16 = 0)
    if (!r.Skip(6u)) {
        return false;
    }
    std::uint8_t num_state_props = 0u;
    std::uint8_t num_state_groups = 0u;
    std::uint16_t num_rtpc = 0u;
    if (!r.ReadU8(num_state_props) || !r.ReadU8(num_state_groups) || !r.ReadU16(num_rtpc)) {
        return false;
    }
    return (num_state_props == 0u && num_state_groups == 0u && num_rtpc == 0u &&
            r.Remaining() == 0u);
}

bool ValidateFxCustomPayload(const std::uint8_t* payload, std::size_t size) noexcept {
    SafeReader r(payload, size);
    std::uint32_t obj_id = 0u;
    std::uint32_t fx_id = 0u;
    std::uint32_t param_size = 0u;
    if (!r.ReadU32(obj_id) || !r.ReadU32(fx_id) || !r.ReadU32(param_size)) {
        return false;
    }
    if (obj_id == 0u || !r.Skip(static_cast<std::size_t>(param_size))) {
        return false;
    }
    std::uint8_t num_bank_data = 0u;
    std::uint16_t num_rtpc = 0u;
    std::uint8_t num_state_props = 0u;
    std::uint8_t num_state_groups = 0u;
    std::uint16_t num_prop_values = 0u;
    if (!r.ReadU8(num_bank_data) || !r.ReadU16(num_rtpc) || !r.ReadU8(num_state_props) ||
        !r.ReadU8(num_state_groups) || !r.ReadU16(num_prop_values)) {
        return false;
    }
    return (num_bank_data == 0u && num_rtpc == 0u && num_state_props == 0u &&
            num_state_groups == 0u && num_prop_values == 0u && r.Remaining() == 0u);
}

bool ValidateSoundPayload(const std::uint8_t* payload, std::size_t size,
                          bool& out_is_spatial_3d,
                          std::uint32_t& out_referenced_attenuation_id) noexcept {
    out_is_spatial_3d = false;
    out_referenced_attenuation_id = 0u;
    SafeReader r(payload, size);

    std::uint32_t obj_id = 0u;
    std::uint32_t plugin_id = 0u;
    std::uint8_t stream_type = 0u;
    std::uint32_t source_id = 0u;
    std::uint32_t in_mem_media_size = 0u;
    std::uint8_t source_bits = 0u;
    if (!r.ReadU32(obj_id) || obj_id == 0u || !r.ReadU32(plugin_id) || !r.ReadU8(stream_type) ||
        !r.ReadU32(source_id) || !r.ReadU32(in_mem_media_size) || !r.ReadU8(source_bits)) {
        return false;
    }
    (void)stream_type;
    (void)source_id;
    (void)in_mem_media_size;
    (void)source_bits;

    if ((plugin_id & 0x0Fu) == static_cast<std::uint32_t>(wwise::AkPluginTypeSource)) {
        std::uint32_t param_size = 0u;
        if (!r.ReadU32(param_size) || !r.Skip(static_cast<std::size_t>(param_size))) {
            return false;
        }
    }

    // NodeInitialFxParams
    std::uint8_t override_fx = 0u;
    std::uint8_t num_fx = 0u;
    if (!r.ReadU8(override_fx) || !r.ReadU8(num_fx)) {
        return false;
    }
    (void)override_fx;
    if (num_fx > 0u) {
        if (!r.Skip(1u + static_cast<std::size_t>(num_fx) * 7u)) {
            return false;
        }
    }

    // bOverrideAttachmentParams(1), OverrideBusId(4), DirectParentID(4), byBitVector(1)
    if (!r.Skip(10u)) {
        return false;
    }

    // NodeInitialParams: PropBundle (cProps * u8 pID + cProps * u32 pValue) + RangedPropBundle
    std::uint8_t c_props = 0u;
    if (!r.ReadU8(c_props)) {
        return false;
    }
    std::uint8_t prop_ids[255]{};
    for (std::uint8_t i = 0u; i < c_props; ++i) {
        if (!r.ReadU8(prop_ids[i])) {
            return false;
        }
    }
    bool has_attenuation_prop = false;
    std::uint32_t attenuation_prop_id = 0u;
    for (std::uint8_t i = 0u; i < c_props; ++i) {
        std::uint32_t prop_val = 0u;
        if (!r.ReadU32(prop_val)) {
            return false;
        }
        if (prop_ids[i] == kAkPropIdAttenuationId) {
            if (has_attenuation_prop || prop_val == 0u) {
                return false;
            }
            has_attenuation_prop = true;
            attenuation_prop_id = prop_val;
        }
    }

    std::uint8_t c_ranged_props = 0u;
    if (!r.ReadU8(c_ranged_props) || !r.Skip(static_cast<std::size_t>(c_ranged_props) * 9u)) {
        return false;
    }

    bool attenuation_enabled = false;
    if (!ValidateSoundPositioningTailInternal(payload + r.Pos(), r.Remaining(),
                                              out_is_spatial_3d, attenuation_enabled)) {
        return false;
    }
    if (out_is_spatial_3d && attenuation_enabled) {
        if (!has_attenuation_prop || attenuation_prop_id == 0u) {
            return false;
        }
        out_referenced_attenuation_id = attenuation_prop_id;
    }
    return true;
}

bool ValidateActionPayload(const std::uint8_t* payload, std::size_t size) noexcept {
    SafeReader r(payload, size);
    std::uint32_t obj_id = 0u;
    std::uint16_t action_type = 0u;
    std::uint32_t target_id = 0u;
    std::uint8_t id_ext = 0u;
    std::uint8_t c_props = 0u;
    std::uint8_t c_ranged = 0u;
    if (!r.ReadU32(obj_id) || obj_id == 0u || !r.ReadU16(action_type) || !r.ReadU32(target_id) ||
        !r.ReadU8(id_ext) || !r.ReadU8(c_props) ||
        !r.Skip(static_cast<std::size_t>(c_props) * 5u) || !r.ReadU8(c_ranged) ||
        !r.Skip(static_cast<std::size_t>(c_ranged) * 9u)) {
        return false;
    }
    (void)target_id;
    (void)id_ext;
    if (action_type == 0x0403u) {
        return r.Skip(5u) && r.Remaining() == 0u;
    }
    if (action_type == 0x0103u) {
        return r.Skip(3u) && r.Remaining() == 0u;
    }
    return false;
}

bool ValidateEventPayload(const std::uint8_t* payload, std::size_t size) noexcept {
    SafeReader r(payload, size);
    std::uint32_t obj_id = 0u;
    std::uint8_t action_count = 0u;
    if (!r.ReadU32(obj_id) || obj_id == 0u || !r.ReadU8(action_count)) {
        return false;
    }
    const std::size_t action_bytes = static_cast<std::size_t>(action_count) * 4u;
    return r.Skip(action_bytes) && r.Remaining() == 0u;
}

}  // namespace

bool ValidateAttenuationPayload(const std::uint8_t* payload, std::size_t size) noexcept {
    if (!payload || size < 15u) {
        return false;
    }
    SafeReader r(payload, size);

    std::uint32_t obj_id = 0u;
    std::uint8_t cone_enabled = 0u;
    if (!r.ReadU32(obj_id) || obj_id == 0u || !r.ReadU8(cone_enabled)) {
        return false;
    }
    if (cone_enabled == 1u) {
        for (int i = 0; i < 5; ++i) {
            float cone_param = 0.0f;
            if (!r.ReadF32(cone_param) || !std::isfinite(cone_param)) {
                return false;
            }
        }
    } else if (cone_enabled != 0u) {
        return false;
    }

    std::int8_t curve_to_use[7]{};
    for (int i = 0; i < 7; ++i) {
        if (!r.ReadI8(curve_to_use[i])) {
            return false;
        }
    }

    std::uint8_t num_curves = 0u;
    if (!r.ReadU8(num_curves) || num_curves > 7u) {
        return false;
    }
    for (int i = 0; i < 7; ++i) {
        if (curve_to_use[i] != -1 &&
            (curve_to_use[i] < 0 || static_cast<std::uint8_t>(curve_to_use[i]) >= num_curves)) {
            return false;
        }
    }

    for (std::uint8_t c = 0u; c < num_curves; ++c) {
        std::uint8_t scaling = 0u;
        std::uint16_t num_pts = 0u;
        if (!r.ReadU8(scaling) || !IsValidAttenuationScaling(scaling) ||
            !r.ReadU16(num_pts) || num_pts == 0u) {
            return false;
        }
        const std::size_t pts_bytes = static_cast<std::size_t>(num_pts) * 12u;
        if (pts_bytes > r.Remaining()) {
            return false;
        }
        float prev_x = -1.0f;
        for (std::uint16_t p_idx = 0u; p_idx < num_pts; ++p_idx) {
            float x = 0.0f;
            float y = 0.0f;
            std::uint32_t interp = 0u;
            if (!r.ReadF32(x) || !r.ReadF32(y) || !r.ReadU32(interp)) {
                return false;
            }
            if (!std::isfinite(x) || !std::isfinite(y) || x < 0.0f) {
                return false;
            }
            if (p_idx > 0u && x < prev_x) {
                return false;
            }
            if (interp > wwise::AkCurveInterpolation_Constant) {
                return false;
            }
            prev_x = x;
        }
    }

    std::uint16_t num_rtpc = 0u;
    if (!r.ReadU16(num_rtpc) || num_rtpc != 0u) {
        return false;
    }
    return r.Remaining() == 0u;
}

bool ValidateSoundPositioningTail(const std::uint8_t* tail, std::size_t size,
                                  bool& out_is_spatial_3d) noexcept {
    bool attenuation_enabled = false;
    return ValidateSoundPositioningTailInternal(tail, size, out_is_spatial_3d, attenuation_enabled);
}

std::vector<std::uint8_t> BuildRoutingSoundBank(const BankBuildParams& params) {
    if (params.bank_generator_version == 0u || params.override_bus_id == 0u ||
        params.bank_id == 0u || params.fx_custom_id == 0u || params.sound_id == 0u ||
        params.play_action_id == 0u || params.stop_action_id == 0u ||
        params.play_event_id == 0u || params.stop_event_id == 0u) {
        return {};
    }

    const bool emit_attenuation = params.spatial_3d && params.enable_attenuation;
    if (emit_attenuation) {
        if (params.attenuation_id == 0u) {
            return {};
        }
        if (!ValidateAttenuationCurveInput(params.attenuation.volume_dry, /*required=*/true) ||
            !ValidateAttenuationCurveInput(params.attenuation.aux_game_def, /*required=*/false) ||
            !ValidateAttenuationCurveInput(params.attenuation.lpf, /*required=*/false) ||
            !ValidateAttenuationCurveInput(params.attenuation.spread, /*required=*/false)) {
            return {};
        }
    }

    // Reject duplicate HIRC object IDs (prevents AK_DuplicateUniqueID / runtime overwrite in Wwise).
    std::uint32_t hirc_ids[7] = {
        params.fx_custom_id,
        params.sound_id,
        params.play_action_id,
        params.stop_action_id,
        params.play_event_id,
        params.stop_event_id,
        params.attenuation_id,
    };
    const std::size_t id_count = emit_attenuation ? 7u : 6u;
    for (std::size_t i = 0u; i < id_count; ++i) {
        for (std::size_t j = i + 1u; j < id_count; ++j) {
            if (hirc_ids[i] == hirc_ids[j]) {
                return {};
            }
        }
    }

    // 1. BKHD chunk (20-byte body)
    ByteWriter bkhd_body;
    bkhd_body.WriteU32(params.bank_generator_version);
    bkhd_body.WriteU32(params.bank_id);
    bkhd_body.WriteU32(0u);   // dwLanguageID
    bkhd_body.WriteU16(16u);  // uAlignment
    bkhd_body.WriteU16(0u);   // bDeviceAllocated
    bkhd_body.WriteU32(0u);   // dwProjectID

    // 2. HIRC chunk (6 objects for 2D, or 7 objects with leading CAkAttenuation for 3D)
    ByteWriter hirc_body;
    hirc_body.WriteU32(emit_attenuation ? 7u : 6u);

    if (emit_attenuation) {
        AppendHircObject(hirc_body, 0x0Eu, params.attenuation_id,
                         BuildAttenuationBody(params.attenuation));
    }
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

    try {
        std::vector<std::uint32_t> seen_obj_ids;
        std::vector<std::uint32_t> attenuation_ids;
        std::vector<std::uint32_t> required_attenuation_ids;

        for (std::uint32_t i = 0u; i < obj_count; ++i) {
            if (total - cursor < 5u) {
                return summary;
            }
            const std::uint8_t hirc_type = p[cursor];
            const std::uint32_t sec_size = ReadLe32(p + cursor + 1u);
            const std::size_t sec_size_sz = static_cast<std::size_t>(sec_size);
            const std::size_t payload_start = cursor + 5u;
            if (sec_size < 4u || sec_size_sz > total - payload_start) {
                return summary;
            }

            const std::uint8_t* obj_payload = p + payload_start;
            const std::uint32_t obj_id = ReadLe32(obj_payload);
            if (obj_id == 0u ||
                std::find(seen_obj_ids.begin(), seen_obj_ids.end(), obj_id) != seen_obj_ids.end()) {
                return summary;
            }
            seen_obj_ids.push_back(obj_id);

            switch (hirc_type) {
                case 0x0Eu:  // CAkAttenuation
                    if (!ValidateAttenuationPayload(obj_payload, sec_size_sz)) {
                        return summary;
                    }
                    summary.has_attenuation = true;
                    attenuation_ids.push_back(obj_id);
                    break;
                case 0x11u:  // CAkFxCustom
                    if (!ValidateFxCustomPayload(obj_payload, sec_size_sz)) {
                        return summary;
                    }
                    break;
                case 0x02u: {  // CAkSound
                    bool is_spatial_3d = false;
                    std::uint32_t ref_atten_id = 0u;
                    if (!ValidateSoundPayload(obj_payload, sec_size_sz, is_spatial_3d,
                                              ref_atten_id)) {
                        return summary;
                    }
                    if (is_spatial_3d) {
                        summary.has_spatial_3d = true;
                    }
                    if (ref_atten_id != 0u) {
                        required_attenuation_ids.push_back(ref_atten_id);
                    }
                    break;
                }
                case 0x03u:  // CAkAction
                    if (!ValidateActionPayload(obj_payload, sec_size_sz)) {
                        return summary;
                    }
                    break;
                case 0x04u:  // CAkEvent
                    if (!ValidateEventPayload(obj_payload, sec_size_sz)) {
                        return summary;
                    }
                    break;
                default:
                    return summary;
            }

            cursor = payload_start + sec_size_sz;
        }

        if (cursor != total) {
            return summary;
        }

        for (std::uint32_t req_id : required_attenuation_ids) {
            if (std::find(attenuation_ids.begin(), attenuation_ids.end(), req_id) ==
                attenuation_ids.end()) {
                return summary;
            }
        }
    } catch (...) {
        return summary;
    }

    summary.hirc_object_count = obj_count;
    summary.valid = true;
    return summary;
}

}  // namespace edmp
