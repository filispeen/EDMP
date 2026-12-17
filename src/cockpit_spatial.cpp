#include "cockpit_spatial.h"

#include <algorithm>
#include <cctype>
#include <cmath>

namespace edmp {

namespace {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kDegToRad = kPi / 180.0f;
constexpr float kInvSqrt2 = 0.70710678118654752440f;
constexpr float kInvSqrt5 = 0.44721359549995793928f;
constexpr float kInvSqrt7 = 0.37796447300922722721f;
constexpr float kInvSqrt9 = 0.33333333333333333333f;

bool IsFiniteVec(const wwise::AkVector& v) noexcept {
    return std::isfinite(v.X) && std::isfinite(v.Y) && std::isfinite(v.Z);
}

float Dot(const wwise::AkVector& a, const wwise::AkVector& b) noexcept {
    return a.X * b.X + a.Y * b.Y + a.Z * b.Z;
}

wwise::AkVector Cross(const wwise::AkVector& a, const wwise::AkVector& b) noexcept {
    return {
        a.Y * b.Z - a.Z * b.Y,
        a.Z * b.X - a.X * b.Z,
        a.X * b.Y - a.Y * b.X,
    };
}

wwise::AkVector NormalizeOrFallback(wwise::AkVector v, wwise::AkVector fallback) noexcept {
    if (!IsFiniteVec(v)) {
        return fallback;
    }
    const float len_sq = Dot(v, v);
    if (!std::isfinite(len_sq) || len_sq < 1e-8f) {
        return fallback;
    }
    const float inv_len = 1.0f / std::sqrt(len_sq);
    return {v.X * inv_len, v.Y * inv_len, v.Z * inv_len};
}

void BuildOrthonormalBasis(const wwise::AkVector& raw_front, const wwise::AkVector& raw_top,
                           wwise::AkVector& out_right, wwise::AkVector& out_top,
                           wwise::AkVector& out_front) noexcept {
    out_front = NormalizeOrFallback(raw_front, {0.0f, 0.0f, 1.0f});
    const wwise::AkVector top_hint = NormalizeOrFallback(raw_top, {0.0f, 1.0f, 0.0f});
    // Wwise left-handed basis: right = top x front, top = front x right.
    wwise::AkVector right = Cross(top_hint, out_front);
    const float r_len_sq = Dot(right, right);
    if (!std::isfinite(r_len_sq) || r_len_sq < 1e-8f) {
        const wwise::AkVector alt_top = (std::fabs(out_front.Y) < 0.9f)
                                            ? wwise::AkVector{0.0f, 1.0f, 0.0f}
                                            : wwise::AkVector{0.0f, 0.0f, 1.0f};
        out_right = NormalizeOrFallback(Cross(alt_top, out_front), {1.0f, 0.0f, 0.0f});
    } else {
        out_right = NormalizeOrFallback(right, {1.0f, 0.0f, 0.0f});
    }
    out_top = NormalizeOrFallback(Cross(out_front, out_right), {0.0f, 1.0f, 0.0f});
}

std::string ToLowerAscii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char ch : s) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return out;
}

bool ExtractJsonStringField(std::string_view line, std::string_view key, std::string& out_val) {
    std::string pattern;
    pattern.reserve(key.size() + 3u);
    pattern.push_back('"');
    pattern.append(key);
    pattern.push_back('"');

    std::size_t pos = 0u;
    while ((pos = line.find(pattern, pos)) != std::string_view::npos) {
        std::size_t p = pos + pattern.size();
        while (p < line.size() && (line[p] == ' ' || line[p] == '\t')) {
            ++p;
        }
        if (p >= line.size() || line[p] != ':') {
            pos += pattern.size();
            continue;
        }
        ++p;
        while (p < line.size() && (line[p] == ' ' || line[p] == '\t')) {
            ++p;
        }
        if (p >= line.size() || line[p] != '"') {
            return false;
        }
        ++p;
        std::string val;
        while (p < line.size() && line[p] != '"') {
            if (line[p] == '\\' && (p + 1u) < line.size()) {
                ++p;
            }
            val.push_back(line[p]);
            ++p;
        }
        if (p < line.size() && line[p] == '"') {
            out_val = std::move(val);
            return true;
        }
        return false;
    }
    return false;
}

