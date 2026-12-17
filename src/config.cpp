#include "config.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <sstream>

namespace edmp {
namespace {

std::string_view Trim(std::string_view sv) noexcept {
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) {
        sv.remove_suffix(1);
    }
    return sv;
}

std::string ToLower(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (char ch : sv) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return out;
}

bool ParseBool(std::string_view sv, bool fallback) noexcept {
    const std::string lower = ToLower(Trim(sv));
    if (lower == "1" || lower == "true" || lower == "yes" || lower == "on") {
        return true;
    }
    if (lower == "0" || lower == "false" || lower == "no" || lower == "off") {
        return false;
    }
    return fallback;
}

template <typename UInt>
UInt ParseUint(std::string_view sv, UInt fallback) noexcept {
    sv = Trim(sv);
    if (sv.empty()) {
        return fallback;
    }
    int base = 10;
    if (sv.size() > 2 && sv[0] == '0' && (sv[1] == 'x' || sv[1] == 'X')) {
        base = 16;
        sv.remove_prefix(2);
    }
    UInt value = 0;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), value, base);
    if (ec == std::errc{} && ptr == sv.data() + sv.size()) {
        return value;
    }
    return fallback;
}

float ParseFloat(std::string_view sv, float fallback) noexcept {
    sv = Trim(sv);
    if (sv.empty()) {
        return fallback;
    }
    std::string tmp(sv);
    char* end = nullptr;
    const float value = std::strtof(tmp.c_str(), &end);
    if (end != tmp.c_str() && *end == '\0' && std::isfinite(value)) {
        return value;
    }
    return fallback;
}

enum class BusKeyKind : std::uint8_t {
    Enabled = 0,
    Volume = 1,
    Reverb = 2,
};

bool TryMatchBusKey(std::string_view key, std::size_t& out_idx, BusKeyKind& out_kind) noexcept {
    static constexpr const char* kNames[kRoutingModeCount] = {
        "music", "galnet", "cockpit", "radio_atc", "audio_logs", "station_pa", "suit_helmet",
    };
    for (std::size_t i = 0u; i < kRoutingModeCount; ++i) {
        const std::string_view prefix(kNames[i]);
        if (key.size() == prefix.size() + 8u && key.substr(0u, prefix.size()) == prefix &&
            key.substr(prefix.size()) == "_enabled") {
            out_idx = i;
            out_kind = BusKeyKind::Enabled;
            return true;
        }
        if (key.size() == prefix.size() + 7u && key.substr(0u, prefix.size()) == prefix &&
            key.substr(prefix.size()) == "_volume") {
            out_idx = i;
            out_kind = BusKeyKind::Volume;
            return true;
        }
        if (key.size() == prefix.size() + 7u && key.substr(0u, prefix.size()) == prefix &&
            key.substr(prefix.size()) == "_reverb") {
            out_idx = i;
            out_kind = BusKeyKind::Reverb;
            return true;
        }
    }
    return false;
}

}  // namespace

RoutingMode ParseRoutingMode(std::string_view value) noexcept {
    const std::string lower = ToLower(Trim(value));
    if (lower == "cockpit") {
        return RoutingMode::Cockpit;
    }
    if (lower == "galnet") {
        return RoutingMode::GalNet;
    }
    if (lower == "music") {
        return RoutingMode::Music;
    }
    if (lower == "radio_atc" || lower == "atc") {
        return RoutingMode::RadioAtc;
    }
    if (lower == "audio_logs" || lower == "logs") {
        return RoutingMode::AudioLogs;
    }
    if (lower == "station_pa" || lower == "starport") {
        return RoutingMode::StationPa;
    }
    if (lower == "suit_helmet" || lower == "suit") {
        return RoutingMode::SuitHelmet;
    }
    // Legacy "direct" and unknown values default to Music.
    return RoutingMode::Music;
}

