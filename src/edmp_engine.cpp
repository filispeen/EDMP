#include "edmp_engine.h"
#include "wwise_bank_builder.h"
#include "wwise_recon.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
#include <sstream>
#include <thread>
#include <utility>

namespace edmp {
namespace {

bool IsStationEnvAuxBus(std::uint32_t aux_bus_id) noexcept {
    return aux_bus_id == EdmpEngine::kStationConcourseAuxBusId ||
           aux_bus_id == EdmpEngine::kStationHangarAuxBusIdA ||
           aux_bus_id == EdmpEngine::kStationHangarAuxBusIdB;
}

wwise::AkVector NormalizeOrFallback(wwise::AkVector v, wwise::AkVector fallback) noexcept {
    const float len_sq = v.X * v.X + v.Y * v.Y + v.Z * v.Z;
    if (!std::isfinite(len_sq) || len_sq < 1e-8f) {
        return fallback;
    }
    const float inv = 1.0f / std::sqrt(len_sq);
    return {v.X * inv, v.Y * inv, v.Z * inv};
}

wwise::AkVector CrossProduct(wwise::AkVector a, wwise::AkVector b) noexcept {
    return {a.Y * b.Z - a.Z * b.Y, a.Z * b.X - a.X * b.Z, a.X * b.Y - a.Y * b.X};
}

bool VectorApproxEqual(wwise::AkVector a, wwise::AkVector b, float eps) noexcept {
    return std::fabs(a.X - b.X) <= eps && std::fabs(a.Y - b.Y) <= eps &&
           std::fabs(a.Z - b.Z) <= eps;
}

bool TransformApproxEqual(const wwise::AkTransform& a, const wwise::AkTransform& b,
                          float eps) noexcept {
    return VectorApproxEqual(a.position, b.position, eps) &&
           VectorApproxEqual(a.orientationFront, b.orientationFront, eps) &&
           VectorApproxEqual(a.orientationTop, b.orientationTop, eps);
}

bool ExtractJsonUint32(std::string_view json, std::string_view key, std::uint32_t& out) noexcept {
    std::size_t pos = 0u;
    while (pos < json.size()) {
        const std::size_t found = json.find(key, pos);
        if (found == std::string_view::npos) {
            return false;
        }
        std::size_t cur = found + key.size();
        while (cur < json.size() && std::isspace(static_cast<unsigned char>(json[cur]))) {
            ++cur;
        }
        if (cur >= json.size() || json[cur] != ':') {
            pos = found + key.size();
            continue;
        }
        ++cur;
        while (cur < json.size() && std::isspace(static_cast<unsigned char>(json[cur]))) {
            ++cur;
        }
        std::size_t end = cur;
        while (end < json.size() && std::isdigit(static_cast<unsigned char>(json[end]))) {
            ++end;
        }
        if (end == cur) {
            return false;
        }
        std::uint32_t val = 0u;
        const auto [ptr, ec] = std::from_chars(json.data() + cur, json.data() + end, val, 10);
        if (ec == std::errc{} && ptr == json.data() + end) {
            out = val;
            return true;
        }
        return false;
    }
    return false;
}

}  // namespace

const char* PlayerContextToString(PlayerContext ctx) noexcept {
    switch (ctx) {
        case PlayerContext::InShip:
            return "In Ship";
        case PlayerContext::OnFoot:
            return "On Foot";
        case PlayerContext::OnFootStation:
            return "On Foot (Station)";
        case PlayerContext::MainMenu:
        default:
            return "Main Menu";
    }
}

PlayerContext ParseEliteStatusJsonContext(std::string_view json_text) noexcept {
    std::uint32_t flags = 0u;
    std::uint32_t flags2 = 0u;
    const bool has_flags = ExtractJsonUint32(json_text, "\"Flags\"", flags);
    const bool has_flags2 = ExtractJsonUint32(json_text, "\"Flags2\"", flags2);
    if (!has_flags && !has_flags2) {
        return PlayerContext::MainMenu;
    }

    // Elite Dangerous Journal Status.json Flags2 bitmask:
    // bit 0: OnFoot, bit 3: OnFootInStation, bit 4: OnFootOnPlanet,
    // bit 11: OnFootInHangar, bit 12: OnFootSocialSpace, bit 13: OnFootExterior
    constexpr std::uint32_t kOnFootStationMask = (1u << 3u) | (1u << 11u) | (1u << 12u);
    constexpr std::uint32_t kOnFootMask = (1u << 0u) | (1u << 4u) | (1u << 13u) | kOnFootStationMask;
    if (has_flags2 && (flags2 & kOnFootStationMask) != 0u) {
        return PlayerContext::OnFootStation;
    }
    if (has_flags2 && (flags2 & kOnFootMask) != 0u) {
        return PlayerContext::OnFoot;
    }

    // Flags bit 24: InMainShip, bit 25: InFighter, bit 26: InSRV
    // Flags2 bit 1: InTaxi, bit 2: InMulticrew
    constexpr std::uint32_t kInShipFlagsMask = (1u << 24u) | (1u << 25u) | (1u << 26u);
    constexpr std::uint32_t kInShipFlags2Mask = (1u << 1u) | (1u << 2u);
    if ((has_flags && (flags & kInShipFlagsMask) != 0u) ||
        (has_flags2 && (flags2 & kInShipFlags2Mask) != 0u)) {
        return PlayerContext::InShip;
    }

    return PlayerContext::MainMenu;
}

wwise::AkTransform ComputeListenerRelativeTransform(const wwise::AkTransform& listener,
                                                  float offset_x, float offset_y,
                                                  float offset_z) noexcept {
    const wwise::AkVector front = NormalizeOrFallback(listener.orientationFront, {0.0f, 0.0f, 1.0f});
    wwise::AkVector top = NormalizeOrFallback(listener.orientationTop, {0.0f, 1.0f, 0.0f});
    // Wwise uses a left-handed coordinate system: right = top x front.
    wwise::AkVector right = CrossProduct(top, front);
    const float right_len_sq = right.X * right.X + right.Y * right.Y + right.Z * right.Z;
    if (!std::isfinite(right_len_sq) || right_len_sq < 1e-8f) {
        const wwise::AkVector alt_top =
            (std::fabs(front.Y) < 0.9f) ? wwise::AkVector{0.0f, 1.0f, 0.0f}
                                        : wwise::AkVector{0.0f, 0.0f, 1.0f};
        right = NormalizeOrFallback(CrossProduct(alt_top, front), {1.0f, 0.0f, 0.0f});
    } else {
        right = NormalizeOrFallback(right, {1.0f, 0.0f, 0.0f});
    }
    top = NormalizeOrFallback(CrossProduct(front, right), {0.0f, 1.0f, 0.0f});

    wwise::AkTransform out{};
    out.position = {
        listener.position.X + right.X * offset_x + top.X * offset_y + front.X * offset_z,
        listener.position.Y + right.Y * offset_x + top.Y * offset_y + front.Y * offset_z,
        listener.position.Z + right.Z * offset_x + top.Z * offset_y + front.Z * offset_z,
    };
    out.orientationFront = {-front.X, -front.Y, -front.Z};
    out.orientationTop = top;
    return out;
}

EdmpEngine::~EdmpEngine() { Shutdown(); }

wwise::AkGameObjectID EdmpEngine::TargetGameObjectLocked() const noexcept {
    return (cfg_.cockpit_game_object_id != 0u) ? cfg_.cockpit_game_object_id : kEdmpGameObjectId;
}

wwise::AkGameObjectID EdmpEngine::GameObjectForSlotLocked(std::size_t slot) const noexcept {
    if (cfg_.cockpit_game_object_id != 0u) {
        return cfg_.cockpit_game_object_id;
    }
    return GameObjectIdForSlot((slot < kRoutingModeCount) ? slot : 0u);
}

bool EdmpEngine::HasSpatialReverbBusActiveLocked() const noexcept {
    for (std::size_t i = 1u; i < kRoutingModeCount; ++i) {
        if (cfg_.bus_enabled[i]) {
            return true;
        }
    }
    return false;
}

bool EdmpEngine::HasReverbEligibleBusActiveLocked() const noexcept {
    if (spatial_voice_count_ > 0u &&
        cfg_.bus_reverb[RoutingModeIndex(RoutingMode::Cockpit)] > 0.001f) {
        return true;
    }
    for (std::size_t i = 0u; i < kRoutingModeCount; ++i) {
        if (playing_ids_[i] != wwise::AK_INVALID_PLAYING_ID && cfg_.bus_reverb[i] > 0.001f) {
            return true;
        }
    }
    return false;
}

PlayerContext EdmpEngine::EffectivePlayerContextLocked() const noexcept {
    PlayerContext eff_ctx = status_json_context_;
    if (eff_ctx == PlayerContext::MainMenu && helmet_on_) {
        eff_ctx = PlayerContext::OnFoot;
    }
    if (eff_ctx == PlayerContext::OnFoot && station_env_aux_active_) {
        eff_ctx = PlayerContext::OnFootStation;
    }
    return eff_ctx;
}

void EdmpEngine::UpdateGameMusicMuteLocked(PlayerContext eff_ctx) noexcept {
    const bool should_mute =
        initialized_ && cfg_.auto_context_transitions && eff_ctx == PlayerContext::MainMenu &&
        cfg_.bus_enabled[RoutingModeIndex(RoutingMode::Music)];
    if (should_mute == game_music_muted_) {
        return;
    }
    game_music_muted_ = should_mute;
    game_music_muted_atomic_.store(should_mute, std::memory_order_release);
    if (api_.MuteBackgroundMusic) {
        api_.MuteBackgroundMusic(should_mute);
        std::ostringstream oss;
        oss << "EdmpEngine: MuteBackgroundMusic(" << (should_mute ? "true" : "false")
            << ") [ctx=" << PlayerContextToString(eff_ctx) << "]";
        WwiseRecon::LogLine(oss.str());
    }
}

void EdmpEngine::UpdateBusGainsLocked() noexcept {
    const PlayerContext eff_ctx = EffectivePlayerContextLocked();
    player_context_atomic_.store(static_cast<std::uint8_t>(eff_ctx), std::memory_order_release);

    float targets[kRoutingModeCount]{};
    for (std::size_t i = 0u; i < kRoutingModeCount; ++i) {
        const float v = std::isfinite(cfg_.bus_volume[i]) ? std::clamp(cfg_.bus_volume[i], 0.0f, 1.0f)
                                                          : 1.0f;
        const float r = std::isfinite(cfg_.bus_reverb[i])
                            ? std::clamp(cfg_.bus_reverb[i], 0.0f, 1.0f)
                            : ((i == 0u) ? 0.0f : 0.15f);
        cfg_.bus_volume[i] = v;
        cfg_.bus_reverb[i] = r;
        targets[i] = cfg_.bus_enabled[i] ? PerceptualVolumeToGain(v) : 0.0f;
        bus_enabled_atomic_[i].store(cfg_.bus_enabled[i], std::memory_order_release);
        bus_volume_atomic_[i].store(v, std::memory_order_release);
        bus_reverb_atomic_[i].store(r, std::memory_order_release);
    }

    // Exclusive context routing when auto_context_transitions is enabled:
    // - MainMenu: Music only (in-game menu music muted via MuteBackgroundMusic).
    // - InShip: Ship buses only (Cockpit / GalNet / RadioAtc / AudioLogs); Music/Suit/Station muted.
    // - OnFootStation: StationPa only if enabled, otherwise SuitHelmet only; all other buses muted.
    // - OnFoot (outside station): SuitHelmet only; all other buses muted.
    if (cfg_.auto_context_transitions) {
        constexpr std::size_t kMusic = RoutingModeIndex(RoutingMode::Music);
        constexpr std::size_t kGalNet = RoutingModeIndex(RoutingMode::GalNet);
        constexpr std::size_t kCockpit = RoutingModeIndex(RoutingMode::Cockpit);
        constexpr std::size_t kRadioAtc = RoutingModeIndex(RoutingMode::RadioAtc);
        constexpr std::size_t kAudioLogs = RoutingModeIndex(RoutingMode::AudioLogs);
        constexpr std::size_t kStationPa = RoutingModeIndex(RoutingMode::StationPa);
        constexpr std::size_t kSuit = RoutingModeIndex(RoutingMode::SuitHelmet);

        switch (eff_ctx) {
            case PlayerContext::MainMenu:
                targets[kGalNet] = 0.0f;
                targets[kCockpit] = 0.0f;
                targets[kRadioAtc] = 0.0f;
                targets[kAudioLogs] = 0.0f;
                targets[kStationPa] = 0.0f;
                targets[kSuit] = 0.0f;
                break;
            case PlayerContext::InShip:
                targets[kMusic] = 0.0f;
                targets[kStationPa] = 0.0f;
                targets[kSuit] = 0.0f;
                break;
            case PlayerContext::OnFootStation:
                targets[kMusic] = 0.0f;
                targets[kGalNet] = 0.0f;
                targets[kCockpit] = 0.0f;
                targets[kRadioAtc] = 0.0f;
                targets[kAudioLogs] = 0.0f;
                if (cfg_.bus_enabled[kStationPa]) {
                    targets[kSuit] = 0.0f;
                } else {
                    targets[kStationPa] = 0.0f;
                }
                break;
            case PlayerContext::OnFoot:
                targets[kMusic] = 0.0f;
                targets[kGalNet] = 0.0f;
                targets[kCockpit] = 0.0f;
                targets[kRadioAtc] = 0.0f;
                targets[kAudioLogs] = 0.0f;
                targets[kStationPa] = 0.0f;
                break;
        }
        if (WwiseRecon::Hijack().ShouldDuckSuitHelmet()) {
            targets[kSuit] = 0.0f;
        }
    }

    constexpr std::size_t kCockpitSlot = RoutingModeIndex(RoutingMode::Cockpit);
    if (spatial_voice_count_ > 0u && active_spatial_mode_ != CockpitSpatialMode::Off) {
        targets[kCockpitSlot] *= CockpitSpatialLoudnessTrim(active_spatial_mode_);
    }

    UpdateGameMusicMuteLocked(eff_ctx);

    auto& shared = GetGlobalAudioState();
    for (std::size_t i = 0u; i < kRoutingModeCount; ++i) {
        shared.bus_target_gain[i].store(targets[i], std::memory_order_relaxed);
        bus_effective_gain_atomic_[i].store(targets[i], std::memory_order_release);
    }
    auto_context_transitions_atomic_.store(cfg_.auto_context_transitions,
                                           std::memory_order_release);
}

void EdmpEngine::SyncSummaryAtomicsLocked() noexcept {
    std::uint32_t active_count = 0u;
    wwise::AkPlayingID first_playing = wwise::AK_INVALID_PLAYING_ID;
    wwise::AkBankID first_bank = wwise::AK_INVALID_BANK_ID;
    RoutingMode primary = RoutingMode::Music;
    bool found_primary = false;

    const std::size_t cockpit_slot = RoutingModeIndex(RoutingMode::Cockpit);
    for (std::size_t i = 0u; i < kRoutingModeCount; ++i) {
        const bool slot_playing =
            (playing_ids_[i] != wwise::AK_INVALID_PLAYING_ID) ||
            (i == cockpit_slot && spatial_voice_count_ > 0u &&
             spatial_voices_[0].playing_id != wwise::AK_INVALID_PLAYING_ID);
        if (slot_playing) {
            ++active_count;
            if (first_playing == wwise::AK_INVALID_PLAYING_ID) {
                first_playing = (playing_ids_[i] != wwise::AK_INVALID_PLAYING_ID)
                                    ? playing_ids_[i]
                                    : spatial_voices_[0].playing_id;
            }
            if (!found_primary) {
                primary = static_cast<RoutingMode>(i);
                found_primary = true;
            }
        }
        if (first_bank == wwise::AK_INVALID_BANK_ID) {
            if (loaded_banks_[i] != wwise::AK_INVALID_BANK_ID) {
                first_bank = loaded_banks_[i];
            } else if (i == cockpit_slot && spatial_voice_count_ > 0u &&
                       spatial_voices_[0].bank_id != wwise::AK_INVALID_BANK_ID) {
                first_bank = spatial_voices_[0].bank_id;
            }
        }
    }
    active_cockpit_spatial_mode_atomic_.store(static_cast<std::uint8_t>(active_spatial_mode_),
                                              std::memory_order_release);
    spatial_voice_count_atomic_.store(static_cast<std::uint32_t>(spatial_voice_count_),
                                      std::memory_order_release);

    active_mode_ = primary;
    cfg_.routing_mode = primary;
    active_mode_atomic_.store(static_cast<int>(primary), std::memory_order_release);
    active_bus_count_atomic_.store(active_count, std::memory_order_release);
    playing_id_atomic_.store(first_playing, std::memory_order_release);
    loaded_bank_id_atomic_.store(first_bank, std::memory_order_release);
}

bool EdmpEngine::Initialize(const WwiseApi& api, const Config& cfg) {
    WwiseApi api_copy{};
    bool hijack_enabled = true;
    std::string hijack_rules_path;
    {
    std::lock_guard<std::mutex> lk(mutex_);
    if (initialized_) {
        return true;
    }

    if (!api.RegisterPlugin) {
        WwiseRecon::LogLine("EdmpEngine: missing required Wwise RegisterPlugin API (fail-open)");
        return false;
    }

    api_ = api;
    cfg_ = cfg;
    recon_enabled_atomic_.store(cfg.recon_enabled, std::memory_order_release);
    cfg_.overlay_hotkey = SanitizeOverlayHotkey(cfg.overlay_hotkey);
    overlay_hotkey_atomic_.store(cfg_.overlay_hotkey, std::memory_order_release);
    ui_theme_atomic_.store(static_cast<std::uint8_t>(cfg_.ui_theme), std::memory_order_release);

    // Backward-compatible normalization when caller only set legacy cfg.routing_mode.
    bool any_non_music = false;
    for (std::size_t i = 1u; i < kRoutingModeCount; ++i) {
        if (cfg_.bus_enabled[i]) {
            any_non_music = true;
        }
    }
    if (cfg_.routing_mode != RoutingMode::Music && cfg_.bus_enabled[0] && !any_non_music) {
        cfg_.bus_enabled[0] = false;
        cfg_.bus_enabled[RoutingModeIndex(cfg_.routing_mode)] = true;
    }

    for (std::size_t i = 0u; i < kTotalCockpitSpatialGameObjects; ++i) {
        spatial_game_obj_registered_[i] = false;
    }
    for (std::size_t i = 0u; i < kEdmpHijackShadowPoolSize; ++i) {
        hijack_game_obj_registered_[i] = false;
        hijack_slot_banks_[i] = wwise::AK_INVALID_BANK_ID;
    }
    for (auto& sv : spatial_voices_) {
        sv = SpatialVoiceSlot{};
    }
    spatial_voice_count_ = 0u;
    active_spatial_mode_ = CockpitSpatialMode::Off;
    detected_ship_class_ = ShipClass::Medium;
    detected_ship_name_.clear();
    cockpit_anchor_ = CockpitFrameAnchorState{};

    for (std::size_t i = 0u; i < kRoutingModeCount; ++i) {
        loaded_banks_[i] = wwise::AK_INVALID_BANK_ID;
        playing_ids_[i] = wwise::AK_INVALID_PLAYING_ID;
        bus_game_obj_registered_[i] = false;
        cfg_.bus_volume[i] =
            std::isfinite(cfg_.bus_volume[i]) ? std::clamp(cfg_.bus_volume[i], 0.0f, 1.0f) : 1.0f;
        cfg_.bus_reverb[i] =
            std::isfinite(cfg_.bus_reverb[i])
                ? std::clamp(cfg_.bus_reverb[i], 0.0f, 1.0f)
                : ((i == 0u) ? 0.0f : 0.15f);
    }

    auto& shared = GetGlobalAudioState();
    shared.volume.store(std::clamp(cfg.volume, 0.0f, 1.0f), std::memory_order_release);
    shared.ipc_volume_controlled.store(false, std::memory_order_release);
    shared.muted.store(false, std::memory_order_release);
    shared.debug_test_tone.store(cfg.debug_test_tone, std::memory_order_release);
    shared.disconnect_timeout_ms.store(cfg.disconnect_timeout_ms, std::memory_order_release);
    shared.rt_reset_epoch.fetch_add(1u, std::memory_order_acq_rel);
    shared.create_plugin_calls.store(0u, std::memory_order_relaxed);
    shared.create_param_calls.store(0u, std::memory_order_relaxed);
    shared.param_init_calls.store(0u, std::memory_order_relaxed);
    shared.get_plugin_info_calls.store(0u, std::memory_order_relaxed);
    shared.term_calls.store(0u, std::memory_order_relaxed);
    shared.init_calls.store(0u, std::memory_order_relaxed);
    shared.execute_calls.store(0u, std::memory_order_relaxed);
    shared.frames_read.store(0u, std::memory_order_relaxed);
    shared.underruns.store(0u, std::memory_order_relaxed);
    shared.last_peak_abs.store(0.0f, std::memory_order_relaxed);
    shared.last_render_state.store(static_cast<std::uint32_t>(AudioRenderState::Idle),
                                   std::memory_order_relaxed);


    const wwise::AKRESULT reg_res = api_.RegisterPlugin(
        wwise::AkPluginTypeSource, wwise::EDMP_WWISE_COMPANY_ID, wwise::EDMP_WWISE_PLUGIN_ID,
        &CreateEdmpSourcePlugin, &CreateEdmpSourcePluginParam, nullptr);
    {
        std::ostringstream oss;
        oss << "EdmpEngine: RegisterPlugin(company=" << wwise::EDMP_WWISE_COMPANY_ID
            << ", plugin=" << wwise::EDMP_WWISE_PLUGIN_ID << ") -> AKRESULT="
            << static_cast<int>(reg_res);
        WwiseRecon::LogLine(oss.str());
    }
    if (reg_res != wwise::AK_Success && reg_res != wwise::AK_DuplicateUniqueID) {
        shared.ring_header.store(nullptr, std::memory_order_release);
        shared.ring_samples.store(nullptr, std::memory_order_release);
        return false;
    }
    plugin_registered_ = true;

    if (api_.RegisterGameObjAnsi) {
        static constexpr const char* kBusObjNames[kRoutingModeCount] = {
            "EDMP_Bus_Music",     "EDMP_Bus_GalNet",    "EDMP_Bus_Cockpit",   "EDMP_Bus_RadioAtc",
            "EDMP_Bus_AudioLogs", "EDMP_Bus_StationPa", "EDMP_Bus_SuitHelmet",
        };
        for (std::size_t i = 0u; i < kRoutingModeCount; ++i) {
            const wwise::AkGameObjectID go_id = GameObjectIdForSlot(i);
            const wwise::AKRESULT go_res = api_.RegisterGameObjAnsi(go_id, kBusObjNames[i]);
            bus_game_obj_registered_[i] = (go_res == wwise::AK_Success);
            if (i == 0u || go_res != wwise::AK_Success) {
                std::ostringstream oss;
                oss << "EdmpEngine: RegisterGameObj(0x" << std::hex << go_id << ", "
                    << kBusObjNames[i] << ") -> AKRESULT=" << std::dec << static_cast<int>(go_res);
                WwiseRecon::LogLine(oss.str());
            }
        }
        for (std::size_t i = 0u; i < kTotalCockpitSpatialGameObjects; ++i) {
            const wwise::AkGameObjectID go_id = kAllCockpitSpatialGameObjects[i];
            const wwise::AKRESULT go_res =
                api_.RegisterGameObjAnsi(go_id, kAllCockpitSpatialGameObjectNames[i]);
            spatial_game_obj_registered_[i] = (go_res == wwise::AK_Success);
            if (go_res != wwise::AK_Success) {
                std::ostringstream oss;
                oss << "EdmpEngine: RegisterGameObj(0x" << std::hex << go_id << ", "
                    << kAllCockpitSpatialGameObjectNames[i] << ") -> AKRESULT=" << std::dec
                    << static_cast<int>(go_res);
                WwiseRecon::LogLine(oss.str());
            }
        }
        for (std::size_t i = 0u; i < kEdmpHijackShadowPoolSize; ++i) {
            const wwise::AkGameObjectID go_id = HijackShadowGoForSlot(i);
            char name_buf[32]{};
            std::snprintf(name_buf, sizeof(name_buf), "EDMP_Hijack_%02zu", i);
            const wwise::AKRESULT go_res = api_.RegisterGameObjAnsi(go_id, name_buf);
            hijack_game_obj_registered_[i] = (go_res == wwise::AK_Success);
            if (go_res != wwise::AK_Success) {
                std::ostringstream oss;
                oss << "EdmpEngine: RegisterGameObj(0x" << std::hex << go_id << ", " << name_buf
                    << ") -> AKRESULT=" << std::dec << static_cast<int>(go_res);
                WwiseRecon::LogLine(oss.str());
            }
        }
    }

    initialized_ = true;
    initialized_atomic_.store(true, std::memory_order_release);
    bank_generation_ = 0u;
    ResetAutoEnvStateLocked();
    auto_env_reverb_enabled_atomic_.store(cfg.auto_env_reverb, std::memory_order_release);
    auto_env_reverb_scale_atomic_.store(std::clamp(cfg.auto_env_reverb_scale, 0.0f, 1.0f),
                                        std::memory_order_release);
    vacuum_depth_ = 0.0f;
    helmet_on_ = false;
    station_env_aux_active_ = false;
    game_music_muted_ = false;
    game_music_muted_atomic_.store(false, std::memory_order_release);
    pending_bus_start_ = false;
    pending_bus_start_atomic_.store(false, std::memory_order_release);
    status_json_context_ = PlayerContext::MainMenu;
    last_applied_3d_ = false;
    has_last_applied_pos_ = false;
    last_applied_pos_ = wwise::AkTransform{};
    config_dirty_ = false;
    config_dirty_has_anchor_ = false;
    config_dirty_anchor_ms_ = 0u;
    cfg_.covas_ducking_gain = std::clamp(cfg_.covas_ducking_gain, 0.10f, 1.0f);
    cfg_.covas_ducking_hold_ms = std::clamp(cfg_.covas_ducking_hold_ms, 200u, 10000u);
    cfg_.emitter_offset_x = std::clamp(cfg_.emitter_offset_x, -50.0f, 50.0f);
    cfg_.emitter_offset_y = std::clamp(cfg_.emitter_offset_y, -50.0f, 50.0f);
    cfg_.emitter_offset_z = std::clamp(cfg_.emitter_offset_z, -50.0f, 50.0f);
    vacuum_filter_enabled_atomic_.store(cfg_.vacuum_filter_enabled, std::memory_order_release);
    covas_ducking_enabled_atomic_.store(cfg_.covas_ducking_enabled, std::memory_order_release);
    covas_ducking_gain_atomic_.store(cfg_.covas_ducking_gain, std::memory_order_release);
    spatial_3d_enabled_atomic_.store(cfg_.spatial_3d_enabled, std::memory_order_release);
    emitter_offset_x_atomic_.store(cfg_.emitter_offset_x, std::memory_order_release);
    emitter_offset_y_atomic_.store(cfg_.emitter_offset_y, std::memory_order_release);
    emitter_offset_z_atomic_.store(cfg_.emitter_offset_z, std::memory_order_release);
    cockpit_spatial_mode_atomic_.store(static_cast<std::uint8_t>(cfg_.cockpit_spatial_mode),
                                       std::memory_order_release);
    active_cockpit_spatial_mode_atomic_.store(static_cast<std::uint8_t>(CockpitSpatialMode::Off),
                                              std::memory_order_release);
    cockpit_ship_class_setting_atomic_.store(static_cast<std::uint8_t>(cfg_.cockpit_ship_class),
                                             std::memory_order_release);
    effective_ship_class_atomic_.store(
        static_cast<std::uint8_t>(
            ResolveEffectiveShipClass(cfg_.cockpit_ship_class, detected_ship_class_)),
        std::memory_order_release);
    cockpit_anchor_kind_atomic_.store(static_cast<std::uint8_t>(CockpitAnchorKind::None),
                                      std::memory_order_release);
    cockpit_anchor_go_atomic_.store(wwise::AK_INVALID_GAME_OBJECT, std::memory_order_release);
    spatial_voice_count_atomic_.store(0u, std::memory_order_release);
    active_vacuum_depth_atomic_.store(0.0f, std::memory_order_release);
    active_duck_gain_atomic_.store(1.0f, std::memory_order_release);
    active_lpf_cutoff_hz_atomic_.store(20000.0f, std::memory_order_release);
    helmet_on_atomic_.store(false, std::memory_order_release);
    hijack_enabled_atomic_.store(cfg_.hijack_enabled, std::memory_order_release);
    hijack_active_count_atomic_.store(0u, std::memory_order_release);
    hijack_first_orig_go_atomic_.store(wwise::AK_INVALID_GAME_OBJECT, std::memory_order_release);
    hijack_first_shadow_go_atomic_.store(wwise::AK_INVALID_GAME_OBJECT, std::memory_order_release);
    shared.bus_target_gain[AudioEngineSharedState::kHijackBusSlot].store(
        1.0f, std::memory_order_relaxed);
    shared.target_duck_gain.store(1.0f, std::memory_order_relaxed);
    shared.target_lpf_cutoff_hz.store(20000.0f, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> vlk(volume_sync_mutex_);
        last_remote_volume_.reset();
        last_local_volume_edit_ms_ = 0u;
    }
    // Attempt initial listener binding if a game listener was already captured.
    const wwise::AkGameObjectID captured_listener = WwiseRecon::CapturedListenerId();
    if (captured_listener != wwise::AK_INVALID_GAME_OBJECT) {
        BindListenerLocked(captured_listener, /*force=*/true);
    }

    UpdateBusGainsLocked();
    bool any_pending = false;
    for (std::size_t i = 0u; i < kRoutingModeCount; ++i) {
        if (cfg_.bus_enabled[i]) {
            if (!StartBusVoiceLocked(static_cast<RoutingMode>(i))) {
                any_pending = true;
            }
        }
    }
    pending_bus_start_ = any_pending;
    pending_bus_start_atomic_.store(any_pending, std::memory_order_release);
    UpdateBusGainsLocked();
    SyncSummaryAtomicsLocked();

    aux_bus_id_atomic_.store(cfg_.aux_bus_id, std::memory_order_release);
    aux_send_gain_atomic_.store(std::clamp(cfg_.aux_send_gain, 0.0f, 1.0f),
                                std::memory_order_release);
    if (cfg_.aux_send_enabled && cfg_.aux_bus_id != 0u && api_.SetGameObjectAuxSendValues) {
        wwise::AkAuxSendValue send{};
        send.listenerID = bound_listener_id_atomic_.load(std::memory_order_acquire);
        send.auxBusID = cfg_.aux_bus_id;
        send.fControlValue = std::clamp(cfg_.aux_send_gain, 0.0f, 1.0f);
        const wwise::AKRESULT aux_res =
            api_.SetGameObjectAuxSendValues(TargetGameObjectLocked(), &send, 1u);
        aux_send_enabled_atomic_.store(aux_res == wwise::AK_Success, std::memory_order_release);
        std::ostringstream oss;
        oss << "EdmpEngine: initial AuxSend(bus=0x" << std::hex << cfg_.aux_bus_id
            << ", gain=" << std::dec << send.fControlValue
            << ") -> AKRESULT=" << static_cast<int>(aux_res);
        WwiseRecon::LogLine(oss.str());
    }

    api_copy = api_;
    hijack_enabled = cfg_.hijack_enabled;
    hijack_rules_path = cfg_.hijack_rules_path;
    }

    // Configure Phase D HijackManager outside mutex_ to prevent any lock-order inversion.
    {
        const WwiseTrampolines tr = WwiseRecon::GetOriginalTrampolines();
        HijackOrigDispatch dispatch{};
        dispatch.set_position = tr.SetPosition ? tr.SetPosition : api_copy.SetPosition;
        dispatch.set_multiple_positions =
            tr.SetMultiplePositions ? tr.SetMultiplePositions : api_copy.SetMultiplePositions;
        dispatch.set_obstruction_occlusion = tr.SetObjectObstructionAndOcclusion
                                                 ? tr.SetObjectObstructionAndOcclusion
                                                 : api_copy.SetObjectObstructionAndOcclusion;
        dispatch.set_aux_send_values = tr.SetGameObjectAuxSendValues
                                           ? tr.SetGameObjectAuxSendValues
                                           : api_copy.SetGameObjectAuxSendValues;
        dispatch.set_output_bus_volume = tr.SetGameObjectOutputBusVolume
                                             ? tr.SetGameObjectOutputBusVolume
                                             : api_copy.SetGameObjectOutputBusVolume;
        dispatch.set_listeners = tr.SetListeners ? tr.SetListeners : api_copy.SetListeners;
        dispatch.post_event_by_id = tr.PostEventById ? tr.PostEventById : api_copy.PostEventById;
        dispatch.stop_playing_id = tr.StopPlayingID ? tr.StopPlayingID : api_copy.StopPlayingID;
        dispatch.start_shadow_voice = [this](wwise::AkGameObjectID shadow_go,
                                             std::size_t slot_index,
                                             const HijackRule& rule) -> wwise::AkPlayingID {
            return StartHijackShadowVoice(shadow_go, slot_index, rule);
        };
        dispatch.on_shadow_stopped = [this](wwise::AkGameObjectID shadow_go, std::size_t slot_index,
                                            bool immediate) {
            OnHijackShadowStopped(shadow_go, slot_index, immediate);
        };
        dispatch.on_active_hijacks_changed = [this]() { OnHijackActiveChanged(); };
        dispatch.log_line = &WwiseRecon::LogLine;

        WwiseRecon::Hijack().SetDispatch(std::move(dispatch));
        if (!hijack_rules_path.empty()) {
            std::error_code ec;
            if (std::filesystem::exists(hijack_rules_path, ec)) {
                WwiseRecon::Hijack().SetRules(HijackRulesConfig::LoadFromFile(hijack_rules_path));
            } else if (WwiseRecon::Hijack().GetRules().rules.empty()) {
                WwiseRecon::Hijack().SetRules(HijackRulesConfig::Default());
            }
        } else {
            WwiseRecon::Hijack().SetRules(HijackRulesConfig::Default());
        }
        WwiseRecon::Hijack().SetEnabled(hijack_enabled, WwiseRecon::NowMonotonicMs());
    }

    return true;
}

std::uint32_t EdmpEngine::ResolveBusIdForMode(RoutingMode mode) const {
    std::uint32_t configured = 0u;
    std::uint32_t verified_default = 0u;
    switch (mode) {
        case RoutingMode::Cockpit:
            configured = cfg_.cockpit_bus_id;
            verified_default = kDefaultCockpitBusId;
            break;
        case RoutingMode::GalNet:
            configured = cfg_.galnet_bus_id;
            verified_default = kDefaultGalNetBusId;
            break;
        case RoutingMode::Music:
            if (cfg_.music_bus_id != 0u) {
                return cfg_.music_bus_id;
            }
            // Route EDMP's Music voice to the parent bus of Music (Master Audio Bus) when captured
            // from Init.bnk so AK::SoundEngine::MuteBackgroundMusic(true) silences only in-game
            // music while keeping EDMP audible in the Main Menu.
            if (const std::uint32_t parent_bus = WwiseRecon::CapturedBusParentId(kDefaultMusicBusId);
                parent_bus != 0u) {
                return parent_bus;
            }
            return WwiseRecon::HasCapturedBusId(kDefaultMusicBusId) ? kDefaultMusicBusId : 0u;
        case RoutingMode::RadioAtc:
            verified_default = kDefaultRadioAtcBusId;
            break;
        case RoutingMode::AudioLogs:
            verified_default = kDefaultAudioLogsBusId;
            break;
        case RoutingMode::StationPa:
            verified_default = kDefaultStationPaBusId;
            break;
        case RoutingMode::SuitHelmet:
            verified_default = kDefaultSuitHelmetBusId;
            break;
        default:
            return 0u;
    }
    if (configured != 0u) {
        return configured;
    }
    return WwiseRecon::HasCapturedBusId(verified_default) ? verified_default : 0u;
}

std::uint32_t EdmpEngine::EffectiveBankVersionLocked() const noexcept {
    return (cfg_.bank_generator_version != 0u) ? cfg_.bank_generator_version
                                               : WwiseRecon::CapturedBankGeneratorVersion();
}

bool EdmpEngine::BindListenerLocked(wwise::AkGameObjectID listener_id, bool force) {
    if (!initialized_) {
        return false;
    }

    const bool use_custom_go = (cfg_.cockpit_game_object_id != 0u);

    if (listener_id != wwise::AK_INVALID_GAME_OBJECT) {
        if (!force && listener_bound_atomic_.load(std::memory_order_acquire) &&
            bound_listener_id_atomic_.load(std::memory_order_acquire) == listener_id) {
            return true;
        }
        if (api_.SetListeners) {
            wwise::AKRESULT res = wwise::AK_Fail;
            if (use_custom_go) {
                res = api_.SetListeners(cfg_.cockpit_game_object_id, &listener_id, 1u);
            } else {
                for (std::size_t idx = 0u; idx < kTotalCockpitSpatialGameObjects; ++idx) {
                    if (spatial_game_obj_registered_[idx]) {
                        (void)api_.SetListeners(kAllCockpitSpatialGameObjects[idx], &listener_id,
                                                1u);
                    }
                }
                for (std::size_t idx = 0u; idx < kEdmpHijackShadowPoolSize; ++idx) {
                    if (hijack_game_obj_registered_[idx]) {
                        (void)api_.SetListeners(HijackShadowGoForSlot(idx), &listener_id, 1u);
                    }
                }
                for (std::size_t idx = kRoutingModeCount; idx-- > 0u;) {
                    const wwise::AKRESULT r =
                        api_.SetListeners(GameObjectIdForSlot(idx), &listener_id, 1u);
                    if (idx == 0u) {
                        res = r;
                    }
                }
            }
            std::ostringstream oss;
            oss << "EdmpEngine: SetListeners(gameObj=0x" << std::hex << TargetGameObjectLocked()
                << ", listener=0x" << listener_id << ") -> AKRESULT=" << std::dec
                << static_cast<int>(res);
            WwiseRecon::LogLine(oss.str());
            if (res == wwise::AK_Success) {
                listener_bound_atomic_.store(true, std::memory_order_release);
                bound_listener_id_atomic_.store(listener_id, std::memory_order_release);
                return true;
            }
        }
    }

    if (api_.ResetListenersToDefault) {
        wwise::AKRESULT res = wwise::AK_Fail;
        if (use_custom_go) {
            res = api_.ResetListenersToDefault(cfg_.cockpit_game_object_id);
        } else {
            for (std::size_t idx = 0u; idx < kTotalCockpitSpatialGameObjects; ++idx) {
                if (spatial_game_obj_registered_[idx]) {
                    (void)api_.ResetListenersToDefault(kAllCockpitSpatialGameObjects[idx]);
                }
            }
            for (std::size_t idx = 0u; idx < kEdmpHijackShadowPoolSize; ++idx) {
                if (hijack_game_obj_registered_[idx]) {
                    (void)api_.ResetListenersToDefault(HijackShadowGoForSlot(idx));
                }
            }
            for (std::size_t idx = kRoutingModeCount; idx-- > 0u;) {
                const wwise::AKRESULT r = api_.ResetListenersToDefault(GameObjectIdForSlot(idx));
                if (idx == 0u) {
                    res = r;
                }
            }
        }
        std::ostringstream oss;
        oss << "EdmpEngine: ResetListenersToDefault(gameObj=0x" << std::hex
            << TargetGameObjectLocked() << ") -> AKRESULT=" << std::dec << static_cast<int>(res);
        WwiseRecon::LogLine(oss.str());
        if (res == wwise::AK_Success) {
            listener_bound_atomic_.store(true, std::memory_order_release);
            bound_listener_id_atomic_.store(wwise::AK_INVALID_GAME_OBJECT,
                                            std::memory_order_release);
            return true;
        }
    }

    return false;
}

bool EdmpEngine::BindListener(wwise::AkGameObjectID listener_id, bool force) {
    std::lock_guard<std::mutex> lk(mutex_);
    return BindListenerLocked(listener_id, force);
}

void EdmpEngine::MarkConfigDirtyLocked() noexcept {
    config_dirty_ = true;
    config_dirty_has_anchor_ = false;
    config_dirty_anchor_ms_ = 0u;
}

void EdmpEngine::ResetAutoEnvStateLocked() noexcept {
    auto_env_current_count_ = 0u;
    auto_env_last_tick_ms_ = 0u;
    for (std::size_t s = 0u; s < kRoutingModeCount; ++s) {
        bus_aux_applied_count_[s] = 0u;
        for (std::uint32_t i = 0u; i < 4u; ++i) {
            bus_aux_applied_sends_[s][i] = CapturedAuxSend{};
        }
    }
    for (std::size_t k = 0u; k < kMaxSpatialCockpitSpeakers; ++k) {
        spatial_voices_[k].aux_applied_count = 0u;
        for (std::uint32_t i = 0u; i < 4u; ++i) {
            spatial_voices_[k].aux_applied_sends[i] = CapturedAuxSend{};
        }
    }
    for (std::uint32_t i = 0u; i < 4u; ++i) {
        auto_env_current_sends_[i] = CapturedAuxSend{};
        auto_env_active_bus_ids_atomic_[i].store(0u, std::memory_order_release);
        auto_env_active_gains_atomic_[i].store(0.0f, std::memory_order_release);
    }
    auto_env_active_count_atomic_.store(0u, std::memory_order_release);
    auto_env_active_bus_id_atomic_.store(0u, std::memory_order_release);
    auto_env_active_gain_atomic_.store(0.0f, std::memory_order_release);
}

void EdmpEngine::ClearBusAuxSendsLocked(std::size_t slot) noexcept {
    if (slot >= kRoutingModeCount) {
        return;
    }
    if (bus_aux_applied_count_[slot] > 0u) {
        if (initialized_ && api_.SetGameObjectAuxSendValues) {
            api_.SetGameObjectAuxSendValues(GameObjectForSlotLocked(slot), nullptr, 0u);
        }
        bus_aux_applied_count_[slot] = 0u;
        for (std::uint32_t i = 0u; i < 4u; ++i) {
            bus_aux_applied_sends_[slot][i] = CapturedAuxSend{};
        }
    }
}

void EdmpEngine::ClearSpatialAuxSendsLocked(std::size_t idx) noexcept {
    if (idx >= kMaxSpatialCockpitSpeakers) {
        return;
    }
    auto& sv = spatial_voices_[idx];
    if (sv.aux_applied_count > 0u) {
        if (initialized_ && api_.SetGameObjectAuxSendValues &&
            sv.spec.game_obj != wwise::AK_INVALID_GAME_OBJECT) {
            api_.SetGameObjectAuxSendValues(sv.spec.game_obj, nullptr, 0u);
        }
        sv.aux_applied_count = 0u;
        for (std::uint32_t i = 0u; i < 4u; ++i) {
            sv.aux_applied_sends[i] = CapturedAuxSend{};
        }
    }
}

void EdmpEngine::ClearAllAutoEnvSendsLocked() noexcept {
    if (cfg_.cockpit_game_object_id != 0u) {
        bool any_applied = false;
        for (std::size_t s = 0u; s < kRoutingModeCount; ++s) {
            if (bus_aux_applied_count_[s] > 0u) {
                any_applied = true;
                break;
            }
        }
        if (any_applied && initialized_ && api_.SetGameObjectAuxSendValues) {
            api_.SetGameObjectAuxSendValues(cfg_.cockpit_game_object_id, nullptr, 0u);
        }
    } else {
        for (std::size_t s = 0u; s < kRoutingModeCount; ++s) {
            ClearBusAuxSendsLocked(s);
        }
        for (std::size_t k = 0u; k < kMaxSpatialCockpitSpeakers; ++k) {
            ClearSpatialAuxSendsLocked(k);
        }
    }
    ResetAutoEnvStateLocked();
}

void EdmpEngine::RefreshAutoEnvTelemetryLocked() noexcept {
    const CapturedAuxSend* best_sends = nullptr;
    std::uint32_t best_cnt = 0u;
    float best_sum = 0.0f;

    for (std::size_t s = 0u; s < kRoutingModeCount; ++s) {
        if (bus_aux_applied_count_[s] == 0u) {
            continue;
        }
        float sum = 0.0f;
        for (std::uint32_t i = 0u; i < bus_aux_applied_count_[s] && i < 4u; ++i) {
            sum += bus_aux_applied_sends_[s][i].gain;
        }
        if (best_sends == nullptr || sum > best_sum) {
            best_sends = bus_aux_applied_sends_[s];
            best_cnt = std::min<std::uint32_t>(bus_aux_applied_count_[s], 4u);
            best_sum = sum;
        }
    }
    for (std::size_t k = 0u; k < spatial_voice_count_; ++k) {
        if (spatial_voices_[k].aux_applied_count == 0u) {
            continue;
        }
        float sum = 0.0f;
        for (std::uint32_t i = 0u; i < spatial_voices_[k].aux_applied_count && i < 4u; ++i) {
            sum += spatial_voices_[k].aux_applied_sends[i].gain;
        }
        if (best_sends == nullptr || sum > best_sum) {
            best_sends = spatial_voices_[k].aux_applied_sends;
            best_cnt = std::min<std::uint32_t>(spatial_voices_[k].aux_applied_count, 4u);
            best_sum = sum;
        }
    }

    if (best_sends == nullptr || best_cnt == 0u) {
        for (std::uint32_t i = 0u; i < 4u; ++i) {
            auto_env_active_bus_ids_atomic_[i].store(0u, std::memory_order_release);
            auto_env_active_gains_atomic_[i].store(0.0f, std::memory_order_release);
        }
        auto_env_active_count_atomic_.store(0u, std::memory_order_release);
        auto_env_active_bus_id_atomic_.store(0u, std::memory_order_release);
        auto_env_active_gain_atomic_.store(0.0f, std::memory_order_release);
        return;
    }

    for (std::uint32_t i = 0u; i < 4u; ++i) {
        if (i < best_cnt) {
            auto_env_active_bus_ids_atomic_[i].store(best_sends[i].aux_bus_id,
                                                     std::memory_order_release);
            auto_env_active_gains_atomic_[i].store(best_sends[i].gain, std::memory_order_release);
        } else {
            auto_env_active_bus_ids_atomic_[i].store(0u, std::memory_order_release);
            auto_env_active_gains_atomic_[i].store(0.0f, std::memory_order_release);
        }
    }
    auto_env_active_count_atomic_.store(best_cnt, std::memory_order_release);
    auto_env_active_bus_id_atomic_.store(best_sends[0].aux_bus_id, std::memory_order_release);
    auto_env_active_gain_atomic_.store(best_sum, std::memory_order_release);
}

void EdmpEngine::StopBusVoiceLocked(RoutingMode mode) {
    if (mode == RoutingMode::Cockpit) {
        StopSpatialCockpitVoicesLocked();
    }
    const std::size_t slot = RoutingModeIndex(mode);
    if (playing_ids_[slot] != wwise::AK_INVALID_PLAYING_ID) {
        if (api_.StopPlayingID) {
            api_.StopPlayingID(playing_ids_[slot], 0, wwise::AkCurveInterpolation_Linear);
        }
        playing_ids_[slot] = wwise::AK_INVALID_PLAYING_ID;
    }

    if (loaded_banks_[slot] != wwise::AK_INVALID_BANK_ID && api_.UnloadBankById) {
        api_.UnloadBankById(loaded_banks_[slot], nullptr);
        loaded_banks_[slot] = wwise::AK_INVALID_BANK_ID;
    }
}

void EdmpEngine::StopCurrentPlaybackLocked() {
    for (std::size_t i = 0u; i < kRoutingModeCount; ++i) {
        StopBusVoiceLocked(static_cast<RoutingMode>(i));
    }
    GetGlobalAudioState().rt_reset_epoch.fetch_add(1u, std::memory_order_acq_rel);
    SyncSummaryAtomicsLocked();
}

EdmpEngine::LoadedBankResult EdmpEngine::LoadRoutingBankWithFailOpen(
    const BankBuildParams& params) {
    std::lock_guard<std::mutex> lk(mutex_);
    return LoadRoutingBankWithFailOpenLocked(params);
}

bool EdmpEngine::UnloadRoutingBankLocked(wwise::AkBankID bank_id) {
    if (!initialized_ || bank_id == wwise::AK_INVALID_BANK_ID) {
        return false;
    }
    const auto it = std::find(extra_loaded_banks_.begin(), extra_loaded_banks_.end(), bank_id);
    if (it == extra_loaded_banks_.end()) {
        return false;
    }
    extra_loaded_banks_.erase(it);
    if (!api_.UnloadBankById) {
        return false;
    }
    return api_.UnloadBankById(bank_id, nullptr) == wwise::AK_Success;
}

bool EdmpEngine::UnloadRoutingBank(wwise::AkBankID bank_id) {
    std::lock_guard<std::mutex> lk(mutex_);
    return UnloadRoutingBankLocked(bank_id);
}

EdmpEngine::LoadedBankResult EdmpEngine::LoadRoutingBankWithFailOpenLocked(
    const BankBuildParams& params) {
    LoadedBankResult result{};
    if (!initialized_) {
        result.final_result = wwise::AK_NotInitialized;
        if (params.spatial_3d) {
            result.last_3d_result = wwise::AK_NotInitialized;
        }
        WwiseRecon::LogLine("EdmpEngine: LoadRoutingBankWithFailOpen called while uninitialized");
        return result;
    }
    if (!api_.LoadBankMemoryCopy) {
        result.final_result = wwise::AK_Fail;
        if (params.spatial_3d) {
            result.last_3d_result = wwise::AK_Fail;
        }
        WwiseRecon::LogLine("EdmpEngine: LoadRoutingBankWithFailOpen missing LoadBankMemoryCopy");
        return result;
    }

    if (params.spatial_3d) {
        const std::vector<std::uint8_t> bank_3d = BuildRoutingSoundBank(params);
        if (!bank_3d.empty()) {
            wwise::AkBankID out_id = wwise::AK_INVALID_BANK_ID;
            const wwise::AKRESULT res_3d = api_.LoadBankMemoryCopy(
                bank_3d.data(), static_cast<wwise::AkUInt32>(bank_3d.size()), out_id);
            result.last_3d_result = res_3d;
            if (res_3d == wwise::AK_Success) {
                result.ok = true;
                result.used_spatial_3d = true;
                result.bank_id = (out_id != wwise::AK_INVALID_BANK_ID) ? out_id : params.bank_id;
                result.final_result = wwise::AK_Success;
                if (result.bank_id != wwise::AK_INVALID_BANK_ID) {
                    extra_loaded_banks_.push_back(result.bank_id);
                }
                return result;
            }
            std::ostringstream oss;
            oss << "EdmpEngine: 3D bank LoadBankMemoryCopy(bankId=0x" << std::hex << params.bank_id
                << ") failed AKRESULT=" << std::dec << static_cast<int>(res_3d)
                << " -> fail-open fallback to 2D bank";
            WwiseRecon::LogLine(oss.str());
        } else {
            result.last_3d_result = wwise::AK_InvalidParameter;
            WwiseRecon::LogLine(
                "EdmpEngine: failed to build 3D routing SoundBank -> fail-open fallback to 2D bank");
        }
    }

    BankBuildParams fallback = params;
    fallback.spatial_3d = false;
    fallback.enable_attenuation = false;
    fallback.attenuation_id = 0u;
    const std::vector<std::uint8_t> bank_2d = BuildRoutingSoundBank(fallback);
    if (bank_2d.empty()) {
        result.final_result = wwise::AK_InvalidParameter;
        WwiseRecon::LogLine("EdmpEngine: failed to build 2D routing SoundBank");
        return result;
    }

    wwise::AkBankID out_id = wwise::AK_INVALID_BANK_ID;
    const wwise::AKRESULT res_2d = api_.LoadBankMemoryCopy(
        bank_2d.data(), static_cast<wwise::AkUInt32>(bank_2d.size()), out_id);
    result.final_result = res_2d;
    if (res_2d == wwise::AK_Success) {
        result.ok = true;
        result.used_spatial_3d = false;
        result.bank_id = (out_id != wwise::AK_INVALID_BANK_ID) ? out_id : fallback.bank_id;
        if (result.bank_id != wwise::AK_INVALID_BANK_ID) {
            extra_loaded_banks_.push_back(result.bank_id);
        }
    } else {
        std::ostringstream oss;
        oss << "EdmpEngine: 2D fallback LoadBankMemoryCopy(bankId=0x" << std::hex
            << fallback.bank_id << ") failed AKRESULT=" << std::dec << static_cast<int>(res_2d);
        WwiseRecon::LogLine(oss.str());
    }
    return result;
}

void EdmpEngine::StopSpatialCockpitVoicesLocked() {
    for (std::size_t k = 0u; k < kMaxSpatialCockpitSpeakers; ++k) {
        auto& sv = spatial_voices_[k];
        if (sv.playing_id != wwise::AK_INVALID_PLAYING_ID) {
            if (api_.StopPlayingID) {
                api_.StopPlayingID(sv.playing_id, 0, wwise::AkCurveInterpolation_Linear);
            }
            sv.playing_id = wwise::AK_INVALID_PLAYING_ID;
        }
        ClearSpatialAuxSendsLocked(k);
        if (sv.bank_id != wwise::AK_INVALID_BANK_ID) {
            (void)UnloadRoutingBankLocked(sv.bank_id);
            sv.bank_id = wwise::AK_INVALID_BANK_ID;
        }
        sv = SpatialVoiceSlot{};
    }
    spatial_voice_count_ = 0u;
    active_spatial_mode_ = CockpitSpatialMode::Off;
    cockpit_anchor_ = CockpitFrameAnchorState{};
    active_cockpit_spatial_mode_atomic_.store(static_cast<std::uint8_t>(CockpitSpatialMode::Off),
                                              std::memory_order_release);
    spatial_voice_count_atomic_.store(0u, std::memory_order_release);
    cockpit_anchor_kind_atomic_.store(static_cast<std::uint8_t>(CockpitAnchorKind::None),
                                      std::memory_order_release);
    cockpit_anchor_go_atomic_.store(wwise::AK_INVALID_GAME_OBJECT, std::memory_order_release);
}

bool EdmpEngine::StartSpatialCockpitVoicesLocked(CockpitSpatialMode mode) {
    if (mode == CockpitSpatialMode::Off) {
        return false;
    }
    const std::size_t cockpit_slot = RoutingModeIndex(RoutingMode::Cockpit);
    const std::uint32_t bus_id = ResolveBusIdForMode(RoutingMode::Cockpit);
    const std::uint32_t bank_ver = EffectiveBankVersionLocked();
    if (bus_id == 0u || bank_ver == 0u || !api_.LoadBankMemoryCopy || !api_.PostEventById) {
        return false;
    }

    // Mutual exclusion: stop any active base 2D Cockpit voice and any previous spatial voices.
    if (playing_ids_[cockpit_slot] != wwise::AK_INVALID_PLAYING_ID ||
        loaded_banks_[cockpit_slot] != wwise::AK_INVALID_BANK_ID) {
        if (playing_ids_[cockpit_slot] != wwise::AK_INVALID_PLAYING_ID && api_.StopPlayingID) {
            api_.StopPlayingID(playing_ids_[cockpit_slot], 0, wwise::AkCurveInterpolation_Linear);
            playing_ids_[cockpit_slot] = wwise::AK_INVALID_PLAYING_ID;
        }
        if (loaded_banks_[cockpit_slot] != wwise::AK_INVALID_BANK_ID && api_.UnloadBankById) {
            api_.UnloadBankById(loaded_banks_[cockpit_slot], nullptr);
            loaded_banks_[cockpit_slot] = wwise::AK_INVALID_BANK_ID;
        }
        ClearBusAuxSendsLocked(cockpit_slot);
    }
    StopSpatialCockpitVoicesLocked();

    const ShipClass eff_ship = ResolveEffectiveShipClass(cfg_.cockpit_ship_class, detected_ship_class_);
    effective_ship_class_atomic_.store(static_cast<std::uint8_t>(eff_ship),
                                       std::memory_order_release);

    std::array<CockpitSpeakerSpec, kMaxSpatialCockpitSpeakers> specs{};
    const std::size_t count = FillCockpitSpatialLayout(mode, eff_ship, specs);
    if (count == 0u) {
        return false;
    }

    if (api_.RegisterGameObjAnsi) {
        for (std::size_t k = 0u; k < count; ++k) {
            bool reg_ok = false;
            for (std::size_t r = 0u; r < kTotalCockpitSpatialGameObjects; ++r) {
                if (kAllCockpitSpatialGameObjects[r] == specs[k].game_obj) {
                    reg_ok = spatial_game_obj_registered_[r];
                    break;
                }
            }
            if (!reg_ok) {
                std::ostringstream oss;
                oss << "EdmpEngine: spatial GameObj " << specs[k].name
                    << " not registered -> falling back to 2D Cockpit";
                WwiseRecon::LogLine(oss.str());
                return false;
            }
        }
    }

    const auto listener_tf = WwiseRecon::GetCapturedListenerTransform();
    if (listener_tf.valid) {
        const auto candidates = WwiseRecon::GetShipFrameCandidates(WwiseRecon::NowMonotonicMs(), 8u);
        UpdateCockpitFrameAnchor(cockpit_anchor_, listener_tf.transform, candidates);
        cockpit_anchor_kind_atomic_.store(static_cast<std::uint8_t>(cockpit_anchor_.kind),
                                          std::memory_order_release);
        cockpit_anchor_go_atomic_.store(cockpit_anchor_.locked_anchor_go,
                                        std::memory_order_release);
    }

    // Ensure bus_target_gain[Cockpit] is ready before Wwise invokes Init() on the new voices.
    UpdateBusGainsLocked();

    const AttenuationParams atten = BuildCockpitAttenuationParams();
    for (std::size_t k = 0u; k < count; ++k) {
        const CockpitSpeakerSpec& spec = specs[k];
        BankBuildParams params{};
        params.bank_generator_version = bank_ver;
        params.override_bus_id = bus_id;
        params.enable_game_aux_sends = spec.is_spatial_3d;
        params.param_bus_slot = static_cast<std::uint32_t>(cockpit_slot);
        params.channel_mode = spec.channel_mode;
        params.spatial_3d = spec.is_spatial_3d;
        params.spatial_orientation = true;
        params.enable_attenuation = spec.is_spatial_3d;
        params.attenuation_id = WwiseFnv1_32("EDMP_Cockpit_Atten");
        params.attenuation = atten;

        const std::uint32_t gen = ++bank_generation_;
        const std::uint32_t salt = gen * 0x9E3779B1u;
        params.bank_id ^= salt;
        params.fx_custom_id ^= salt;
        params.sound_id ^= salt;
        params.play_action_id ^= salt;
        params.stop_action_id ^= salt;
        params.play_event_id ^= salt;
        params.stop_event_id ^= salt;
        params.attenuation_id ^= salt;

        const LoadedBankResult loaded = LoadRoutingBankWithFailOpenLocked(params);
        if (!loaded.ok || (spec.is_spatial_3d && !loaded.used_spatial_3d)) {
            if (loaded.ok && loaded.bank_id != wwise::AK_INVALID_BANK_ID) {
                (void)UnloadRoutingBankLocked(loaded.bank_id);
            }
            std::ostringstream oss;
            oss << "EdmpEngine: spatial 3D bank unavailable for " << spec.name
                << " (ok=" << (loaded.ok ? 1 : 0)
                << " 3d=" << (loaded.used_spatial_3d ? 1 : 0)
                << " res3d=" << static_cast<int>(loaded.last_3d_result)
                << ") -> rolling back to single 2D Cockpit voice";
            WwiseRecon::LogLine(oss.str());
            StopSpatialCockpitVoicesLocked();
            return false;
        }

        spatial_voices_[k].spec = spec;
        spatial_voices_[k].bank_id = loaded.bank_id;
        spatial_voices_[k].used_spatial_3d = loaded.used_spatial_3d;

        if (spec.is_spatial_3d && api_.SetPosition && cockpit_anchor_.valid) {
            const wwise::AkTransform world_tf =
                ComputeSpeakerWorldTransform(cockpit_anchor_.basis, spec);
            if (api_.SetPosition(spec.game_obj, world_tf) == wwise::AK_Success) {
                spatial_voices_[k].last_pos = world_tf;
                spatial_voices_[k].has_last_pos = true;
            }
        }

        const wwise::AkPlayingID pid = api_.PostEventById(
            params.play_event_id, spec.game_obj, 0u, nullptr, nullptr, 0u, nullptr,
            wwise::AK_INVALID_PLAYING_ID);
        if (pid == wwise::AK_INVALID_PLAYING_ID) {
            std::ostringstream oss;
            oss << "EdmpEngine: spatial cockpit PostEvent failed for " << spec.name
                << " -> rolling back to 2D Cockpit";
            WwiseRecon::LogLine(oss.str());
            StopSpatialCockpitVoicesLocked();
            return false;
        }
        spatial_voices_[k].playing_id = pid;
        spatial_voice_count_ = k + 1u;
    }

    active_spatial_mode_ = mode;
    active_cockpit_spatial_mode_atomic_.store(static_cast<std::uint8_t>(mode),
                                              std::memory_order_release);
    spatial_voice_count_atomic_.store(static_cast<std::uint32_t>(spatial_voice_count_),
                                      std::memory_order_release);
    UpdateBusGainsLocked();

    std::ostringstream oss;
    oss << "EdmpEngine: started cockpit spatial mode=" << CockpitSpatialModeToString(mode)
        << " voices=" << spatial_voice_count_ << " shipClass=" << ShipClassToString(eff_ship)
        << " anchor=" << CockpitAnchorKindToString(cockpit_anchor_.kind);
    WwiseRecon::LogLine(oss.str());
    return true;
}

bool EdmpEngine::StartBusVoiceLocked(RoutingMode mode) {
    if (mode == RoutingMode::Cockpit && cfg_.cockpit_spatial_mode != CockpitSpatialMode::Off &&
        cfg_.cockpit_game_object_id == 0u) {
        if (active_spatial_mode_ == cfg_.cockpit_spatial_mode && spatial_voice_count_ > 0u) {
            return true;
        }
        if (StartSpatialCockpitVoicesLocked(cfg_.cockpit_spatial_mode)) {
            return true;
        }
        // Fail-open fallback to legacy 2D Cockpit stereo voice.
    }
    return StartBase2DBusVoiceLocked(mode);
}

bool EdmpEngine::StartBase2DBusVoiceLocked(RoutingMode mode) {
    const std::size_t slot = RoutingModeIndex(mode);
    if (playing_ids_[slot] != wwise::AK_INVALID_PLAYING_ID) {
        return true;
    }

    const std::uint32_t bus_id = ResolveBusIdForMode(mode);
    const std::uint32_t bank_ver = EffectiveBankVersionLocked();
    if (bus_id == 0u || bank_ver == 0u) {
        std::ostringstream oss;
        oss << "EdmpEngine: StartBusVoice(" << RoutingModeToString(mode) << ") bus_id=0x"
            << std::hex << bus_id << " bank_ver=" << std::dec << bank_ver
            << " -> unverified/unconfigured";
        WwiseRecon::LogLine(oss.str());
        return false;
    }

    if (!api_.LoadBankMemoryCopy || !api_.PostEventById) {
        WwiseRecon::LogLine("EdmpEngine: LoadBankMemoryCopy/PostEvent missing");
        return false;
    }

    BankBuildParams params{};
    params.bank_generator_version = bank_ver;
    params.override_bus_id = bus_id;
    params.enable_game_aux_sends = true;
    params.param_bus_slot = static_cast<std::uint32_t>(slot);
    const std::uint32_t gen = ++bank_generation_;
    if (gen > 0u) {
        const std::uint32_t salt = gen * 0x9E3779B1u;
        params.bank_id ^= salt;
        params.fx_custom_id ^= salt;
        params.sound_id ^= salt;
        params.play_action_id ^= salt;
        params.stop_action_id ^= salt;
        params.play_event_id ^= salt;
        params.stop_event_id ^= salt;
    }

    const std::vector<std::uint8_t> bank = BuildRoutingSoundBank(params);
    if (bank.empty()) {
        WwiseRecon::LogLine("EdmpEngine: failed to build routing SoundBank");
        return false;
    }

    wwise::AkBankID out_bank_id = wwise::AK_INVALID_BANK_ID;
    const wwise::AKRESULT load_res = api_.LoadBankMemoryCopy(
        bank.data(), static_cast<wwise::AkUInt32>(bank.size()), out_bank_id);
    if (load_res != wwise::AK_Success) {
        std::ostringstream oss;
        oss << "EdmpEngine: LoadBankMemoryCopy(" << RoutingModeToString(mode)
            << ") failed AKRESULT=" << static_cast<int>(load_res);
        WwiseRecon::LogLine(oss.str());
        return false;
    }

    loaded_banks_[slot] = (out_bank_id != wwise::AK_INVALID_BANK_ID) ? out_bank_id : params.bank_id;

    const wwise::AkGameObjectID target_go = GameObjectForSlotLocked(slot);
    if (api_.SetPosition && cfg_.cockpit_game_object_id == 0u) {
        const auto listener_tf = WwiseRecon::GetCapturedListenerTransform();
        if (listener_tf.valid) {
            if (cfg_.spatial_3d_enabled && HasSpatialReverbBusActiveLocked()) {
                const wwise::AkTransform rel = ComputeListenerRelativeTransform(
                    listener_tf.transform, cfg_.emitter_offset_x, cfg_.emitter_offset_y,
                    cfg_.emitter_offset_z);
                if (api_.SetPosition(target_go, rel) == wwise::AK_Success) {
                    last_applied_pos_ = rel;
                    has_last_applied_pos_ = true;
                    last_applied_3d_ = true;
                }
            } else {
                if (api_.SetPosition(target_go, listener_tf.transform) == wwise::AK_Success) {
                    last_applied_pos_ = listener_tf.transform;
                    has_last_applied_pos_ = true;
                    last_applied_3d_ = false;
                }
            }
        }
    }

    // Ensure bus_target_gain[slot] is up to date before Wwise invokes Init() on the new voice.
    UpdateBusGainsLocked();

    playing_ids_[slot] = api_.PostEventById(params.play_event_id, target_go, 0u, nullptr, nullptr,
                                            0u, nullptr, wwise::AK_INVALID_PLAYING_ID);
    if (playing_ids_[slot] == wwise::AK_INVALID_PLAYING_ID) {
        WwiseRecon::LogLine("EdmpEngine: PostEvent failed -> unloading bus bank");
        StopBusVoiceLocked(mode);
        return false;
    }

    std::ostringstream oss;
    oss << "EdmpEngine: routed bus=" << RoutingModeToString(mode) << " slot=" << slot
        << " bankVer=" << params.bank_generator_version << " busId=0x" << std::hex << bus_id
        << " bankId=0x" << loaded_banks_[slot] << " fxId=0x" << params.fx_custom_id
        << " eventId=0x" << params.play_event_id << " playingId=" << std::dec
        << playing_ids_[slot];
    WwiseRecon::LogLine(oss.str());
    return true;
}

bool EdmpEngine::PollDeferredRouting() {
    if (!pending_bus_start_atomic_.load(std::memory_order_acquire)) {
        return false;
    }
    std::lock_guard<std::mutex> lk(mutex_);
    if (!initialized_ || !pending_bus_start_) {
        pending_bus_start_atomic_.store(false, std::memory_order_release);
        return false;
    }
    if (EffectiveBankVersionLocked() == 0u) {
        return false;
    }

    bool any_started = false;
    bool any_still_pending = false;
    const std::size_t cockpit_slot = RoutingModeIndex(RoutingMode::Cockpit);
    for (std::size_t i = 0u; i < kRoutingModeCount; ++i) {
        if (!cfg_.bus_enabled[i]) {
            continue;
        }
        const bool already_playing =
            (playing_ids_[i] != wwise::AK_INVALID_PLAYING_ID) ||
            (i == cockpit_slot && spatial_voice_count_ > 0u &&
             spatial_voices_[0].playing_id != wwise::AK_INVALID_PLAYING_ID);
        if (already_playing) {
            continue;
        }
        if (StartBusVoiceLocked(static_cast<RoutingMode>(i))) {
            any_started = true;
        } else {
            any_still_pending = true;
        }
    }
    pending_bus_start_ = any_still_pending;
    pending_bus_start_atomic_.store(any_still_pending, std::memory_order_release);
    if (any_started) {
        UpdateBusGainsLocked();
        SyncSummaryAtomicsLocked();
    }
    return any_started;
}

bool EdmpEngine::SetRoutingMode(RoutingMode mode) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!initialized_) {
        return false;
    }
    StopCurrentPlaybackLocked();
    for (std::size_t i = 0u; i < kRoutingModeCount; ++i) {
        cfg_.bus_enabled[i] = false;
    }
    cfg_.bus_enabled[RoutingModeIndex(mode)] = true;
    const bool ok = StartBusVoiceLocked(mode);
    pending_bus_start_ = !ok;
    pending_bus_start_atomic_.store(pending_bus_start_, std::memory_order_release);
    if (!aux_send_enabled_atomic_.load(std::memory_order_acquire) &&
        !HasReverbEligibleBusActiveLocked()) {
        ClearAllAutoEnvSendsLocked();
    }
    UpdateBusGainsLocked();
    SyncSummaryAtomicsLocked();
    MarkConfigDirtyLocked();
    return ok;
}

