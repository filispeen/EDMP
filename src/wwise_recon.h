#pragma once

#include "config.h"
#include "wwise_api.h"
#include "wwise_hirc_inspector.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace edmp {

using wwise::IsEdmpOwnGameObject;

class SourceAuditor;
class HijackManager;

// Original (unhooked / MinHook trampoline) Wwise API pointers for reentrancy-safe calls.
struct WwiseTrampolines {
    WwiseApi::FnPostEventById PostEventById = nullptr;
    WwiseApi::FnStopPlayingID StopPlayingID = nullptr;
    WwiseApi::FnExecuteActionOnEventById ExecuteActionOnEventById = nullptr;
    WwiseApi::FnStopAll StopAll = nullptr;
    WwiseApi::FnSetPosition SetPosition = nullptr;
    WwiseApi::FnSetMultiplePositions SetMultiplePositions = nullptr;
    WwiseApi::FnSetGameObjectOutputBusVolume SetGameObjectOutputBusVolume = nullptr;
    WwiseApi::FnSetObjectObstructionAndOcclusion SetObjectObstructionAndOcclusion = nullptr;
    WwiseApi::FnSetGameObjectAuxSendValues SetGameObjectAuxSendValues = nullptr;
    WwiseApi::FnSetListeners SetListeners = nullptr;
    WwiseApi::FnLoadBankMemoryCopy LoadBankMemoryCopy = nullptr;
};

struct BkhdHeader {
    std::uint32_t chunk_size = 0;
    std::uint32_t bank_generator_version = 0;
    std::uint32_t bank_id = 0;
};

inline constexpr std::uint32_t kBusTagCanopy = 1u << 0;
inline constexpr std::uint32_t kBusTagVacuum = 1u << 1;
inline constexpr std::uint32_t kBusTagMainGameFlow = 1u << 2;
inline constexpr std::uint32_t kBusTagMediaPlayer = 1u << 3;
inline constexpr std::uint32_t kBusTagPlayerLoc = 1u << 4;
inline constexpr std::uint32_t kBusTagHelmet = 1u << 5;

struct HircBusEntry {
    std::uint8_t hirc_type = 0;  // 0x08 = CAkBus, 0x12 = CAkAuxBus
    std::uint32_t bus_id = 0;
    std::uint32_t parent_bus_id = 0;
    std::uint32_t payload_size = 0;
    std::uint32_t tag_flags = 0;
};

struct CapturedAuxSend {
    std::uint32_t aux_bus_id = 0u;
    float gain = 0.0f;
};

struct CapturedEnvAuxState {
    std::uint32_t count = 0u;
    CapturedAuxSend sends[4]{};
    std::uint64_t updated_ms = 0u;
};

struct CapturedGameAudioContext {
    float vacuum_rtpc = 0.0f;
    bool has_vacuum_rtpc = false;
    bool vacuum_state_active = false;
    float cockpit_atmosphere_rtpc = 1.0f;
    bool has_atmosphere_rtpc = false;
    bool saw_pressurized_atmosphere = false;
    bool helmet_on = false;
    std::uint32_t player_location_id = 0u;
    std::uint64_t last_voice_activity_ms = 0u;
    std::uint64_t updated_ms = 0u;
};

struct CapturedListenerTransformState {
    wwise::AkTransform transform{};
    std::uint64_t updated_ms = 0u;
    bool valid = false;
};

// Parses HIRC CAkBus (0x08) and CAkAuxBus (0x12) IDs, parent OverrideBusIds, and DSP state/RTPC tags from an in-memory .bnk buffer.
[[nodiscard]] std::vector<HircBusEntry> ParseBankBusEntries(const void* data,
                                                            std::uint32_t size_bytes);

// Parses the leading BKHD chunk of a Wwise SoundBank buffer.
[[nodiscard]] std::optional<BkhdHeader> ParseBkhdHeader(const void* data,
                                                        std::uint32_t size_bytes) noexcept;

// Reads the first 64 bytes of a .bnk file on disk and parses its BKHD header.
[[nodiscard]] std::optional<BkhdHeader> ParseBkhdFile(const std::filesystem::path& bnk_path);

struct DiskBkhdDiscovery {
    BkhdHeader header{};
    std::filesystem::path file_path;
};