const char* RoutingModeToString(RoutingMode mode) noexcept {
    switch (mode) {
        case RoutingMode::Cockpit:
            return "cockpit";
        case RoutingMode::GalNet:
            return "galnet";
        case RoutingMode::RadioAtc:
            return "radio_atc";
        case RoutingMode::AudioLogs:
            return "audio_logs";
        case RoutingMode::StationPa:
            return "station_pa";
        case RoutingMode::SuitHelmet:
            return "suit_helmet";
        case RoutingMode::Music:
        default:
            return "music";
    }
}

CockpitSpatialMode ParseCockpitSpatialMode(std::string_view value) noexcept {
    const std::string v = ToLower(Trim(value));
    if (v == "stereo_lr" || v == "cockpit_stereo_lr" || v == "lr" || v == "stereo" || v == "1") {
        return CockpitSpatialMode::CockpitStereoLR;
    }
    if (v == "surround_6" || v == "virtual_surround_6" || v == "surround" || v == "5.1" ||
        v == "6" || v == "2") {
        return CockpitSpatialMode::VirtualSurround6;
    }
    if (v == "surround_7_1" || v == "virtual_surround_7_1" || v == "surround_71" ||
        v == "surround_8" || v == "7.1" || v == "8" || v == "3") {
        return CockpitSpatialMode::VirtualSurround71;
    }
    if (v == "surround_9_1" || v == "virtual_surround_9_1" || v == "surround_91" ||
        v == "surround_10" || v == "9.1" || v == "10" || v == "4") {
        return CockpitSpatialMode::VirtualSurround91;
    }
    return CockpitSpatialMode::Off;
}

const char* CockpitSpatialModeToString(CockpitSpatialMode mode) noexcept {
    switch (mode) {
        case CockpitSpatialMode::CockpitStereoLR:
            return "stereo_lr";
        case CockpitSpatialMode::VirtualSurround6:
            return "surround_6";
        case CockpitSpatialMode::VirtualSurround71:
            return "surround_7_1";
        case CockpitSpatialMode::VirtualSurround91:
            return "surround_9_1";
        case CockpitSpatialMode::Off:
        default:
            return "off";
    }
}

ShipClassSetting ParseShipClassSetting(std::string_view value) noexcept {
    const std::string v = ToLower(Trim(value));
    if (v == "compact" || v == "small" || v == "fighter") {
        return ShipClassSetting::Compact;
    }
    if (v == "medium" || v == "med") {
        return ShipClassSetting::Medium;
    }
    if (v == "wide" || v == "large" || v == "bridge") {
        return ShipClassSetting::Wide;
    }
    return ShipClassSetting::Auto;
}

const char* ShipClassSettingToString(ShipClassSetting setting) noexcept {
    switch (setting) {
        case ShipClassSetting::Compact:
            return "compact";
        case ShipClassSetting::Medium:
            return "medium";
        case ShipClassSetting::Wide:
            return "wide";
        case ShipClassSetting::Auto:
        default:
            return "auto";
    }
}

const char* ShipClassToString(ShipClass ship_class) noexcept {
    switch (ship_class) {
        case ShipClass::Compact:
            return "Compact";
        case ShipClass::Wide:
            return "Wide";
        case ShipClass::Medium:
        default:
            return "Medium";
    }
}

UiTheme ParseUiTheme(std::string_view value) noexcept {
    const std::string v = ToLower(Trim(value));
    if (v == "elite_amber" || v == "elite" || v == "amber") {
        return UiTheme::EliteAmber;
    }
    if (v == "midnight" || v == "midnight_blue" || v == "blue") {
        return UiTheme::Midnight;
    }
    return UiTheme::YtmDark;
}

const char* UiThemeToString(UiTheme theme) noexcept {
    switch (theme) {
        case UiTheme::EliteAmber:
            return "elite_amber";
        case UiTheme::Midnight:
            return "midnight";
        case UiTheme::YtmDark:
        default:
            return "ytm_dark";
    }
}

const char* UiThemeDisplayName(UiTheme theme) noexcept {
    switch (theme) {
        case UiTheme::EliteAmber:
            return "Elite Amber";
        case UiTheme::Midnight:
            return "Midnight Blue";
        case UiTheme::YtmDark:
        default:
            return "YouTube Music Dark";
    }
}

