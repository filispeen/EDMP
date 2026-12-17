#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace edmp {

enum class RoutingMode {
    Music,
    GalNet,
    Cockpit,
    RadioAtc,
    AudioLogs,
    StationPa,
    SuitHelmet,
};

inline constexpr std::size_t kRoutingModeCount = 7u;

[[nodiscard]] constexpr std::size_t RoutingModeIndex(RoutingMode mode) noexcept {
    const auto idx = static_cast<std::size_t>(mode);
    return (idx < kRoutingModeCount) ? idx : 0u;
}

enum class CockpitSpatialMode : std::uint8_t {
    Off = 0,                // Legacy 2D stereo voice on Cockpit bus (slot 3)
    CockpitStereoLR = 1,    // 2 physical 3D Mono cockpit speakers (Left / Right)
    VirtualSurround6 = 2,   // 5 discrete 3D Mono satellites (FL/FR/C/RL/RR) + 1 2D Mono LFE
    VirtualSurround71 = 3,  // 7 discrete 3D Mono satellites (+SL/SR) + 1 2D Mono LFE
    VirtualSurround91 = 4,  // 9 discrete 3D Mono satellites (+FWL/FWR) + 1 2D Mono LFE
};

enum class ShipClass : std::uint8_t {
    Compact = 0,  // Sidewinder, Eagle, Vulture, SLF
    Medium = 1,   // Cobra Mk III/V, Krait Mk II, Python, FDL
    Wide = 2,     // Anaconda, Cutter, Corvette, Type-9, Panther
};

enum class ShipClassSetting : std::uint8_t {
    Auto = 0,
    Compact = 1,
    Medium = 2,
    Wide = 3,
};

enum class UiTheme : std::uint8_t {
    YtmDark = 0,     // Default YouTube Music dark theme (#0F0F0F + #FF0033 accent)
    EliteAmber = 1,  // Elite Dangerous HUD amber (#FF7100 accent)
    Midnight = 2,    // Deep slate blue (#38BDF8 accent)
};

inline constexpr std::uint32_t kDefaultOverlayHotkey = 0x75u;  // VK_F6

struct Config {
    // [General]
    bool recon_enabled = false;
    bool recon_verbose_hooks = false;
    std::string log_path = "edmp_recon.log";
    std::uint32_t recon_dedup_window_ms = 1000;
    std::uint32_t max_log_size_mb = 4u;
    bool debug_test_tone = false;
    float volume = 0.85f;
    std::string active_provider = "ytm";

    // [Overlay]
    std::uint32_t overlay_hotkey = kDefaultOverlayHotkey;
    UiTheme ui_theme = UiTheme::YtmDark;

    // [Routing]
    RoutingMode routing_mode = RoutingMode::Music;
    // 0 = auto-detect from live Wwise Init.bnk (deferred startup until captured)
    std::uint32_t bank_generator_version = 0;
    std::uint32_t cockpit_bus_id = 0;
    std::uint32_t galnet_bus_id = 0;
    std::uint32_t music_bus_id = 0;
    std::uint64_t cockpit_game_object_id = 0;
    bool auto_env_reverb = true;
    float auto_env_reverb_scale = 0.15f;
    bool aux_send_enabled = false;
    std::uint32_t aux_bus_id = 0;
    float aux_send_gain = 0.5f;
    bool vacuum_filter_enabled = true;
    bool covas_ducking_enabled = true;
    float covas_ducking_gain = 0.45f;
    std::uint32_t covas_ducking_hold_ms = 1800u;
    bool spatial_3d_enabled = false;
    float emitter_offset_x = 0.0f;
    float emitter_offset_y = 0.25f;
    float emitter_offset_z = 0.80f;
    CockpitSpatialMode cockpit_spatial_mode = CockpitSpatialMode::Off;
    ShipClassSetting cockpit_ship_class = ShipClassSetting::Auto;
    bool hijack_enabled = true;
    std::string hijack_rules_path = "hijack_rules.json";

    // [BusMixer]
    // Multi-bus routing with per-bus volume, per-bus reverberation wet send, and automatic
    // exclusive context switching across Main Menu / Cockpit / Suit / Station PA.
    bool auto_context_transitions = true;
    bool bus_enabled[kRoutingModeCount] = {
        true,   // Music (default / Main Menu)
        false,  // GalNet
        false,  // Cockpit
        false,  // RadioAtc
        false,  // AudioLogs
        false,  // StationPa
        false,  // SuitHelmet
    };
    float bus_volume[kRoutingModeCount] = {
        1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f,
    };
    float bus_reverb[kRoutingModeCount] = {
        0.00f,  // Music (dry by default)
        0.15f,  // GalNet
        0.15f,  // Cockpit
        0.15f,  // RadioAtc
        0.15f,  // AudioLogs
        0.15f,  // StationPa
        0.15f,  // SuitHelmet
    };

    // [IPC]
    bool ipc_enabled = true;
    std::uint32_t disconnect_timeout_ms = 250;
};

[[nodiscard]] RoutingMode ParseRoutingMode(std::string_view value) noexcept;
[[nodiscard]] const char* RoutingModeToString(RoutingMode mode) noexcept;
[[nodiscard]] CockpitSpatialMode ParseCockpitSpatialMode(std::string_view value) noexcept;
[[nodiscard]] const char* CockpitSpatialModeToString(CockpitSpatialMode mode) noexcept;
[[nodiscard]] ShipClassSetting ParseShipClassSetting(std::string_view value) noexcept;
[[nodiscard]] const char* ShipClassSettingToString(ShipClassSetting setting) noexcept;
[[nodiscard]] const char* ShipClassToString(ShipClass ship_class) noexcept;

[[nodiscard]] UiTheme ParseUiTheme(std::string_view value) noexcept;
[[nodiscard]] const char* UiThemeToString(UiTheme theme) noexcept;
[[nodiscard]] const char* UiThemeDisplayName(UiTheme theme) noexcept;

[[nodiscard]] bool IsValidOverlayHotkey(std::uint32_t vk) noexcept;
[[nodiscard]] std::uint32_t SanitizeOverlayHotkey(std::uint32_t vk) noexcept;
[[nodiscard]] std::uint32_t ParseOverlayHotkey(std::string_view value) noexcept;
[[nodiscard]] std::string OverlayHotkeyToString(std::uint32_t vk);

// Parses edmp.ini text into Config (missing/malformed keys keep defaults).
[[nodiscard]] Config ParseConfigString(std::string_view ini_text);

// Loads edmp.ini from disk if present, then applies EDMP_RECON environment override.
[[nodiscard]] Config LoadConfig(const std::filesystem::path& ini_path);

// Serializes Config into clean [General]/[Overlay]/[Routing]/[BusMixer]/[IPC] edmp.ini text.
[[nodiscard]] std::string SerializeConfig(const Config& cfg);

// Atomically writes serialized Config to disk via a temporary sibling file.
bool SaveConfig(const std::filesystem::path& ini_path, const Config& cfg);

}  // namespace edmp