bool IsOnFootSuitName(std::string_view lower_name) noexcept {
    return lower_name.find("suit") != std::string_view::npos;
}

CockpitSpeakerSpec MakeSurroundSatellite(wwise::AkGameObjectID go, const char* name,
                                         VoiceChannelMode mode, float radius, float azimuth_deg,
                                         float height_y, float reverb_weight) noexcept {
    const float rad = azimuth_deg * kDegToRad;
    const float lx = radius * std::sin(rad);
    const float lz = radius * std::cos(rad);
    const wwise::AkVector inward = NormalizeOrFallback({-lx, 0.0f, -lz}, {0.0f, 0.0f, -1.0f});
    CockpitSpeakerSpec spec{};
    spec.game_obj = go;
    spec.name = name;
    spec.channel_mode = mode;
    spec.is_spatial_3d = true;
    spec.local_x = lx;
    spec.local_y = height_y;
    spec.local_z = lz;
    spec.dir_x = inward.X;
    spec.dir_y = inward.Y;
    spec.dir_z = inward.Z;
    spec.reverb_weight = reverb_weight;
    return spec;
}

}  // namespace

const char* CockpitAnchorKindToString(CockpitAnchorKind kind) noexcept {
    switch (kind) {
        case CockpitAnchorKind::ShipFrame:
            return "ShipFrame";
        case CockpitAnchorKind::ListenerFallback:
            return "ListenerFallback";
        case CockpitAnchorKind::None:
        default:
            return "None";
    }
}

ShipClass ClassifyEliteShip(std::string_view ship_name) noexcept {
    if (ship_name.empty()) {
        return ShipClass::Medium;
    }
    const std::string s = ToLowerAscii(ship_name);

    // Ship-Launched Fighters (SLF) & SRVs
    if (s.find("fighter") != std::string::npos || s == "slf" || s == "testbuggy" ||
        s.find("srv") != std::string::npos) {
        return ShipClass::Compact;
    }

    // Compact / Fighter class
    if (s == "sidewinder" || s == "eagle" || s == "empire_eagle" || s == "vulture" ||
        s == "hauler" || s == "adder" || s == "viper" || s == "viper_mkiv" ||
        s == "empire_courier" || s == "courier" || s == "diamondback" ||
        s == "diamondbackxl" || s == "dolphin") {
        return ShipClass::Compact;
    }

    // Wide Bridge class
    if (s == "anaconda" || s == "cutter" || s == "empire_cutter" || s == "corvette" ||
        s == "federation_corvette" || s == "type9" || s == "type9_military" ||
        s == "lakon_type9" || s == "type10" || s == "lakon_type10" ||
        s == "belugaliner" || s == "beluga" || s == "orca" || s == "type7" ||
        s.find("panther") != std::string::npos) {
        return ShipClass::Wide;
    }

    // Medium Cockpit (Cobra Mk III/IV/V, Krait Mk II/Phantom, Python, FDL, Asp, etc.)
    return ShipClass::Medium;
}

ShipClass ResolveEffectiveShipClass(ShipClassSetting setting, ShipClass detected) noexcept {
    switch (setting) {
        case ShipClassSetting::Compact:
            return ShipClass::Compact;
        case ShipClassSetting::Medium:
            return ShipClass::Medium;
        case ShipClassSetting::Wide:
            return ShipClass::Wide;
        case ShipClassSetting::Auto:
        default:
            return detected;
    }
}

std::string ParseEliteJournalShipName(std::string_view journal_text) {
    std::string last_ship;
    std::size_t line_start = 0u;
    while (line_start < journal_text.size()) {
        std::size_t line_end = journal_text.find('\n', line_start);
        if (line_end == std::string_view::npos) {
            line_end = journal_text.size();
        }
        const std::string_view line = journal_text.substr(line_start, line_end - line_start);
        line_start = (line_end < journal_text.size()) ? (line_end + 1u) : journal_text.size();

        if (line.find("\"event\"") == std::string_view::npos) {
            continue;
        }
        std::string event_name;
        if (!ExtractJsonStringField(line, "event", event_name)) {
            continue;
        }
        std::string ship_val;
        if (event_name == "LoadGame" || event_name == "Loadout") {
            (void)ExtractJsonStringField(line, "Ship", ship_val);
        } else if (event_name == "ShipyardSwap") {
            (void)ExtractJsonStringField(line, "ShipType", ship_val);
        } else {
            continue;
        }
        if (!ship_val.empty()) {
            const std::string lower = ToLowerAscii(ship_val);
            if (!IsOnFootSuitName(lower)) {
                last_ship = std::move(ship_val);
            }
        }
    }
    return last_ship;
}