bool EdmpEngine::SetBusEnabled(RoutingMode mode, bool enabled) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!initialized_) {
        return false;
    }

    const std::size_t slot = RoutingModeIndex(mode);
    bool ok = true;

    if (enabled) {
        cfg_.bus_enabled[slot] = true;
        ok = StartBusVoiceLocked(mode);
        if (!ok) {
            // Preserve the user's bus selection if Init.bnk has not finished loading yet.
            if (EffectiveBankVersionLocked() == 0u || ResolveBusIdForMode(mode) == 0u) {
                pending_bus_start_ = true;
                pending_bus_start_atomic_.store(true, std::memory_order_release);
            } else {
                cfg_.bus_enabled[slot] = false;
            }
        }
    } else {
        cfg_.bus_enabled[slot] = false;
        StopBusVoiceLocked(mode);
        if (!aux_send_enabled_atomic_.load(std::memory_order_acquire)) {
            ClearBusAuxSendsLocked(slot);
        }
    }

    if (!aux_send_enabled_atomic_.load(std::memory_order_acquire)) {
        if (!HasReverbEligibleBusActiveLocked()) {
            ClearAllAutoEnvSendsLocked();
        } else {
            RefreshAutoEnvTelemetryLocked();
        }
    }

    UpdateBusGainsLocked();
    SyncSummaryAtomicsLocked();
    MarkConfigDirtyLocked();
    return ok;
}

