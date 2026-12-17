#include "cockpit_spatial.h"
#include "config.h"
#include "test_check.h"
#include "wwise_bank_builder.h"

#include <cmath>
#include <iostream>
#include <string>
#include <vector>

namespace {

constexpr float kEps = 1e-3f;

bool Approx(float a, float b, float eps = kEps) noexcept {
    return std::fabs(a - b) <= eps;
}

void TestConfigRoundTrip() {
    const std::string ini = R"(
[Routing]
cockpit_spatial_mode = surround_6
cockpit_ship_class = wide
)";
    const edmp::Config parsed = edmp::ParseConfigString(ini);
    EDMP_CHECK(parsed.cockpit_spatial_mode == edmp::CockpitSpatialMode::VirtualSurround6);
    EDMP_CHECK(parsed.cockpit_ship_class == edmp::ShipClassSetting::Wide);

    const std::string ser = edmp::SerializeConfig(parsed);
    EDMP_CHECK(ser.find("cockpit_spatial_mode = surround_6") != std::string::npos);
    EDMP_CHECK(ser.find("cockpit_ship_class = wide") != std::string::npos);

    const edmp::Config roundtrip = edmp::ParseConfigString(ser);
    EDMP_CHECK(roundtrip.cockpit_spatial_mode == edmp::CockpitSpatialMode::VirtualSurround6);
    EDMP_CHECK(roundtrip.cockpit_ship_class == edmp::ShipClassSetting::Wide);

    // Aliases and defaults
    EDMP_CHECK(edmp::ParseCockpitSpatialMode("stereo_lr") ==
               edmp::CockpitSpatialMode::CockpitStereoLR);
    EDMP_CHECK(edmp::ParseCockpitSpatialMode("5.1") == edmp::CockpitSpatialMode::VirtualSurround6);
    EDMP_CHECK(edmp::ParseCockpitSpatialMode("unknown_val") == edmp::CockpitSpatialMode::Off);
    EDMP_CHECK(edmp::ParseShipClassSetting("fighter") == edmp::ShipClassSetting::Compact);
    EDMP_CHECK(edmp::ParseShipClassSetting("bridge") == edmp::ShipClassSetting::Wide);
    EDMP_CHECK(edmp::ParseShipClassSetting("anything") == edmp::ShipClassSetting::Auto);
}

void TestShipClassifierAndJournalParser() {
    // Compact
    EDMP_CHECK(edmp::ClassifyEliteShip("SideWinder") == edmp::ShipClass::Compact);
    EDMP_CHECK(edmp::ClassifyEliteShip("Eagle") == edmp::ShipClass::Compact);
    EDMP_CHECK(edmp::ClassifyEliteShip("Vulture") == edmp::ShipClass::Compact);
    EDMP_CHECK(edmp::ClassifyEliteShip("Empire_Fighter") == edmp::ShipClass::Compact);
    EDMP_CHECK(edmp::ClassifyEliteShip("TestBuggy") == edmp::ShipClass::Compact);

    // Medium
    EDMP_CHECK(edmp::ClassifyEliteShip("CobraMkIII") == edmp::ShipClass::Medium);
    EDMP_CHECK(edmp::ClassifyEliteShip("Krait_MkII") == edmp::ShipClass::Medium);
    EDMP_CHECK(edmp::ClassifyEliteShip("Python") == edmp::ShipClass::Medium);
    EDMP_CHECK(edmp::ClassifyEliteShip("FerDeLance") == edmp::ShipClass::Medium);
    EDMP_CHECK(edmp::ClassifyEliteShip("") == edmp::ShipClass::Medium);

    // Wide
    EDMP_CHECK(edmp::ClassifyEliteShip("Anaconda") == edmp::ShipClass::Wide);
    EDMP_CHECK(edmp::ClassifyEliteShip("Cutter") == edmp::ShipClass::Wide);
    EDMP_CHECK(edmp::ClassifyEliteShip("Corvette") == edmp::ShipClass::Wide);
    EDMP_CHECK(edmp::ClassifyEliteShip("Type9") == edmp::ShipClass::Wide);
    EDMP_CHECK(edmp::ClassifyEliteShip("PantherMkII") == edmp::ShipClass::Wide);

    // Journal parsing: latest ship wins, on-foot suit events are ignored
    const std::string journal = R"(
{"timestamp":"2026-12-17T10:00:00Z","event":"LoadGame","Commander":"CMDR","Ship":"SideWinder"}
{"timestamp":"2026-12-17T10:05:00Z","event":"ShipyardSwap","ShipType":"anaconda"}
{"timestamp":"2026-12-17T10:10:00Z","event":"Loadout","Ship":"Krait_MkII"}
{"timestamp":"2026-12-17T10:15:00Z","event":"LoadGame","Commander":"CMDR","Ship":"explorationsuit_class5"}
)";
    const std::string ship = edmp::ParseEliteJournalShipName(journal);
    EDMP_CHECK(ship == "Krait_MkII");
    EDMP_CHECK(edmp::ClassifyEliteShip(ship) == edmp::ShipClass::Medium);

    EDMP_CHECK(edmp::ResolveEffectiveShipClass(edmp::ShipClassSetting::Auto,
                                               edmp::ShipClass::Wide) == edmp::ShipClass::Wide);
    EDMP_CHECK(edmp::ResolveEffectiveShipClass(edmp::ShipClassSetting::Compact,
                                               edmp::ShipClass::Wide) == edmp::ShipClass::Compact);
}