bool IsValidOverlayHotkey(std::uint32_t vk) noexcept {
    if (vk < 0x08u || vk > 0xFEu) {
        return false;
    }
    // Reject reserved navigation/editing/modifier-only keys that conflict with game/ImGui input.
    switch (vk) {
        case 0x08u:  // VK_BACK
        case 0x09u:  // VK_TAB
        case 0x0Du:  // VK_RETURN
        case 0x10u:  // VK_SHIFT
        case 0x11u:  // VK_CONTROL
        case 0x12u:  // VK_MENU (Alt)
        case 0x1Bu:  // VK_ESCAPE (reserved to close overlay)
        case 0x20u:  // VK_SPACE
        case 0xA0u:  // VK_LSHIFT
        case 0xA1u:  // VK_RSHIFT
        case 0xA2u:  // VK_LCONTROL
        case 0xA3u:  // VK_RCONTROL
        case 0xA4u:  // VK_LMENU
        case 0xA5u:  // VK_RMENU
            return false;
        default:
            return true;
    }
}

std::uint32_t SanitizeOverlayHotkey(std::uint32_t vk) noexcept {
    return IsValidOverlayHotkey(vk) ? vk : kDefaultOverlayHotkey;
}

std::uint32_t ParseOverlayHotkey(std::string_view value) noexcept {
    const std::string v = ToLower(Trim(value));
    if (v.empty()) {
        return kDefaultOverlayHotkey;
    }
    if (v.size() >= 2u && v[0] == 'f') {
        std::uint32_t fn_num = 0u;
        const auto [ptr, ec] = std::from_chars(v.data() + 1, v.data() + v.size(), fn_num, 10);
        if (ec == std::errc{} && ptr == v.data() + v.size() && fn_num >= 1u && fn_num <= 24u) {
            return 0x70u + (fn_num - 1u);
        }
    }
    if (v == "insert" || v == "ins") return 0x2Du;
    if (v == "home") return 0x24u;
    if (v == "end") return 0x23u;
    if (v == "pageup" || v == "pgup") return 0x21u;
    if (v == "pagedown" || v == "pgdn") return 0x22u;
    if (v == "pause") return 0x13u;
    if (v == "scrolllock" || v == "scroll") return 0x91u;
    if (v == "tilde" || v == "grave" || v == "`" || v == "~") return 0xC0u;

    const std::uint32_t parsed = ParseUint<std::uint32_t>(v, 0u);
    return SanitizeOverlayHotkey(parsed);
}

std::string OverlayHotkeyToString(std::uint32_t vk) {
    vk = SanitizeOverlayHotkey(vk);
    if (vk >= 0x70u && vk <= 0x87u) {
        char buf[16]{};
        std::snprintf(buf, sizeof(buf), "F%u", static_cast<unsigned>((vk - 0x70u) + 1u));
        return std::string(buf);
    }
    switch (vk) {
        case 0x2Du: return "INSERT";
        case 0x24u: return "HOME";
        case 0x23u: return "END";
        case 0x21u: return "PAGEUP";
        case 0x22u: return "PAGEDOWN";
        case 0x13u: return "PAUSE";
        case 0x91u: return "SCROLLLOCK";
        case 0xC0u: return "TILDE";
        default: {
            std::ostringstream oss;
            oss << "0x" << std::hex << std::uppercase << vk;
            return oss.str();
        }
    }
}

