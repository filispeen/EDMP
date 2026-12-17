#include "test_check.h"
#include "wwise_hirc_inspector.h"
#include "wwise_recon.h"

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <vector>

namespace {

constexpr float kDegToRad = 0.01745329251994329577f;

void PushU8(std::vector<std::uint8_t>& b, std::uint8_t v) { b.push_back(v); }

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

void PushFourCC(std::vector<std::uint8_t>& b, const char cc[4]) {
    for (int i = 0; i < 4; ++i) {
        b.push_back(static_cast<std::uint8_t>(cc[i]));
    }
}

void AppendHirc(std::vector<std::uint8_t>& hirc, std::uint8_t type, std::uint32_t obj_id,
                const std::vector<std::uint8_t>& body) {
    PushU8(hirc, type);
    PushU32(hirc, static_cast<std::uint32_t>(4u + body.size()));
    PushU32(hirc, obj_id);
    hirc.insert(hirc.end(), body.begin(), body.end());
}

std::vector<std::uint8_t> BuildSoundBody(bool is_source_plugin, std::uint32_t override_bus_id,
                                         std::uint8_t u_bits_pos,
                                         const std::vector<std::uint8_t>& extra_pos_bytes) {
    std::vector<std::uint8_t> w;
    // AkBankSourceData
    const std::uint32_t plugin_id = is_source_plugin ? 0x00010F72u : 0x00040001u;  // Source vs Vorbis codec
    PushU32(w, plugin_id);
    PushU8(w, 0u);          // StreamType
    PushU32(w, 0x11223344u);  // ulSourceID
    PushU32(w, 1024u);      // uInMemoryMediaSize
    PushU8(w, 0u);          // uSourceBits
    if (is_source_plugin) {
        PushU32(w, 0u);  // uParamSize
    }
    // NodeBaseParams::NodeInitialFxParams
    PushU8(w, 0u);  // bIsOverrideParentFX
    PushU8(w, 0u);  // uNumFx
    // bOverrideAttachmentParams, OverrideBusId, DirectParentID, byBitVector
    PushU8(w, 0u);
    PushU32(w, override_bus_id);
    PushU32(w, 0u);
    PushU8(w, 0u);
    // NodeInitialParams: 1 prop (5B) + 0 ranged props
    PushU8(w, 1u);
    PushU8(w, 0x00u);       // pID
    PushU32(w, 0x3F800000u);  // pValue
    PushU8(w, 0u);          // cRangedProps
    // PositioningParams
    PushU8(w, u_bits_pos);
    w.insert(w.end(), extra_pos_bytes.begin(), extra_pos_bytes.end());
    // Trailing AuxParams / AdvSettings / State / RTPC
    PushU8(w, 0u);
    PushU32(w, 0u);
    PushU16(w, 0u);
    return w;
}

std::vector<std::uint8_t> BuildSyntheticBank(std::uint32_t version, std::uint32_t bank_id) {
    std::vector<std::uint8_t> bkhd;
    PushU32(bkhd, version);
    PushU32(bkhd, bank_id);
    PushU32(bkhd, 0u);
    PushU16(bkhd, 16u);
    PushU16(bkhd, 0u);
    PushU32(bkhd, 0u);

    std::vector<std::uint8_t> hirc;
    PushU32(hirc, 3u);  // 3 objects: 2D CAkSound, 3D CAkSound, CAkAttenuation

    // 1. 2D CAkSound (uBitsPositioning == 0) — must be skipped
    AppendHirc(hirc, 0x02u, 0xAAAA0001u, BuildSoundBody(true, 0xEDF036D6u, 0x00u, {}));

    // 2. 3D CAkSound (uBitsPositioning == 0x0B) — must be captured
    const std::vector<std::uint8_t> pos3d_extra = {0x03u, 0x78u, 0x56u, 0x34u, 0x12u};
    AppendHirc(hirc, 0x02u, 0xBBBB0002u, BuildSoundBody(false, 0x80C77EB0u, 0x0Bu, pos3d_extra));

    // 3. CAkAttenuation (0x0E) — must be captured
    std::vector<std::uint8_t> atten_body(24u, 0x5Au);
    atten_body[0] = 0x01u;
    atten_body[1] = 0x02u;
    AppendHirc(hirc, 0x0Eu, 0xCCCC0003u, atten_body);

    std::vector<std::uint8_t> bank;
    PushFourCC(bank, "BKHD");
    PushU32(bank, static_cast<std::uint32_t>(bkhd.size()));
    bank.insert(bank.end(), bkhd.begin(), bkhd.end());

    PushFourCC(bank, "HIRC");
    PushU32(bank, static_cast<std::uint32_t>(hirc.size()));
    bank.insert(bank.end(), hirc.begin(), hirc.end());
    return bank;
}

edmp::wwise::AkTransform MakeTransform(float x, float y, float z, float yaw_deg) {
    edmp::wwise::AkTransform tf{};
    tf.position = {x, y, z};
    const float rad = yaw_deg * kDegToRad;
    tf.orientationFront = {std::sin(rad), 0.0f, std::cos(rad)};
    tf.orientationTop = {0.0f, 1.0f, 0.0f};
    return tf;
}

void TestSyntheticBkhd135SchemaInspector() {
    const auto bank = BuildSyntheticBank(135u, 0x12345678u);
    const edmp::Bank3DSchemaInspection info =
        edmp::InspectBankMemoryFor3DSchema(bank.data(), bank.size());

    EDMP_CHECK(info.valid_bkhd_v135);
    EDMP_CHECK(info.bank_generator_version == 135u);
    EDMP_CHECK(info.bank_id == 0x12345678u);
    EDMP_CHECK(info.hirc_object_count == 3u);

    EDMP_CHECK(info.sound_3d.found);
    EDMP_CHECK(info.sound_3d.object_id == 0xBBBB0002u);
    EDMP_CHECK(info.sound_3d.override_bus_id == 0x80C77EB0u);
    EDMP_CHECK(info.sound_3d.u_bits_positioning == 0x0Bu);
    EDMP_CHECK(info.sound_3d.positioning_bytes.size() >= 6u);
    EDMP_CHECK(info.sound_3d.positioning_bytes[0] == 0x0Bu);
    EDMP_CHECK(info.sound_3d.positioning_bytes[1] == 0x03u);

    EDMP_CHECK(info.attenuation.found);
    EDMP_CHECK(info.attenuation.object_id == 0xCCCC0003u);
    EDMP_CHECK(info.attenuation.object_size == 28u);
    EDMP_CHECK(info.attenuation.payload_bytes.size() == 28u);

    const auto lines = edmp::FormatBkhd135SchemaDump(info);
    EDMP_CHECK(lines.size() == 2u);
    EDMP_CHECK(lines[0].find("CAkSound3D(0x02)") != std::string::npos);
    EDMP_CHECK(lines[0].find("bbbb0002") != std::string::npos);
    EDMP_CHECK(lines[1].find("CAkAttenuation(0x0E)") != std::string::npos);
    EDMP_CHECK(lines[1].find("cccc0003") != std::string::npos);
    EDMP_CHECK((lines[0].size() + lines[1].size()) < 4096u);

    // Bounded capture budget test through WwiseRecon
    edmp::Config cfg{};
    cfg.recon_enabled = false;
    cfg.log_path = "test_hirc_inspector_tmp.log";
    edmp::WwiseApi empty_api{};
    EDMP_CHECK(edmp::WwiseRecon::Install(empty_api, cfg));
    // Budget is 0 when recon_enabled == false
    EDMP_CHECK(!edmp::WwiseRecon::TryCaptureBkhd135FromBankView(
        bank.data(), static_cast<std::uint32_t>(bank.size())));
    // Arm 1 sample -> first call captures, second call auto-disables
    edmp::WwiseRecon::ArmBkhd135SchemaCapture(1u);
    EDMP_CHECK(edmp::WwiseRecon::TryCaptureBkhd135FromBankView(
        bank.data(), static_cast<std::uint32_t>(bank.size())));
    EDMP_CHECK(edmp::WwiseRecon::HasCapturedBkhd135Schema());
    EDMP_CHECK(!edmp::WwiseRecon::TryCaptureBkhd135FromBankView(
        bank.data(), static_cast<std::uint32_t>(bank.size())));
    edmp::WwiseRecon::Uninstall();
    std::error_code ec;
    std::filesystem::remove(cfg.log_path, ec);
}

void TestCorruptedAndTruncatedBanks() {
    // 1. Null and empty buffers
    EDMP_CHECK(!edmp::InspectBankMemoryFor3DSchema(nullptr, 0u).valid_bkhd_v135);
    EDMP_CHECK(!edmp::InspectBankMemoryFor3DSchema(nullptr, 128u).valid_bkhd_v135);
    const std::uint8_t tiny[4] = {'B', 'K', 'H', 'D'};
    EDMP_CHECK(!edmp::InspectBankMemoryFor3DSchema(tiny, sizeof(tiny)).valid_bkhd_v135);

    // 2. Wrong BKHD version (134)
    const auto wrong_ver = BuildSyntheticBank(134u, 0x1u);
    const auto res_wrong = edmp::InspectBankMemoryFor3DSchema(wrong_ver.data(), wrong_ver.size());
    EDMP_CHECK(!res_wrong.valid_bkhd_v135);
    EDMP_CHECK(!res_wrong.sound_3d.found);
    EDMP_CHECK(!res_wrong.attenuation.found);

    // 3. Truncate valid bank at every possible prefix length — must never crash or read OOB
    const auto valid = BuildSyntheticBank(135u, 0x2u);
    for (std::size_t len = 0u; len < valid.size(); ++len) {
        const auto partial = edmp::InspectBankMemoryFor3DSchema(valid.data(), len);
        (void)partial;
    }

    // 4. Malicious chunkSize > remaining & secSize > remaining
    auto bad_chunk = valid;
    // Corrupt HIRC chunk size to 0x7FFFFFFF
    bad_chunk[32] = 0xFFu;
    bad_chunk[33] = 0xFFu;
    bad_chunk[34] = 0xFFu;
    bad_chunk[35] = 0x7Fu;
    const auto res_bad = edmp::InspectBankMemoryFor3DSchema(bad_chunk.data(), bad_chunk.size());
    EDMP_CHECK(res_bad.valid_bkhd_v135);
    EDMP_CHECK(!res_bad.sound_3d.found);
    EDMP_CHECK(!res_bad.attenuation.found);
}

void TestShipFrameOrientationProbe() {
    edmp::ShipFrameOrientationProbe probe;
    constexpr edmp::wwise::AkGameObjectID kHeadLocked = 0x2167AEA0080ULL;
    constexpr edmp::wwise::AkGameObjectID kShipLocked = 0x2167AEA0540ULL;
    constexpr edmp::wwise::AkGameObjectID kFarShipLocked = 0x2167AEA0A00ULL;

    // t = 1000ms: initial orientation yaw = 0 deg
    probe.OnListenerTransform(MakeTransform(0.0f, 0.0f, 0.0f, 0.0f), 1000u);
    probe.OnEmitterTransform(kHeadLocked, MakeTransform(0.5f, 0.0f, 1.0f, 0.0f), 1000u);
    probe.OnEmitterTransform(kShipLocked, MakeTransform(0.0f, 0.0f, 2.0f, 0.0f), 1000u);
    probe.OnEmitterTransform(kFarShipLocked, MakeTransform(0.0f, 0.0f, 15.0f, 0.0f), 1000u);

    // t = 2000ms: listener rotates 45 deg; head-locked rotates 45 deg; ship-locked drifts 0.5 deg
    probe.OnListenerTransform(MakeTransform(0.0f, 0.0f, 0.0f, 45.0f), 2000u);
    probe.OnEmitterTransform(kHeadLocked, MakeTransform(0.5f, 0.0f, 1.0f, 45.0f), 2000u);
    probe.OnEmitterTransform(kShipLocked, MakeTransform(0.0f, 0.0f, 2.0f, 0.5f), 2000u);
    probe.OnEmitterTransform(kFarShipLocked, MakeTransform(0.0f, 0.0f, 15.0f, 0.5f), 2000u);

    const auto candidates = probe.GetCandidates(2500u, 10u);
    EDMP_CHECK(candidates.size() == 1u);
    EDMP_CHECK(candidates[0].game_obj == kShipLocked);
    EDMP_CHECK(candidates[0].listener_yaw_span_deg > 44.0f);
    EDMP_CHECK(candidates[0].emitter_yaw_span_deg < 1.0f);
    EDMP_CHECK(candidates[0].dist_to_listener < 3.0f);

    // Unregister clears candidate cleanly (0x4c0 pool reuse safety)
    probe.OnUnregisterGameObj(kShipLocked);
    EDMP_CHECK(probe.GetCandidates(2600u, 10u).empty());

    // Wrap-around across +/-180 deg must not trigger false large emitter span
    probe.Clear();
    probe.OnListenerTransform(MakeTransform(0.0f, 0.0f, 0.0f, 170.0f), 5000u);
    probe.OnEmitterTransform(kShipLocked, MakeTransform(0.0f, 0.0f, 1.5f, 179.5f), 5000u);
    probe.OnListenerTransform(MakeTransform(0.0f, 0.0f, 0.0f, -150.0f), 6000u);  // +40 deg across 180
    probe.OnEmitterTransform(kShipLocked, MakeTransform(0.0f, 0.0f, 1.5f, -179.5f), 6000u);  // +1 deg
    const auto wrapped = probe.GetCandidates(6100u, 10u);
    EDMP_CHECK(wrapped.size() == 1u);
    EDMP_CHECK(wrapped[0].game_obj == kShipLocked);
    EDMP_CHECK(wrapped[0].listener_yaw_span_deg > 39.0f && wrapped[0].listener_yaw_span_deg < 41.0f);
    EDMP_CHECK(wrapped[0].emitter_yaw_span_deg > 0.5f && wrapped[0].emitter_yaw_span_deg < 1.5f);
}

}  // namespace

int main() {
    TestSyntheticBkhd135SchemaInspector();
    TestCorruptedAndTruncatedBanks();
    TestShipFrameOrientationProbe();
    std::cout << "[PASS] hirc_inspector_and_ship_frame\n";
    return 0;
}
