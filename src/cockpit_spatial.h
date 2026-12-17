#pragma once

#include "config.h"
#include "edmp/wwise_abi.h"
#include "wwise_bank_builder.h"
#include "wwise_hirc_inspector.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace edmp {

// Owned AkGameObjectID registry for cockpit spatial audio (Section 3.2 of spatial audio spec).
// All IDs share the unified 0x45444D50________ EDMP prefix and satisfy IsEdmpOwnGameObject().
inline constexpr wwise::AkGameObjectID kEdmpCockpitLeftGo = 0x45444D5000000101ULL;
inline constexpr wwise::AkGameObjectID kEdmpCockpitRightGo = 0x45444D5000000102ULL;

inline constexpr wwise::AkGameObjectID kEdmpSurroundFlGo = 0x45444D5000000110ULL;
inline constexpr wwise::AkGameObjectID kEdmpSurroundFrGo = 0x45444D5000000111ULL;
inline constexpr wwise::AkGameObjectID kEdmpSurroundCGo = 0x45444D5000000112ULL;
inline constexpr wwise::AkGameObjectID kEdmpSurroundRlGo = 0x45444D5000000113ULL;
inline constexpr wwise::AkGameObjectID kEdmpSurroundRrGo = 0x45444D5000000114ULL;
inline constexpr wwise::AkGameObjectID kEdmpSurroundLfeGo = 0x45444D5000000115ULL;

inline constexpr std::size_t kCockpitStereoSpeakerCount = 2u;
inline constexpr std::size_t kVirtualSurroundSpeakerCount = 6u;
inline constexpr std::size_t kTotalCockpitSpatialGameObjects =
    kCockpitStereoSpeakerCount + kVirtualSurroundSpeakerCount;

inline constexpr std::array<wwise::AkGameObjectID, kTotalCockpitSpatialGameObjects>
    kAllCockpitSpatialGameObjects = {
        kEdmpCockpitLeftGo, kEdmpCockpitRightGo, kEdmpSurroundFlGo, kEdmpSurroundFrGo,
        kEdmpSurroundCGo,   kEdmpSurroundRlGo,   kEdmpSurroundRrGo, kEdmpSurroundLfeGo,
};

inline constexpr std::array<const char*, kTotalCockpitSpatialGameObjects>
    kAllCockpitSpatialGameObjectNames = {
        "EDMP_Cockpit_L",   "EDMP_Cockpit_R",   "EDMP_Surround_FL", "EDMP_Surround_FR",
        "EDMP_Surround_C",  "EDMP_Surround_RL", "EDMP_Surround_RR", "EDMP_Surround_LFE",
};

static_assert(wwise::IsEdmpOwnGameObject(kEdmpCockpitLeftGo));
static_assert(wwise::IsEdmpOwnGameObject(kEdmpCockpitRightGo));
static_assert(wwise::IsEdmpOwnGameObject(kEdmpSurroundFlGo));
static_assert(wwise::IsEdmpOwnGameObject(kEdmpSurroundFrGo));
static_assert(wwise::IsEdmpOwnGameObject(kEdmpSurroundCGo));
static_assert(wwise::IsEdmpOwnGameObject(kEdmpSurroundRlGo));
static_assert(wwise::IsEdmpOwnGameObject(kEdmpSurroundRrGo));
static_assert(wwise::IsEdmpOwnGameObject(kEdmpSurroundLfeGo));

struct CockpitSpeakerSpec {
    wwise::AkGameObjectID game_obj = wwise::AK_INVALID_GAME_OBJECT;
    const char* name = "";
    VoiceChannelMode channel_mode = VoiceChannelMode::MonoSum;
    bool is_spatial_3d = true;
    // Position in cockpit-local left-handed basis (+X right, +Y up, +Z forward), meters.
    float local_x = 0.0f;
    float local_y = 0.0f;
    float local_z = 0.0f;
    // Unit orientation front in cockpit-local basis.
    float dir_x = 0.0f;
    float dir_y = 0.0f;
    float dir_z = -1.0f;
    // Per-speaker AutoEnvReverb multiplier (already scaled by 1/sqrt(N_spatial); 0.0 = dry LFE).
    float reverb_weight = 0.0f;
};

enum class CockpitAnchorKind : std::uint8_t {
    None = 0,
    ShipFrame = 1,
    ListenerFallback = 2,
};

[[nodiscard]] const char* CockpitAnchorKindToString(CockpitAnchorKind kind) noexcept;

struct CockpitFrameAnchorState {
    wwise::AkGameObjectID locked_anchor_go = wwise::AK_INVALID_GAME_OBJECT;
    float anchor_front_sign = 1.0f;
    bool valid = false;
    CockpitAnchorKind kind = CockpitAnchorKind::None;
    wwise::AkTransform basis{};
};

// Maps an Elite Dangerous internal Journal ship identifier (case-insensitive) to ShipClass.
// Unknown or empty names default to ShipClass::Medium.
[[nodiscard]] ShipClass ClassifyEliteShip(std::string_view ship_name) noexcept;

// Resolves effective ShipClass from user setting (Auto vs explicit override) and detected class.
[[nodiscard]] ShipClass ResolveEffectiveShipClass(ShipClassSetting setting,
                                                  ShipClass detected) noexcept;

// Extracts the most recent ship name from Elite Dangerous Journal JSON-lines text
// (LoadGame / Loadout / ShipyardSwap events), ignoring on-foot suit names.
// Returns empty string if no valid ship event is present.
[[nodiscard]] std::string ParseEliteJournalShipName(std::string_view journal_text);

// Returns speaker layout for Mode A: Cockpit Stereo L/R (2 x 3D Mono).
[[nodiscard]] std::array<CockpitSpeakerSpec, kCockpitStereoSpeakerCount> GetCockpitStereoLrLayout(
    ShipClass ship_class) noexcept;

// Returns speaker layout for Mode B: Virtual 6-Speaker Surround (5 x 3D Mono + 1 x 2D Mono LFE).
[[nodiscard]] std::array<CockpitSpeakerSpec, kVirtualSurroundSpeakerCount>
GetVirtualSurround6Layout(ShipClass ship_class) noexcept;

// Updates cockpit frame anchor using Priority 1 (native Wwise ship-frame GameObj) with
// Priority 3 graceful fallback to listener-relative orientation.
void UpdateCockpitFrameAnchor(CockpitFrameAnchorState& state,
                              const wwise::AkTransform& listener,
                              const std::vector<ShipFrameCandidate>& candidates) noexcept;

// Transforms a cockpit-local speaker specification into a world-space Wwise AkTransform.
[[nodiscard]] wwise::AkTransform ComputeSpeakerWorldTransform(
    const wwise::AkTransform& anchor_basis, const CockpitSpeakerSpec& spec) noexcept;

// Builds a cockpit-appropriate AttenuationParams (flat 0 dB within cockpit radius, smooth rolloff).
[[nodiscard]] AttenuationParams BuildCockpitAttenuationParams() noexcept;

}  // namespace edmp