Config ParseConfigString(std::string_view ini_text) {
    if (ini_text.size() >= 3u && static_cast<unsigned char>(ini_text[0]) == 0xEFu &&
        static_cast<unsigned char>(ini_text[1]) == 0xBBu &&
        static_cast<unsigned char>(ini_text[2]) == 0xBFu) {
        ini_text.remove_prefix(3u);
    }
    Config cfg{};
    std::string current_section;
    bool saw_bus_mixer_enabled = false;
    bool saw_legacy_direct_enabled = false;
    bool saw_auto_env_scale = false;
    bool saw_bus_reverb[kRoutingModeCount]{};

    std::size_t pos = 0;
    while (pos <= ini_text.size()) {
        const std::size_t nl = ini_text.find('\n', pos);
        std::string_view line =
            (nl == std::string_view::npos) ? ini_text.substr(pos) : ini_text.substr(pos, nl - pos);
        pos = (nl == std::string_view::npos) ? ini_text.size() + 1 : nl + 1;

        // Strip trailing CR
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }

        // Strip inline comments (# or ;)
        const std::size_t comment_pos = line.find_first_of("#;");
        if (comment_pos != std::string_view::npos) {
            line = line.substr(0, comment_pos);
        }

        line = Trim(line);
        if (line.empty()) {
            continue;
        }

        if (line.front() == '[' && line.back() == ']') {
            current_section = ToLower(Trim(line.substr(1, line.size() - 2)));
            continue;
        }

        const std::size_t eq = line.find('=');
        if (eq == std::string_view::npos) {
            continue;
        }

        const std::string key = ToLower(Trim(line.substr(0, eq)));
        const std::string_view val = Trim(line.substr(eq + 1));

        if (current_section.empty() || current_section == "general") {
            if (key == "recon_enabled") {
                cfg.recon_enabled = ParseBool(val, cfg.recon_enabled);
            } else if (key == "recon_verbose_hooks") {
                cfg.recon_verbose_hooks = ParseBool(val, cfg.recon_verbose_hooks);
            } else if (key == "log_path" && !val.empty()) {
                cfg.log_path = std::string(val);
            } else if (key == "recon_dedup_window_ms") {
                cfg.recon_dedup_window_ms =
                    std::clamp(ParseUint<std::uint32_t>(val, cfg.recon_dedup_window_ms), 0u, 60000u);
            } else if (key == "max_log_size_mb") {
                cfg.max_log_size_mb =
                    std::clamp(ParseUint<std::uint32_t>(val, cfg.max_log_size_mb), 1u, 100u);
            } else if (key == "debug_test_tone") {
                cfg.debug_test_tone = ParseBool(val, cfg.debug_test_tone);
            } else if (key == "volume") {
                cfg.volume = std::clamp(ParseFloat(val, cfg.volume), 0.0f, 1.0f);
            } else if (key == "active_provider" && !val.empty()) {
                cfg.active_provider = ToLower(val);
            } else if (key == "overlay_hotkey") {
                cfg.overlay_hotkey = ParseOverlayHotkey(val);
            } else if (key == "ui_theme") {
                cfg.ui_theme = ParseUiTheme(val);
            }
        } else if (current_section == "overlay") {
            if (key == "hotkey" || key == "overlay_hotkey") {
                cfg.overlay_hotkey = ParseOverlayHotkey(val);
            } else if (key == "theme" || key == "ui_theme") {
                cfg.ui_theme = ParseUiTheme(val);
            }
        } else if (current_section == "routing") {
            if (key == "mode") {
                cfg.routing_mode = ParseRoutingMode(val);
            } else if (key == "auto_context_transitions") {
                cfg.auto_context_transitions = ParseBool(val, cfg.auto_context_transitions);
            } else if (key == "bank_generator_version") {
                cfg.bank_generator_version =
                    ParseUint<std::uint32_t>(val, cfg.bank_generator_version);
            } else if (key == "cockpit_bus_id") {
                cfg.cockpit_bus_id = ParseUint<std::uint32_t>(val, cfg.cockpit_bus_id);
            } else if (key == "galnet_bus_id") {
                cfg.galnet_bus_id = ParseUint<std::uint32_t>(val, cfg.galnet_bus_id);
            } else if (key == "music_bus_id") {
                cfg.music_bus_id = ParseUint<std::uint32_t>(val, cfg.music_bus_id);
            } else if (key == "cockpit_game_object_id") {
                cfg.cockpit_game_object_id =
                    ParseUint<std::uint64_t>(val, cfg.cockpit_game_object_id);
            } else if (key == "auto_env_reverb") {
                cfg.auto_env_reverb = ParseBool(val, cfg.auto_env_reverb);
            } else if (key == "auto_env_reverb_scale") {
                cfg.auto_env_reverb_scale =
                    std::clamp(ParseFloat(val, cfg.auto_env_reverb_scale), 0.0f, 1.0f);
                saw_auto_env_scale = true;
            } else if (key == "aux_send_enabled") {
                cfg.aux_send_enabled = ParseBool(val, cfg.aux_send_enabled);
            } else if (key == "aux_bus_id") {
                cfg.aux_bus_id = ParseUint<std::uint32_t>(val, cfg.aux_bus_id);
            } else if (key == "aux_send_gain") {
                cfg.aux_send_gain = std::clamp(ParseFloat(val, cfg.aux_send_gain), 0.0f, 1.0f);
            } else if (key == "vacuum_filter_enabled") {
                cfg.vacuum_filter_enabled = ParseBool(val, cfg.vacuum_filter_enabled);
            } else if (key == "covas_ducking_enabled") {
                cfg.covas_ducking_enabled = ParseBool(val, cfg.covas_ducking_enabled);
            } else if (key == "covas_ducking_gain") {
                cfg.covas_ducking_gain =
                    std::clamp(ParseFloat(val, cfg.covas_ducking_gain), 0.10f, 1.0f);
            } else if (key == "covas_ducking_hold_ms") {
                cfg.covas_ducking_hold_ms =
                    std::clamp(ParseUint<std::uint32_t>(val, cfg.covas_ducking_hold_ms), 200u, 10000u);
            } else if (key == "spatial_3d_enabled") {
                cfg.spatial_3d_enabled = ParseBool(val, cfg.spatial_3d_enabled);
            } else if (key == "emitter_offset_x") {
                const float v = ParseFloat(val, cfg.emitter_offset_x);
                if (std::isfinite(v)) {
                    cfg.emitter_offset_x = std::clamp(v, -50.0f, 50.0f);
                }
            } else if (key == "emitter_offset_y") {
                const float v = ParseFloat(val, cfg.emitter_offset_y);
                if (std::isfinite(v)) {
                    cfg.emitter_offset_y = std::clamp(v, -50.0f, 50.0f);
                }
            } else if (key == "emitter_offset_z") {
                const float v = ParseFloat(val, cfg.emitter_offset_z);
                if (std::isfinite(v)) {
                    cfg.emitter_offset_z = std::clamp(v, -50.0f, 50.0f);
                }
            } else if (key == "cockpit_spatial_mode") {
                cfg.cockpit_spatial_mode = ParseCockpitSpatialMode(val);
            } else if (key == "cockpit_ship_class") {
                cfg.cockpit_ship_class = ParseShipClassSetting(val);
            } else if (key == "hijack_enabled") {
                cfg.hijack_enabled = ParseBool(val, cfg.hijack_enabled);
            } else if (key == "hijack_rules_path") {
                if (!val.empty()) {
                    cfg.hijack_rules_path = std::string(val);
                }
            }
        } else if (current_section == "busmixer") {
            std::size_t bus_idx = 0u;
            BusKeyKind key_kind = BusKeyKind::Enabled;
            if (key == "auto_context_transitions") {
                cfg.auto_context_transitions = ParseBool(val, cfg.auto_context_transitions);
            } else if (key == "direct_enabled") {
                if (ParseBool(val, false)) {
                    saw_legacy_direct_enabled = true;
                }
            } else if (key == "direct_volume" || key == "direct_reverb") {
                // Legacy Direct keys ignored after Direct -> Music migration.
            } else if (TryMatchBusKey(key, bus_idx, key_kind)) {
                if (key_kind == BusKeyKind::Volume) {
                    cfg.bus_volume[bus_idx] =
                        std::clamp(ParseFloat(val, cfg.bus_volume[bus_idx]), 0.0f, 1.0f);
                } else if (key_kind == BusKeyKind::Reverb) {
                    cfg.bus_reverb[bus_idx] =
                        std::clamp(ParseFloat(val, cfg.bus_reverb[bus_idx]), 0.0f, 1.0f);
                    saw_bus_reverb[bus_idx] = true;
                } else {
                    if (!saw_bus_mixer_enabled) {
                        for (std::size_t i = 0u; i < kRoutingModeCount; ++i) {
                            cfg.bus_enabled[i] = false;
                        }
                        saw_bus_mixer_enabled = true;
                    }
                    cfg.bus_enabled[bus_idx] = ParseBool(val, cfg.bus_enabled[bus_idx]);
                }
            }
        } else if (current_section == "ipc") {
            if (key == "enabled") {
                cfg.ipc_enabled = ParseBool(val, cfg.ipc_enabled);
            } else if (key == "disconnect_timeout_ms") {
                cfg.disconnect_timeout_ms =
                    std::clamp(ParseUint<std::uint32_t>(val, cfg.disconnect_timeout_ms), 50u, 5000u);
            }
        }
    }

    // Migrate legacy global auto_env_reverb_scale into spatial buses when per-bus reverb keys are absent.
    if (saw_auto_env_scale) {
        for (std::size_t i = 1u; i < kRoutingModeCount; ++i) {
            if (!saw_bus_reverb[i]) {
                cfg.bus_reverb[i] = cfg.auto_env_reverb_scale;
            }
        }
    }

    // Reconcile [Routing].mode with [BusMixer] flags.
    if (!saw_bus_mixer_enabled) {
        for (std::size_t i = 0u; i < kRoutingModeCount; ++i) {
            cfg.bus_enabled[i] = false;
        }
        cfg.bus_enabled[RoutingModeIndex(cfg.routing_mode)] = true;
    } else {
        if (saw_legacy_direct_enabled) {
            // Migrate legacy direct_enabled=true to Music while preserving other bus checkboxes.
            cfg.bus_enabled[RoutingModeIndex(RoutingMode::Music)] = true;
        }
        bool any_enabled = false;
        for (std::size_t i = 0u; i < kRoutingModeCount; ++i) {
            if (cfg.bus_enabled[i]) {
                cfg.routing_mode = static_cast<RoutingMode>(i);
                any_enabled = true;
                break;
            }
        }
        if (!any_enabled) {
            cfg.routing_mode = RoutingMode::Music;
        }
    }

    return cfg;
}