void EdmpEngine::SetBusVolume(RoutingMode mode, float volume) {
    std::lock_guard<std::mutex> lk(mutex_);
    const float clamped = std::isfinite(volume) ? std::clamp(volume, 0.0f, 1.0f) : 0.0f;
    cfg_.bus_volume[RoutingModeIndex(mode)] = clamped;
    UpdateBusGainsLocked();
    MarkConfigDirtyLocked();
}

void EdmpEngine::SetBusReverb(RoutingMode mode, float wet) {
    std::lock_guard<std::mutex> lk(mutex_);
    const std::size_t slot = RoutingModeIndex(mode);
    const float clamped = std::isfinite(wet) ? std::clamp(wet, 0.0f, 1.0f) : 0.0f;
    cfg_.bus_reverb[slot] = clamped;
    bus_reverb_atomic_[slot].store(clamped, std::memory_order_release);
    if (clamped <= 0.001f && !aux_send_enabled_atomic_.load(std::memory_order_acquire)) {
        ClearBusAuxSendsLocked(slot);
        if (mode == RoutingMode::Cockpit) {
            for (std::size_t k = 0u; k < kMaxSpatialCockpitSpeakers; ++k) {
                ClearSpatialAuxSendsLocked(k);
            }
        }
        if (!HasReverbEligibleBusActiveLocked()) {
            ClearAllAutoEnvSendsLocked();
        } else {
            RefreshAutoEnvTelemetryLocked();
        }
    }
    MarkConfigDirtyLocked();
}

