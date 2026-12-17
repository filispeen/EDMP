#pragma once

#include "edmp/wwise_abi.h"

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace edmp {

struct CapturedSound3DSample {
    bool found = false;
    std::uint32_t bank_id = 0u;
    std::uint32_t object_id = 0u;
    std::uint32_t object_size = 0u;
    std::uint32_t override_bus_id = 0u;
    std::uint32_t positioning_offset = 0u;
    std::uint8_t u_bits_positioning = 0u;
    std::vector<std::uint8_t> positioning_bytes;  // capped at 256 bytes
};

struct CapturedAttenuationSample {
    bool found = false;
    std::uint32_t bank_id = 0u;
    std::uint32_t object_id = 0u;
    std::uint32_t object_size = 0u;
    std::vector<std::uint8_t> payload_bytes;  // capped at 512 bytes
};

struct Bank3DSchemaInspection {
    bool valid_bkhd_v135 = false;
    std::uint32_t bank_generator_version = 0u;
    std::uint32_t bank_id = 0u;
    std::uint32_t hirc_object_count = 0u;
    CapturedSound3DSample sound_3d{};
    CapturedAttenuationSample attenuation{};
};

inline constexpr std::size_t kMaxSoundPositioningDumpBytes = 256u;
inline constexpr std::size_t kMaxAttenuationDumpBytes = 512u;

// Read-only bounded scanner for BKHD v135 in-memory SoundBanks.
// Finds the first 3D CAkSound (0x02 with uBitsPositioning != 0) and first CAkAttenuation (0x0E).
[[nodiscard]] Bank3DSchemaInspection InspectBankMemoryFor3DSchema(const void* data,
                                                                  std::size_t size) noexcept;

// Formats a Bank3DSchemaInspection into concise log lines (< 4 KB total).
[[nodiscard]] std::vector<std::string> FormatBkhd135SchemaDump(
    const Bank3DSchemaInspection& info);

struct ShipFrameCandidate {
    wwise::AkGameObjectID game_obj = wwise::AK_INVALID_GAME_OBJECT;
    float dist_to_listener = 0.0f;
    float listener_yaw_span_deg = 0.0f;
    float emitter_yaw_span_deg = 0.0f;
    wwise::AkVector position{};
    wwise::AkVector orientation_front{};
    std::uint64_t last_seen_ms = 0u;
};

struct EmitterOrientationSummary {
    bool valid = false;
    float emitter_yaw_span_deg = 0.0f;
    float listener_yaw_span_deg = 0.0f;
    float dist_to_listener = 0.0f;
};

// Tracks listener and emitter yaw spans over a 10-second window to detect
// ship-frame GameObjects that translate with the ship without rotating with head freelook.
class ShipFrameOrientationProbe {
public:
    static constexpr std::uint64_t kWindowMs = 10000u;
    static constexpr std::size_t kMaxTrackedEmitters = 1024u;
    static constexpr float kMaxCandidateDistMeters = 8.0f;
    static constexpr float kMinListenerYawSpanDeg = 25.0f;
    static constexpr float kMaxEmitterYawSpanDeg = 3.0f;

    void OnListenerTransform(const wwise::AkTransform& tf, std::uint64_t now_ms);
    void OnEmitterTransform(wwise::AkGameObjectID game_obj, const wwise::AkTransform& tf,
                            std::uint64_t now_ms);
    void OnUnregisterGameObj(wwise::AkGameObjectID game_obj);
    void OnUnregisterAllGameObj();
    void Clear();

    [[nodiscard]] std::vector<ShipFrameCandidate> GetCandidates(std::uint64_t now_ms,
                                                                std::size_t max_results = 10u) const;
    [[nodiscard]] bool TryGetCandidate(wwise::AkGameObjectID game_obj,
                                       ShipFrameCandidate& out) const;
    [[nodiscard]] EmitterOrientationSummary GetEmitterSummary(wwise::AkGameObjectID game_obj) const;
    [[nodiscard]] float ListenerYawSpanDeg() const noexcept;

    [[nodiscard]] static float ComputeYawDeg(const wwise::AkVector& front) noexcept;
    [[nodiscard]] static float WrapAngleDeltaDeg(float delta_deg) noexcept;

private:
    struct EmitterState {
        wwise::AkVector initial_pos{};
        wwise::AkVector current_pos{};
        wwise::AkVector initial_front{};
        wwise::AkVector current_front{};
        float anchor_yaw_deg = 0.0f;
        float prev_yaw_deg = 0.0f;
        float rel_yaw_deg = 0.0f;
        float min_rel_yaw_deg = 0.0f;
        float max_rel_yaw_deg = 0.0f;
        float listener_anchor_rel_deg = 0.0f;
        float listener_min_rel_deg = 0.0f;
        float listener_max_rel_deg = 0.0f;
        float dist_to_listener = 0.0f;
        std::uint64_t window_start_ms = 0u;
        std::uint64_t last_seen_ms = 0u;
        bool has_listener_ref = false;
    };

    mutable std::mutex mutex_;
    bool listener_valid_ = false;
    wwise::AkVector listener_pos_{};
    float listener_prev_yaw_deg_ = 0.0f;
    float listener_unwrapped_yaw_deg_ = 0.0f;
    float listener_window_min_yaw_deg_ = 0.0f;
    float listener_window_max_yaw_deg_ = 0.0f;
    std::uint64_t listener_window_start_ms_ = 0u;
    std::uint64_t listener_last_seen_ms_ = 0u;
    std::unordered_map<wwise::AkGameObjectID, EmitterState> emitters_;
};

}  // namespace edmp