std::array<CockpitSpeakerSpec, kCockpitStereoSpeakerCount> GetCockpitStereoLrLayout(
    ShipClass ship_class) noexcept {
    float half_w = 1.05f;
    float y = 0.25f;
    float z = 1.15f;
    float toe_deg = 30.0f;

    switch (ship_class) {
        case ShipClass::Compact:
            half_w = 0.65f;
            y = 0.15f;
            z = 0.85f;
            toe_deg = 25.0f;
            break;
        case ShipClass::Wide:
            half_w = 1.75f;
            y = 0.45f;
            z = 1.60f;
            toe_deg = 35.0f;
            break;
        case ShipClass::Medium:
        default:
            half_w = 1.05f;
            y = 0.25f;
            z = 1.15f;
            toe_deg = 30.0f;
            break;
    }

    const float toe_rad = toe_deg * kDegToRad;
    const float sin_toe = std::sin(toe_rad);
    const float cos_toe = std::cos(toe_rad);

    CockpitSpeakerSpec left{};
    left.game_obj = kEdmpCockpitLeftGo;
    left.name = "EDMP_Cockpit_L";
    left.channel_mode = VoiceChannelMode::MonoL;
    left.is_spatial_3d = true;
    left.local_x = -half_w;
    left.local_y = y;
    left.local_z = z;
    left.dir_x = sin_toe;
    left.dir_y = 0.0f;
    left.dir_z = -cos_toe;
    left.reverb_weight = kInvSqrt2;

    CockpitSpeakerSpec right{};
    right.game_obj = kEdmpCockpitRightGo;
    right.name = "EDMP_Cockpit_R";
    right.channel_mode = VoiceChannelMode::MonoR;
    right.is_spatial_3d = true;
    right.local_x = half_w;
    right.local_y = y;
    right.local_z = z;
    right.dir_x = -sin_toe;
    right.dir_y = 0.0f;
    right.dir_z = -cos_toe;
    right.reverb_weight = kInvSqrt2;

    return {left, right};
}

std::array<CockpitSpeakerSpec, kVirtualSurroundSpeakerCount> GetVirtualSurround6Layout(
    ShipClass ship_class) noexcept {
    float radius = 1.6f;
    switch (ship_class) {
        case ShipClass::Compact:
            radius = 1.1f;
            break;
        case ShipClass::Wide:
            radius = 2.4f;
            break;
        case ShipClass::Medium:
        default:
            radius = 1.6f;
            break;
    }

    CockpitSpeakerSpec lfe{};
    lfe.game_obj = kEdmpSurroundLfeGo;
    lfe.name = "EDMP_Surround_LFE";
    lfe.channel_mode = VoiceChannelMode::SurroundLFE;
    lfe.is_spatial_3d = false;  // 2D Mono dry subwoofer
    lfe.local_x = 0.0f;
    lfe.local_y = 0.0f;
    lfe.local_z = 0.0f;
    lfe.dir_x = 0.0f;
    lfe.dir_y = 0.0f;
    lfe.dir_z = 1.0f;
    lfe.reverb_weight = 0.0f;

    return {
        MakeSurroundSatellite(kEdmpSurroundFlGo, "EDMP_Surround_FL", VoiceChannelMode::SurroundFL,
                              radius, -30.0f, 0.20f, 1.0f * kInvSqrt5),
        MakeSurroundSatellite(kEdmpSurroundFrGo, "EDMP_Surround_FR", VoiceChannelMode::SurroundFR,
                              radius, 30.0f, 0.20f, 1.0f * kInvSqrt5),
        MakeSurroundSatellite(kEdmpSurroundCGo, "EDMP_Surround_C", VoiceChannelMode::SurroundC,
                              radius, 0.0f, 0.25f, 0.6f * kInvSqrt5),
        MakeSurroundSatellite(kEdmpSurroundRlGo, "EDMP_Surround_RL", VoiceChannelMode::SurroundRL,
                              radius, -115.0f, 0.35f, 1.2f * kInvSqrt5),
        MakeSurroundSatellite(kEdmpSurroundRrGo, "EDMP_Surround_RR", VoiceChannelMode::SurroundRR,
                              radius, 115.0f, 0.35f, 1.2f * kInvSqrt5),
        lfe,
    };
}