void EdmpEngine::SetAutoContextTransitions(bool enabled) {
    std::lock_guard<std::mutex> lk(mutex_);
    cfg_.auto_context_transitions = enabled;
    UpdateBusGainsLocked();
    MarkConfigDirtyLocked();
}

void EdmpEngine::SyncPlayerContext(PlayerContext ctx) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (ctx == status_json_context_) {
        return;
    }
    status_json_context_ = ctx;
    UpdateBusGainsLocked();
}

bool EdmpEngine::RestartActiveVoicesLocked() {
    bool desired[kRoutingModeCount]{};
    for (std::size_t i = 0u; i < kRoutingModeCount; ++i) {
        desired[i] = cfg_.bus_enabled[i];
    }
    StopCurrentPlaybackLocked();
    std::uint32_t started = 0u;
    bool any_pending = false;
    for (std::size_t i = 0u; i < kRoutingModeCount; ++i) {
        if (desired[i]) {
            cfg_.bus_enabled[i] = true;
            if (StartBusVoiceLocked(static_cast<RoutingMode>(i))) {
                ++started;
            } else {
                any_pending = true;
            }
        }
    }
    pending_bus_start_ = any_pending;
    pending_bus_start_atomic_.store(any_pending, std::memory_order_release);
    UpdateBusGainsLocked();
    SyncSummaryAtomicsLocked();
    return started > 0u;
}

