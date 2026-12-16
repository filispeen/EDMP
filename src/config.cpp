#include "config.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdlib>
#include <fstream>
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
    if (end != tmp.c_str() && *end == '\0') {
        return value;
    }
    return fallback;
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
    return RoutingMode::Direct;
}

const char* RoutingModeToString(RoutingMode mode) noexcept {
    switch (mode) {
        case RoutingMode::Cockpit:
            return "cockpit";
        case RoutingMode::GalNet:
            return "galnet";
        case RoutingMode::Music:
            return "music";
        case RoutingMode::RadioAtc:
            return "radio_atc";
        case RoutingMode::AudioLogs:
            return "audio_logs";
        case RoutingMode::StationPa:
            return "station_pa";
        case RoutingMode::SuitHelmet:
            return "suit_helmet";
        case RoutingMode::Direct:
        default:
            return "direct";
    }
}

Config ParseConfigString(std::string_view ini_text) {
    Config cfg{};
    std::string current_section;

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
            } else if (key == "log_path" && !val.empty()) {
                cfg.log_path = std::string(val);
            } else if (key == "recon_dedup_window_ms") {
                cfg.recon_dedup_window_ms = ParseUint<std::uint32_t>(val, cfg.recon_dedup_window_ms);
            } else if (key == "debug_test_tone") {
                cfg.debug_test_tone = ParseBool(val, cfg.debug_test_tone);
            } else if (key == "volume") {
                cfg.volume = std::clamp(ParseFloat(val, cfg.volume), 0.0f, 1.0f);
            }
        } else if (current_section == "routing") {
            if (key == "mode") {
                cfg.routing_mode = ParseRoutingMode(val);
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
            } else if (key == "aux_send_enabled") {
                cfg.aux_send_enabled = ParseBool(val, cfg.aux_send_enabled);
            } else if (key == "aux_bus_id") {
                cfg.aux_bus_id = ParseUint<std::uint32_t>(val, cfg.aux_bus_id);
            } else if (key == "aux_send_gain") {
                cfg.aux_send_gain = std::clamp(ParseFloat(val, cfg.aux_send_gain), 0.0f, 1.0f);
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
#else
    if (const char* env_val = std::getenv("EDMP_RECON"); env_val != nullptr) {
        cfg.recon_enabled = ParseBool(env_val, cfg.recon_enabled);
    }
#endif

    return cfg;
}

}  // namespace edmp