std::array<CockpitSpeakerSpec, kVirtualSurround71SpeakerCount> GetVirtualSurround71Layout(
    ShipClass ship_class) noexcept {
    float radius = 1.6f;
    switch (ship_class) {
        case ShipClass::Compact:
            radius = 1.1f;
            break;
        case ShipClass::Wide:
            radius = 2.4f;
            break;
        case ShipClass::Medium:
        default:
            radius = 1.6f;
            break;
    }

    CockpitSpeakerSpec lfe{};
    lfe.game_obj = kEdmpSurroundLfeGo;
    lfe.name = "EDMP_Surround_LFE";
    lfe.channel_mode = VoiceChannelMode::SurroundLFE;
    lfe.is_spatial_3d = false;
    lfe.dir_z = 1.0f;
    lfe.reverb_weight = 0.0f;

    return {
        MakeSurroundSatellite(kEdmpSurroundFlGo, "EDMP_Surround_FL", VoiceChannelMode::SurroundFL,
                              radius, -30.0f, 0.20f, 1.0f * kInvSqrt7),
        MakeSurroundSatellite(kEdmpSurroundFrGo, "EDMP_Surround_FR", VoiceChannelMode::SurroundFR,
                              radius, 30.0f, 0.20f, 1.0f * kInvSqrt7),
        MakeSurroundSatellite(kEdmpSurroundCGo, "EDMP_Surround_C", VoiceChannelMode::SurroundC,
                              radius, 0.0f, 0.25f, 0.6f * kInvSqrt7),
        MakeSurroundSatellite(kEdmpSurroundSlGo, "EDMP_Surround_SL", VoiceChannelMode::SurroundSL,
                              radius, -90.0f, 0.30f, 1.1f * kInvSqrt7),
        MakeSurroundSatellite(kEdmpSurroundSrGo, "EDMP_Surround_SR", VoiceChannelMode::SurroundSR,
                              radius, 90.0f, 0.30f, 1.1f * kInvSqrt7),
        MakeSurroundSatellite(kEdmpSurroundRlGo, "EDMP_Surround_RL", VoiceChannelMode::SurroundRL,
                              radius, -140.0f, 0.35f, 1.2f * kInvSqrt7),
        MakeSurroundSatellite(kEdmpSurroundRrGo, "EDMP_Surround_RR", VoiceChannelMode::SurroundRR,
                              radius, 140.0f, 0.35f, 1.2f * kInvSqrt7),
        lfe,
    };
}