// Recursively scans up to max_files .bnk files under root_dir for a valid BKHD header.
[[nodiscard]] std::optional<DiskBkhdDiscovery> ScanDirectoryForBkhdVersion(
    const std::filesystem::path& root_dir, std::size_t max_files = 64u);

// Formats a raw byte span as lowercase space-separated hex ("48 89 5c ...").
[[nodiscard]] std::string FormatCodeBytesHex(const void* data, std::size_t len);

struct ReconKey {
    std::uint8_t kind = 0;
    std::uint32_t id1 = 0;
    std::uint32_t id2 = 0;
    std::uint64_t game_obj = 0;

    bool operator==(const ReconKey& other) const noexcept = default;
};

struct ReconKeyHash {
    std::size_t operator()(const ReconKey& k) const noexcept {
        std::size_t h = static_cast<std::size_t>(k.kind);
        h ^= static_cast<std::size_t>(k.id1) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        h ^= static_cast<std::size_t>(k.id2) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        h ^= static_cast<std::size_t>(k.game_obj) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        return h;
    }
};

struct ReconDecision {
    bool should_log = true;
    std::uint32_t suppressed_before_this = 0;
};

// Rate-limits and deduplicates repetitive Wwise recon telemetry so edmp_recon.log
// never floods disk during high-frequency RTPC/PostEvent bursts.
class ReconDeduplicator {
public:
    explicit ReconDeduplicator(std::uint32_t window_ms = 1000, std::size_t max_entries = 4096)
        : window_ms_(window_ms), max_entries_(max_entries) {}

    [[nodiscard]] ReconDecision Check(const ReconKey& key, std::uint64_t now_ms);
    void Clear() noexcept;
    [[nodiscard]] std::size_t Size() const noexcept { return entries_.size(); }

private:
    struct Entry {
        std::uint64_t last_logged_ms = 0;
        std::uint32_t suppressed_count = 0;
    };

    std::uint32_t window_ms_;
    std::size_t max_entries_;
    std::unordered_map<ReconKey, Entry, ReconKeyHash> entries_;
};

class WwiseRecon {
public:
    static bool Install(const WwiseApi& api, const Config& cfg);
    static void Uninstall();
    static void LogLine(const std::string& line);
    static void SetLogRotationThresholdBytes(std::uint64_t max_bytes) noexcept;
    static bool IsInstalled() noexcept;

    // Safely dumps leading machine-code bytes of a resolved Wwise export into edmp_recon.log.
    static void LogExportBytes(const char* label, const void* fn_ptr, std::size_t max_bytes = 96u);

    // Active Wwise listener captured from SetDefaultListeners/AddDefaultListener/SetListeners/AddListener.
    static void RecordCapturedListener(wwise::AkGameObjectID listener_id) noexcept;
    [[nodiscard]] static wwise::AkGameObjectID CapturedListenerId() noexcept;
    [[nodiscard]] static bool HasCapturedListener() noexcept;
    static void ResetCapturedListener() noexcept;

    // Tracks whether the game itself has posted a real PostEvent (implying Init.bnk / Master Bus loaded).
    static void RecordObservedPostEvent(wwise::AkGameObjectID game_obj,
                                        wwise::AkPlayingID playing_id) noexcept;
    [[nodiscard]] static bool HasObservedGameEvent() noexcept;
    static void ResetObservedGameEvent() noexcept;

    // Captures live BKHD dwBankGeneratorVersion from LoadBankMemory* / LoadBank* calls.
    static void RecordCapturedBankGeneratorVersion(std::uint32_t version) noexcept;
    [[nodiscard]] static std::uint32_t CapturedBankGeneratorVersion() noexcept;
    static void ResetCapturedBankGeneratorVersion() noexcept;

    // Tracks live CAkBus (0x08) IDs and parent bus IDs captured from Init.bnk.
    static void RecordCapturedBusId(std::uint32_t bus_id, std::uint32_t parent_bus_id = 0u);
    [[nodiscard]] static bool HasCapturedBusId(std::uint32_t bus_id);
    [[nodiscard]] static std::uint32_t CapturedBusParentId(std::uint32_t bus_id);
    static void ResetCapturedBusIds();