Config LoadConfig(const std::filesystem::path& ini_path) {
    Config cfg{};
    if (std::ifstream ifs(ini_path, std::ios::binary); ifs.is_open()) {
        std::ostringstream oss;
        oss << ifs.rdbuf();
        cfg = ParseConfigString(oss.str());
    }

#ifdef _WIN32
    char* env_buf = nullptr;
    std::size_t env_len = 0;
    if (_dupenv_s(&env_buf, &env_len, "EDMP_RECON") == 0 && env_buf != nullptr) {
        cfg.recon_enabled = ParseBool(env_buf, cfg.recon_enabled);
        std::free(env_buf);
    }
    char* verbose_buf = nullptr;
    std::size_t verbose_len = 0;
    if (_dupenv_s(&verbose_buf, &verbose_len, "EDMP_RECON_VERBOSE") == 0 &&
        verbose_buf != nullptr) {
        cfg.recon_verbose_hooks = ParseBool(verbose_buf, cfg.recon_verbose_hooks);
        std::free(verbose_buf);
    }
#else
    if (const char* env_val = std::getenv("EDMP_RECON"); env_val != nullptr) {
        cfg.recon_enabled = ParseBool(env_val, cfg.recon_enabled);
    }
    if (const char* env_verbose = std::getenv("EDMP_RECON_VERBOSE"); env_verbose != nullptr) {
        cfg.recon_verbose_hooks = ParseBool(env_verbose, cfg.recon_verbose_hooks);
    }
#endif

    return cfg;
}