std::array<CockpitSpeakerSpec, kVirtualSurround91SpeakerCount> GetVirtualSurround91Layout(
    ShipClass ship_class) noexcept {
    float radius = 1.6f;
    switch (ship_class) {
        case ShipClass::Compact:
            radius = 1.1f;
            break;
        case ShipClass::Wide:
            radius = 2.4f;
            break;
        case ShipClass::Medium:
        default:
            radius = 1.6f;
            break;
    }

    CockpitSpeakerSpec lfe{};
    lfe.game_obj = kEdmpSurroundLfeGo;
    lfe.name = "EDMP_Surround_LFE";
    lfe.channel_mode = VoiceChannelMode::SurroundLFE;
    lfe.is_spatial_3d = false;
    lfe.dir_z = 1.0f;
    lfe.reverb_weight = 0.0f;

    return {
        MakeSurroundSatellite(kEdmpSurroundFlGo, "EDMP_Surround_FL", VoiceChannelMode::SurroundFL,
                              radius, -30.0f, 0.20f, 1.0f * kInvSqrt9),
        MakeSurroundSatellite(kEdmpSurroundFrGo, "EDMP_Surround_FR", VoiceChannelMode::SurroundFR,
                              radius, 30.0f, 0.20f, 1.0f * kInvSqrt9),
        MakeSurroundSatellite(kEdmpSurroundCGo, "EDMP_Surround_C", VoiceChannelMode::SurroundC,
                              radius, 0.0f, 0.25f, 0.6f * kInvSqrt9),
        MakeSurroundSatellite(kEdmpSurroundFwlGo, "EDMP_Surround_FWL",
                              VoiceChannelMode::SurroundFWL, radius, -60.0f, 0.55f,
                              0.9f * kInvSqrt9),
        MakeSurroundSatellite(kEdmpSurroundFwrGo, "EDMP_Surround_FWR",
                              VoiceChannelMode::SurroundFWR, radius, 60.0f, 0.55f,
                              0.9f * kInvSqrt9),
        MakeSurroundSatellite(kEdmpSurroundSlGo, "EDMP_Surround_SL", VoiceChannelMode::SurroundSL,
                              radius, -95.0f, 0.30f, 1.1f * kInvSqrt9),
        MakeSurroundSatellite(kEdmpSurroundSrGo, "EDMP_Surround_SR", VoiceChannelMode::SurroundSR,
                              radius, 95.0f, 0.30f, 1.1f * kInvSqrt9),
        MakeSurroundSatellite(kEdmpSurroundRlGo, "EDMP_Surround_RL", VoiceChannelMode::SurroundRL,
                              radius, -140.0f, 0.35f, 1.2f * kInvSqrt9),
        MakeSurroundSatellite(kEdmpSurroundRrGo, "EDMP_Surround_RR", VoiceChannelMode::SurroundRR,
                              radius, 140.0f, 0.35f, 1.2f * kInvSqrt9),
        lfe,
    };
}

std::size_t FillCockpitSpatialLayout(
    CockpitSpatialMode mode, ShipClass ship_class,
    std::array<CockpitSpeakerSpec, kMaxSpatialCockpitSpeakers>& out) noexcept {
    switch (mode) {
        case CockpitSpatialMode::CockpitStereoLR: {
            const auto lr = GetCockpitStereoLrLayout(ship_class);
            for (std::size_t i = 0u; i < lr.size(); ++i) {
                out[i] = lr[i];
            }
            return lr.size();
        }
        case CockpitSpatialMode::VirtualSurround6: {
            const auto sur = GetVirtualSurround6Layout(ship_class);
            for (std::size_t i = 0u; i < sur.size(); ++i) {
                out[i] = sur[i];
            }
            return sur.size();
        }
        case CockpitSpatialMode::VirtualSurround71: {
            const auto sur = GetVirtualSurround71Layout(ship_class);
            for (std::size_t i = 0u; i < sur.size(); ++i) {
                out[i] = sur[i];
            }
            return sur.size();
        }
        case CockpitSpatialMode::VirtualSurround91: {
            const auto sur = GetVirtualSurround91Layout(ship_class);
            for (std::size_t i = 0u; i < sur.size(); ++i) {
                out[i] = sur[i];
            }
            return sur.size();
        }
        case CockpitSpatialMode::Off:
        default:
            return 0u;
    }
}