bool EdmpEngine::RestartVoice() {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!initialized_) {
        return false;
    }
    return RestartActiveVoicesLocked();
}

bool EdmpEngine::RebindAndRestartVoice(wwise::AkGameObjectID listener_id) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!initialized_) {
        return false;
    }
    BindListenerLocked(listener_id, /*force=*/true);
    return RestartActiveVoicesLocked();
}

bool EdmpEngine::SetExperimentalAuxSend(bool enabled, std::uint32_t aux_bus_id, float gain) {
    std::lock_guard<std::mutex> lk(mutex_);
    const float clamped_gain = std::isfinite(gain) ? std::clamp(gain, 0.0f, 1.0f) : 0.0f;
    cfg_.aux_send_enabled = enabled && aux_bus_id != 0u;
    cfg_.aux_bus_id = aux_bus_id;
    cfg_.aux_send_gain = clamped_gain;
    aux_bus_id_atomic_.store(aux_bus_id, std::memory_order_release);
    aux_send_gain_atomic_.store(clamped_gain, std::memory_order_release);
    MarkConfigDirtyLocked();

    if (!initialized_ || !api_.SetGameObjectAuxSendValues) {
        cfg_.aux_send_enabled = false;
        aux_send_enabled_atomic_.store(false, std::memory_order_release);
        return false;
    }

    const bool use_custom_go = (cfg_.cockpit_game_object_id != 0u);
    if (!enabled || aux_bus_id == 0u) {
        wwise::AKRESULT res = wwise::AK_Success;
        if (use_custom_go) {
            res = api_.SetGameObjectAuxSendValues(cfg_.cockpit_game_object_id, nullptr, 0u);
        } else {
            for (std::size_t s = 0u; s < kRoutingModeCount; ++s) {
                const wwise::AKRESULT r =
                    api_.SetGameObjectAuxSendValues(GameObjectIdForSlot(s), nullptr, 0u);
                if (s == 0u || r != wwise::AK_Success) {
                    res = r;
                }
            }
            for (std::size_t k = 0u; k < kTotalCockpitSpatialGameObjects; ++k) {
                if (spatial_game_obj_registered_[k]) {
                    (void)api_.SetGameObjectAuxSendValues(kAllCockpitSpatialGameObjects[k], nullptr,
                                                          0u);
                }
            }
        }
        cfg_.aux_send_enabled = false;
        aux_send_enabled_atomic_.store(false, std::memory_order_release);
        std::ostringstream oss;
        oss << "EdmpEngine: cleared AuxSend(gameObj=0x" << std::hex << TargetGameObjectLocked()
            << ") -> AKRESULT=" << std::dec << static_cast<int>(res);
        WwiseRecon::LogLine(oss.str());
        return res == wwise::AK_Success;
    }

    wwise::AkAuxSendValue send{};
    send.listenerID = bound_listener_id_atomic_.load(std::memory_order_acquire);
    send.auxBusID = aux_bus_id;
    send.fControlValue = clamped_gain;
    wwise::AKRESULT res = wwise::AK_Success;
    if (use_custom_go) {
        res = api_.SetGameObjectAuxSendValues(cfg_.cockpit_game_object_id, &send, 1u);
    } else {
        bool applied_any = false;
        for (std::size_t s = 1u; s < kRoutingModeCount; ++s) {
            if (playing_ids_[s] != wwise::AK_INVALID_PLAYING_ID) {
                const wwise::AKRESULT r =
                    api_.SetGameObjectAuxSendValues(GameObjectIdForSlot(s), &send, 1u);
                if (r != wwise::AK_Success) {
                    res = r;
                }
                applied_any = true;
            }
        }
        for (std::size_t k = 0u; k < spatial_voice_count_; ++k) {
            const auto& sv = spatial_voices_[k];
            if (sv.playing_id != wwise::AK_INVALID_PLAYING_ID && sv.spec.reverb_weight > 0.001f) {
                wwise::AkAuxSendValue sp_send = send;
                sp_send.fControlValue = std::clamp(clamped_gain * sv.spec.reverb_weight, 0.0f, 1.0f);
                const wwise::AKRESULT r =
                    api_.SetGameObjectAuxSendValues(sv.spec.game_obj, &sp_send, 1u);
                if (r != wwise::AK_Success) {
                    res = r;
                }
                applied_any = true;
            }
        }
        if (!applied_any) {
            res = api_.SetGameObjectAuxSendValues(GameObjectIdForSlot(0u), &send, 1u);
        }
    }
    std::ostringstream oss;
    oss << "EdmpEngine: SetGameObjectAuxSendValues(gameObj=0x" << std::hex
        << TargetGameObjectLocked() << ", auxBus=0x" << aux_bus_id << ", gain=" << std::dec
        << clamped_gain << ") -> AKRESULT=" << static_cast<int>(res);
    WwiseRecon::LogLine(oss.str());

    if (res != wwise::AK_Success) {
        // Fail-open: clear aux send and keep playback intact
        if (use_custom_go) {
            api_.SetGameObjectAuxSendValues(cfg_.cockpit_game_object_id, nullptr, 0u);
        } else {
            for (std::size_t s = 0u; s < kRoutingModeCount; ++s) {
                api_.SetGameObjectAuxSendValues(GameObjectIdForSlot(s), nullptr, 0u);
            }
            for (std::size_t k = 0u; k < kTotalCockpitSpatialGameObjects; ++k) {
                if (spatial_game_obj_registered_[k]) {
                    api_.SetGameObjectAuxSendValues(kAllCockpitSpatialGameObjects[k], nullptr, 0u);
                }
            }
        }
        cfg_.aux_send_enabled = false;
        aux_send_enabled_atomic_.store(false, std::memory_order_release);
        return false;
    }

    aux_send_enabled_atomic_.store(true, std::memory_order_release);
    ResetAutoEnvStateLocked();
    return true;
}

void EdmpEngine::SetAutoEnvReverb(bool enabled, float wet_scale) {
    std::lock_guard<std::mutex> lk(mutex_);
    const float clamped = std::isfinite(wet_scale) ? std::clamp(wet_scale, 0.0f, 1.0f) : 0.0f;
    cfg_.auto_env_reverb = enabled;
    cfg_.auto_env_reverb_scale = clamped;
    auto_env_reverb_enabled_atomic_.store(enabled, std::memory_order_release);
    auto_env_reverb_scale_atomic_.store(clamped, std::memory_order_release);
    for (std::size_t i = 1u; i < kRoutingModeCount; ++i) {
        cfg_.bus_reverb[i] = clamped;
        bus_reverb_atomic_[i].store(clamped, std::memory_order_release);
    }
    MarkConfigDirtyLocked();

    if ((!enabled || clamped <= 0.001f) &&
        !aux_send_enabled_atomic_.load(std::memory_order_acquire)) {
        if (!enabled || !HasReverbEligibleBusActiveLocked()) {
            ClearAllAutoEnvSendsLocked();
        }
    }
}

void EdmpEngine::SetAutoEnvReverbEnabled(bool enabled) {
    std::lock_guard<std::mutex> lk(mutex_);
    cfg_.auto_env_reverb = enabled;
    auto_env_reverb_enabled_atomic_.store(enabled, std::memory_order_release);
    MarkConfigDirtyLocked();

    if (!enabled && !aux_send_enabled_atomic_.load(std::memory_order_acquire)) {
        ClearAllAutoEnvSendsLocked();
    }
}

