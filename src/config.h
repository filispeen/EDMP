#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace edmp {

enum class RoutingMode {
    Direct,
    Music,
    GalNet,
    Cockpit,
    RadioAtc,
    AudioLogs,
    StationPa,
    SuitHelmet,
};

struct Config {
    // [General]
    bool recon_enabled = false;
    std::string log_path = "edmp_recon.log";
    std::uint32_t recon_dedup_window_ms = 1000;
    bool debug_test_tone = false;
    float volume = 0.85f;

    // [Routing]
    RoutingMode routing_mode = RoutingMode::Direct;
    // Must be populated from live Stage 1 recon (0 = unverified -> fail-open to Direct)
    std::uint32_t bank_generator_version = 0;
    std::uint32_t cockpit_bus_id = 0;
    std::uint32_t galnet_bus_id = 0;
    std::uint32_t music_bus_id = 0;
    std::uint64_t cockpit_game_object_id = 0;
    bool auto_env_reverb = true;
    float auto_env_reverb_scale = 0.20f;
    bool aux_send_enabled = false;
    std::uint32_t aux_bus_id = 0;
    float aux_send_gain = 0.5f;

    // [IPC]
    bool ipc_enabled = true;
    std::uint32_t disconnect_timeout_ms = 250;
};

[[nodiscard]] RoutingMode ParseRoutingMode(std::string_view value) noexcept;
[[nodiscard]] const char* RoutingModeToString(RoutingMode mode) noexcept;

// Parses edmp.ini text into Config (missing/malformed keys keep defaults).
[[nodiscard]] Config ParseConfigString(std::string_view ini_text);

// Loads edmp.ini from disk if present, then applies EDMP_RECON environment override.
[[nodiscard]] Config LoadConfig(const std::filesystem::path& ini_path);

}  // namespace edmp