void UpdateCockpitFrameAnchor(CockpitFrameAnchorState& state,
                              const wwise::AkTransform& listener,
                              const std::vector<ShipFrameCandidate>& candidates) noexcept {
    constexpr float kMinAnchorAlignDot = 0.96f;  // ~16.2 deg max deviation from pilot forward
    constexpr float kAlignTieEpsilon = 0.005f;

    const wwise::AkVector lis_front =
        NormalizeOrFallback(listener.orientationFront, {0.0f, 0.0f, 1.0f});
    const wwise::AkVector lis_top =
        NormalizeOrFallback(listener.orientationTop, {0.0f, 1.0f, 0.0f});

    auto project_horiz = [](const wwise::AkVector& v, const wwise::AkVector& up) noexcept {
        const float d = Dot(v, up);
        return NormalizeOrFallback({v.X - up.X * d, v.Y - up.Y * d, v.Z - up.Z * d}, v);
    };

    const ShipFrameCandidate* chosen = nullptr;

    // 1. Stick to the currently locked ship-frame GameObj while it remains valid.
    if (state.locked_anchor_go != wwise::AK_INVALID_GAME_OBJECT) {
        for (const auto& c : candidates) {
            if (c.game_obj == state.locked_anchor_go &&
                std::isfinite(c.dist_to_listener) &&
                c.dist_to_listener <= ShipFrameOrientationProbe::kMaxCandidateDistMeters &&
                std::isfinite(c.emitter_yaw_span_deg) &&
                c.emitter_yaw_span_deg <= ShipFrameOrientationProbe::kMaxEmitterYawSpanDeg &&
                IsFiniteVec(c.orientation_front) &&
                Dot(c.orientation_front, c.orientation_front) > 1e-8f) {
                chosen = &c;
                break;
            }
        }
    }

    // 2. Otherwise pick the best forward-aligned valid candidate (never fall back to skewed
    //    side-panel emitters, which would rotate L/R off-center and cause ear bias).
    if (chosen == nullptr) {
        const ShipFrameCandidate* best_aligned = nullptr;
        float best_align_dot = -1.0f;
        for (const auto& c : candidates) {
            if (c.game_obj == wwise::AK_INVALID_GAME_OBJECT ||
                wwise::IsEdmpOwnGameObject(c.game_obj)) {
                continue;
            }
            if (!std::isfinite(c.dist_to_listener) ||
                c.dist_to_listener > ShipFrameOrientationProbe::kMaxCandidateDistMeters ||
                !std::isfinite(c.emitter_yaw_span_deg) ||
                c.emitter_yaw_span_deg > ShipFrameOrientationProbe::kMaxEmitterYawSpanDeg) {
                continue;
            }
            if (!IsFiniteVec(c.orientation_front) ||
                Dot(c.orientation_front, c.orientation_front) < 1e-8f) {
                continue;
            }
            const wwise::AkVector c_front =
                NormalizeOrFallback(c.orientation_front, {0.0f, 0.0f, 1.0f});
            const float abs_dot = std::fabs(Dot(c_front, lis_front));
            if (abs_dot >= kMinAnchorAlignDot) {
                const bool better_align =
                    (best_aligned == nullptr) || (abs_dot > best_align_dot + kAlignTieEpsilon);
                const bool tied_and_closer =
                    (best_aligned != nullptr) &&
                    (std::fabs(abs_dot - best_align_dot) <= kAlignTieEpsilon) &&
                    (c.dist_to_listener < best_aligned->dist_to_listener);
                if (better_align || tied_and_closer) {
                    best_aligned = &c;
                    best_align_dot = abs_dot;
                }
            }
        }
        chosen = best_aligned;
        if (chosen != nullptr) {
            state.locked_anchor_go = chosen->game_obj;
            const wwise::AkVector c_front =
                NormalizeOrFallback(chosen->orientation_front, {0.0f, 0.0f, 1.0f});
            state.anchor_front_sign = (Dot(c_front, lis_front) >= 0.0f) ? 1.0f : -1.0f;
            const wwise::AkVector signed_init{
                c_front.X * state.anchor_front_sign,
                c_front.Y * state.anchor_front_sign,
                c_front.Z * state.anchor_front_sign,
            };
            const wwise::AkVector s_h = project_horiz(signed_init, lis_top);
            const wwise::AkVector l_h = project_horiz(lis_front, lis_top);
            const wwise::AkVector s_right =
                NormalizeOrFallback(Cross(lis_top, s_h), {1.0f, 0.0f, 0.0f});
            const float cos_off = std::clamp(Dot(s_h, l_h), -1.0f, 1.0f);
            const float sin_off = std::clamp(Dot(s_right, l_h), -1.0f, 1.0f);
            const float norm = std::hypot(cos_off, sin_off);
            state.anchor_yaw_cos = (norm > 1e-6f) ? (cos_off / norm) : 1.0f;
            state.anchor_yaw_sin = (norm > 1e-6f) ? (sin_off / norm) : 0.0f;
        }
    }

    wwise::AkVector right{};
    wwise::AkVector top{};
    wwise::AkVector front{};
    if (chosen != nullptr) {
        const wwise::AkVector signed_front{
            chosen->orientation_front.X * state.anchor_front_sign,
            chosen->orientation_front.Y * state.anchor_front_sign,
            chosen->orientation_front.Z * state.anchor_front_sign,
        };
        const wwise::AkVector s_h = project_horiz(signed_front, lis_top);
        const wwise::AkVector s_right =
            NormalizeOrFallback(Cross(lis_top, s_h), {1.0f, 0.0f, 0.0f});
        const wwise::AkVector calibrated_front{
            s_h.X * state.anchor_yaw_cos + s_right.X * state.anchor_yaw_sin,
            s_h.Y * state.anchor_yaw_cos + s_right.Y * state.anchor_yaw_sin,
            s_h.Z * state.anchor_yaw_cos + s_right.Z * state.anchor_yaw_sin,
        };
        BuildOrthonormalBasis(calibrated_front, lis_top, right, top, front);
        state.kind = CockpitAnchorKind::ShipFrame;
    } else {
        state.locked_anchor_go = wwise::AK_INVALID_GAME_OBJECT;
        state.anchor_front_sign = 1.0f;
        state.anchor_yaw_cos = 1.0f;
        state.anchor_yaw_sin = 0.0f;
        BuildOrthonormalBasis(lis_front, lis_top, right, top, front);
        state.kind = CockpitAnchorKind::ListenerFallback;
    }

    state.basis.position =
        IsFiniteVec(listener.position) ? listener.position : wwise::AkVector{0.0f, 0.0f, 0.0f};
    state.basis.orientationFront = front;
    state.basis.orientationTop = top;
    state.valid = true;
}