void EdmpEngine::SyncAutoEnvReverb(const CapturedEnvAuxState& env, std::uint64_t now_ms) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!initialized_) {
        return;
    }

    // Track live station/hangar AuxBus presence even if AutoEnvReverb is disabled so
    // OnFoot elevator transitions reliably promote to OnFootStation.
    bool has_station_aux = false;
    if (env.count > 0u && now_ms >= env.updated_ms && (now_ms - env.updated_ms) <= 3000u) {
        const std::uint32_t raw_cnt = std::min<std::uint32_t>(env.count, 4u);
        for (std::uint32_t i = 0u; i < raw_cnt; ++i) {
            if (IsStationEnvAuxBus(env.sends[i].aux_bus_id) &&
                std::isfinite(env.sends[i].gain) && env.sends[i].gain > 0.001f) {
                has_station_aux = true;
                break;
            }
        }
    }
    if (has_station_aux != station_env_aux_active_) {
        station_env_aux_active_ = has_station_aux;
        if (status_json_context_ == PlayerContext::OnFoot) {
            UpdateBusGainsLocked();
        }
    }

    if (!api_.SetGameObjectAuxSendValues ||
        aux_send_enabled_atomic_.load(std::memory_order_acquire)) {
        return;
    }

    const bool active =
        auto_env_reverb_enabled_atomic_.load(std::memory_order_acquire) &&
        HasReverbEligibleBusActiveLocked();
    const bool fresh =
        active && env.count > 0u && now_ms >= env.updated_ms && (now_ms - env.updated_ms) <= 3000u;

    if (!fresh) {
        ClearAllAutoEnvSendsLocked();
        return;
    }

    float env_scale = 1.0f;
    if (vacuum_depth_ > 0.001f) {
        env_scale *= (1.0f - 0.8f * std::clamp(vacuum_depth_, 0.0f, 1.0f));
    }
    if (helmet_on_) {
        env_scale *= 0.5f;
    }
    if (env_scale <= 0.001f) {
        ClearAllAutoEnvSendsLocked();
        return;
    }

    float dt_sec = 0.025f;
    if (auto_env_last_tick_ms_ > 0u && now_ms > auto_env_last_tick_ms_) {
        dt_sec = std::clamp(static_cast<float>(now_ms - auto_env_last_tick_ms_) * 0.001f, 0.010f,
                            0.200f);
    }
    auto_env_last_tick_ms_ = now_ms;

    // Normalize live environment AuxBus weights into [0..1] (sum <= 1.0) so each bus can
    // independently scale them by its own per-bus Reverberation setting.
    CapturedAuxSend targets[4]{};
    std::uint32_t target_count = 0u;
    const std::uint32_t raw_count = std::min<std::uint32_t>(env.count, 4u);
    for (std::uint32_t i = 0u; i < raw_count; ++i) {
        const std::uint32_t bus_id = env.sends[i].aux_bus_id;
        const float raw_gain = env.sends[i].gain;
        if (bus_id == 0u || !std::isfinite(raw_gain) || raw_gain <= 0.001f) {
            continue;
        }
        const float g = std::clamp(raw_gain, 0.0f, 1.0f);
        bool merged = false;
        for (std::uint32_t j = 0u; j < target_count; ++j) {
            if (targets[j].aux_bus_id == bus_id) {
                targets[j].gain = std::clamp(targets[j].gain + g, 0.0f, 1.0f);
                merged = true;
                break;
            }
        }
        if (!merged && target_count < 4u) {
            targets[target_count++] = CapturedAuxSend{bus_id, g};
        }
    }
    if (target_count == 0u) {
        ClearAllAutoEnvSendsLocked();
        return;
    }

    float raw_target_sum = 0.0f;
    for (std::uint32_t i = 0u; i < target_count; ++i) {
        raw_target_sum += targets[i].gain;
    }
    const float target_norm = (raw_target_sum > 1.0f) ? (1.0f / raw_target_sum) : 1.0f;
    for (std::uint32_t i = 0u; i < target_count; ++i) {
        targets[i].gain *= target_norm;
    }

    struct CrossfadeSlot {
        std::uint32_t bus_id = 0u;
        float current = 0.0f;
        float target = 0.0f;
        float next = 0.0f;
    };
    CrossfadeSlot slots[8]{};
    std::uint32_t slot_count = 0u;

    for (std::uint32_t i = 0u; i < auto_env_current_count_ && i < 4u; ++i) {
        if (auto_env_current_sends_[i].aux_bus_id != 0u) {
            slots[slot_count++] = CrossfadeSlot{auto_env_current_sends_[i].aux_bus_id,
                                                auto_env_current_sends_[i].gain, 0.0f, 0.0f};
        }
    }
    for (std::uint32_t i = 0u; i < target_count; ++i) {
        bool found = false;
        for (std::uint32_t j = 0u; j < slot_count; ++j) {
            if (slots[j].bus_id == targets[i].aux_bus_id) {
                slots[j].target = targets[i].gain;
                found = true;
                break;
            }
        }
        if (!found && slot_count < 8u) {
            slots[slot_count++] = CrossfadeSlot{targets[i].aux_bus_id, 0.0f, targets[i].gain, 0.0f};
        }
    }

    const float attack_step = 1.25f * dt_sec;
    const float release_step = 2.50f * dt_sec;

    CrossfadeSlot active_slots[8]{};
    std::uint32_t active_slot_count = 0u;
    for (std::uint32_t i = 0u; i < slot_count; ++i) {
        CrossfadeSlot& s = slots[i];
        const float diff = s.target - s.current;
        if (diff > 0.0f) {
            s.next = s.current + std::min(diff, attack_step);
        } else {
            s.next = s.current - std::min(-diff, release_step);
        }
        s.next = std::clamp(s.next, 0.0f, 1.0f);
        if (s.next >= 0.005f || s.target >= 0.005f) {
            active_slots[active_slot_count++] = s;
        }
    }

    auto slot_better = [](const CrossfadeSlot& a, const CrossfadeSlot& b) noexcept -> bool {
        if (a.next != b.next) {
            return a.next > b.next;
        }
        if (a.target != b.target) {
            return a.target > b.target;
        }
        return a.bus_id < b.bus_id;
    };
    const std::uint32_t bounded_count = std::min<std::uint32_t>(active_slot_count, 8u);
    for (std::uint32_t i = 1u; i < bounded_count; ++i) {
        const CrossfadeSlot key = active_slots[i];
        std::uint32_t j = i;
        while (j > 0u && slot_better(key, active_slots[j - 1u])) {
            active_slots[j] = active_slots[j - 1u];
            --j;
        }
        active_slots[j] = key;
    }

    const std::uint32_t next_count = std::min<std::uint32_t>(active_slot_count, 4u);
    float total_next = 0.0f;
    for (std::uint32_t i = 0u; i < next_count; ++i) {
        total_next += active_slots[i].next;
    }
    if (total_next > 1.0f && total_next > 1e-6f) {
        const float scale_cap = 1.0f / total_next;
        for (std::uint32_t i = 0u; i < next_count; ++i) {
            active_slots[i].next *= scale_cap;
        }
    }

    auto_env_current_count_ = next_count;
    for (std::uint32_t i = 0u; i < 4u; ++i) {
        if (i < next_count) {
            auto_env_current_sends_[i] =
                CapturedAuxSend{active_slots[i].bus_id, active_slots[i].next};
        } else {
            auto_env_current_sends_[i] = CapturedAuxSend{};
        }
    }

    if (next_count == 0u) {
        ClearAllAutoEnvSendsLocked();
        return;
    }

    const wwise::AkGameObjectID listener_id =
        bound_listener_id_atomic_.load(std::memory_order_acquire);

    auto apply_to_slot = [&](std::size_t slot, wwise::AkGameObjectID target_go, float bus_wet) {
        if (bus_wet <= 0.001f) {
            ClearBusAuxSendsLocked(slot);
            return;
        }

        auto find_applied_gain = [&](std::uint32_t bus_id, float& out_gain) noexcept -> bool {
            for (std::uint32_t j = 0u; j < bus_aux_applied_count_[slot] && j < 4u; ++j) {
                if (bus_aux_applied_sends_[slot][j].aux_bus_id == bus_id) {
                    out_gain = bus_aux_applied_sends_[slot][j].gain;
                    return true;
                }
            }
            return false;
        };

        bool should_apply = (next_count != bus_aux_applied_count_[slot]);
        if (!should_apply) {
            for (std::uint32_t i = 0u; i < next_count; ++i) {
                float prev_gain = 0.0f;
                if (!find_applied_gain(active_slots[i].bus_id, prev_gain)) {
                    should_apply = true;
                    break;
                }
                const float desired = active_slots[i].next * bus_wet;
                const float target = active_slots[i].target * bus_wet;
                const float delta = std::fabs(desired - prev_gain);
                const bool settled_change =
                    std::fabs(desired - target) < 1e-5f && delta >= 0.002f;
                if (delta >= 0.008f || settled_change) {
                    should_apply = true;
                    break;
                }
            }
        }
        if (!should_apply) {
            return;
        }

        wwise::AkAuxSendValue ak_sends[4]{};
        for (std::uint32_t i = 0u; i < next_count; ++i) {
            ak_sends[i].listenerID = listener_id;
            ak_sends[i].auxBusID = active_slots[i].bus_id;
            ak_sends[i].fControlValue = active_slots[i].next * bus_wet;
        }

        const wwise::AKRESULT res = api_.SetGameObjectAuxSendValues(target_go, ak_sends, next_count);
        if (res == wwise::AK_Success) {
            bus_aux_applied_count_[slot] = next_count;
            for (std::uint32_t i = 0u; i < 4u; ++i) {
                if (i < next_count) {
                    bus_aux_applied_sends_[slot][i] =
                        CapturedAuxSend{active_slots[i].bus_id, ak_sends[i].fControlValue};
                } else {
                    bus_aux_applied_sends_[slot][i] = CapturedAuxSend{};
                }
            }
        } else {
            ClearBusAuxSendsLocked(slot);
        }
    };

    if (cfg_.cockpit_game_object_id != 0u) {
        float max_rev = 0.0f;
        for (std::size_t s = 0u; s < kRoutingModeCount; ++s) {
            if (playing_ids_[s] != wwise::AK_INVALID_PLAYING_ID) {
                max_rev = std::max(max_rev, cfg_.bus_reverb[s]);
            }
        }
        apply_to_slot(0u, cfg_.cockpit_game_object_id, std::clamp(max_rev * env_scale, 0.0f, 1.0f));
    } else {
        for (std::size_t s = 0u; s < kRoutingModeCount; ++s) {
            if (playing_ids_[s] != wwise::AK_INVALID_PLAYING_ID) {
                const float bus_wet = std::clamp(cfg_.bus_reverb[s] * env_scale, 0.0f, 1.0f);
                apply_to_slot(s, GameObjectIdForSlot(s), bus_wet);
            } else if (bus_aux_applied_count_[s] > 0u) {
                ClearBusAuxSendsLocked(s);
            }
        }

        const float cockpit_wet_base =
            std::clamp(cfg_.bus_reverb[RoutingModeIndex(RoutingMode::Cockpit)] * env_scale, 0.0f,
                       1.0f);
        for (std::size_t k = 0u; k < spatial_voice_count_; ++k) {
            auto& sv = spatial_voices_[k];
            const float sp_wet =
                (sv.playing_id != wwise::AK_INVALID_PLAYING_ID && sv.spec.reverb_weight > 0.001f)
                    ? std::clamp(cockpit_wet_base * sv.spec.reverb_weight, 0.0f, 1.0f)
                    : 0.0f;
            if (sp_wet <= 0.001f) {
                ClearSpatialAuxSendsLocked(k);
                continue;
            }
            bool should_apply = (next_count != sv.aux_applied_count);
            if (!should_apply) {
                for (std::uint32_t i = 0u; i < next_count; ++i) {
                    float prev_gain = 0.0f;
                    bool found = false;
                    for (std::uint32_t j = 0u; j < sv.aux_applied_count && j < 4u; ++j) {
                        if (sv.aux_applied_sends[j].aux_bus_id == active_slots[i].bus_id) {
                            prev_gain = sv.aux_applied_sends[j].gain;
                            found = true;
                            break;
                        }
                    }
                    if (!found) {
                        should_apply = true;
                        break;
                    }
                    const float desired = active_slots[i].next * sp_wet;
                    const float target = active_slots[i].target * sp_wet;
                    const float delta = std::fabs(desired - prev_gain);
                    if (delta >= 0.008f ||
                        (std::fabs(desired - target) < 1e-5f && delta >= 0.002f)) {
                        should_apply = true;
                        break;
                    }
                }
            }
            if (!should_apply) {
                continue;
            }
            wwise::AkAuxSendValue ak_sends[4]{};
            for (std::uint32_t i = 0u; i < next_count; ++i) {
                ak_sends[i].listenerID = listener_id;
                ak_sends[i].auxBusID = active_slots[i].bus_id;
                ak_sends[i].fControlValue = active_slots[i].next * sp_wet;
            }
            if (api_.SetGameObjectAuxSendValues(sv.spec.game_obj, ak_sends, next_count) ==
                wwise::AK_Success) {
                sv.aux_applied_count = next_count;
                for (std::uint32_t i = 0u; i < 4u; ++i) {
                    sv.aux_applied_sends[i] =
                        (i < next_count)
                            ? CapturedAuxSend{active_slots[i].bus_id, ak_sends[i].fControlValue}
                            : CapturedAuxSend{};
                }
            } else {
                ClearSpatialAuxSendsLocked(k);
            }
        }
    }

    RefreshAutoEnvTelemetryLocked();
}

void EdmpEngine::SetDynamicEffects(bool vacuum_enabled, bool covas_ducking_enabled,
                                   float covas_ducking_gain) {
    std::lock_guard<std::mutex> lk(mutex_);
    const float clamped_gain =
        std::isfinite(covas_ducking_gain) ? std::clamp(covas_ducking_gain, 0.10f, 1.0f) : 0.45f;
    cfg_.vacuum_filter_enabled = vacuum_enabled;
    cfg_.covas_ducking_enabled = covas_ducking_enabled;
    cfg_.covas_ducking_gain = clamped_gain;
    vacuum_filter_enabled_atomic_.store(vacuum_enabled, std::memory_order_release);
    covas_ducking_enabled_atomic_.store(covas_ducking_enabled, std::memory_order_release);
    covas_ducking_gain_atomic_.store(clamped_gain, std::memory_order_release);
    MarkConfigDirtyLocked();
}

void EdmpEngine::SetSpatial3D(bool enabled, float offset_x, float offset_y, float offset_z) {
    std::lock_guard<std::mutex> lk(mutex_);
    cfg_.spatial_3d_enabled = enabled;
    cfg_.emitter_offset_x = std::isfinite(offset_x) ? std::clamp(offset_x, -50.0f, 50.0f) : 0.0f;
    cfg_.emitter_offset_y = std::isfinite(offset_y) ? std::clamp(offset_y, -50.0f, 50.0f) : 0.25f;
    cfg_.emitter_offset_z = std::isfinite(offset_z) ? std::clamp(offset_z, -50.0f, 50.0f) : 0.80f;
    spatial_3d_enabled_atomic_.store(cfg_.spatial_3d_enabled, std::memory_order_release);
    emitter_offset_x_atomic_.store(cfg_.emitter_offset_x, std::memory_order_release);
    emitter_offset_y_atomic_.store(cfg_.emitter_offset_y, std::memory_order_release);
    emitter_offset_z_atomic_.store(cfg_.emitter_offset_z, std::memory_order_release);
    MarkConfigDirtyLocked();
}

bool EdmpEngine::SetCockpitSpatialMode(CockpitSpatialMode mode) {
    std::lock_guard<std::mutex> lk(mutex_);
    const bool changed = (cfg_.cockpit_spatial_mode != mode);
    cfg_.cockpit_spatial_mode = mode;
    cockpit_spatial_mode_atomic_.store(static_cast<std::uint8_t>(mode), std::memory_order_release);
    if (changed) {
        MarkConfigDirtyLocked();
    }
    if (!initialized_) {
        return true;
    }
    const std::size_t cockpit_slot = RoutingModeIndex(RoutingMode::Cockpit);
    if (!cfg_.bus_enabled[cockpit_slot]) {
        return true;
    }
    if (!changed && active_spatial_mode_ == mode &&
        ((mode == CockpitSpatialMode::Off &&
          playing_ids_[cockpit_slot] != wwise::AK_INVALID_PLAYING_ID) ||
         (mode != CockpitSpatialMode::Off && spatial_voice_count_ > 0u))) {
        return true;
    }
    StopBusVoiceLocked(RoutingMode::Cockpit);
    if (!aux_send_enabled_atomic_.load(std::memory_order_acquire)) {
        ClearBusAuxSendsLocked(cockpit_slot);
    }
    const bool ok = StartBusVoiceLocked(RoutingMode::Cockpit);
    UpdateBusGainsLocked();
    SyncSummaryAtomicsLocked();
    return ok;
}

void EdmpEngine::SetCockpitShipClass(ShipClassSetting setting) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (cfg_.cockpit_ship_class == setting) {
        return;
    }
    cfg_.cockpit_ship_class = setting;
    cockpit_ship_class_setting_atomic_.store(static_cast<std::uint8_t>(setting),
                                             std::memory_order_release);
    const ShipClass eff = ResolveEffectiveShipClass(cfg_.cockpit_ship_class, detected_ship_class_);
    effective_ship_class_atomic_.store(static_cast<std::uint8_t>(eff), std::memory_order_release);
    for (std::size_t k = 0u; k < spatial_voice_count_; ++k) {
        spatial_voices_[k].has_last_pos = false;
    }
    MarkConfigDirtyLocked();
}

void EdmpEngine::SyncShipName(std::string_view ship_name) {
    if (ship_name.empty()) {
        return;
    }
    std::lock_guard<std::mutex> lk(mutex_);
    if (detected_ship_name_ == ship_name) {
        return;
    }
    detected_ship_name_.assign(ship_name.data(), ship_name.size());
    const ShipClass prev_eff =
        ResolveEffectiveShipClass(cfg_.cockpit_ship_class, detected_ship_class_);
    detected_ship_class_ = ClassifyEliteShip(ship_name);
    const ShipClass next_eff =
        ResolveEffectiveShipClass(cfg_.cockpit_ship_class, detected_ship_class_);
    effective_ship_class_atomic_.store(static_cast<std::uint8_t>(next_eff),
                                       std::memory_order_release);
    if (next_eff != prev_eff) {
        for (std::size_t k = 0u; k < spatial_voice_count_; ++k) {
            spatial_voices_[k].has_last_pos = false;
        }
        std::ostringstream oss;
        oss << "EdmpEngine: Journal ship='" << detected_ship_name_
            << "' -> ShipClass=" << ShipClassToString(next_eff);
        WwiseRecon::LogLine(oss.str());
    }
}

void EdmpEngine::SyncGameAudioContext(const CapturedGameAudioContext& ctx, std::uint64_t now_ms) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!initialized_) {
        return;
    }

    float vacuum_depth = 0.0f;
    if (ctx.saw_pressurized_atmosphere && ctx.has_atmosphere_rtpc &&
        std::isfinite(ctx.cockpit_atmosphere_rtpc)) {
        // Elite Dangerous sets global inside_vacuum=1 at 60 FPS while the ship is in space even
        // when the canopy is intact (cockpit_atmosphere=1 / "pressurised" 0x3ef470c8). Once
        // cockpit_atmosphere is observed, drive the canopy-breach LPF strictly from atmosphere loss.
        vacuum_depth = std::clamp(1.0f - ctx.cockpit_atmosphere_rtpc, 0.0f, 1.0f);
    } else {
        vacuum_depth = ctx.vacuum_state_active ? 1.0f : 0.0f;
        if (ctx.has_vacuum_rtpc && std::isfinite(ctx.vacuum_rtpc)) {
            vacuum_depth = std::max(vacuum_depth, std::clamp(ctx.vacuum_rtpc, 0.0f, 1.0f));
        }
    }

    const PlayerContext eff_ctx = EffectivePlayerContextLocked();
    const bool dry_bypass = (cfg_.auto_context_transitions && eff_ctx == PlayerContext::MainMenu) ||
                            !HasSpatialReverbBusActiveLocked();
    const float effective_vac = (!dry_bypass && cfg_.vacuum_filter_enabled) ? vacuum_depth : 0.0f;
    const bool covas_duck_active =
        !dry_bypass && cfg_.covas_ducking_enabled && ctx.last_voice_activity_ms > 0u &&
        now_ms >= ctx.last_voice_activity_ms &&
        (now_ms - ctx.last_voice_activity_ms) <= cfg_.covas_ducking_hold_ms;

    float cutoff_hz = 20000.0f;
    if (effective_vac > 0.001f) {
        cutoff_hz = std::clamp(20000.0f * std::pow(450.0f / 20000.0f, effective_vac), 450.0f,
                               20000.0f);
    }

    float duck_gain = 1.0f;
    if (effective_vac > 0.001f) {
        duck_gain *= (1.0f - 0.35f * effective_vac);
    }
    if (covas_duck_active) {
        duck_gain *= std::clamp(cfg_.covas_ducking_gain, 0.10f, 1.0f);
    }
    duck_gain = std::clamp(duck_gain, 0.05f, 1.0f);

    const bool prev_helmet = helmet_on_;
    vacuum_depth_ = effective_vac;
    helmet_on_ = ctx.helmet_on;
    active_vacuum_depth_atomic_.store(effective_vac, std::memory_order_release);
    active_duck_gain_atomic_.store(duck_gain, std::memory_order_release);
    active_lpf_cutoff_hz_atomic_.store(cutoff_hz, std::memory_order_release);
    helmet_on_atomic_.store(ctx.helmet_on, std::memory_order_release);

    if (prev_helmet != helmet_on_ && status_json_context_ == PlayerContext::MainMenu) {
        UpdateBusGainsLocked();
    }

    auto& shared = GetGlobalAudioState();
    shared.target_lpf_cutoff_hz.store(cutoff_hz, std::memory_order_relaxed);
    shared.target_duck_gain.store(duck_gain, std::memory_order_relaxed);
}

void EdmpEngine::SyncCockpitSpatialPositionsLocked(
    const CapturedListenerTransformState& listener_tf,
    const std::vector<ShipFrameCandidate>& candidates) {
    if (!initialized_ || !api_.SetPosition || !listener_tf.valid || spatial_voice_count_ == 0u ||
        active_spatial_mode_ == CockpitSpatialMode::Off || cfg_.cockpit_game_object_id != 0u) {
        return;
    }
    UpdateCockpitFrameAnchor(cockpit_anchor_, listener_tf.transform, candidates);
    cockpit_anchor_kind_atomic_.store(static_cast<std::uint8_t>(cockpit_anchor_.kind),
                                      std::memory_order_release);
    cockpit_anchor_go_atomic_.store(cockpit_anchor_.locked_anchor_go, std::memory_order_release);
    if (!cockpit_anchor_.valid) {
        return;
    }

    const ShipClass eff_ship = ResolveEffectiveShipClass(cfg_.cockpit_ship_class, detected_ship_class_);
    std::array<CockpitSpeakerSpec, kMaxSpatialCockpitSpeakers> layout{};
    const std::size_t layout_count = FillCockpitSpatialLayout(active_spatial_mode_, eff_ship, layout);
    const std::size_t n = std::min(spatial_voice_count_, layout_count);
    for (std::size_t k = 0u; k < n; ++k) {
        auto& sv = spatial_voices_[k];
        // Never call SetPosition on 2D Mono LFE subwoofer.
        if (!layout[k].is_spatial_3d || sv.playing_id == wwise::AK_INVALID_PLAYING_ID) {
            continue;
        }
        const wwise::AkTransform world_tf =
            ComputeSpeakerWorldTransform(cockpit_anchor_.basis, layout[k]);
        if (sv.has_last_pos && TransformApproxEqual(sv.last_pos, world_tf, 0.01f)) {
            continue;
        }
        if (api_.SetPosition(layout[k].game_obj, world_tf) == wwise::AK_Success) {
            sv.last_pos = world_tf;
            sv.has_last_pos = true;
        }
    }
}