    // Captures live non-zero environment AuxBus sends from in-game GameObjects.
    static void RecordCapturedEnvAuxSends(wwise::AkGameObjectID game_obj,
                                          const wwise::AkAuxSendValue* sends,
                                          wwise::AkUInt32 count, std::uint64_t now_ms);
    static void RecordCapturedEmitterPosition(wwise::AkGameObjectID game_obj,
                                              const wwise::AkVector& pos, std::uint64_t now_ms);
    static void ResetCapturedEmitterPositions();
    [[nodiscard]] static edmp::CapturedEnvAuxState CapturedEnvAuxState();
    static void ResetCapturedEnvAuxState();

    // Captures live cockpit vacuum, atmosphere, helmet, location, and COVAS voice telemetry.
    static void RecordObservedRtpc(std::uint32_t rtpc_id, float value, std::uint64_t now_ms);
    static void RecordObservedState(std::uint32_t group_id, std::uint32_t state_id,
                                    std::uint64_t now_ms);
    static void RecordObservedSwitch(std::uint32_t group_id, std::uint32_t switch_id,
                                     std::uint64_t now_ms);
    static void RecordObservedVoiceEvent(const char* event_name, wwise::AkGameObjectID game_obj,
                                         std::uint64_t now_ms);
    [[nodiscard]] static edmp::CapturedGameAudioContext GetCapturedGameAudioContext();
    static void ResetCapturedGameAudioContext();

    // Captures active listener AkTransform from Hook_SetPosition without log spam.
    static void RecordCapturedListenerTransform(wwise::AkGameObjectID game_obj,
                                                const wwise::AkTransform& tf,
                                                std::uint64_t now_ms);
    [[nodiscard]] static edmp::CapturedListenerTransformState GetCapturedListenerTransform();
    static void ResetCapturedListenerTransform();

    // Returns original (g_orig_* trampoline) pointers for reentrancy-safe Wwise calls.
    [[nodiscard]] static WwiseTrampolines GetOriginalTrampolines() noexcept;

    // Always-active O(1) GameObject lifecycle tracking (handles 0x4c0 pool reuse cleanly).
    static void RecordGameObjRegistered(wwise::AkGameObjectID game_obj, const char* name,
                                        std::uint64_t now_ms);
    static void RecordGameObjUnregistered(wwise::AkGameObjectID game_obj);
    static void RecordAllGameObjUnregistered();
    [[nodiscard]] static std::size_t TrackedGameObjectCount();
    [[nodiscard]] static bool IsGameObjectTracked(wwise::AkGameObjectID game_obj);
    static void ResetTrackedGameObjects();

    // BKHD v135 one-shot/bounded 3D schema capture (Hypothesis 1).
    static void ArmBkhd135SchemaCapture(std::uint32_t max_samples = 1u);
    static bool TryCaptureBkhd135FromBankView(const void* data, std::uint32_t size);
    [[nodiscard]] static bool HasCapturedBkhd135Schema() noexcept;

    // Ship-frame orientation probe (Hypothesis 3).
    static void RecordCapturedEmitterTransform(wwise::AkGameObjectID game_obj,
                                               const wwise::AkTransform& tf,
                                               std::uint64_t now_ms);
    [[nodiscard]] static bool TryGetShipFrameCandidate(wwise::AkGameObjectID game_obj,
                                                     ShipFrameCandidate& out);
    [[nodiscard]] static std::vector<ShipFrameCandidate> GetShipFrameCandidates(
        std::uint64_t now_ms, std::size_t max_results = 10u);
    [[nodiscard]] static EmitterOrientationSummary GetEmitterOrientationSummary(
        wwise::AkGameObjectID game_obj);
    static std::size_t DumpShipFrameCandidates(std::uint64_t now_ms = 0u);

    // Global Live Source Auditor (backed by original g_orig_* trampolines).
    [[nodiscard]] static SourceAuditor& Auditor() noexcept;

    // Global Phase D HijackManager (backed by original g_orig_* trampolines).
    [[nodiscard]] static HijackManager& Hijack() noexcept;

    [[nodiscard]] static std::uint64_t NowMonotonicMs() noexcept;
};

}  // namespace edmp