void TestStereoLrLayouts() {
    const auto compact = edmp::GetCockpitStereoLrLayout(edmp::ShipClass::Compact);
    EDMP_CHECK(compact[0].game_obj == edmp::kEdmpCockpitLeftGo);
    EDMP_CHECK(compact[1].game_obj == edmp::kEdmpCockpitRightGo);
    EDMP_CHECK(compact[0].channel_mode == edmp::VoiceChannelMode::MonoL);
    EDMP_CHECK(compact[1].channel_mode == edmp::VoiceChannelMode::MonoR);
    EDMP_CHECK(compact[0].is_spatial_3d && compact[1].is_spatial_3d);
    EDMP_CHECK(Approx(compact[0].local_x, -0.65f));
    EDMP_CHECK(Approx(compact[1].local_x, 0.65f));
    EDMP_CHECK(Approx(compact[0].local_y, 0.15f));
    EDMP_CHECK(Approx(compact[0].local_z, 0.85f));
    EDMP_CHECK(Approx(compact[0].reverb_weight, 1.0f / std::sqrt(2.0f)));
    EDMP_CHECK(Approx(compact[1].reverb_weight, 1.0f / std::sqrt(2.0f)));
    // Left speaker toe-in points inward (+X) and back (-Z)
    EDMP_CHECK(compact[0].dir_x > 0.0f && compact[0].dir_z < 0.0f);
    EDMP_CHECK(compact[1].dir_x < 0.0f && compact[1].dir_z < 0.0f);

    const auto med = edmp::GetCockpitStereoLrLayout(edmp::ShipClass::Medium);
    EDMP_CHECK(Approx(med[0].local_x, -1.05f));
    EDMP_CHECK(Approx(med[0].local_y, 0.25f));
    EDMP_CHECK(Approx(med[0].local_z, 1.15f));

    const auto wide = edmp::GetCockpitStereoLrLayout(edmp::ShipClass::Wide);
    EDMP_CHECK(Approx(wide[0].local_x, -1.75f));
    EDMP_CHECK(Approx(wide[0].local_y, 0.45f));
    EDMP_CHECK(Approx(wide[0].local_z, 1.60f));
}

void TestVirtualSurround6Layouts() {
    const float inv_s5 = 1.0f / std::sqrt(5.0f);
    const auto med = edmp::GetVirtualSurround6Layout(edmp::ShipClass::Medium);

    EDMP_CHECK(med[0].game_obj == edmp::kEdmpSurroundFlGo);
    EDMP_CHECK(med[1].game_obj == edmp::kEdmpSurroundFrGo);
    EDMP_CHECK(med[2].game_obj == edmp::kEdmpSurroundCGo);
    EDMP_CHECK(med[3].game_obj == edmp::kEdmpSurroundRlGo);
    EDMP_CHECK(med[4].game_obj == edmp::kEdmpSurroundRrGo);
    EDMP_CHECK(med[5].game_obj == edmp::kEdmpSurroundLfeGo);

    // 5 satellites are 3D, LFE is 2D dry
    for (std::size_t i = 0u; i < 5u; ++i) {
        EDMP_CHECK(med[i].is_spatial_3d);
        const float r = std::hypot(med[i].local_x, med[i].local_z);
        EDMP_CHECK(Approx(r, 1.6f));
    }
    EDMP_CHECK(!med[5].is_spatial_3d);
    EDMP_CHECK(Approx(med[5].reverb_weight, 0.0f));

    // Reverb weights: FL=1, FR=1, C=0.6, RL=1.2, RR=1.2 divided by sqrt(5)
    EDMP_CHECK(Approx(med[0].reverb_weight, 1.0f * inv_s5));
    EDMP_CHECK(Approx(med[1].reverb_weight, 1.0f * inv_s5));
    EDMP_CHECK(Approx(med[2].reverb_weight, 0.6f * inv_s5));
    EDMP_CHECK(Approx(med[3].reverb_weight, 1.2f * inv_s5));
    EDMP_CHECK(Approx(med[4].reverb_weight, 1.2f * inv_s5));

    // Azimuth signs: FL (-X, +Z), FR (+X, +Z), C (0, +Z), RL (-X, -Z), RR (+X, -Z)
    EDMP_CHECK(med[0].local_x < 0.0f && med[0].local_z > 0.0f);
    EDMP_CHECK(med[1].local_x > 0.0f && med[1].local_z > 0.0f);
    EDMP_CHECK(Approx(med[2].local_x, 0.0f) && Approx(med[2].local_z, 1.6f));
    EDMP_CHECK(med[3].local_x < 0.0f && med[3].local_z < 0.0f);
    EDMP_CHECK(med[4].local_x > 0.0f && med[4].local_z < 0.0f);

    // Radii for Compact (1.1m) and Wide (2.4m)
    const auto compact = edmp::GetVirtualSurround6Layout(edmp::ShipClass::Compact);
    const auto wide = edmp::GetVirtualSurround6Layout(edmp::ShipClass::Wide);
    EDMP_CHECK(Approx(std::hypot(compact[0].local_x, compact[0].local_z), 1.1f));
    EDMP_CHECK(Approx(std::hypot(wide[0].local_x, wide[0].local_z), 2.4f));
}