void EdmpEngine::SyncCockpitSpatialPositions(const CapturedListenerTransformState& listener_tf,
                                             const std::vector<ShipFrameCandidate>& candidates) {
    std::lock_guard<std::mutex> lk(mutex_);
    SyncCockpitSpatialPositionsLocked(listener_tf, candidates);
}

void EdmpEngine::SyncListenerPosition(const CapturedListenerTransformState& listener_tf) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!initialized_ || !api_.SetPosition || !listener_tf.valid ||
        cfg_.cockpit_game_object_id != 0u) {
        return;
    }

    if (spatial_voice_count_ > 0u) {
        auto candidates = WwiseRecon::GetShipFrameCandidates(WwiseRecon::NowMonotonicMs(), 8u);
        if (cockpit_anchor_.locked_anchor_go != wwise::AK_INVALID_GAME_OBJECT) {
            bool already_present = false;
            for (const auto& c : candidates) {
                if (c.game_obj == cockpit_anchor_.locked_anchor_go) {
                    already_present = true;
                    break;
                }
            }
            if (!already_present) {
                ShipFrameCandidate locked_cand{};
                if (WwiseRecon::TryGetShipFrameCandidate(cockpit_anchor_.locked_anchor_go,
                                                         locked_cand)) {
                    candidates.push_back(locked_cand);
                }
            }
        }
        SyncCockpitSpatialPositionsLocked(listener_tf, candidates);
        bool any_base_bus_active = false;
        for (std::size_t s = 0u; s < kRoutingModeCount; ++s) {
            if (playing_ids_[s] != wwise::AK_INVALID_PLAYING_ID) {
                any_base_bus_active = true;
                break;
            }
        }
        if (!any_base_bus_active) {
            return;
        }
    }

    auto apply_pos_to_active = [&](const wwise::AkTransform& tf) -> bool {
        bool ok = false;
        bool any_active = false;
        for (std::size_t s = 0u; s < kRoutingModeCount; ++s) {
            if (playing_ids_[s] != wwise::AK_INVALID_PLAYING_ID) {
                any_active = true;
                if (api_.SetPosition(GameObjectIdForSlot(s), tf) == wwise::AK_Success) {
                    ok = true;
                }
            }
        }
        if (!any_active) {
            ok = (api_.SetPosition(kEdmpGameObjectId, tf) == wwise::AK_Success);
        }
        return ok;
    };

    const bool want_3d = cfg_.spatial_3d_enabled && HasSpatialReverbBusActiveLocked();
    if (!want_3d) {
        if (cfg_.bus_enabled[0]) {
            if (last_applied_3d_) {
                if (apply_pos_to_active(listener_tf.transform)) {
                    last_applied_pos_ = listener_tf.transform;
                    has_last_applied_pos_ = true;
                }
                last_applied_3d_ = false;
            }
            return;
        }
        if (has_last_applied_pos_ && !last_applied_3d_ &&
            TransformApproxEqual(last_applied_pos_, listener_tf.transform, 0.05f)) {
            return;
        }
        if (apply_pos_to_active(listener_tf.transform)) {
            last_applied_pos_ = listener_tf.transform;
            has_last_applied_pos_ = true;
            last_applied_3d_ = false;
        }
        return;
    }

    const wwise::AkTransform next = ComputeListenerRelativeTransform(
        listener_tf.transform, cfg_.emitter_offset_x, cfg_.emitter_offset_y,
        cfg_.emitter_offset_z);
    if (has_last_applied_pos_ && last_applied_3d_ &&
        TransformApproxEqual(last_applied_pos_, next, 0.01f)) {
        return;
    }
    if (apply_pos_to_active(next)) {
        last_applied_pos_ = next;
        has_last_applied_pos_ = true;
        last_applied_3d_ = true;
    }
}

Config EdmpEngine::ExportRuntimeConfig() const {
    std::lock_guard<std::mutex> lk(mutex_);
    Config out = cfg_;
    out.volume = std::clamp(GetGlobalAudioState().volume.load(std::memory_order_relaxed), 0.0f,
                            1.0f);
    out.routing_mode = active_mode_;
    return out;
}

bool EdmpEngine::ConsumePendingConfigSave(std::uint64_t now_ms, std::uint64_t debounce_ms,
                                          Config& out_cfg) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!config_dirty_) {
        return false;
    }
    if (debounce_ms > 0u) {
        if (!config_dirty_has_anchor_) {
            config_dirty_has_anchor_ = true;
            config_dirty_anchor_ms_ = now_ms;
            return false;
        }
        if (now_ms < config_dirty_anchor_ms_ || (now_ms - config_dirty_anchor_ms_) < debounce_ms) {
            return false;
        }
    }
    config_dirty_ = false;
    config_dirty_has_anchor_ = false;
    out_cfg = cfg_;
    out_cfg.volume =
        std::clamp(GetGlobalAudioState().volume.load(std::memory_order_relaxed), 0.0f, 1.0f);
    out_cfg.routing_mode = active_mode_;
    return true;
}

void EdmpEngine::Shutdown() {
    const std::uint64_t shutdown_ms = WwiseRecon::NowMonotonicMs();
    WwiseRecon::Hijack().SetEnabled(false, shutdown_ms);
    WwiseRecon::Hijack().DisableAll(/*immediate=*/true, shutdown_ms);
    WwiseRecon::Hijack().SetDispatch(HijackOrigDispatch{});
    if (WwiseRecon::Auditor().HasActiveOverrides()) {
        WwiseRecon::Auditor().ResetAll();
    }
    last_overlay_visible_ms_.store(0u, std::memory_order_release);
    last_ship_frame_dump_ms_.store(0u, std::memory_order_release);
    std::lock_guard<std::mutex> lk(mutex_);
    if (!initialized_) {
        return;
    }
    StopCurrentPlaybackLocked();
    for (std::size_t i = 0u; i < kEdmpHijackShadowPoolSize; ++i) {
        if (hijack_slot_banks_[i] != wwise::AK_INVALID_BANK_ID) {
            (void)UnloadRoutingBankLocked(hijack_slot_banks_[i]);
            hijack_slot_banks_[i] = wwise::AK_INVALID_BANK_ID;
        }
    }
    if (api_.UnloadBankById) {
        for (auto it = extra_loaded_banks_.rbegin(); it != extra_loaded_banks_.rend(); ++it) {
            if (*it != wwise::AK_INVALID_BANK_ID) {
                api_.UnloadBankById(*it, nullptr);
            }
        }
    }
    extra_loaded_banks_.clear();
    if (api_.UnregisterGameObj) {
        for (std::size_t i = 0u; i < kEdmpHijackShadowPoolSize; ++i) {
            if (hijack_game_obj_registered_[i]) {
                api_.UnregisterGameObj(HijackShadowGoForSlot(i));
                hijack_game_obj_registered_[i] = false;
            }
        }
        for (std::size_t i = 0u; i < kTotalCockpitSpatialGameObjects; ++i) {
            if (spatial_game_obj_registered_[i]) {
                api_.UnregisterGameObj(kAllCockpitSpatialGameObjects[i]);
                spatial_game_obj_registered_[i] = false;
            }
        }
        for (std::size_t i = 0u; i < kRoutingModeCount; ++i) {
            if (bus_game_obj_registered_[i]) {
                api_.UnregisterGameObj(GameObjectIdForSlot(i));
                bus_game_obj_registered_[i] = false;
            }
        }
    }

    auto& shared = GetGlobalAudioState();
    shared.ipc_volume_controlled.store(false, std::memory_order_release);
    shared.ring_header.store(nullptr, std::memory_order_release);
    shared.ring_samples.store(nullptr, std::memory_order_release);
    // Drain any in-flight Wwise audio-thread Execute() reader before unmapping shared memory.
    const auto drain_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
    while (shared.active_ring_readers.load(std::memory_order_acquire) > 0u &&
           std::chrono::steady_clock::now() < drain_deadline) {
        std::this_thread::yield();
    }

    if (game_music_muted_ && api_.MuteBackgroundMusic) {
        api_.MuteBackgroundMusic(false);
    }
    game_music_muted_ = false;
    game_music_muted_atomic_.store(false, std::memory_order_release);
    pending_bus_start_ = false;
    pending_bus_start_atomic_.store(false, std::memory_order_release);
    station_env_aux_active_ = false;

    initialized_ = false;
    plugin_registered_ = false;
    bank_generation_ = 0u;
    initialized_atomic_.store(false, std::memory_order_release);
    listener_bound_atomic_.store(false, std::memory_order_release);
    bound_listener_id_atomic_.store(wwise::AK_INVALID_GAME_OBJECT, std::memory_order_release);
    aux_send_enabled_atomic_.store(false, std::memory_order_release);
    ResetAutoEnvStateLocked();
    vacuum_depth_ = 0.0f;
    helmet_on_ = false;
    status_json_context_ = PlayerContext::MainMenu;
    player_context_atomic_.store(static_cast<std::uint8_t>(PlayerContext::MainMenu),
                                 std::memory_order_release);
    last_applied_3d_ = false;
    has_last_applied_pos_ = false;
    config_dirty_ = false;
    config_dirty_has_anchor_ = false;
    active_vacuum_depth_atomic_.store(0.0f, std::memory_order_release);
    active_duck_gain_atomic_.store(1.0f, std::memory_order_release);
    active_lpf_cutoff_hz_atomic_.store(20000.0f, std::memory_order_release);
    helmet_on_atomic_.store(false, std::memory_order_release);
    cockpit_anchor_ = CockpitFrameAnchorState{};
    detected_ship_class_ = ShipClass::Medium;
    detected_ship_name_.clear();
    active_cockpit_spatial_mode_atomic_.store(static_cast<std::uint8_t>(CockpitSpatialMode::Off),
                                              std::memory_order_release);
    cockpit_anchor_kind_atomic_.store(static_cast<std::uint8_t>(CockpitAnchorKind::None),
                                      std::memory_order_release);
    cockpit_anchor_go_atomic_.store(wwise::AK_INVALID_GAME_OBJECT, std::memory_order_release);
    spatial_voice_count_atomic_.store(0u, std::memory_order_release);
    hijack_enabled_atomic_.store(false, std::memory_order_release);
    hijack_active_count_atomic_.store(0u, std::memory_order_release);
    hijack_first_orig_go_atomic_.store(wwise::AK_INVALID_GAME_OBJECT, std::memory_order_release);
    hijack_first_shadow_go_atomic_.store(wwise::AK_INVALID_GAME_OBJECT, std::memory_order_release);
    shared.bus_target_gain[AudioEngineSharedState::kHijackBusSlot].store(
        1.0f, std::memory_order_relaxed);
    shared.target_duck_gain.store(1.0f, std::memory_order_relaxed);
    shared.target_lpf_cutoff_hz.store(20000.0f, std::memory_order_relaxed);
    for (std::size_t i = 0u; i < kRoutingModeCount; ++i) {
        shared.bus_target_gain[i].store(1.0f, std::memory_order_relaxed);
        bus_effective_gain_atomic_[i].store(0.0f, std::memory_order_release);
    }
    {
        std::lock_guard<std::mutex> vlk(volume_sync_mutex_);
        last_remote_volume_.reset();
        last_local_volume_edit_ms_ = 0u;
    }
}

void EdmpEngine::SetVolume(float volume) {
    const float clamped = std::isfinite(volume) ? std::clamp(volume, 0.0f, 1.0f) : 0.0f;
    GetGlobalAudioState().volume.store(clamped, std::memory_order_release);
}

void EdmpEngine::SetIpcVolumeControlled(bool controlled) noexcept {
    GetGlobalAudioState().ipc_volume_controlled.store(controlled, std::memory_order_release);
}

void EdmpEngine::SetVolumeLocal(float volume, std::uint64_t now_ms) {
    const float clamped = std::isfinite(volume) ? std::clamp(volume, 0.0f, 1.0f) : 0.0f;
    {
        std::lock_guard<std::mutex> vlk(volume_sync_mutex_);
        last_local_volume_edit_ms_ = now_ms;
    }
    SetVolume(clamped);
    std::lock_guard<std::mutex> lk(mutex_);
    cfg_.volume = clamped;
    MarkConfigDirtyLocked();
}

bool EdmpEngine::SyncRemoteVolume(float remote_volume, std::uint64_t now_ms) {
    if (!std::isfinite(remote_volume)) {
        return false;
    }
    const float clamped = std::clamp(remote_volume, 0.0f, 1.0f);
    std::lock_guard<std::mutex> vlk(volume_sync_mutex_);
    if (!last_remote_volume_.has_value()) {
        last_remote_volume_ = clamped;
        SetVolume(clamped);
        return true;
    }
    if (std::fabs(clamped - *last_remote_volume_) < 0.0005f) {
        return false;
    }
    last_remote_volume_ = clamped;
    if (last_local_volume_edit_ms_ > 0u && now_ms >= last_local_volume_edit_ms_ &&
        (now_ms - last_local_volume_edit_ms_) < 300u) {
        return false;
    }
    SetVolume(clamped);
    return true;
}

void EdmpEngine::ResetRemoteVolumeSync() {
    std::lock_guard<std::mutex> vlk(volume_sync_mutex_);
    last_remote_volume_.reset();
}

void EdmpEngine::SetMuted(bool muted) {
    GetGlobalAudioState().muted.store(muted, std::memory_order_release);
}

void EdmpEngine::SetDebugTestTone(bool enabled) {
    GetGlobalAudioState().debug_test_tone.store(enabled, std::memory_order_release);
}

void EdmpEngine::UpdateClockTick(std::uint64_t now_ms) noexcept {
    GetGlobalAudioState().current_time_ms.store(now_ms, std::memory_order_relaxed);
    const std::uint64_t monotonic_ms = WwiseRecon::NowMonotonicMs();
    const std::uint64_t last_vis = last_overlay_visible_ms_.load(std::memory_order_acquire);
    const bool overlay_visible =
        (last_vis > 0u) && (monotonic_ms >= last_vis) && ((monotonic_ms - last_vis) <= 1000u);
    try {
        WwiseRecon::Auditor().TickWatchdog(monotonic_ms, overlay_visible);
        WwiseRecon::Hijack().Tick(monotonic_ms);
        if (recon_enabled_atomic_.load(std::memory_order_acquire) &&
            static_cast<PlayerContext>(player_context_atomic_.load(std::memory_order_acquire)) ==
                PlayerContext::InShip) {
            const std::uint64_t last_dump =
                last_ship_frame_dump_ms_.load(std::memory_order_acquire);
            if (last_dump == 0u ||
                (monotonic_ms >= last_dump && (monotonic_ms - last_dump) >= 10000u)) {
                if (!WwiseRecon::GetShipFrameCandidates(monotonic_ms, 1u).empty()) {
                    last_ship_frame_dump_ms_.store(monotonic_ms, std::memory_order_release);
                    (void)WwiseRecon::DumpShipFrameCandidates(monotonic_ms);
                }
            }
        }
    } catch (...) {
    }
}

void EdmpEngine::SwapAudioRing(IAudioSource* new_source) noexcept {
    auto& shared = GetGlobalAudioState();
    shared.ring_header.store(nullptr, std::memory_order_release);
    shared.ring_samples.store(nullptr, std::memory_order_release);
    const auto drain_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
    while (shared.active_ring_readers.load(std::memory_order_acquire) > 0u &&
           std::chrono::steady_clock::now() < drain_deadline) {
        std::this_thread::yield();
    }
    if (new_source && new_source->IsOpen()) {
        const auto view = new_source->View();
        shared.ring_samples.store(view.Samples(), std::memory_order_release);
        shared.ring_header.store(view.Header(), std::memory_order_release);
    }
}

void EdmpEngine::SetActiveProvider(std::string_view provider_id) {
    if (provider_id.empty()) {
        return;
    }
    std::lock_guard<std::mutex> lk(mutex_);
    if (cfg_.active_provider != provider_id) {
        cfg_.active_provider.assign(provider_id.data(), provider_id.size());
        MarkConfigDirtyLocked();
    }
}

void EdmpEngine::SetOverlayHotkey(std::uint32_t vk) {
    const std::uint32_t sanitized = SanitizeOverlayHotkey(vk);
    std::lock_guard<std::mutex> lk(mutex_);
    if (cfg_.overlay_hotkey != sanitized) {
        cfg_.overlay_hotkey = sanitized;
        overlay_hotkey_atomic_.store(sanitized, std::memory_order_release);
        MarkConfigDirtyLocked();
    }
}

void EdmpEngine::SetUiTheme(UiTheme theme) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (cfg_.ui_theme != theme) {
        cfg_.ui_theme = theme;
        ui_theme_atomic_.store(static_cast<std::uint8_t>(theme), std::memory_order_release);
        MarkConfigDirtyLocked();
    }
}

void EdmpEngine::NotifyOverlayVisible(std::uint64_t monotonic_ms) noexcept {
    last_overlay_visible_ms_.store(monotonic_ms, std::memory_order_release);
}

AuditorUiSnapshot EdmpEngine::GetAuditorSnapshot(AuditorFilterMode filter,
                                                 std::size_t max_items) const {
    return WwiseRecon::Auditor().BuildUiSnapshot(WwiseRecon::NowMonotonicMs(), filter, max_items);
}