std::string SerializeConfig(const Config& cfg) {
    auto write_hex_or_zero = [](std::ostringstream& oss, std::uint64_t val) {
        if (val == 0u) {
            oss << '0';
        } else {
            oss << "0x" << std::hex << val << std::dec;
        }
    };

    auto safe_float = [](float val, float lo, float hi, float fallback) noexcept -> float {
        return std::isfinite(val) ? std::clamp(val, lo, hi) : fallback;
    };
    std::string safe_log_path;
    safe_log_path.reserve(cfg.log_path.size());
    for (char ch : cfg.log_path) {
        if (ch != '\r' && ch != '\n' && static_cast<unsigned char>(ch) >= 0x20u) {
            safe_log_path.push_back(ch);
        }
    }
    if (safe_log_path.empty()) {
        safe_log_path = "edmp_recon.log";
    }

    // Normalize bus_enabled if caller only updated legacy cfg.routing_mode on a default Config.
    bool eff_enabled[kRoutingModeCount]{};
    bool any_non_music = false;
    for (std::size_t i = 0u; i < kRoutingModeCount; ++i) {
        eff_enabled[i] = cfg.bus_enabled[i];
        if (i > 0u && eff_enabled[i]) {
            any_non_music = true;
        }
    }
    if (cfg.routing_mode != RoutingMode::Music && eff_enabled[0] && !any_non_music) {
        eff_enabled[0] = false;
        eff_enabled[RoutingModeIndex(cfg.routing_mode)] = true;
    }

    std::ostringstream oss;
    oss << std::fixed << std::setprecision(3);
    oss << "[General]\n";
    oss << "recon_enabled = " << (cfg.recon_enabled ? "true" : "false") << "\n";
    oss << "recon_verbose_hooks = " << (cfg.recon_verbose_hooks ? "true" : "false") << "\n";
    oss << "log_path = " << safe_log_path << "\n";
    oss << "recon_dedup_window_ms = " << std::clamp(cfg.recon_dedup_window_ms, 0u, 60000u) << "\n";
    oss << "max_log_size_mb = " << std::clamp(cfg.max_log_size_mb, 1u, 100u) << "\n";
    oss << "debug_test_tone = " << (cfg.debug_test_tone ? "true" : "false") << "\n";
    oss << "volume = " << safe_float(cfg.volume, 0.0f, 1.0f, 0.85f) << "\n";
    std::string safe_provider;
    for (char ch : cfg.active_provider) {
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
            (ch >= '0' && ch <= '9') || ch == '_' || ch == '-') {
            safe_provider.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
        }
    }
    if (safe_provider.empty()) {
        safe_provider = "ytm";
    }
    oss << "active_provider = " << safe_provider << "\n\n";

    oss << "[Overlay]\n";
    oss << "hotkey = " << OverlayHotkeyToString(cfg.overlay_hotkey) << "\n";
    oss << "theme = " << UiThemeToString(cfg.ui_theme) << "\n\n";

    oss << "[Routing]\n";
    oss << "mode = " << RoutingModeToString(cfg.routing_mode) << "\n";
    oss << "bank_generator_version = " << cfg.bank_generator_version << "\n";
    oss << "cockpit_bus_id = ";
    write_hex_or_zero(oss, cfg.cockpit_bus_id);
    oss << "\n";
    oss << "galnet_bus_id = ";
    write_hex_or_zero(oss, cfg.galnet_bus_id);
    oss << "\n";
    oss << "music_bus_id = ";
    write_hex_or_zero(oss, cfg.music_bus_id);
    oss << "\n";
    oss << "cockpit_game_object_id = ";
    write_hex_or_zero(oss, cfg.cockpit_game_object_id);
    oss << "\n";
    oss << "auto_env_reverb = " << (cfg.auto_env_reverb ? "true" : "false") << "\n";
    oss << "auto_env_reverb_scale = " << safe_float(cfg.auto_env_reverb_scale, 0.0f, 1.0f, 0.15f) << "\n";
    oss << "aux_send_enabled = " << (cfg.aux_send_enabled ? "true" : "false") << "\n";
    oss << "aux_bus_id = ";
    write_hex_or_zero(oss, cfg.aux_bus_id);
    oss << "\n";
    oss << "aux_send_gain = " << safe_float(cfg.aux_send_gain, 0.0f, 1.0f, 0.5f) << "\n";
    oss << "vacuum_filter_enabled = " << (cfg.vacuum_filter_enabled ? "true" : "false") << "\n";
    oss << "covas_ducking_enabled = " << (cfg.covas_ducking_enabled ? "true" : "false") << "\n";
    oss << "covas_ducking_gain = " << safe_float(cfg.covas_ducking_gain, 0.10f, 1.0f, 0.45f) << "\n";
    oss << "covas_ducking_hold_ms = " << std::clamp(cfg.covas_ducking_hold_ms, 200u, 10000u)
        << "\n";
    oss << "spatial_3d_enabled = " << (cfg.spatial_3d_enabled ? "true" : "false") << "\n";
    oss << "emitter_offset_x = " << safe_float(cfg.emitter_offset_x, -50.0f, 50.0f, 0.0f) << "\n";
    oss << "emitter_offset_y = " << safe_float(cfg.emitter_offset_y, -50.0f, 50.0f, 0.25f) << "\n";
    oss << "emitter_offset_z = " << safe_float(cfg.emitter_offset_z, -50.0f, 50.0f, 0.80f) << "\n";
    oss << "cockpit_spatial_mode = " << CockpitSpatialModeToString(cfg.cockpit_spatial_mode) << "\n";
    oss << "cockpit_ship_class = " << ShipClassSettingToString(cfg.cockpit_ship_class) << "\n";
    oss << "hijack_enabled = " << (cfg.hijack_enabled ? "true" : "false") << "\n";
    std::string safe_hijack_path;
    safe_hijack_path.reserve(cfg.hijack_rules_path.size());
    for (char ch : cfg.hijack_rules_path) {
        if (ch != '\r' && ch != '\n' && static_cast<unsigned char>(ch) >= 0x20u) {
            safe_hijack_path.push_back(ch);
        }
    }
    if (safe_hijack_path.empty()) {
        safe_hijack_path = "hijack_rules.json";
    }
    oss << "hijack_rules_path = " << safe_hijack_path << "\n\n";

    oss << "[BusMixer]\n";
    oss << "auto_context_transitions = " << (cfg.auto_context_transitions ? "true" : "false") << "\n";
    for (std::size_t i = 0u; i < kRoutingModeCount; ++i) {
        const char* name = RoutingModeToString(static_cast<RoutingMode>(i));
        oss << name << "_enabled = " << (eff_enabled[i] ? "true" : "false") << "\n";
        oss << name << "_volume = " << safe_float(cfg.bus_volume[i], 0.0f, 1.0f, 1.0f) << "\n";
        const float default_rev = (i == 0u) ? 0.0f : 0.15f;
        oss << name << "_reverb = " << safe_float(cfg.bus_reverb[i], 0.0f, 1.0f, default_rev)
            << "\n";
    }
    oss << "\n";

    oss << "[IPC]\n";
    oss << "enabled = " << (cfg.ipc_enabled ? "true" : "false") << "\n";
    oss << "disconnect_timeout_ms = " << std::clamp(cfg.disconnect_timeout_ms, 50u, 5000u) << "\n";
    return oss.str();
}

bool SaveConfig(const std::filesystem::path& ini_path, const Config& cfg) {
    if (ini_path.empty()) {
        return false;
    }

    std::error_code ec;
    const auto parent = ini_path.parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
    }

    const std::string text = SerializeConfig(cfg);
    std::filesystem::path tmp_path = ini_path;
    tmp_path += ".tmp";

    {
        std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            return false;
        }
        ofs.write(text.data(), static_cast<std::streamsize>(text.size()));
        ofs.flush();
        if (!ofs.good()) {
            std::filesystem::remove(tmp_path, ec);
            return false;
        }
    }

    std::filesystem::rename(tmp_path, ini_path, ec);
    if (!ec) {
        return true;
    }

    ec.clear();
    std::filesystem::copy_file(tmp_path, ini_path,
                               std::filesystem::copy_options::overwrite_existing, ec);
    std::error_code rm_ec;
    std::filesystem::remove(tmp_path, rm_ec);
    if (!ec) {
        return true;
    }

    std::ofstream direct(ini_path, std::ios::binary | std::ios::trunc);
    if (!direct.is_open()) {
        return false;
    }
    direct.write(text.data(), static_cast<std::streamsize>(text.size()));
    direct.flush();
    return direct.good();
}

}  // namespace edmp