void TestShipFrameAnchoringDecouplesHeadTurn() {
    edmp::CockpitFrameAnchorState state{};
    edmp::wwise::AkTransform listener{};
    listener.position = {1.0f, -0.6f, -9.1f};
    listener.orientationFront = {0.0f, 0.0f, 1.0f};
    listener.orientationTop = {0.0f, 1.0f, 0.0f};

    // Real-world-like candidate from Phase A recon (dist=0.00m, front=(0,0,1))
    edmp::ShipFrameCandidate cand{};
    cand.game_obj = 0x24a1adcb9c0ULL;
    cand.dist_to_listener = 0.0f;
    cand.emitter_yaw_span_deg = 0.0f;
    cand.orientation_front = {0.0f, 0.0f, 1.0f};
    const std::vector<edmp::ShipFrameCandidate> cands = {cand};

    edmp::UpdateCockpitFrameAnchor(state, listener, cands);
    EDMP_CHECK(state.valid);
    EDMP_CHECK(state.kind == edmp::CockpitAnchorKind::ShipFrame);
    EDMP_CHECK(state.locked_anchor_go == cand.game_obj);

    const auto lr = edmp::GetCockpitStereoLrLayout(edmp::ShipClass::Medium);
    const auto left_initial = edmp::ComputeSpeakerWorldTransform(state.basis, lr[0]);
    const auto right_initial = edmp::ComputeSpeakerWorldTransform(state.basis, lr[1]);
    EDMP_CHECK(Approx(left_initial.position.X, 1.0f - 1.05f));
    EDMP_CHECK(Approx(right_initial.position.X, 1.0f + 1.05f));
    EDMP_CHECK(Approx(left_initial.position.Z, -9.1f + 1.15f));

    // Pilot turns head 90 deg right, then 180 deg behind — ship-frame candidate stays at (0,0,1).
    listener.orientationFront = {1.0f, 0.0f, 0.0f};
    edmp::UpdateCockpitFrameAnchor(state, listener, cands);
    const auto left_turn90 = edmp::ComputeSpeakerWorldTransform(state.basis, lr[0]);
    EDMP_CHECK(Approx(left_turn90.position.X, left_initial.position.X));
    EDMP_CHECK(Approx(left_turn90.position.Y, left_initial.position.Y));
    EDMP_CHECK(Approx(left_turn90.position.Z, left_initial.position.Z));

    listener.orientationFront = {0.0f, 0.0f, -1.0f};
    edmp::UpdateCockpitFrameAnchor(state, listener, cands);
    const auto left_turn180 = edmp::ComputeSpeakerWorldTransform(state.basis, lr[0]);
    EDMP_CHECK(Approx(left_turn180.position.X, left_initial.position.X));
    EDMP_CHECK(Approx(left_turn180.position.Z, left_initial.position.Z));

    // Fallback to listener when candidates disappear
    edmp::UpdateCockpitFrameAnchor(state, listener, {});
    EDMP_CHECK(state.kind == edmp::CockpitAnchorKind::ListenerFallback);
    EDMP_CHECK(Approx(state.basis.orientationFront.Z, -1.0f));
}

void TestCockpitAttenuationBankValid() {
    edmp::BankBuildParams params{};
    params.bank_generator_version = 135u;
    params.override_bus_id = 0x80C77EB0u;
    params.param_bus_slot = 3u;
    params.channel_mode = edmp::VoiceChannelMode::MonoL;
    params.spatial_3d = true;
    params.spatial_orientation = true;
    params.enable_attenuation = true;
    params.attenuation_id = edmp::WwiseFnv1_32("EDMP_Cockpit_Atten");
    params.attenuation = edmp::BuildCockpitAttenuationParams();

    const auto bank = edmp::BuildRoutingSoundBank(params);
    EDMP_CHECK(!bank.empty());
    const auto summary = edmp::ValidateSoundBankStructure(bank);
    EDMP_CHECK(summary.valid);
    EDMP_CHECK(summary.has_spatial_3d);
    EDMP_CHECK(summary.has_attenuation);
}

}  // namespace

int main() {
    TestConfigRoundTrip();
    TestShipClassifierAndJournalParser();
    TestStereoLrLayouts();
    TestVirtualSurround6Layouts();
    TestShipFrameAnchoringDecouplesHeadTurn();
    TestCockpitAttenuationBankValid();
    std::cout << "[PASS] stage11_cockpit_spatial (Stage 1)\n";
    return 0;
}