wwise::AkTransform ComputeSpeakerWorldTransform(const wwise::AkTransform& anchor_basis,
                                                const CockpitSpeakerSpec& spec) noexcept {
    wwise::AkVector right{};
    wwise::AkVector top{};
    wwise::AkVector front{};
    BuildOrthonormalBasis(anchor_basis.orientationFront, anchor_basis.orientationTop, right, top,
                          front);

    wwise::AkTransform out{};
    out.position = {
        anchor_basis.position.X + right.X * spec.local_x + top.X * spec.local_y +
            front.X * spec.local_z,
        anchor_basis.position.Y + right.Y * spec.local_x + top.Y * spec.local_y +
            front.Y * spec.local_z,
        anchor_basis.position.Z + right.Z * spec.local_x + top.Z * spec.local_y +
            front.Z * spec.local_z,
    };

    const wwise::AkVector world_dir{
        right.X * spec.dir_x + top.X * spec.dir_y + front.X * spec.dir_z,
        right.Y * spec.dir_x + top.Y * spec.dir_y + front.Y * spec.dir_z,
        right.Z * spec.dir_x + top.Z * spec.dir_y + front.Z * spec.dir_z,
    };
    out.orientationFront =
        NormalizeOrFallback(world_dir, {-front.X, -front.Y, -front.Z});
    out.orientationTop = top;
    return out;
}

float CockpitSpatialLoudnessTrim(CockpitSpatialMode mode) noexcept {
    switch (mode) {
        case CockpitSpatialMode::VirtualSurround6:
            return 0.80f;  // ~-1.9 dB (compensates coherent FL+FR+C+LFE summation)
        case CockpitSpatialMode::VirtualSurround71:
            return 0.70f;  // ~-3.1 dB (compensates additional SL/SR contribution)
        case CockpitSpatialMode::VirtualSurround91:
            return 0.60f;  // ~-4.4 dB (compensates additional FWL/FWR contribution)
        case CockpitSpatialMode::CockpitStereoLR:
        case CockpitSpatialMode::Off:
        default:
            return 1.0f;
    }
}

AttenuationParams BuildCockpitAttenuationParams() noexcept {
    AttenuationParams params{};
    params.volume_dry.scaling = 2u;  // dB/log
    params.volume_dry.points = {
        {0.0f, 0.0f, wwise::AkCurveInterpolation_Linear},
        {3.5f, 0.0f, wwise::AkCurveInterpolation_Log1},
        {18.0f, -1.0f, wwise::AkCurveInterpolation_Linear},
    };
    return params;
}

}  // namespace edmp