bool EdmpEngine::AuditorToggleSolo(wwise::AkGameObjectID target_go) {
    return WwiseRecon::Auditor().ToggleSolo(target_go, WwiseRecon::NowMonotonicMs());
}

bool EdmpEngine::AuditorToggleMute(wwise::AkGameObjectID target_go) {
    return WwiseRecon::Auditor().ToggleMute(target_go, WwiseRecon::NowMonotonicMs());
}

bool EdmpEngine::AuditorBringToListener(wwise::AkGameObjectID target_go) {
    return WwiseRecon::Auditor().BringToListener(target_go, WwiseRecon::NowMonotonicMs());
}

bool EdmpEngine::AuditorPing(wwise::AkGameObjectID target_go, wwise::AkUniqueID event_id) {
    return WwiseRecon::Auditor().Ping(target_go, event_id, WwiseRecon::NowMonotonicMs());
}

wwise::AkPlayingID EdmpEngine::StartHijackShadowVoice(wwise::AkGameObjectID shadow_go,
                                                      std::size_t slot_index,
                                                      const HijackRule& rule) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!initialized_ || slot_index >= kEdmpHijackShadowPoolSize) {
        return wwise::AK_INVALID_PLAYING_ID;
    }
    const std::uint32_t bank_ver = EffectiveBankVersionLocked();
    if (bank_ver == 0u) {
        return wwise::AK_INVALID_PLAYING_ID;
    }
    if (api_.RegisterGameObjAnsi && !hijack_game_obj_registered_[slot_index]) {
        return wwise::AK_INVALID_PLAYING_ID;
    }

    std::uint32_t bus_id = ResolveBusIdForMode(RoutingMode::StationPa);
    if (bus_id == 0u) {
        bus_id = ResolveBusIdForMode(RoutingMode::Cockpit);
    }
    if (bus_id == 0u) {
        bus_id = ResolveBusIdForMode(RoutingMode::Music);
    }
    if (bus_id == 0u) {
        return wwise::AK_INVALID_PLAYING_ID;
    }

    if (hijack_slot_banks_[slot_index] != wwise::AK_INVALID_BANK_ID) {
        (void)UnloadRoutingBankLocked(hijack_slot_banks_[slot_index]);
        hijack_slot_banks_[slot_index] = wwise::AK_INVALID_BANK_ID;
    }

    const float max_dist = std::isfinite(rule.max_distance_m)
                               ? std::clamp(rule.max_distance_m, 2.0f, 500.0f)
                               : 32.0f;
    const float knee_dist = std::min(1.5f, max_dist * 0.25f);
    AttenuationParams atten{};
    atten.volume_dry.scaling = 2u;
    atten.volume_dry.points = {
        {0.0f, 0.0f, wwise::AkCurveInterpolation_Linear},
        {knee_dist, 0.0f, wwise::AkCurveInterpolation_Log1},
        {max_dist, -1.0f, wwise::AkCurveInterpolation_Linear},
    };
    atten.lpf.scaling = 0u;
    atten.lpf.points = {
        {0.0f, 0.0f, wwise::AkCurveInterpolation_Linear},
        {max_dist * 0.4f, 0.0f, wwise::AkCurveInterpolation_Linear},
        {max_dist, 45.0f, wwise::AkCurveInterpolation_Linear},
    };
    atten.spread.scaling = 0u;
    atten.spread.points = {
        {0.0f, 50.0f, wwise::AkCurveInterpolation_Linear},
        {std::min(4.0f, max_dist * 0.25f), 15.0f, wwise::AkCurveInterpolation_Linear},
        {max_dist, 0.0f, wwise::AkCurveInterpolation_Linear},
    };

    BankBuildParams params{};
    params.bank_generator_version = bank_ver;
    params.override_bus_id = bus_id;
    params.enable_game_aux_sends = true;
    params.param_bus_slot = static_cast<std::uint32_t>(AudioEngineSharedState::kHijackBusSlot);
    params.channel_mode = VoiceChannelMode::MonoSum;
    params.spatial_3d = true;
    params.spatial_orientation = true;
    params.enable_attenuation = true;
    params.attenuation_id = WwiseFnv1_32("EDMP_Hijack_Atten");
    params.attenuation = std::move(atten);

    const std::uint32_t gen = ++bank_generation_;
    const std::uint32_t salt = gen * 0x9E3779B1u;
    params.bank_id ^= salt;
    params.fx_custom_id ^= salt;
    params.sound_id ^= salt;
    params.play_action_id ^= salt;
    params.stop_action_id ^= salt;
    params.play_event_id ^= salt;
    params.stop_event_id ^= salt;
    params.attenuation_id ^= salt;

    const WwiseTrampolines tr = WwiseRecon::GetOriginalTrampolines();
    const WwiseApi::FnLoadBankMemoryCopy load_fn =
        tr.LoadBankMemoryCopy ? tr.LoadBankMemoryCopy : api_.LoadBankMemoryCopy;
    const WwiseApi::FnPostEventById post_fn =
        tr.PostEventById ? tr.PostEventById : api_.PostEventById;
    if (!load_fn || !post_fn) {
        return wwise::AK_INVALID_PLAYING_ID;
    }

    const std::vector<std::uint8_t> bank_3d = BuildRoutingSoundBank(params);
    if (bank_3d.empty()) {
        return wwise::AK_INVALID_PLAYING_ID;
    }

    wwise::AkBankID out_bank_id = wwise::AK_INVALID_BANK_ID;
    const wwise::AKRESULT res_3d =
        load_fn(bank_3d.data(), static_cast<wwise::AkUInt32>(bank_3d.size()), out_bank_id);
    if (res_3d != wwise::AK_Success) {
        std::ostringstream oss;
        oss << "EdmpEngine: hijack 3D bank load failed (bankId=0x" << std::hex << params.bank_id
            << " res=" << std::dec << static_cast<int>(res_3d) << ") -> fail-open";
        WwiseRecon::LogLine(oss.str());
        return wwise::AK_INVALID_PLAYING_ID;
    }
    const wwise::AkBankID loaded_bank_id =
        (out_bank_id != wwise::AK_INVALID_BANK_ID) ? out_bank_id : params.bank_id;
    if (loaded_bank_id != wwise::AK_INVALID_BANK_ID) {
        extra_loaded_banks_.push_back(loaded_bank_id);
    }

    const wwise::AkPlayingID pid =
        post_fn(params.play_event_id, shadow_go, 0u, nullptr, nullptr, 0u, nullptr,
                wwise::AK_INVALID_PLAYING_ID);
    if (pid == wwise::AK_INVALID_PLAYING_ID) {
        (void)UnloadRoutingBankLocked(loaded_bank_id);
        return wwise::AK_INVALID_PLAYING_ID;
    }

    hijack_slot_banks_[slot_index] = loaded_bank_id;
    return pid;
}

void EdmpEngine::OnHijackShadowStopped(wwise::AkGameObjectID, std::size_t slot_index, bool) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (slot_index < kEdmpHijackShadowPoolSize &&
        hijack_slot_banks_[slot_index] != wwise::AK_INVALID_BANK_ID) {
        (void)UnloadRoutingBankLocked(hijack_slot_banks_[slot_index]);
        hijack_slot_banks_[slot_index] = wwise::AK_INVALID_BANK_ID;
    }
}

void EdmpEngine::OnHijackActiveChanged() {
    const auto active = WwiseRecon::Hijack().SnapshotActive();
    hijack_active_count_atomic_.store(static_cast<std::uint32_t>(active.size()),
                                      std::memory_order_release);
    if (!active.empty()) {
        hijack_first_orig_go_atomic_.store(active[0].orig_go, std::memory_order_release);
        hijack_first_shadow_go_atomic_.store(active[0].shadow_go, std::memory_order_release);
    } else {
        hijack_first_orig_go_atomic_.store(wwise::AK_INVALID_GAME_OBJECT,
                                           std::memory_order_release);
        hijack_first_shadow_go_atomic_.store(wwise::AK_INVALID_GAME_OBJECT,
                                             std::memory_order_release);
    }

    std::lock_guard<std::mutex> lk(mutex_);
    if (initialized_) {
        UpdateBusGainsLocked();
    }
}

void EdmpEngine::SetHijackEnabled(bool enabled) {
    {
        std::lock_guard<std::mutex> lk(mutex_);
        cfg_.hijack_enabled = enabled;
        hijack_enabled_atomic_.store(enabled, std::memory_order_release);
        MarkConfigDirtyLocked();
    }
    WwiseRecon::Hijack().SetEnabled(enabled, WwiseRecon::NowMonotonicMs());
}

bool EdmpEngine::AuditorToggleHijack(wwise::AkGameObjectID target_go,
                                     wwise::AkUniqueID event_id) {
    const std::uint64_t now_ms = WwiseRecon::NowMonotonicMs();
    if (WwiseRecon::Hijack().IsHijacked(target_go)) {
        return WwiseRecon::Hijack().ManualRelease(target_go, now_ms);
    }
    return WwiseRecon::Hijack().ManualHijack(target_go, event_id, now_ms);
}

bool EdmpEngine::IsEmitterHijacked(wwise::AkGameObjectID target_go) const {
    return WwiseRecon::Hijack().IsHijacked(target_go);
}

void EdmpEngine::AuditorResetAll() {
    WwiseRecon::Auditor().ResetAll();
    WwiseRecon::Hijack().DisableAll(/*immediate=*/false, WwiseRecon::NowMonotonicMs());
}

std::size_t EdmpEngine::AuditorDumpSnapshot(const char* tag) {
    const std::uint64_t now_ms = WwiseRecon::NowMonotonicMs();
    const auto ctx =
        static_cast<PlayerContext>(player_context_atomic_.load(std::memory_order_acquire));
    const std::size_t n =
        WwiseRecon::Auditor().DumpSpatialSnapshotToLog(tag, PlayerContextToString(ctx), now_ms);
    (void)WwiseRecon::DumpShipFrameCandidates(now_ms);
    return n;
}

void EdmpEngine::AuditorArmBkhd135Dump() { WwiseRecon::ArmBkhd135SchemaCapture(1u); }

TelemetrySnapshot EdmpEngine::GetTelemetrySnapshot(bool ipc_connected) const noexcept {
    TelemetrySnapshot snap{};
    snap.initialized = initialized_atomic_.load(std::memory_order_acquire);
    snap.ipc_connected = ipc_connected;
    snap.routing_mode =
        static_cast<RoutingMode>(active_mode_atomic_.load(std::memory_order_acquire));
    snap.auto_context_transitions =
        auto_context_transitions_atomic_.load(std::memory_order_acquire);
    snap.game_music_muted = game_music_muted_atomic_.load(std::memory_order_acquire);
    snap.player_context =
        static_cast<PlayerContext>(player_context_atomic_.load(std::memory_order_acquire));
    snap.active_bus_count = active_bus_count_atomic_.load(std::memory_order_acquire);
    for (std::size_t i = 0u; i < kRoutingModeCount; ++i) {
        snap.bus_enabled[i] = bus_enabled_atomic_[i].load(std::memory_order_acquire);
        snap.bus_volume[i] = bus_volume_atomic_[i].load(std::memory_order_acquire);
        snap.bus_reverb[i] = bus_reverb_atomic_[i].load(std::memory_order_acquire);
        snap.bus_effective_gain[i] = bus_effective_gain_atomic_[i].load(std::memory_order_acquire);
    }
    snap.playing_id = playing_id_atomic_.load(std::memory_order_acquire);
    snap.listener_bound = listener_bound_atomic_.load(std::memory_order_acquire);
    snap.bound_listener_id = bound_listener_id_atomic_.load(std::memory_order_acquire);
    snap.aux_send_enabled = aux_send_enabled_atomic_.load(std::memory_order_acquire);
    snap.aux_bus_id = aux_bus_id_atomic_.load(std::memory_order_acquire);
    snap.aux_send_gain = aux_send_gain_atomic_.load(std::memory_order_acquire);
    snap.auto_env_reverb_enabled =
        auto_env_reverb_enabled_atomic_.load(std::memory_order_acquire);
    snap.auto_env_reverb_scale = auto_env_reverb_scale_atomic_.load(std::memory_order_acquire);
    snap.auto_env_active_bus_id =
        auto_env_active_bus_id_atomic_.load(std::memory_order_acquire);
    snap.auto_env_active_gain = auto_env_active_gain_atomic_.load(std::memory_order_acquire);
    snap.auto_env_active_count =
        std::min<std::uint32_t>(auto_env_active_count_atomic_.load(std::memory_order_acquire), 4u);
    for (std::uint32_t i = 0u; i < snap.auto_env_active_count; ++i) {
        snap.auto_env_active_sends[i].aux_bus_id =
            auto_env_active_bus_ids_atomic_[i].load(std::memory_order_acquire);
        snap.auto_env_active_sends[i].gain =
            auto_env_active_gains_atomic_[i].load(std::memory_order_acquire);
    }
    snap.vacuum_filter_enabled =
        vacuum_filter_enabled_atomic_.load(std::memory_order_acquire);
    snap.covas_ducking_enabled =
        covas_ducking_enabled_atomic_.load(std::memory_order_acquire);
    snap.covas_ducking_gain = covas_ducking_gain_atomic_.load(std::memory_order_acquire);
    snap.spatial_3d_enabled = spatial_3d_enabled_atomic_.load(std::memory_order_acquire);
    snap.emitter_offset_x = emitter_offset_x_atomic_.load(std::memory_order_acquire);
    snap.emitter_offset_y = emitter_offset_y_atomic_.load(std::memory_order_acquire);
    snap.emitter_offset_z = emitter_offset_z_atomic_.load(std::memory_order_acquire);
    snap.cockpit_spatial_mode = static_cast<CockpitSpatialMode>(
        cockpit_spatial_mode_atomic_.load(std::memory_order_acquire));
    snap.active_cockpit_spatial_mode = static_cast<CockpitSpatialMode>(
        active_cockpit_spatial_mode_atomic_.load(std::memory_order_acquire));
    snap.cockpit_ship_class_setting = static_cast<ShipClassSetting>(
        cockpit_ship_class_setting_atomic_.load(std::memory_order_acquire));
    snap.effective_ship_class =
        static_cast<ShipClass>(effective_ship_class_atomic_.load(std::memory_order_acquire));
    snap.cockpit_anchor_kind = static_cast<CockpitAnchorKind>(
        cockpit_anchor_kind_atomic_.load(std::memory_order_acquire));
    snap.cockpit_anchor_go = cockpit_anchor_go_atomic_.load(std::memory_order_acquire);
    snap.spatial_voice_count = spatial_voice_count_atomic_.load(std::memory_order_acquire);
    snap.hijack_enabled = hijack_enabled_atomic_.load(std::memory_order_acquire);
    snap.hijack_active_count = hijack_active_count_atomic_.load(std::memory_order_acquire);
    snap.hijack_first_orig_go = hijack_first_orig_go_atomic_.load(std::memory_order_acquire);
    snap.hijack_first_shadow_go = hijack_first_shadow_go_atomic_.load(std::memory_order_acquire);
    snap.active_vacuum_depth = active_vacuum_depth_atomic_.load(std::memory_order_acquire);
    snap.active_duck_gain = active_duck_gain_atomic_.load(std::memory_order_acquire);
    snap.active_lpf_cutoff_hz = active_lpf_cutoff_hz_atomic_.load(std::memory_order_acquire);
    snap.helmet_on = helmet_on_atomic_.load(std::memory_order_acquire);

    const auto& shared = GetGlobalAudioState();
    snap.volume = shared.volume.load(std::memory_order_relaxed);
    snap.debug_tone_enabled = shared.debug_test_tone.load(std::memory_order_relaxed);
    snap.create_plugin_calls = shared.create_plugin_calls.load(std::memory_order_relaxed);
    snap.create_param_calls = shared.create_param_calls.load(std::memory_order_relaxed);
    snap.param_init_calls = shared.param_init_calls.load(std::memory_order_relaxed);
    snap.get_plugin_info_calls = shared.get_plugin_info_calls.load(std::memory_order_relaxed);
    snap.term_calls = shared.term_calls.load(std::memory_order_relaxed);
    snap.init_calls = shared.init_calls.load(std::memory_order_relaxed);
    snap.execute_calls = shared.execute_calls.load(std::memory_order_relaxed);
    snap.frames_read = shared.frames_read.load(std::memory_order_relaxed);
    snap.underruns = shared.underruns.load(std::memory_order_relaxed);
    snap.last_peak_abs = shared.last_peak_abs.load(std::memory_order_relaxed);
    snap.render_state =
        static_cast<AudioRenderState>(shared.last_render_state.load(std::memory_order_relaxed));
    snap.output_sample_rate = shared.output_sample_rate.load(std::memory_order_relaxed);

    auto* hdr = shared.ring_header.load(std::memory_order_acquire);
    auto* samples = shared.ring_samples.load(std::memory_order_acquire);
    SpscAudioRingView ring(hdr, samples);
    if (ring.IsValid()) {
        snap.ring_valid = true;
        snap.ring_available_frames = ring.AvailableToRead();
        snap.ring_write_idx = hdr->write_pos.load(std::memory_order_acquire);
        snap.ring_read_idx = hdr->read_pos.load(std::memory_order_acquire);
        snap.ring_flags = hdr->flags.load(std::memory_order_acquire);
        snap.ring_producer_sample_rate = hdr->producer_sample_rate.load(std::memory_order_relaxed);
    }

    return snap;
}

}  // namespace edmp
