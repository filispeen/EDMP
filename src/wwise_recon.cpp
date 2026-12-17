#include "wwise_recon.h"
#include "hijack_manager.h"
#include "source_auditor.h"
#include "wwise_bank_builder.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <limits>
#include <mutex>
#include <sstream>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#endif

#if defined(_WIN32) && defined(EDMP_HAS_MINHOOK)
#include <MinHook.h>
#endif

namespace edmp {

std::optional<BkhdHeader> ParseBkhdHeader(const void* data, std::uint32_t size_bytes) noexcept {
    if (!data || size_bytes < 16u) {
        return std::nullopt;
    }
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    if (bytes[0] != 'B' || bytes[1] != 'K' || bytes[2] != 'H' || bytes[3] != 'D') {
        return std::nullopt;
    }
    auto read_le32 = [](const std::uint8_t* p) noexcept -> std::uint32_t {
        return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8u) |
               (static_cast<std::uint32_t>(p[2]) << 16u) |
               (static_cast<std::uint32_t>(p[3]) << 24u);
    };
    BkhdHeader hdr{};
    hdr.chunk_size = read_le32(bytes + 4);
    if (hdr.chunk_size < 8u) {
        return std::nullopt;
    }
    hdr.bank_generator_version = read_le32(bytes + 8);
    hdr.bank_id = read_le32(bytes + 12);
    return hdr;
}

std::vector<HircBusEntry> ParseBankBusEntries(const void* data, std::uint32_t size_bytes) {
    std::vector<HircBusEntry> out;
    if (!data || size_bytes < 12u) {
        return out;
    }
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    auto read_le32 = [](const std::uint8_t* p) noexcept -> std::uint32_t {
        return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8u) |
               (static_cast<std::uint32_t>(p[2]) << 16u) |
               (static_cast<std::uint32_t>(p[3]) << 24u);
    };

    std::size_t offset = 0u;
    while (offset + 8u <= size_bytes) {
        const std::uint32_t chunk_size = read_le32(bytes + offset + 4u);
        const std::size_t chunk_start = offset + 8u;
        if (chunk_size > static_cast<std::size_t>(size_bytes) - chunk_start) {
            break;
        }

        if (bytes[offset] == 'H' && bytes[offset + 1u] == 'I' && bytes[offset + 2u] == 'R' &&
            bytes[offset + 3u] == 'C' && chunk_size >= 4u) {
            const std::size_t chunk_end = chunk_start + chunk_size;
            const std::uint32_t raw_count = read_le32(bytes + chunk_start);
            const std::uint32_t obj_count = std::min<std::uint32_t>(raw_count, 65536u);
            std::size_t cursor = chunk_start + 4u;
            for (std::uint32_t i = 0u; i < obj_count && cursor + 5u <= chunk_end; ++i) {
                const std::uint8_t hirc_type = bytes[cursor];
                const std::uint32_t sec_size = read_le32(bytes + cursor + 1u);
                const std::size_t payload_start = cursor + 5u;
                if (sec_size < 4u || sec_size > chunk_end - payload_start) {
                    break;
                }
                if ((hirc_type == 0x08u || hirc_type == 0x12u) && sec_size >= 8u) {
                    const std::uint32_t bus_id = read_le32(bytes + payload_start);
                    const std::uint32_t parent_bus_id = read_le32(bytes + payload_start + 4u);
                    std::uint32_t tag_flags = 0u;
                    for (std::size_t off = 0u; off + 4u <= sec_size; ++off) {
                        const std::uint32_t w = read_le32(bytes + payload_start + off);
                        switch (w) {
                            case 0xBCF9566Fu:
                                tag_flags |= kBusTagCanopy;
                                break;
                            case 0x66ED1701u:
                                tag_flags |= kBusTagVacuum;
                                break;
                            case 0xDB34E0D4u:
                                tag_flags |= kBusTagMainGameFlow;
                                break;
                            case 0x39687993u:
                                tag_flags |= kBusTagMediaPlayer;
                                break;
                            case 0xC10E8C4Cu:
                                tag_flags |= kBusTagPlayerLoc;
                                break;
                            case 0x8E24E444u:
                                tag_flags |= kBusTagHelmet;
                                break;
                            default:
                                break;
                        }
                    }
                    out.push_back(HircBusEntry{hirc_type, bus_id, parent_bus_id, sec_size, tag_flags});
                }
                cursor = payload_start + sec_size;
            }
        }

        offset = chunk_start + chunk_size;
    }
    return out;
}

std::optional<BkhdHeader> ParseBkhdFile(const std::filesystem::path& bnk_path) {
    std::ifstream ifs(bnk_path, std::ios::binary);
    if (!ifs.is_open()) {
        return std::nullopt;
    }
    std::uint8_t buf[64]{};
    ifs.read(reinterpret_cast<char*>(buf), sizeof(buf));
    const std::streamsize got = ifs.gcount();
    if (got < 16) {
        return std::nullopt;
    }
    return ParseBkhdHeader(buf, static_cast<std::uint32_t>(got));
}

std::optional<DiskBkhdDiscovery> ScanDirectoryForBkhdVersion(
    const std::filesystem::path& root_dir, std::size_t max_files) {
    std::error_code ec;
    if (root_dir.empty() || !std::filesystem::exists(root_dir, ec) ||
        !std::filesystem::is_directory(root_dir, ec)) {
        return std::nullopt;
    }

    std::size_t checked = 0u;
    std::filesystem::recursive_directory_iterator it(
        root_dir, std::filesystem::directory_options::skip_permission_denied, ec);
    std::filesystem::recursive_directory_iterator end{};
    for (; !ec && it != end && checked < max_files; it.increment(ec)) {
        if (ec) {
            break;
        }
        std::error_code entry_ec;
        if (!it->is_regular_file(entry_ec) || entry_ec) {
            continue;
        }
        std::string ext = it->path().extension().string();
        for (char& ch : ext) {
            if (ch >= 'A' && ch <= 'Z') {
                ch = static_cast<char>(ch - 'A' + 'a');
            }
        }
        if (ext != ".bnk") {
            continue;
        }
        ++checked;
        if (const auto hdr = ParseBkhdFile(it->path());
            hdr.has_value() && hdr->bank_generator_version > 0u) {
            return DiskBkhdDiscovery{*hdr, it->path()};
        }
    }
    return std::nullopt;
}

std::string FormatCodeBytesHex(const void* data, std::size_t len) {
    if (!data || len == 0u) {
        return {};
    }
    static constexpr char kHex[] = "0123456789abcdef";
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    std::string out;
    out.reserve(len * 3u);
    for (std::size_t i = 0; i < len; ++i) {
        if (i > 0u) {
            out.push_back(' ');
        }
        out.push_back(kHex[(bytes[i] >> 4u) & 0x0Fu]);
        out.push_back(kHex[bytes[i] & 0x0Fu]);
    }
    return out;
}

ReconDecision ReconDeduplicator::Check(const ReconKey& key, std::uint64_t now_ms) {
    if (window_ms_ == 0) {
        return ReconDecision{true, 0};
    }

    auto it = entries_.find(key);
    if (it == entries_.end()) {
        if (entries_.size() >= max_entries_) {
            entries_.clear();
        }
        entries_.emplace(key, Entry{now_ms, 0});
        return ReconDecision{true, 0};
    }

    Entry& entry = it->second;
    if (now_ms >= entry.last_logged_ms && (now_ms - entry.last_logged_ms) >= window_ms_) {
        const std::uint32_t suppressed = entry.suppressed_count;
        entry.last_logged_ms = now_ms;
        entry.suppressed_count = 0;
        return ReconDecision{true, suppressed};
    }

    ++entry.suppressed_count;
    return ReconDecision{false, 0};
}

void ReconDeduplicator::Clear() noexcept { entries_.clear(); }

namespace {

std::mutex g_log_mutex;
std::ofstream g_log_stream;
ReconDeduplicator g_dedup(1000, 16384);
std::atomic<bool> g_installed{false};
std::atomic<bool> g_verbose_hooks{false};
std::uint64_t g_start_ms = 0;
std::filesystem::path g_log_path;
std::uint64_t g_log_bytes_written = 0u;
std::uint64_t g_max_log_bytes = 4ULL * 1024ULL * 1024ULL;
std::uint64_t g_last_flush_ms = 0u;
std::string g_last_log_message;
std::uint64_t g_last_log_repeat_count = 0u;
std::atomic<wwise::AkGameObjectID> g_captured_listener_id{wwise::AK_INVALID_GAME_OBJECT};
std::mutex g_trampoline_mutex;
WwiseTrampolines g_published_trampolines{};
std::mutex g_lifecycle_mutex;
constexpr std::size_t kMaxTrackedGameObjects = 4096u;
std::unordered_set<wwise::AkGameObjectID> g_tracked_game_objects;
std::atomic<bool> g_observed_game_event{false};
std::atomic<std::uint32_t> g_captured_bank_version{0u};
std::mutex g_bus_set_mutex;
std::unordered_set<std::uint32_t> g_captured_bus_ids;
std::unordered_map<std::uint32_t, std::uint32_t> g_captured_bus_parents;
std::mutex g_env_aux_mutex;
constexpr std::size_t kMaxEnvEmitters = 1024u;
constexpr std::size_t kMaxEmitterPositions = 2048u;
constexpr std::uint64_t kEnvAuxWindowMs = 2000u;
constexpr std::uint64_t kEmitterPosWindowMs = 5000u;
struct EmitterAuxEntry {
    std::uint32_t count = 0u;
    CapturedAuxSend sends[4]{};
    std::uint64_t last_seen_ms = 0u;
};
struct EmitterPosEntry {
    wwise::AkVector pos{};
    std::uint64_t updated_ms = 0u;
};
std::unordered_map<wwise::AkGameObjectID, EmitterAuxEntry> g_env_emitters;
std::unordered_map<wwise::AkGameObjectID, EmitterPosEntry> g_emitter_positions;
std::uint64_t g_env_latest_ms = 0u;

std::mutex g_game_ctx_mutex;
edmp::CapturedGameAudioContext g_game_ctx{};
std::mutex g_listener_tf_mutex;
edmp::CapturedListenerTransformState g_listener_tf{};
ShipFrameOrientationProbe g_ship_frame_probe;
std::atomic<std::uint32_t> g_bkhd135_sound_budget{0u};
std::atomic<std::uint32_t> g_bkhd135_atten_budget{0u};
std::mutex g_bkhd135_cache_mutex;
Bank3DSchemaInspection g_bkhd135_cached{};

bool TryConsumeAtomicBudget(std::atomic<std::uint32_t>& budget) noexcept {
    std::uint32_t cur = budget.load(std::memory_order_acquire);
    while (cur > 0u) {
        if (budget.compare_exchange_weak(cur, cur - 1u, std::memory_order_acq_rel,
                                         std::memory_order_acquire)) {
            return true;
        }
    }
    return false;
}

constexpr std::uint32_t kIdCockpitAtmosphere = 0xBCF9566Fu;
constexpr std::uint32_t kIdInsideVacuum = 0x66ED1701u;
constexpr std::uint32_t kIdPlayerLocation = 0xC10E8C4Cu;
constexpr std::uint32_t kIdHelmetOn = 0x8E24E444u;

float NormalizeRtpc01(float value) noexcept {
    if (!std::isfinite(value)) {
        return 0.0f;
    }
    const float scaled = (value > 1.5f) ? (value * 0.01f) : value;
    return std::clamp(scaled, 0.0f, 1.0f);
}

bool ContainsAsciiInsensitive(const char* haystack, std::string_view needle) noexcept {
    if (!haystack || needle.empty()) {
        return false;
    }
    const std::string_view hs(haystack);
    if (hs.size() < needle.size()) {
        return false;
    }
    for (std::size_t i = 0u; i + needle.size() <= hs.size(); ++i) {
        bool match = true;
        for (std::size_t j = 0u; j < needle.size(); ++j) {
            const char a = static_cast<char>(
                std::tolower(static_cast<unsigned char>(hs[i + j])));
            const char b = static_cast<char>(
                std::tolower(static_cast<unsigned char>(needle[j])));
            if (a != b) {
                match = false;
                break;
            }
        }
        if (match) {
            return true;
        }
    }
    return false;
}

bool IsTruthyStateHash(std::uint32_t state_id) noexcept {
    return state_id == 1u || state_id == WwiseFnv1_32("yes") || state_id == WwiseFnv1_32("true") ||
           state_id == WwiseFnv1_32("on") || state_id == WwiseFnv1_32("vacuum") ||
           state_id == WwiseFnv1_32("breached") || state_id == WwiseFnv1_32("helmet_on") ||
           state_id == WwiseFnv1_32("pressurized") || state_id == WwiseFnv1_32("normal") ||
           state_id == WwiseFnv1_32("intact");
}

bool IsFalsyStateHash(std::uint32_t state_id) noexcept {
    return state_id == 0u || state_id == WwiseFnv1_32("no") || state_id == WwiseFnv1_32("false") ||
           state_id == WwiseFnv1_32("off") || state_id == WwiseFnv1_32("none") ||
           state_id == WwiseFnv1_32("helmet_off") || state_id == WwiseFnv1_32("depressurized") ||
           state_id == WwiseFnv1_32("depressurised");
}

bool IsVacuumBreachStateHash(std::uint32_t state_id) noexcept {
    return state_id == 1u || state_id == WwiseFnv1_32("yes") || state_id == WwiseFnv1_32("true") ||
           state_id == WwiseFnv1_32("on") || state_id == WwiseFnv1_32("vacuum") ||
           state_id == WwiseFnv1_32("breached");
}

bool IsAtmospherePressurizedHash(std::uint32_t state_id) noexcept {
    return state_id == WwiseFnv1_32("pressurized") || state_id == WwiseFnv1_32("pressurised") ||
           state_id == WwiseFnv1_32("normal") || state_id == WwiseFnv1_32("intact") ||
           state_id == WwiseFnv1_32("yes") || state_id == WwiseFnv1_32("true") ||
           state_id == WwiseFnv1_32("on");
}

bool IsAtmosphereBreachedHash(std::uint32_t state_id) noexcept {
    return state_id == WwiseFnv1_32("breached") || state_id == WwiseFnv1_32("vacuum") ||
           state_id == WwiseFnv1_32("depressurized") || state_id == WwiseFnv1_32("depressurised") ||
           state_id == WwiseFnv1_32("no") || state_id == WwiseFnv1_32("false") ||
           state_id == WwiseFnv1_32("off") || state_id == WwiseFnv1_32("none");
}


std::uint64_t NowMs() noexcept {
    using namespace std::chrono;
    return static_cast<std::uint64_t>(
        duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

void WriteFormattedLineLocked(std::uint64_t now_ms, const std::string& line) {
    const std::uint64_t elapsed = (now_ms >= g_start_ms) ? (now_ms - g_start_ms) : 0u;
    std::ostringstream oss;
    oss << "[" << std::setw(8) << elapsed << "ms] " << line << '\n';
    const std::string formatted = oss.str();
    g_log_stream.write(formatted.data(), static_cast<std::streamsize>(formatted.size()));
    g_log_bytes_written += static_cast<std::uint64_t>(formatted.size());
    if (now_ms >= g_last_flush_ms && (now_ms - g_last_flush_ms) >= 1000u) {
        g_log_stream.flush();
        g_last_flush_ms = now_ms;
    }
}

void EmitLogLineLocked(const std::string& line) {
    if (!g_log_stream.is_open()) {
        return;
    }
    const std::uint64_t now_ms = NowMs();
    if (g_max_log_bytes > 0u && g_log_bytes_written >= g_max_log_bytes && !g_log_path.empty()) {
        g_log_stream.flush();
        g_log_stream.close();
        std::filesystem::path prev_path = g_log_path;
        prev_path += ".prev";
        std::error_code ec;
        std::filesystem::remove(prev_path, ec);
        std::filesystem::rename(g_log_path, prev_path, ec);
        g_log_stream.open(g_log_path, std::ios::out | std::ios::trunc);
        g_log_bytes_written = 0u;
        g_last_flush_ms = now_ms;
        if (!g_log_stream.is_open()) {
            return;
        }
        WriteFormattedLineLocked(now_ms, "Log rotated (previous log saved to .prev)");
    }
    WriteFormattedLineLocked(now_ms, line);
}

void FlushRepeatSummaryLocked() {
    if (g_last_log_repeat_count > 1u) {
        const std::string summary =
            "(x" + std::to_string(g_last_log_repeat_count) + ") " + g_last_log_message;
        g_last_log_repeat_count = 0u;
        EmitLogLineLocked(summary);
    }
}

void WriteLogLocked(const std::string& line) {
    if (!g_log_stream.is_open()) {
        return;
    }
    if (g_last_log_repeat_count > 0u && line == g_last_log_message) {
        ++g_last_log_repeat_count;
        return;
    }
    FlushRepeatSummaryLocked();
    g_last_log_message = line;
    g_last_log_repeat_count = 1u;
    EmitLogLineLocked(line);
}

#if defined(_WIN32) && defined(EDMP_HAS_MINHOOK)

enum ReconKind : std::uint8_t {
    kPostEventId = 1,
    kPostEventAnsi = 2,
    kSetRtpcId = 3,
    kSetRtpcAnsi = 4,
    kSetStateId = 5,
    kSetStateAnsi = 6,
    kSetSwitchId = 7,
    kSetSwitchAnsi = 8,
    kSetAuxSends = 9,
    kLoadBankCopy = 10,
    kLoadBankView = 11,
    kSetDefaultListeners = 12,
    kAddDefaultListener = 13,
    kSetListeners = 14,
    kAddListener = 15,
    kLoadBankAnsi = 16,
    kLoadBankWide = 17,
    kLoadBankId = 18,
    kRegisterGameObj = 19,
    kUnregisterGameObj = 20,
    kUnregisterAllGameObj = 21,
    kExecuteActionOnEvent = 22,
    kStopAll = 23,
};

WwiseApi::FnPostEventById g_orig_post_event_id = nullptr;
WwiseApi::FnPostEventByAnsi g_orig_post_event_ansi = nullptr;
WwiseApi::FnSetRTPCValueById g_orig_set_rtpc_id = nullptr;
WwiseApi::FnSetRTPCValueByAnsi g_orig_set_rtpc_ansi = nullptr;
WwiseApi::FnSetStateById g_orig_set_state_id = nullptr;
WwiseApi::FnSetStateByAnsi g_orig_set_state_ansi = nullptr;
WwiseApi::FnSetSwitchById g_orig_set_switch_id = nullptr;
WwiseApi::FnSetSwitchByAnsi g_orig_set_switch_ansi = nullptr;
WwiseApi::FnSetGameObjectAuxSendValues g_orig_set_aux_sends = nullptr;
WwiseApi::FnLoadBankMemoryCopy g_orig_load_bank_copy = nullptr;
WwiseApi::FnLoadBankMemoryCopyAsync g_orig_load_bank_copy_async = nullptr;
WwiseApi::FnLoadBankMemoryView g_orig_load_bank_view = nullptr;
WwiseApi::FnLoadBankMemoryViewAsync g_orig_load_bank_view_async = nullptr;
WwiseApi::FnSetDefaultListeners g_orig_set_default_listeners = nullptr;
WwiseApi::FnAddDefaultListener g_orig_add_default_listener = nullptr;
WwiseApi::FnSetListeners g_orig_set_listeners = nullptr;
WwiseApi::FnAddListener g_orig_add_listener = nullptr;
WwiseApi::FnSetPosition g_orig_set_position = nullptr;
WwiseApi::FnSetMultiplePositions g_orig_set_multiple_positions = nullptr;
WwiseApi::FnLoadBankAnsi g_orig_load_bank_ansi = nullptr;
WwiseApi::FnLoadBankAnsiAsync g_orig_load_bank_ansi_async = nullptr;
WwiseApi::FnLoadBankWide g_orig_load_bank_wide = nullptr;
WwiseApi::FnLoadBankId g_orig_load_bank_id = nullptr;
WwiseApi::FnRegisterGameObj g_orig_register_game_obj = nullptr;
WwiseApi::FnRegisterGameObjAnsi g_orig_register_game_obj_ansi = nullptr;
WwiseApi::FnUnregisterGameObj g_orig_unregister_game_obj = nullptr;
WwiseApi::FnUnregisterAllGameObj g_orig_unregister_all_game_obj = nullptr;
WwiseApi::FnSetGameObjectOutputBusVolume g_orig_set_game_obj_output_bus_vol = nullptr;
WwiseApi::FnSetObjectObstructionAndOcclusion g_orig_set_obj_obstruction_occlusion = nullptr;
WwiseApi::FnExecuteActionOnEventById g_orig_execute_action_on_event_id = nullptr;
WwiseApi::FnStopAll g_orig_stop_all = nullptr;

std::vector<void*> g_hooked_targets;
bool g_mh_initialized = false;

wwise::AkPlayingID Hook_PostEventById(wwise::AkUniqueID eventId, wwise::AkGameObjectID gameObj,
                                      wwise::AkUInt32 flags, wwise::AkCallbackFunc cb, void* cookie,
                                      wwise::AkUInt32 extCount, wwise::AkExternalSourceInfo* ext,
                                      wwise::AkPlayingID playingId) {
    const auto res =
        g_orig_post_event_id(eventId, gameObj, flags, cb, cookie, extCount, ext, playingId);
    const std::uint64_t now_ms = NowMs();
    WwiseRecon::RecordObservedPostEvent(gameObj, res);
    if (!IsEdmpOwnGameObject(gameObj)) {
        WwiseRecon::Auditor().Registry().OnPostEvent(gameObj, eventId, now_ms);
        WwiseRecon::Auditor().EnforceSoloOnEmitter(gameObj);
        if (res != wwise::AK_INVALID_PLAYING_ID) {
            (void)WwiseRecon::Hijack().OnPostEvent(gameObj, eventId, res, now_ms);
        }
    }
    if (!g_verbose_hooks.load(std::memory_order_relaxed)) {
        return res;
    }
    std::lock_guard<std::mutex> lk(g_log_mutex);
    const auto d = g_dedup.Check({kPostEventId, eventId, 0, gameObj}, NowMs());
    if (d.should_log) {
        std::ostringstream oss;
        oss << "PostEvent(ID) event=0x" << std::hex << eventId << " gameObj=0x" << gameObj
            << " -> playingId=" << std::dec << res;
        if (d.suppressed_before_this > 0) {
            oss << " (suppressed=" << d.suppressed_before_this << ")";
        }
        WriteLogLocked(oss.str());
    }
    return res;
}

wwise::AkPlayingID Hook_PostEventByAnsi(const char* name, wwise::AkGameObjectID gameObj,
                                        wwise::AkUInt32 flags, wwise::AkCallbackFunc cb,
                                        void* cookie, wwise::AkUInt32 extCount,
                                        wwise::AkExternalSourceInfo* ext,
                                        wwise::AkPlayingID playingId) {
    const auto res =
        g_orig_post_event_ansi(name, gameObj, flags, cb, cookie, extCount, ext, playingId);
    const std::uint64_t now_ms = NowMs();
    WwiseRecon::RecordObservedPostEvent(gameObj, res);
    WwiseRecon::RecordObservedVoiceEvent(name, gameObj, now_ms);
    if (!g_verbose_hooks.load(std::memory_order_relaxed)) {
        return res;
    }
    std::lock_guard<std::mutex> lk(g_log_mutex);
    const std::uint32_t name_hash =
        name ? static_cast<std::uint32_t>(std::hash<std::string_view>{}(name)) : 0u;
    const auto d = g_dedup.Check({kPostEventAnsi, name_hash, 0, gameObj}, now_ms);
    if (d.should_log) {
        std::ostringstream oss;
        oss << "PostEvent(ANSI) name=\"" << (name ? name : "<null>") << "\" gameObj=0x" << std::hex
            << gameObj << " -> playingId=" << std::dec << res;
        if (d.suppressed_before_this > 0) {
            oss << " (suppressed=" << d.suppressed_before_this << ")";
        }
        WriteLogLocked(oss.str());
    }
    return res;
}

wwise::AKRESULT Hook_SetRTPCValueById(wwise::AkRtpcID rtpcId, wwise::AkRtpcValue val,
                                      wwise::AkGameObjectID gameObj, wwise::AkTimeMs dur,
                                      wwise::AkCurveInterpolation curve, bool bypass) {
    const auto res = g_orig_set_rtpc_id(rtpcId, val, gameObj, dur, curve, bypass);
    const std::uint64_t now_ms = NowMs();
    WwiseRecon::RecordObservedRtpc(rtpcId, val, now_ms);
    if (!g_verbose_hooks.load(std::memory_order_relaxed)) {
        return res;
    }
    std::lock_guard<std::mutex> lk(g_log_mutex);
    const auto d = g_dedup.Check({kSetRtpcId, rtpcId, 0, 0}, now_ms);
    if (d.should_log) {
        std::ostringstream oss;
        oss << "SetRTPCValue(ID) rtpc=0x" << std::hex << rtpcId << " val=" << std::dec << val
            << " gameObj=0x" << std::hex << gameObj;
        if (d.suppressed_before_this > 0) {
            oss << " (suppressed=" << std::dec << d.suppressed_before_this << ")";
        }
        WriteLogLocked(oss.str());
    }
    return res;
}

wwise::AKRESULT Hook_SetRTPCValueByAnsi(const char* name, wwise::AkRtpcValue val,
                                        wwise::AkGameObjectID gameObj, wwise::AkTimeMs dur,
                                        wwise::AkCurveInterpolation curve, bool bypass) {
    const auto res = g_orig_set_rtpc_ansi(name, val, gameObj, dur, curve, bypass);
    const std::uint64_t now_ms = NowMs();
    if (name) {
        WwiseRecon::RecordObservedRtpc(WwiseFnv1_32(name), val, now_ms);
    }
    if (!g_verbose_hooks.load(std::memory_order_relaxed)) {
        return res;
    }
    std::lock_guard<std::mutex> lk(g_log_mutex);
    const std::uint32_t name_hash =
        name ? static_cast<std::uint32_t>(std::hash<std::string_view>{}(name)) : 0u;
    const auto d = g_dedup.Check({kSetRtpcAnsi, name_hash, 0, gameObj}, now_ms);
    if (d.should_log) {
        std::ostringstream oss;
        oss << "SetRTPCValue(ANSI) name=\"" << (name ? name : "<null>") << "\" val=" << val
            << " gameObj=0x" << std::hex << gameObj;
        WriteLogLocked(oss.str());
    }
    return res;
}

wwise::AKRESULT Hook_SetStateById(wwise::AkStateGroupID group, wwise::AkStateID state) {
    const auto res = g_orig_set_state_id(group, state);
    const std::uint64_t now_ms = NowMs();
    WwiseRecon::RecordObservedState(group, state, now_ms);
    if (!g_verbose_hooks.load(std::memory_order_relaxed)) {
        return res;
    }
    std::lock_guard<std::mutex> lk(g_log_mutex);
    const auto d = g_dedup.Check({kSetStateId, group, state, 0}, now_ms);
    if (d.should_log) {
        std::ostringstream oss;
        oss << "SetState(ID) group=0x" << std::hex << group << " state=0x" << state;
        WriteLogLocked(oss.str());
    }
    return res;
}

wwise::AKRESULT Hook_SetStateByAnsi(const char* group, const char* state) {
    const auto res = g_orig_set_state_ansi(group, state);
    if (group && state) {
        WwiseRecon::RecordObservedState(WwiseFnv1_32(group), WwiseFnv1_32(state), NowMs());
    }
    if (!g_verbose_hooks.load(std::memory_order_relaxed)) {
        return res;
    }
    std::lock_guard<std::mutex> lk(g_log_mutex);
    const std::uint32_t g_hash = group ? WwiseFnv1_32(group) : 0u;
    const std::uint32_t s_hash = state ? WwiseFnv1_32(state) : 0u;
    const auto d = g_dedup.Check({kSetStateAnsi, g_hash, s_hash, 0u}, NowMs());
    if (d.should_log) {
        std::ostringstream oss;
        oss << "SetState(ANSI) group=\"" << (group ? group : "<null>") << "\" state=\""
            << (state ? state : "<null>") << "\"";
        WriteLogLocked(oss.str());
    }
    return res;
}

wwise::AKRESULT Hook_SetSwitchById(wwise::AkSwitchGroupID group, wwise::AkSwitchStateID sw,
                                   wwise::AkGameObjectID gameObj) {
    const auto res = g_orig_set_switch_id(group, sw, gameObj);
    const std::uint64_t now_ms = NowMs();
    WwiseRecon::RecordObservedSwitch(group, sw, now_ms);
    if (!g_verbose_hooks.load(std::memory_order_relaxed)) {
        return res;
    }
    std::lock_guard<std::mutex> lk(g_log_mutex);
    const auto d = g_dedup.Check({kSetSwitchId, group, sw, 0}, now_ms);
    if (d.should_log) {
        std::ostringstream oss;
        oss << "SetSwitch(ID) group=0x" << std::hex << group << " switch=0x" << sw
            << " gameObj=0x" << gameObj;
        WriteLogLocked(oss.str());
    }
    return res;
}

wwise::AKRESULT Hook_SetSwitchByAnsi(const char* group, const char* sw,
                                     wwise::AkGameObjectID gameObj) {
    const auto res = g_orig_set_switch_ansi(group, sw, gameObj);
    if (group && sw) {
        WwiseRecon::RecordObservedSwitch(WwiseFnv1_32(group), WwiseFnv1_32(sw), NowMs());
    }
    if (!g_verbose_hooks.load(std::memory_order_relaxed)) {
        return res;
    }
    std::lock_guard<std::mutex> lk(g_log_mutex);
    const std::uint32_t g_hash = group ? WwiseFnv1_32(group) : 0u;
    const std::uint32_t s_hash = sw ? WwiseFnv1_32(sw) : 0u;
    const auto d = g_dedup.Check({kSetSwitchAnsi, g_hash, s_hash, gameObj}, NowMs());
    if (d.should_log) {
        std::ostringstream oss;
        oss << "SetSwitch(ANSI) group=\"" << (group ? group : "<null>") << "\" switch=\""
            << (sw ? sw : "<null>") << "\" gameObj=0x" << std::hex << gameObj;
        WriteLogLocked(oss.str());
    }
    return res;
}

wwise::AKRESULT Hook_SetGameObjectAuxSendValues(wwise::AkGameObjectID gameObj,
                                                wwise::AkAuxSendValue* sends,
                                                wwise::AkUInt32 count) {
    const auto res = g_orig_set_aux_sends(gameObj, sends, count);
    const std::uint64_t now_ms = NowMs();
    WwiseRecon::RecordCapturedEnvAuxSends(gameObj, sends, count, now_ms);
    if (!IsEdmpOwnGameObject(gameObj)) {
        WwiseRecon::Auditor().Registry().OnSetAuxSendValues(gameObj, sends, count, now_ms);
        if (res == wwise::AK_Success) {
            WwiseRecon::Hijack().OnSetAuxSendValues(gameObj, sends, count);
        }
    }
    if (!IsEdmpOwnGameObject(gameObj) && !g_verbose_hooks.load(std::memory_order_relaxed)) {
        return res;
    }
    std::lock_guard<std::mutex> lk(g_log_mutex);
    const std::uint32_t first_bus = (sends && count > 0) ? sends[0].auxBusID : 0u;
    const std::uint64_t dedup_obj = (IsEdmpOwnGameObject(gameObj)) ? gameObj : 0u;
    const auto d = g_dedup.Check({kSetAuxSends, first_bus, count, dedup_obj}, NowMs());
    if (d.should_log) {
        std::ostringstream oss;
        oss << "SetGameObjectAuxSendValues gameObj=0x" << std::hex << gameObj
            << " count=" << std::dec << count;
        if (sends && count > 0) {
            bool wrote_any = false;
            for (wwise::AkUInt32 i = 0; i < count && i < 4u; ++i) {
                if (sends[i].auxBusID != 0u && sends[i].fControlValue > 0.001f) {
                    oss << " aux[" << i << "]=0x" << std::hex << sends[i].auxBusID << "@"
                        << std::dec << sends[i].fControlValue;
                    wrote_any = true;
                }
            }
            if (!wrote_any) {
                oss << " firstAuxBus=0x" << std::hex << sends[0].auxBusID
                    << " gain=" << std::dec << sends[0].fControlValue;
            }
        }
        WriteLogLocked(oss.str());
    }
    return res;
}

void LogBankLoad(const char* tag, const void* data, wwise::AkUInt32 size, wwise::AkBankID bankId,
                 wwise::AKRESULT res) {
    const auto bkhd = ParseBkhdHeader(data, size);
    if (bkhd.has_value() && bkhd->bank_generator_version > 0u) {
        WwiseRecon::RecordCapturedBankGeneratorVersion(bkhd->bank_generator_version);
    }
    const auto buses = ParseBankBusEntries(data, size);
    for (const auto& entry : buses) {
        if (entry.hirc_type == 0x08u) {
            WwiseRecon::RecordCapturedBusId(entry.bus_id, entry.parent_bus_id);
        }
    }

    std::lock_guard<std::mutex> lk(g_log_mutex);
    std::ostringstream oss;
    oss << tag << " size=" << size << " outBankId=0x" << std::hex << bankId
        << " res=" << std::dec << static_cast<int>(res);
    if (bkhd.has_value()) {
        oss << " BKHD{chunkSize=" << bkhd->chunk_size
            << ", dwBankGeneratorVersion=" << bkhd->bank_generator_version << " (0x" << std::hex
            << bkhd->bank_generator_version << "), bankId=0x" << bkhd->bank_id << "}";
    }
    if (!buses.empty()) {
        oss << " buses=" << std::dec << buses.size();
    }
    WriteLogLocked(oss.str());

    if (!g_verbose_hooks.load(std::memory_order_relaxed)) {
        return;
    }

    for (const auto& entry : buses) {
        std::ostringstream bss;
        bss << "InitBus type=" << (entry.hirc_type == 0x12u ? "AuxBus" : "Bus") << " id=0x"
            << std::hex << entry.bus_id << " parent=0x" << entry.parent_bus_id
            << " sz=" << std::dec << entry.payload_size;
        if (entry.tag_flags != 0u) {
            bss << " tags=[";
            bool first_tag = true;
            auto add_tag = [&](std::uint32_t bit, const char* name) {
                if ((entry.tag_flags & bit) != 0u) {
                    if (!first_tag) {
                        bss << ',';
                    }
                    bss << name;
                    first_tag = false;
                }
            };
            add_tag(kBusTagCanopy, "canopy");
            add_tag(kBusTagVacuum, "vacuum");
            add_tag(kBusTagMainGameFlow, "flow");
            add_tag(kBusTagMediaPlayer, "media");
            add_tag(kBusTagPlayerLoc, "loc");
            add_tag(kBusTagHelmet, "helmet");
            bss << ']';
        }
        WriteLogLocked(bss.str());
    }
}

wwise::AKRESULT Hook_LoadBankMemoryCopy(const void* data, wwise::AkUInt32 size,
                                        wwise::AkBankID& outBankId) {
    const auto res = g_orig_load_bank_copy(data, size, outBankId);
    LogBankLoad("LoadBankMemoryCopy", data, size, outBankId, res);
    return res;
}

wwise::AKRESULT Hook_LoadBankMemoryCopyAsync(const void* data, wwise::AkUInt32 size,
                                             wwise::AkBankCallbackFunc cb, void* cookie,
                                             wwise::AkBankID& outBankId) {
    const auto res = g_orig_load_bank_copy_async(data, size, cb, cookie, outBankId);
    LogBankLoad("LoadBankMemoryCopy(Async)", data, size, outBankId, res);
    return res;
}

wwise::AKRESULT Hook_LoadBankMemoryView(const void* data, wwise::AkUInt32 size,
                                        wwise::AkBankID& outBankId) {
    const auto res = g_orig_load_bank_view(data, size, outBankId);
    LogBankLoad("LoadBankMemoryView", data, size, outBankId, res);
    WwiseRecon::TryCaptureBkhd135FromBankView(data, size);
    return res;
}

wwise::AKRESULT Hook_LoadBankMemoryViewAsync(const void* data, wwise::AkUInt32 size,
                                             wwise::AkBankCallbackFunc cb, void* cookie,
                                             wwise::AkBankID& outBankId) {
    const auto res = g_orig_load_bank_view_async(data, size, cb, cookie, outBankId);
    LogBankLoad("LoadBankMemoryView(Async)", data, size, outBankId, res);
    WwiseRecon::TryCaptureBkhd135FromBankView(data, size);
    return res;
}

wwise::AKRESULT Hook_SetDefaultListeners(const wwise::AkGameObjectID* listenerIds,
                                         wwise::AkUInt32 count) {
    const auto res = g_orig_set_default_listeners(listenerIds, count);
    if (res == wwise::AK_Success) {
        WwiseRecon::Auditor().Registry().OnSetDefaultListeners(listenerIds, count);
        WwiseRecon::Hijack().OnSetDefaultListeners(listenerIds, count);
        if (listenerIds && count > 0u) {
            WwiseRecon::RecordCapturedListener(listenerIds[0]);
        }
    }
    std::lock_guard<std::mutex> lk(g_log_mutex);
    const wwise::AkGameObjectID first =
        (listenerIds && count > 0u) ? listenerIds[0] : wwise::AK_INVALID_GAME_OBJECT;
    const auto d = g_dedup.Check({kSetDefaultListeners, count, 0u, first}, NowMs());
    if (d.should_log) {
        std::ostringstream oss;
        oss << "SetDefaultListeners count=" << count << " first=0x" << std::hex << first
            << " -> AKRESULT=" << std::dec << static_cast<int>(res);
        WriteLogLocked(oss.str());
    }
    return res;
}

wwise::AKRESULT Hook_AddDefaultListener(wwise::AkGameObjectID listenerId) {
    const auto res = g_orig_add_default_listener(listenerId);
    if (res == wwise::AK_Success) {
        WwiseRecon::RecordCapturedListener(listenerId);
        WwiseRecon::Auditor().Registry().OnAddDefaultListener(listenerId);
        WwiseRecon::Hijack().OnAddDefaultListener(listenerId);
    }
    std::lock_guard<std::mutex> lk(g_log_mutex);
    const auto d = g_dedup.Check({kAddDefaultListener, 0u, 0u, listenerId}, NowMs());
    if (d.should_log) {
        std::ostringstream oss;
        oss << "AddDefaultListener listener=0x" << std::hex << listenerId
            << " -> AKRESULT=" << std::dec << static_cast<int>(res);
        WriteLogLocked(oss.str());
    }
    return res;
}

wwise::AKRESULT Hook_SetListeners(wwise::AkGameObjectID emitterId,
                                  const wwise::AkGameObjectID* listenerIds,
                                  wwise::AkUInt32 count) {
    const auto res = g_orig_set_listeners(emitterId, listenerIds, count);
    if (res == wwise::AK_Success) {
        if (!IsEdmpOwnGameObject(emitterId)) {
            WwiseRecon::Auditor().Registry().OnSetListeners(emitterId, listenerIds, count);
            WwiseRecon::Hijack().OnSetListeners(emitterId, listenerIds, count);
        }
        if (listenerIds && count > 0u) {
            WwiseRecon::RecordCapturedListener(listenerIds[0]);
        }
    }
    if (!g_verbose_hooks.load(std::memory_order_relaxed)) {
        return res;
    }
    std::lock_guard<std::mutex> lk(g_log_mutex);
    const wwise::AkGameObjectID first =
        (listenerIds && count > 0u) ? listenerIds[0] : wwise::AK_INVALID_GAME_OBJECT;
    const auto d = g_dedup.Check({kSetListeners, count, 0u, first}, NowMs());
    if (d.should_log) {
        std::ostringstream oss;
        oss << "SetListeners emitter=0x" << std::hex << emitterId << " count=" << std::dec << count
            << " first=0x" << std::hex << first << " -> AKRESULT=" << std::dec
            << static_cast<int>(res);
        WriteLogLocked(oss.str());
    }
    return res;
}

wwise::AKRESULT Hook_AddListener(wwise::AkGameObjectID emitterId,
                                 wwise::AkGameObjectID listenerId) {
    const auto res = g_orig_add_listener(emitterId, listenerId);
    if (res == wwise::AK_Success) {
        if (!IsEdmpOwnGameObject(emitterId)) {
            WwiseRecon::Auditor().Registry().OnAddListener(emitterId, listenerId);
            WwiseRecon::Hijack().OnAddListener(emitterId, listenerId);
        }
        WwiseRecon::RecordCapturedListener(listenerId);
    }
    if (!g_verbose_hooks.load(std::memory_order_relaxed)) {
        return res;
    }
    std::lock_guard<std::mutex> lk(g_log_mutex);
    const auto d = g_dedup.Check({kAddListener, 0u, 0u, listenerId}, NowMs());
    if (d.should_log) {
        std::ostringstream oss;
        oss << "AddListener emitter=0x" << std::hex << emitterId << " listener=0x" << listenerId
            << " -> AKRESULT=" << std::dec << static_cast<int>(res);
        WriteLogLocked(oss.str());
    }
    return res;
}

wwise::AKRESULT Hook_SetPosition(wwise::AkGameObjectID gameObj,
                                 const wwise::AkTransform& position) {
    wwise::AkTransform effective_tf = position;
    const std::uint64_t now_ms = NowMs();
    const bool is_game_obj = !IsEdmpOwnGameObject(gameObj);
    const wwise::AkGameObjectID listener =
        g_captured_listener_id.load(std::memory_order_acquire);
    const bool is_listener =
        is_game_obj && (listener != wwise::AK_INVALID_GAME_OBJECT && gameObj == listener);
    if (is_game_obj && !is_listener) {
        (void)WwiseRecon::Auditor().InterceptSetPosition(gameObj, position, now_ms, effective_tf);
    }
    const auto res = g_orig_set_position(gameObj, effective_tf);
    if (res == wwise::AK_Success && is_game_obj) {
        if (is_listener) {
            WwiseRecon::RecordCapturedListenerTransform(gameObj, position, now_ms);
        } else {
            WwiseRecon::RecordCapturedEmitterTransform(gameObj, position, now_ms);
            WwiseRecon::Hijack().OnSetPosition(gameObj, effective_tf);
        }
    }
    return res;
}

wwise::AKRESULT Hook_SetMultiplePositions(wwise::AkGameObjectID gameObj,
                                          const wwise::AkTransform* positions,
                                          wwise::AkUInt16 numPositions,
                                          wwise::MultiPositionType multiPosType) {
    wwise::AkTransform brought_tf{};
    bool overridden = false;
    if (positions && numPositions > 0u && !IsEdmpOwnGameObject(gameObj)) {
        overridden = WwiseRecon::Auditor().InterceptSetMultiplePositions(
            gameObj, positions, numPositions, multiPosType, NowMs(), brought_tf);
    }
    const auto res =
        overridden
            ? g_orig_set_multiple_positions(gameObj, &brought_tf, 1u,
                                            wwise::MultiPositionType_SingleSource)
            : g_orig_set_multiple_positions(gameObj, positions, numPositions, multiPosType);
    if (res == wwise::AK_Success && positions && numPositions > 0u &&
        !IsEdmpOwnGameObject(gameObj)) {
        const std::uint64_t now_ms = NowMs();
        const auto listener_tf = WwiseRecon::GetCapturedListenerTransform();
        wwise::AkVector best_pos = positions[0].position;
        if (listener_tf.valid && std::isfinite(listener_tf.transform.position.X) &&
            std::isfinite(listener_tf.transform.position.Y) &&
            std::isfinite(listener_tf.transform.position.Z)) {
            const wwise::AkVector lp = listener_tf.transform.position;
            double best_dist_sq = std::numeric_limits<double>::infinity();
            const wwise::AkUInt16 scan_count = std::min<wwise::AkUInt16>(numPositions, 16u);
            for (wwise::AkUInt16 i = 0u; i < scan_count; ++i) {
                const wwise::AkVector p = positions[i].position;
                if (!std::isfinite(p.X) || !std::isfinite(p.Y) || !std::isfinite(p.Z)) {
                    continue;
                }
                const double dx = static_cast<double>(p.X) - static_cast<double>(lp.X);
                const double dy = static_cast<double>(p.Y) - static_cast<double>(lp.Y);
                const double dz = static_cast<double>(p.Z) - static_cast<double>(lp.Z);
                const double d2 = dx * dx + dy * dy + dz * dz;
                if (d2 < best_dist_sq) {
                    best_dist_sq = d2;
                    best_pos = p;
                }
            }
        }
        WwiseRecon::RecordCapturedEmitterPosition(gameObj, best_pos, now_ms);
        if (overridden) {
            WwiseRecon::Hijack().OnSetMultiplePositions(gameObj, &brought_tf, 1u,
                                                        wwise::MultiPositionType_SingleSource);
        } else {
            WwiseRecon::Hijack().OnSetMultiplePositions(gameObj, positions, numPositions,
                                                        multiPosType);
        }
    }
    return res;
}

wwise::AKRESULT Hook_LoadBankAnsi(const char* name, wwise::AkBankID& outBankId) {
    const auto res = g_orig_load_bank_ansi(name, outBankId);
    std::lock_guard<std::mutex> lk(g_log_mutex);
    std::ostringstream oss;
    oss << "LoadBank(ANSI) name=\"" << (name ? name : "<null>") << "\" outBankId=0x" << std::hex
        << outBankId << " res=" << std::dec << static_cast<int>(res);
    WriteLogLocked(oss.str());
    return res;
}

wwise::AKRESULT Hook_LoadBankAnsiAsync(const char* name, wwise::AkBankCallbackFunc cb, void* cookie,
                                     wwise::AkBankID& outBankId) {
    const auto res = g_orig_load_bank_ansi_async(name, cb, cookie, outBankId);
    std::lock_guard<std::mutex> lk(g_log_mutex);
    std::ostringstream oss;
    oss << "LoadBank(ANSI,Async) name=\"" << (name ? name : "<null>") << "\" outBankId=0x"
        << std::hex << outBankId << " res=" << std::dec << static_cast<int>(res);
    WriteLogLocked(oss.str());
    return res;
}

wwise::AKRESULT Hook_LoadBankWide(const wwise::AkOSChar* name, wwise::AkBankID& outBankId) {
    const auto res = g_orig_load_bank_wide(name, outBankId);
    std::string narrow;
    if (name) {
        for (const wwise::AkOSChar* p = name; *p != 0 && narrow.size() < 128u; ++p) {
            narrow.push_back((*p >= 32 && *p < 127) ? static_cast<char>(*p) : '?');
        }
    }
    std::lock_guard<std::mutex> lk(g_log_mutex);
    std::ostringstream oss;
    oss << "LoadBank(Wide) name=\"" << (name ? narrow.c_str() : "<null>") << "\" outBankId=0x"
        << std::hex << outBankId << " res=" << std::dec << static_cast<int>(res);
    WriteLogLocked(oss.str());
    return res;
}

wwise::AKRESULT Hook_LoadBankId(wwise::AkBankID bankId) {
    const auto res = g_orig_load_bank_id(bankId);
    if (!g_verbose_hooks.load(std::memory_order_relaxed)) {
        return res;
    }
    std::lock_guard<std::mutex> lk(g_log_mutex);
    const auto d = g_dedup.Check({kLoadBankId, bankId, 0u, 0u}, NowMs());
    if (d.should_log) {
        std::ostringstream oss;
        oss << "LoadBank(ID) bankId=0x" << std::hex << bankId << " res=" << std::dec
            << static_cast<int>(res);
        WriteLogLocked(oss.str());
    }
    return res;
}

wwise::AKRESULT Hook_RegisterGameObj(wwise::AkGameObjectID gameObj) {
    const auto res = g_orig_register_game_obj(gameObj);
    if (res == wwise::AK_Success && !IsEdmpOwnGameObject(gameObj)) {
        WwiseRecon::RecordGameObjRegistered(gameObj, nullptr, NowMs());
    }
    if (!g_verbose_hooks.load(std::memory_order_relaxed) || IsEdmpOwnGameObject(gameObj)) {
        return res;
    }
    std::lock_guard<std::mutex> lk(g_log_mutex);
    const auto d = g_dedup.Check({kRegisterGameObj, 0u, 0u, gameObj}, NowMs());
    if (d.should_log) {
        std::ostringstream oss;
        oss << "RegisterGameObj gameObj=0x" << std::hex << gameObj << " -> AKRESULT=" << std::dec
            << static_cast<int>(res);
        WriteLogLocked(oss.str());
    }
    return res;
}

wwise::AKRESULT Hook_RegisterGameObjAnsi(wwise::AkGameObjectID gameObj, const char* name) {
    const auto res = g_orig_register_game_obj_ansi(gameObj, name);
    if (res == wwise::AK_Success && !IsEdmpOwnGameObject(gameObj)) {
        WwiseRecon::RecordGameObjRegistered(gameObj, name, NowMs());
    }
    if (!g_verbose_hooks.load(std::memory_order_relaxed) || IsEdmpOwnGameObject(gameObj)) {
        return res;
    }
    std::lock_guard<std::mutex> lk(g_log_mutex);
    const std::uint32_t name_hash = name ? WwiseFnv1_32(name) : 0u;
    const auto d = g_dedup.Check({kRegisterGameObj, name_hash, 1u, gameObj}, NowMs());
    if (d.should_log) {
        std::ostringstream oss;
        oss << "RegisterGameObj(ANSI) gameObj=0x" << std::hex << gameObj << " name=\""
            << (name ? name : "<null>") << "\" -> AKRESULT=" << std::dec << static_cast<int>(res);
        WriteLogLocked(oss.str());
    }
    return res;
}

wwise::AKRESULT Hook_UnregisterGameObj(wwise::AkGameObjectID gameObj) {
    const auto res = g_orig_unregister_game_obj(gameObj);
    if (!IsEdmpOwnGameObject(gameObj)) {
        WwiseRecon::RecordGameObjUnregistered(gameObj);
        WwiseRecon::Hijack().OnUnregisterGameObj(gameObj, NowMs());
    }
    if (!g_verbose_hooks.load(std::memory_order_relaxed) || IsEdmpOwnGameObject(gameObj)) {
        return res;
    }
    std::lock_guard<std::mutex> lk(g_log_mutex);
    const auto d = g_dedup.Check({kUnregisterGameObj, 0u, 0u, gameObj}, NowMs());
    if (d.should_log) {
        std::ostringstream oss;
        oss << "UnregisterGameObj gameObj=0x" << std::hex << gameObj << " -> AKRESULT=" << std::dec
            << static_cast<int>(res);
        WriteLogLocked(oss.str());
    }
    return res;
}

wwise::AKRESULT Hook_UnregisterAllGameObj() {
    const auto res = g_orig_unregister_all_game_obj();
    WwiseRecon::RecordAllGameObjUnregistered();
    WwiseRecon::Hijack().OnUnregisterAllGameObj(NowMs());
    if (!g_verbose_hooks.load(std::memory_order_relaxed)) {
        return res;
    }
    std::lock_guard<std::mutex> lk(g_log_mutex);
    const auto d = g_dedup.Check({kUnregisterAllGameObj, 0u, 0u, 0u}, NowMs());
    if (d.should_log) {
        std::ostringstream oss;
        oss << "UnregisterAllGameObj -> AKRESULT=" << std::dec << static_cast<int>(res);
        WriteLogLocked(oss.str());
    }
    return res;
}

wwise::AKRESULT Hook_SetGameObjectOutputBusVolume(wwise::AkGameObjectID emitterObjId,
                                                  wwise::AkGameObjectID listenerObjId,
                                                  wwise::AkReal32 controlValue) {
    float effective_vol = WwiseRecon::Auditor().InterceptOutputBusVolume(
        emitterObjId, listenerObjId, controlValue, NowMs());
    if (WwiseRecon::Hijack().OnSetOutputBusVolume(emitterObjId, listenerObjId, controlValue)) {
        effective_vol = 0.0f;
    }
    return g_orig_set_game_obj_output_bus_vol(emitterObjId, listenerObjId, effective_vol);
}

wwise::AKRESULT Hook_SetObjectObstructionAndOcclusion(wwise::AkGameObjectID emitterObjId,
                                                      wwise::AkGameObjectID listenerObjId,
                                                      wwise::AkReal32 obstructionLevel,
                                                      wwise::AkReal32 occlusionLevel) {
    if (!IsEdmpOwnGameObject(emitterObjId)) {
        WwiseRecon::Auditor().Registry().OnSetObstructionOcclusion(
            emitterObjId, listenerObjId, obstructionLevel, occlusionLevel, NowMs());
        WwiseRecon::Hijack().OnSetObstructionOcclusion(emitterObjId, listenerObjId,
                                                       obstructionLevel, occlusionLevel);
    }
    return g_orig_set_obj_obstruction_occlusion(emitterObjId, listenerObjId, obstructionLevel,
                                                occlusionLevel);
}

wwise::AKRESULT Hook_ExecuteActionOnEventById(wwise::AkUniqueID eventId,
                                              wwise::AkActionOnEventType actionType,
                                              wwise::AkGameObjectID gameObj,
                                              wwise::AkTimeMs transitionDuration,
                                              wwise::AkCurveInterpolation fadeCurve,
                                              wwise::AkPlayingID playingId) {
    const auto res = g_orig_execute_action_on_event_id(eventId, actionType, gameObj,
                                                       transitionDuration, fadeCurve, playingId);
    if (res == wwise::AK_Success && !IsEdmpOwnGameObject(gameObj)) {
        WwiseRecon::Hijack().OnExecuteActionOnEvent(gameObj, eventId, actionType, NowMs());
    }
    if (!g_verbose_hooks.load(std::memory_order_relaxed) || IsEdmpOwnGameObject(gameObj)) {
        return res;
    }
    std::lock_guard<std::mutex> lk(g_log_mutex);
    const auto d = g_dedup.Check(
        {kExecuteActionOnEvent, eventId, static_cast<std::uint32_t>(actionType), gameObj}, NowMs());
    if (d.should_log) {
        std::ostringstream oss;
        oss << "ExecuteActionOnEvent(ID) event=0x" << std::hex << eventId
            << " action=" << std::dec << static_cast<int>(actionType) << " gameObj=0x" << std::hex
            << gameObj << " playingId=" << std::dec << playingId
            << " -> AKRESULT=" << static_cast<int>(res);
        WriteLogLocked(oss.str());
    }
    return res;
}

void Hook_StopAll(wwise::AkGameObjectID gameObj) {
    g_orig_stop_all(gameObj);
    if (!g_verbose_hooks.load(std::memory_order_relaxed) || IsEdmpOwnGameObject(gameObj)) {
        return;
    }
    std::lock_guard<std::mutex> lk(g_log_mutex);
    const auto d = g_dedup.Check({kStopAll, 0u, 0u, gameObj}, NowMs());
    if (d.should_log) {
        std::ostringstream oss;
        oss << "StopAll gameObj=0x" << std::hex << gameObj;
        WriteLogLocked(oss.str());
    }
}

template <typename Fn>
void TryHook(Fn target, Fn detour, Fn* original, const char* label,
             std::vector<std::string>& log_lines) {
    if (!target) {
        return;
    }
    void* pTarget = reinterpret_cast<void*>(target);
    if (std::find(g_hooked_targets.begin(), g_hooked_targets.end(), pTarget) !=
        g_hooked_targets.end()) {
        log_lines.push_back(std::string("Skipped ICF-aliased hook target: ") + label);
        return;
    }
    const MH_STATUS create_st = MH_CreateHook(pTarget, reinterpret_cast<void*>(detour),
                                              reinterpret_cast<void**>(original));
    if (create_st == MH_OK) {
        if (MH_EnableHook(pTarget) == MH_OK) {
            g_hooked_targets.push_back(pTarget);
            log_lines.push_back(std::string("Hooked ") + label);
        } else {
            MH_RemoveHook(pTarget);
            log_lines.push_back(std::string("MH_EnableHook failed (cleaned up): ") + label);
        }
    } else if (create_st == MH_ERROR_ALREADY_CREATED) {
        log_lines.push_back(std::string("Skipped already-hooked target: ") + label);
    }
}

#endif  // _WIN32 && EDMP_HAS_MINHOOK

}  // namespace

bool WwiseRecon::Install(const WwiseApi& api, const Config& cfg) {
    if (g_installed.load(std::memory_order_acquire)) {
        return true;
    }

    g_observed_game_event.store(false, std::memory_order_release);
    g_captured_bank_version.store(0u, std::memory_order_release);
    ResetCapturedBusIds();
    ResetCapturedEnvAuxState();
    ResetCapturedEmitterPositions();
    ResetCapturedGameAudioContext();
    ResetCapturedListenerTransform();
    ResetTrackedGameObjects();
    g_ship_frame_probe.Clear();
    {
        std::lock_guard<std::mutex> lk(g_bkhd135_cache_mutex);
        g_bkhd135_cached = Bank3DSchemaInspection{};
    }
    const std::uint32_t initial_bkhd_budget = cfg.recon_enabled ? 2u : 0u;
    g_bkhd135_sound_budget.store(initial_bkhd_budget, std::memory_order_release);
    g_bkhd135_atten_budget.store(initial_bkhd_budget, std::memory_order_release);

    {
        std::lock_guard<std::mutex> lk(g_log_mutex);
        g_start_ms = NowMs();
        g_last_flush_ms = g_start_ms;
        g_log_bytes_written = 0u;
        g_last_log_message.clear();
        g_last_log_repeat_count = 0u;
        g_log_path = cfg.log_path;
        const std::uint32_t max_mb = std::clamp(cfg.max_log_size_mb, 1u, 100u);
        g_max_log_bytes = static_cast<std::uint64_t>(max_mb) * 1024ULL * 1024ULL;
        g_verbose_hooks.store(cfg.recon_verbose_hooks, std::memory_order_release);
        g_dedup = ReconDeduplicator(cfg.recon_dedup_window_ms, 16384u);
        g_log_stream.open(cfg.log_path, std::ios::out | std::ios::trunc);
        std::ostringstream init_oss;
        init_oss << "EDMP Recon initialized (verboseHooks="
                 << (cfg.recon_verbose_hooks ? 1 : 0) << ", maxLogMB=" << max_mb << ")";
        WriteLogLocked(init_oss.str());
    }

#if defined(_WIN32) && defined(EDMP_HAS_MINHOOK)
    const MH_STATUS mh_init = MH_Initialize();
    if (mh_init != MH_OK && mh_init != MH_ERROR_ALREADY_INITIALIZED) {
        LogLine("MinHook MH_Initialize failed; recon hooks disabled (fail-open)");
        std::lock_guard<std::mutex> lk(g_log_mutex);
        if (g_log_stream.is_open()) {
            g_log_stream.flush();
            g_log_stream.close();
        }
        return false;
    }
    g_mh_initialized = (mh_init == MH_OK);
    // Install hooks without holding g_log_mutex to avoid MinHook thread-freeze deadlock.
    std::vector<std::string> hook_logs;
    hook_logs.reserve(32u);
    TryHook(api.PostEventById, &Hook_PostEventById, &g_orig_post_event_id, "PostEvent(ID)",
            hook_logs);
    TryHook(api.PostEventByAnsi, &Hook_PostEventByAnsi, &g_orig_post_event_ansi,
            "PostEvent(ANSI)", hook_logs);
    TryHook(api.SetRTPCValueById, &Hook_SetRTPCValueById, &g_orig_set_rtpc_id,
            "SetRTPCValue(ID)", hook_logs);
    TryHook(api.SetRTPCValueByAnsi, &Hook_SetRTPCValueByAnsi, &g_orig_set_rtpc_ansi,
            "SetRTPCValue(ANSI)", hook_logs);
    TryHook(api.SetStateById, &Hook_SetStateById, &g_orig_set_state_id, "SetState(ID)",
            hook_logs);
    TryHook(api.SetStateByAnsi, &Hook_SetStateByAnsi, &g_orig_set_state_ansi, "SetState(ANSI)",
            hook_logs);
    TryHook(api.SetSwitchById, &Hook_SetSwitchById, &g_orig_set_switch_id, "SetSwitch(ID)",
            hook_logs);
    TryHook(api.SetSwitchByAnsi, &Hook_SetSwitchByAnsi, &g_orig_set_switch_ansi,
            "SetSwitch(ANSI)", hook_logs);
    TryHook(api.SetGameObjectAuxSendValues, &Hook_SetGameObjectAuxSendValues,
            &g_orig_set_aux_sends, "SetGameObjectAuxSendValues", hook_logs);
    TryHook(api.LoadBankMemoryCopy, &Hook_LoadBankMemoryCopy, &g_orig_load_bank_copy,
            "LoadBankMemoryCopy", hook_logs);
    TryHook(api.LoadBankMemoryCopyAsync, &Hook_LoadBankMemoryCopyAsync,
            &g_orig_load_bank_copy_async, "LoadBankMemoryCopy(Async)", hook_logs);
    TryHook(api.LoadBankMemoryView, &Hook_LoadBankMemoryView, &g_orig_load_bank_view,
            "LoadBankMemoryView", hook_logs);
    TryHook(api.LoadBankMemoryViewAsync, &Hook_LoadBankMemoryViewAsync,
            &g_orig_load_bank_view_async, "LoadBankMemoryView(Async)", hook_logs);
    TryHook(api.SetDefaultListeners, &Hook_SetDefaultListeners, &g_orig_set_default_listeners,
            "SetDefaultListeners", hook_logs);
    TryHook(api.AddDefaultListener, &Hook_AddDefaultListener, &g_orig_add_default_listener,
            "AddDefaultListener", hook_logs);
    TryHook(api.SetListeners, &Hook_SetListeners, &g_orig_set_listeners, "SetListeners",
            hook_logs);
    TryHook(api.AddListener, &Hook_AddListener, &g_orig_add_listener, "AddListener", hook_logs);
    TryHook(api.SetPosition, &Hook_SetPosition, &g_orig_set_position, "SetPosition", hook_logs);
    TryHook(api.SetMultiplePositions, &Hook_SetMultiplePositions,
            &g_orig_set_multiple_positions, "SetMultiplePositions", hook_logs);
    TryHook(api.LoadBankAnsi, &Hook_LoadBankAnsi, &g_orig_load_bank_ansi, "LoadBank(ANSI)",
            hook_logs);
    TryHook(api.LoadBankAnsiAsync, &Hook_LoadBankAnsiAsync, &g_orig_load_bank_ansi_async,
            "LoadBank(ANSI,Async)", hook_logs);
    TryHook(api.LoadBankWide, &Hook_LoadBankWide, &g_orig_load_bank_wide, "LoadBank(Wide)",
            hook_logs);
    TryHook(api.LoadBankId, &Hook_LoadBankId, &g_orig_load_bank_id, "LoadBank(ID)", hook_logs);
    TryHook(api.RegisterGameObj, &Hook_RegisterGameObj, &g_orig_register_game_obj,
            "RegisterGameObj", hook_logs);
    TryHook(api.RegisterGameObjAnsi, &Hook_RegisterGameObjAnsi, &g_orig_register_game_obj_ansi,
            "RegisterGameObj(ANSI)", hook_logs);
    TryHook(api.UnregisterGameObj, &Hook_UnregisterGameObj, &g_orig_unregister_game_obj,
            "UnregisterGameObj", hook_logs);
    TryHook(api.UnregisterAllGameObj, &Hook_UnregisterAllGameObj, &g_orig_unregister_all_game_obj,
            "UnregisterAllGameObj", hook_logs);
    TryHook(api.SetGameObjectOutputBusVolume, &Hook_SetGameObjectOutputBusVolume,
            &g_orig_set_game_obj_output_bus_vol, "SetGameObjectOutputBusVolume", hook_logs);
    TryHook(api.SetObjectObstructionAndOcclusion, &Hook_SetObjectObstructionAndOcclusion,
            &g_orig_set_obj_obstruction_occlusion, "SetObjectObstructionAndOcclusion", hook_logs);
    TryHook(api.ExecuteActionOnEventById, &Hook_ExecuteActionOnEventById,
            &g_orig_execute_action_on_event_id, "ExecuteActionOnEvent(ID)", hook_logs);
    TryHook(api.StopAll, &Hook_StopAll, &g_orig_stop_all, "StopAll", hook_logs);
    {
        std::lock_guard<std::mutex> lk(g_log_mutex);
        for (const auto& line : hook_logs) {
            WriteLogLocked(line);
        }
    }
#else
    (void)api;
    LogLine("MinHook not linked in this build; recon hooks skipped (log-only mode)");
#endif

    {
        WwiseTrampolines published{};
#if defined(_WIN32) && defined(EDMP_HAS_MINHOOK)
        published.PostEventById = g_orig_post_event_id ? g_orig_post_event_id : api.PostEventById;
        published.StopPlayingID = api.StopPlayingID;
        published.ExecuteActionOnEventById = g_orig_execute_action_on_event_id
                                                 ? g_orig_execute_action_on_event_id
                                                 : api.ExecuteActionOnEventById;
        published.StopAll = g_orig_stop_all ? g_orig_stop_all : api.StopAll;
        published.SetPosition = g_orig_set_position ? g_orig_set_position : api.SetPosition;
        published.SetMultiplePositions =
            g_orig_set_multiple_positions ? g_orig_set_multiple_positions : api.SetMultiplePositions;
        published.SetGameObjectOutputBusVolume = g_orig_set_game_obj_output_bus_vol
                                                     ? g_orig_set_game_obj_output_bus_vol
                                                     : api.SetGameObjectOutputBusVolume;
        published.SetObjectObstructionAndOcclusion = g_orig_set_obj_obstruction_occlusion
                                                         ? g_orig_set_obj_obstruction_occlusion
                                                         : api.SetObjectObstructionAndOcclusion;
        published.SetGameObjectAuxSendValues =
            g_orig_set_aux_sends ? g_orig_set_aux_sends : api.SetGameObjectAuxSendValues;
        published.SetListeners = g_orig_set_listeners ? g_orig_set_listeners : api.SetListeners;
        published.LoadBankMemoryCopy =
            g_orig_load_bank_copy ? g_orig_load_bank_copy : api.LoadBankMemoryCopy;
#else
        published.PostEventById = api.PostEventById;
        published.StopPlayingID = api.StopPlayingID;
        published.ExecuteActionOnEventById = api.ExecuteActionOnEventById;
        published.StopAll = api.StopAll;
        published.SetPosition = api.SetPosition;
        published.SetMultiplePositions = api.SetMultiplePositions;
        published.SetGameObjectOutputBusVolume = api.SetGameObjectOutputBusVolume;
        published.SetObjectObstructionAndOcclusion = api.SetObjectObstructionAndOcclusion;
        published.SetGameObjectAuxSendValues = api.SetGameObjectAuxSendValues;
        published.SetListeners = api.SetListeners;
        published.LoadBankMemoryCopy = api.LoadBankMemoryCopy;
#endif
        {
            std::lock_guard<std::mutex> lk(g_trampoline_mutex);
            g_published_trampolines = published;
        }
        AuditorWwiseOps ops{};
        ops.post_event_by_id = published.PostEventById;
        ops.stop_playing_id = published.StopPlayingID;
        ops.execute_action_on_event_by_id = published.ExecuteActionOnEventById;
        ops.stop_all = published.StopAll;
        ops.set_position = published.SetPosition;
        ops.set_multiple_positions = published.SetMultiplePositions;
        ops.set_output_bus_volume = published.SetGameObjectOutputBusVolume;
        ops.set_obstruction_occlusion = published.SetObjectObstructionAndOcclusion;
        ops.log_line = &WwiseRecon::LogLine;
        WwiseRecon::Auditor().SetOps(ops);
    }
    g_installed.store(true, std::memory_order_release);
    return true;
}

void WwiseRecon::LogExportBytes(const char* label, const void* fn_ptr, std::size_t max_bytes) {
    if (!label || !fn_ptr || max_bytes == 0u) {
        return;
    }
#ifdef _WIN32
    MEMORY_BASIC_INFORMATION mbi{};
    if (::VirtualQuery(fn_ptr, &mbi, sizeof(mbi)) == 0u || mbi.State != MEM_COMMIT) {
        LogLine(std::string("ExportBytes ") + label + ": unreadable memory");
        return;
    }
    const DWORD prot = mbi.Protect & 0xFFu;
    const bool readable = (prot == PAGE_READONLY || prot == PAGE_READWRITE ||
                           prot == PAGE_WRITECOPY || prot == PAGE_EXECUTE_READ ||
                           prot == PAGE_EXECUTE_READWRITE || prot == PAGE_EXECUTE_WRITECOPY);
    if (!readable || (mbi.Protect & PAGE_GUARD) != 0u) {
        LogLine(std::string("ExportBytes ") + label + ": page not readable");
        return;
    }
    const auto base = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress);
    const auto addr = reinterpret_cast<std::uintptr_t>(fn_ptr);
    const std::size_t avail = static_cast<std::size_t>((base + mbi.RegionSize) - addr);
    const std::size_t count = (avail < max_bytes) ? avail : max_bytes;
    std::ostringstream oss;
    oss << "ExportBytes " << label << " (" << count << "B @ 0x" << std::hex << addr << "): "
        << FormatCodeBytesHex(fn_ptr, count);
    LogLine(oss.str());
#else
    (void)label;
    (void)fn_ptr;
    (void)max_bytes;
#endif
}

void WwiseRecon::Uninstall() {
    if (!g_installed.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
#if defined(_WIN32) && defined(EDMP_HAS_MINHOOK)
    // Disable hooks first so no new game-thread hook calls enter Hijack/Auditor during teardown,
    // while keeping g_orig_* trampolines valid for DisableAll/ResetAll below.
    for (void* target : g_hooked_targets) {
        MH_DisableHook(target);
    }
#endif
    const std::uint64_t teardown_ms = NowMs();
    WwiseRecon::Hijack().SetEnabled(false, teardown_ms);
    WwiseRecon::Hijack().DisableAll(/*immediate=*/true, teardown_ms);
    WwiseRecon::Hijack().SetDispatch(HijackOrigDispatch{});
    WwiseRecon::Auditor().ResetAll();
    WwiseRecon::Auditor().SetOps(AuditorWwiseOps{});
    {
        std::lock_guard<std::mutex> lk(g_trampoline_mutex);
        g_published_trampolines = WwiseTrampolines{};
    }

#if defined(_WIN32) && defined(EDMP_HAS_MINHOOK)
    for (void* target : g_hooked_targets) {
        MH_RemoveHook(target);
    }
    g_hooked_targets.clear();
    {
        std::lock_guard<std::mutex> lk(g_trampoline_mutex);
        g_orig_post_event_id = nullptr;
    g_orig_post_event_ansi = nullptr;
    g_orig_set_rtpc_id = nullptr;
    g_orig_set_rtpc_ansi = nullptr;
    g_orig_set_state_id = nullptr;
    g_orig_set_state_ansi = nullptr;
    g_orig_set_switch_id = nullptr;
    g_orig_set_switch_ansi = nullptr;
    g_orig_set_aux_sends = nullptr;
    g_orig_load_bank_copy = nullptr;
    g_orig_load_bank_copy_async = nullptr;
    g_orig_load_bank_view = nullptr;
    g_orig_load_bank_view_async = nullptr;
    g_orig_set_default_listeners = nullptr;
    g_orig_add_default_listener = nullptr;
    g_orig_set_listeners = nullptr;
    g_orig_add_listener = nullptr;
    g_orig_set_position = nullptr;
    g_orig_set_multiple_positions = nullptr;
    g_orig_load_bank_ansi = nullptr;
    g_orig_load_bank_ansi_async = nullptr;
    g_orig_load_bank_wide = nullptr;
    g_orig_load_bank_id = nullptr;
    g_orig_register_game_obj = nullptr;
    g_orig_register_game_obj_ansi = nullptr;
    g_orig_unregister_game_obj = nullptr;
    g_orig_unregister_all_game_obj = nullptr;
    g_orig_set_game_obj_output_bus_vol = nullptr;
    g_orig_set_obj_obstruction_occlusion = nullptr;
    g_orig_execute_action_on_event_id = nullptr;
        g_orig_stop_all = nullptr;
    }
    if (g_mh_initialized) {
        MH_Uninitialize();
        g_mh_initialized = false;
    }
#endif

    {
        std::lock_guard<std::mutex> lk(g_log_mutex);
        WriteLogLocked("EDMP Recon shut down cleanly");
        FlushRepeatSummaryLocked();
        if (g_log_stream.is_open()) {
            g_log_stream.flush();
            g_log_stream.close();
        }
        g_verbose_hooks.store(false, std::memory_order_release);
        g_log_bytes_written = 0u;
        g_last_log_message.clear();
        g_last_log_repeat_count = 0u;
        g_log_path.clear();
        g_dedup.Clear();
    }
    g_captured_listener_id.store(wwise::AK_INVALID_GAME_OBJECT, std::memory_order_release);
    g_observed_game_event.store(false, std::memory_order_release);
    g_captured_bank_version.store(0u, std::memory_order_release);
    ResetCapturedBusIds();
    ResetCapturedEnvAuxState();
    ResetCapturedEmitterPositions();
    ResetCapturedGameAudioContext();
    ResetCapturedListenerTransform();
    ResetTrackedGameObjects();
    g_ship_frame_probe.Clear();
    g_bkhd135_sound_budget.store(0u, std::memory_order_release);
    g_bkhd135_atten_budget.store(0u, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(g_bkhd135_cache_mutex);
        g_bkhd135_cached = Bank3DSchemaInspection{};
    }
}

void WwiseRecon::LogLine(const std::string& line) {
    std::lock_guard<std::mutex> lk(g_log_mutex);
    WriteLogLocked(line);
}

void WwiseRecon::SetLogRotationThresholdBytes(std::uint64_t max_bytes) noexcept {
    std::lock_guard<std::mutex> lk(g_log_mutex);
    g_max_log_bytes = max_bytes;
}

bool WwiseRecon::IsInstalled() noexcept { return g_installed.load(std::memory_order_acquire); }

void WwiseRecon::RecordCapturedListener(wwise::AkGameObjectID listener_id) noexcept {
    if (listener_id != wwise::AK_INVALID_GAME_OBJECT) {
        g_captured_listener_id.store(listener_id, std::memory_order_release);
    }
}

wwise::AkGameObjectID WwiseRecon::CapturedListenerId() noexcept {
    return g_captured_listener_id.load(std::memory_order_acquire);
}

bool WwiseRecon::HasCapturedListener() noexcept {
    return g_captured_listener_id.load(std::memory_order_acquire) != wwise::AK_INVALID_GAME_OBJECT;
}

void WwiseRecon::ResetCapturedListener() noexcept {
    g_captured_listener_id.store(wwise::AK_INVALID_GAME_OBJECT, std::memory_order_release);
}

void WwiseRecon::RecordObservedPostEvent(wwise::AkGameObjectID game_obj,
                                         wwise::AkPlayingID playing_id) noexcept {
    if (!IsEdmpOwnGameObject(game_obj) && playing_id != wwise::AK_INVALID_PLAYING_ID) {
        g_observed_game_event.store(true, std::memory_order_release);
    }
}

bool WwiseRecon::HasObservedGameEvent() noexcept {
    return g_observed_game_event.load(std::memory_order_acquire);
}

void WwiseRecon::ResetObservedGameEvent() noexcept {
    g_observed_game_event.store(false, std::memory_order_release);
}

void WwiseRecon::RecordCapturedBankGeneratorVersion(std::uint32_t version) noexcept {
    if (version > 0u) {
        g_captured_bank_version.store(version, std::memory_order_release);
    }
}

std::uint32_t WwiseRecon::CapturedBankGeneratorVersion() noexcept {
    return g_captured_bank_version.load(std::memory_order_acquire);
}

void WwiseRecon::ResetCapturedBankGeneratorVersion() noexcept {
    g_captured_bank_version.store(0u, std::memory_order_release);
}

void WwiseRecon::RecordCapturedBusId(std::uint32_t bus_id, std::uint32_t parent_bus_id) {
    if (bus_id != 0u) {
        std::lock_guard<std::mutex> lk(g_bus_set_mutex);
        g_captured_bus_ids.insert(bus_id);
        if (parent_bus_id != 0u) {
            g_captured_bus_parents[bus_id] = parent_bus_id;
        }
    }
}

bool WwiseRecon::HasCapturedBusId(std::uint32_t bus_id) {
    if (bus_id == 0u) {
        return false;
    }
    std::lock_guard<std::mutex> lk(g_bus_set_mutex);
    return g_captured_bus_ids.find(bus_id) != g_captured_bus_ids.end();
}

std::uint32_t WwiseRecon::CapturedBusParentId(std::uint32_t bus_id) {
    if (bus_id == 0u) {
        return 0u;
    }
    std::lock_guard<std::mutex> lk(g_bus_set_mutex);
    const auto it = g_captured_bus_parents.find(bus_id);
    return (it != g_captured_bus_parents.end()) ? it->second : 0u;
}

void WwiseRecon::ResetCapturedBusIds() {
    std::lock_guard<std::mutex> lk(g_bus_set_mutex);
    g_captured_bus_ids.clear();
    g_captured_bus_parents.clear();
}

void WwiseRecon::RecordCapturedEmitterPosition(wwise::AkGameObjectID game_obj,
                                               const wwise::AkVector& pos,
                                               std::uint64_t now_ms) {
    if (IsEdmpOwnGameObject(game_obj) || game_obj == wwise::AK_INVALID_GAME_OBJECT) {
        return;
    }
    if (!std::isfinite(pos.X) || !std::isfinite(pos.Y) || !std::isfinite(pos.Z)) {
        return;
    }
    std::lock_guard<std::mutex> lk(g_env_aux_mutex);
    if (g_emitter_positions.find(game_obj) == g_emitter_positions.end() &&
        g_emitter_positions.size() >= kMaxEmitterPositions) {
        for (auto it = g_emitter_positions.begin(); it != g_emitter_positions.end();) {
            if (now_ms > it->second.updated_ms &&
                (now_ms - it->second.updated_ms) > kEmitterPosWindowMs) {
                it = g_emitter_positions.erase(it);
            } else {
                ++it;
            }
        }
        if (g_emitter_positions.size() >= kMaxEmitterPositions) {
            auto oldest = g_emitter_positions.begin();
            for (auto it = g_emitter_positions.begin(); it != g_emitter_positions.end(); ++it) {
                if (it->second.updated_ms < oldest->second.updated_ms) {
                    oldest = it;
                }
            }
            if (oldest != g_emitter_positions.end()) {
                g_emitter_positions.erase(oldest);
            }
        }
    }
    g_emitter_positions[game_obj] = EmitterPosEntry{pos, now_ms};
}

void WwiseRecon::ResetCapturedEmitterPositions() {
    std::lock_guard<std::mutex> lk(g_env_aux_mutex);
    g_emitter_positions.clear();
}

void WwiseRecon::RecordCapturedEnvAuxSends(wwise::AkGameObjectID game_obj,
                                          const wwise::AkAuxSendValue* sends,
                                          wwise::AkUInt32 count, std::uint64_t now_ms) {
    if (IsEdmpOwnGameObject(game_obj) || !sends || count == 0u) {
        return;
    }

    std::vector<CapturedAuxSend> parsed;
    parsed.reserve(std::min<wwise::AkUInt32>(count, 8u));
    for (wwise::AkUInt32 i = 0u; i < count; ++i) {
        const std::uint32_t bus_id = sends[i].auxBusID;
        const float raw_gain = sends[i].fControlValue;
        if (bus_id == 0u || !std::isfinite(raw_gain) || raw_gain <= 0.001f) {
            continue;
        }
        const float gain = std::clamp(raw_gain, 0.0f, 1.0f);
        bool merged = false;
        for (auto& existing : parsed) {
            if (existing.aux_bus_id == bus_id) {
                existing.gain = std::clamp(existing.gain + gain, 0.0f, 1.0f);
                merged = true;
                break;
            }
        }
        if (!merged) {
            parsed.push_back(CapturedAuxSend{bus_id, gain});
        }
    }
    if (parsed.empty()) {
        return;
    }

    std::sort(parsed.begin(), parsed.end(), [](const CapturedAuxSend& a, const CapturedAuxSend& b) {
        if (a.gain != b.gain) {
            return a.gain > b.gain;
        }
        return a.aux_bus_id < b.aux_bus_id;
    });
    if (parsed.size() > 4u) {
        parsed.resize(4u);
    }

    float sum = 0.0f;
    for (const auto& s : parsed) {
        sum += s.gain;
    }
    if (sum > 1.0f) {
        const float inv = 1.0f / sum;
        for (auto& s : parsed) {
            s.gain *= inv;
        }
    }

    std::lock_guard<std::mutex> lk(g_env_aux_mutex);
    g_env_latest_ms = (now_ms > g_env_latest_ms) ? now_ms : g_env_latest_ms;

    if (g_env_emitters.find(game_obj) == g_env_emitters.end() &&
        g_env_emitters.size() >= kMaxEnvEmitters) {
        for (auto it = g_env_emitters.begin(); it != g_env_emitters.end();) {
            if (g_env_latest_ms > it->second.last_seen_ms &&
                (g_env_latest_ms - it->second.last_seen_ms) > kEnvAuxWindowMs) {
                it = g_env_emitters.erase(it);
            } else {
                ++it;
            }
        }
        if (g_env_emitters.size() >= kMaxEnvEmitters) {
            auto oldest = g_env_emitters.begin();
            for (auto it = g_env_emitters.begin(); it != g_env_emitters.end(); ++it) {
                if (it->second.last_seen_ms < oldest->second.last_seen_ms) {
                    oldest = it;
                }
            }
            if (oldest != g_env_emitters.end()) {
                g_env_emitters.erase(oldest);
            }
        }
    }

    EmitterAuxEntry entry{};
    entry.count = static_cast<std::uint32_t>(parsed.size());
    for (std::uint32_t i = 0u; i < entry.count; ++i) {
        entry.sends[i] = parsed[i];
    }
    entry.last_seen_ms = now_ms;
    g_env_emitters[game_obj] = entry;
}

CapturedEnvAuxState WwiseRecon::CapturedEnvAuxState() {
    const auto listener_tf = GetCapturedListenerTransform();
    const bool listener_valid = listener_tf.valid &&
                                std::isfinite(listener_tf.transform.position.X) &&
                                std::isfinite(listener_tf.transform.position.Y) &&
                                std::isfinite(listener_tf.transform.position.Z);

    std::lock_guard<std::mutex> lk(g_env_aux_mutex);
    edmp::CapturedEnvAuxState out{};

    for (auto it = g_env_emitters.begin(); it != g_env_emitters.end();) {
        if (g_env_latest_ms > it->second.last_seen_ms &&
            (g_env_latest_ms - it->second.last_seen_ms) > kEnvAuxWindowMs) {
            it = g_env_emitters.erase(it);
        } else {
            ++it;
        }
    }
    if (g_env_emitters.empty()) {
        return out;
    }

    auto is_pos_fresh = [&](const EmitterPosEntry& p) noexcept -> bool {
        return !(g_env_latest_ms > p.updated_ms &&
                 (g_env_latest_ms - p.updated_ms) > kEmitterPosWindowMs);
    };

    bool any_fresh_pos = false;
    if (listener_valid) {
        for (const auto& kv : g_env_emitters) {
            const auto pos_it = g_emitter_positions.find(kv.first);
            if (pos_it != g_emitter_positions.end() && is_pos_fresh(pos_it->second)) {
                any_fresh_pos = true;
                break;
            }
        }
    }

    std::unordered_map<std::uint32_t, double> bus_weighted_gain;
    double total_weight = 0.0;
    std::uint64_t latest_ms = 0u;

    for (const auto& kv : g_env_emitters) {
        const EmitterAuxEntry& e = kv.second;
        double w = 1.0;
        if (listener_valid) {
            const auto pos_it = g_emitter_positions.find(kv.first);
            if (pos_it != g_emitter_positions.end() && is_pos_fresh(pos_it->second)) {
                const double dx = static_cast<double>(pos_it->second.pos.X) -
                                  static_cast<double>(listener_tf.transform.position.X);
                const double dy = static_cast<double>(pos_it->second.pos.Y) -
                                  static_cast<double>(listener_tf.transform.position.Y);
                const double dz = static_cast<double>(pos_it->second.pos.Z) -
                                  static_cast<double>(listener_tf.transform.position.Z);
                const double dist_sq = dx * dx + dy * dy + dz * dz;
                w = 1.0 / (1.0 + dist_sq / 36.0);
            } else if (any_fresh_pos) {
                w = 0.15;
            }
        }
        total_weight += w;
        for (std::uint32_t i = 0u; i < e.count && i < 4u; ++i) {
            bus_weighted_gain[e.sends[i].aux_bus_id] += w * static_cast<double>(e.sends[i].gain);
        }
        if (e.last_seen_ms > latest_ms) {
            latest_ms = e.last_seen_ms;
        }
    }

    if (total_weight <= 1e-9 || bus_weighted_gain.empty()) {
        return out;
    }

    std::vector<CapturedAuxSend> ranked;
    ranked.reserve(bus_weighted_gain.size());
    for (const auto& kv : bus_weighted_gain) {
        const float avg_gain =
            std::clamp(static_cast<float>(kv.second / total_weight), 0.0f, 1.0f);
        if (avg_gain > 0.001f) {
            ranked.push_back(CapturedAuxSend{kv.first, avg_gain});
        }
    }
    if (ranked.empty()) {
        return out;
    }

    std::sort(ranked.begin(), ranked.end(), [](const CapturedAuxSend& a, const CapturedAuxSend& b) {
        if (a.gain != b.gain) {
            return a.gain > b.gain;
        }
        return a.aux_bus_id < b.aux_bus_id;
    });

    std::vector<CapturedAuxSend> kept;
    kept.reserve(4u);
    for (const auto& cand : ranked) {
        if (kept.size() >= 4u) {
            break;
        }
        if (cand.gain >= 0.04f || kept.empty()) {
            kept.push_back(cand);
        }
    }

    float kept_sum = 0.0f;
    for (const auto& s : kept) {
        kept_sum += s.gain;
    }
    if (kept_sum > 1.0f) {
        const float inv = 1.0f / kept_sum;
        for (auto& s : kept) {
            s.gain *= inv;
        }
    }

    out.count = static_cast<std::uint32_t>(kept.size());
    for (std::uint32_t i = 0u; i < out.count; ++i) {
        out.sends[i] = kept[i];
    }
    out.updated_ms = latest_ms;
    return out;
}

void WwiseRecon::ResetCapturedEnvAuxState() {
    std::lock_guard<std::mutex> lk(g_env_aux_mutex);
    g_env_emitters.clear();
    g_env_latest_ms = 0u;
}

void WwiseRecon::RecordObservedRtpc(std::uint32_t rtpc_id, float value, std::uint64_t now_ms) {
    if (rtpc_id != kIdCockpitAtmosphere && rtpc_id != kIdInsideVacuum && rtpc_id != kIdHelmetOn) {
        return;
    }
    std::lock_guard<std::mutex> lk(g_game_ctx_mutex);
    if (rtpc_id == kIdInsideVacuum) {
        g_game_ctx.has_vacuum_rtpc = true;
        g_game_ctx.vacuum_rtpc = NormalizeRtpc01(value);
        g_game_ctx.updated_ms = now_ms;
    } else if (rtpc_id == kIdCockpitAtmosphere) {
        const float norm = NormalizeRtpc01(value);
        g_game_ctx.has_atmosphere_rtpc = true;
        g_game_ctx.cockpit_atmosphere_rtpc = norm;
        if (norm >= 0.5f) {
            g_game_ctx.saw_pressurized_atmosphere = true;
        }
        g_game_ctx.updated_ms = now_ms;
    } else if (rtpc_id == kIdHelmetOn) {
        g_game_ctx.helmet_on = (NormalizeRtpc01(value) >= 0.5f);
        g_game_ctx.updated_ms = now_ms;
    }
}

void WwiseRecon::RecordObservedState(std::uint32_t group_id, std::uint32_t state_id,
                                     std::uint64_t now_ms) {
    if (group_id != kIdInsideVacuum && group_id != kIdCockpitAtmosphere &&
        group_id != kIdHelmetOn && group_id != kIdPlayerLocation) {
        return;
    }
    std::lock_guard<std::mutex> lk(g_game_ctx_mutex);
    if (group_id == kIdInsideVacuum) {
        if (IsVacuumBreachStateHash(state_id)) {
            g_game_ctx.vacuum_state_active = true;
        } else if (IsFalsyStateHash(state_id)) {
            g_game_ctx.vacuum_state_active = false;
        }
        g_game_ctx.updated_ms = now_ms;
    } else if (group_id == kIdCockpitAtmosphere) {
        if (IsAtmospherePressurizedHash(state_id)) {
            g_game_ctx.has_atmosphere_rtpc = true;
            g_game_ctx.cockpit_atmosphere_rtpc = 1.0f;
            g_game_ctx.saw_pressurized_atmosphere = true;
        } else if (IsAtmosphereBreachedHash(state_id)) {
            g_game_ctx.has_atmosphere_rtpc = true;
            g_game_ctx.cockpit_atmosphere_rtpc = 0.0f;
        }
        g_game_ctx.updated_ms = now_ms;
    } else if (group_id == kIdHelmetOn) {
        if (IsTruthyStateHash(state_id) && state_id != WwiseFnv1_32("pressurized")) {
            g_game_ctx.helmet_on = true;
        } else if (IsFalsyStateHash(state_id)) {
            g_game_ctx.helmet_on = false;
        }
        g_game_ctx.updated_ms = now_ms;
    } else if (group_id == kIdPlayerLocation) {
        g_game_ctx.player_location_id = state_id;
        g_game_ctx.updated_ms = now_ms;
    }
}

void WwiseRecon::RecordObservedSwitch(std::uint32_t group_id, std::uint32_t switch_id,
                                      std::uint64_t now_ms) {
    if (group_id != kIdPlayerLocation) {
        return;
    }
    std::lock_guard<std::mutex> lk(g_game_ctx_mutex);
    g_game_ctx.player_location_id = switch_id;
    g_game_ctx.updated_ms = now_ms;
}

void WwiseRecon::RecordObservedVoiceEvent(const char* event_name,
                                          wwise::AkGameObjectID game_obj,
                                          std::uint64_t now_ms) {
    if (!event_name || IsEdmpOwnGameObject(game_obj)) {
        return;
    }
    const bool is_voice = ContainsAsciiInsensitive(event_name, "covas") ||
                          ContainsAsciiInsensitive(event_name, "voice_ship") ||
                          ContainsAsciiInsensitive(event_name, "shipvoice") ||
                          ContainsAsciiInsensitive(event_name, "voice_atc") ||
                          ContainsAsciiInsensitive(event_name, "voice_suit") ||
                          ContainsAsciiInsensitive(event_name, "dialogue") ||
                          ContainsAsciiInsensitive(event_name, "speech");
    if (!is_voice) {
        return;
    }
    std::lock_guard<std::mutex> lk(g_game_ctx_mutex);
    g_game_ctx.last_voice_activity_ms = now_ms;
    g_game_ctx.updated_ms = now_ms;
}

edmp::CapturedGameAudioContext WwiseRecon::GetCapturedGameAudioContext() {
    std::lock_guard<std::mutex> lk(g_game_ctx_mutex);
    return g_game_ctx;
}

void WwiseRecon::ResetCapturedGameAudioContext() {
    std::lock_guard<std::mutex> lk(g_game_ctx_mutex);
    g_game_ctx = edmp::CapturedGameAudioContext{};
}

void WwiseRecon::RecordCapturedListenerTransform(wwise::AkGameObjectID game_obj,
                                                 const wwise::AkTransform& tf,
                                                 std::uint64_t now_ms) {
    if (IsEdmpOwnGameObject(game_obj) || game_obj == wwise::AK_INVALID_GAME_OBJECT) {
        return;
    }
    {
        std::lock_guard<std::mutex> lk(g_listener_tf_mutex);
        g_listener_tf.transform = tf;
        g_listener_tf.updated_ms = now_ms;
        g_listener_tf.valid = true;
    }
    g_ship_frame_probe.OnListenerTransform(tf, now_ms);
    WwiseRecon::Auditor().Registry().OnListenerTransform(game_obj, tf, now_ms);
}

edmp::CapturedListenerTransformState WwiseRecon::GetCapturedListenerTransform() {
    std::lock_guard<std::mutex> lk(g_listener_tf_mutex);
    return g_listener_tf;
}

void WwiseRecon::ResetCapturedListenerTransform() {
    std::lock_guard<std::mutex> lk(g_listener_tf_mutex);
    g_listener_tf = edmp::CapturedListenerTransformState{};
}

WwiseTrampolines WwiseRecon::GetOriginalTrampolines() noexcept {
    std::lock_guard<std::mutex> lk(g_trampoline_mutex);
    return g_published_trampolines;
}

void WwiseRecon::RecordGameObjRegistered(wwise::AkGameObjectID game_obj, const char* name,
                                         std::uint64_t now_ms) {
    if (IsEdmpOwnGameObject(game_obj) || game_obj == wwise::AK_INVALID_GAME_OBJECT) {
        return;
    }
    {
        std::lock_guard<std::mutex> lk(g_lifecycle_mutex);
        if (g_tracked_game_objects.size() < kMaxTrackedGameObjects) {
            g_tracked_game_objects.insert(game_obj);
        }
    }
    WwiseRecon::Auditor().Registry().OnRegisterGameObj(game_obj, name, now_ms);
}

void WwiseRecon::RecordGameObjUnregistered(wwise::AkGameObjectID game_obj) {
    if (IsEdmpOwnGameObject(game_obj) || game_obj == wwise::AK_INVALID_GAME_OBJECT) {
        return;
    }
    {
        std::lock_guard<std::mutex> lk(g_lifecycle_mutex);
        g_tracked_game_objects.erase(game_obj);
    }
    {
        std::lock_guard<std::mutex> lk(g_env_aux_mutex);
        g_env_emitters.erase(game_obj);
        g_emitter_positions.erase(game_obj);
    }
    g_ship_frame_probe.OnUnregisterGameObj(game_obj);
    WwiseRecon::Auditor().OnUnregisterGameObj(game_obj);
}

void WwiseRecon::RecordAllGameObjUnregistered() {
    {
        std::lock_guard<std::mutex> lk(g_lifecycle_mutex);
        g_tracked_game_objects.clear();
    }
    {
        std::lock_guard<std::mutex> lk(g_env_aux_mutex);
        g_env_emitters.clear();
        g_emitter_positions.clear();
    }
    g_ship_frame_probe.OnUnregisterAllGameObj();
    WwiseRecon::Auditor().OnUnregisterAllGameObj();
}

std::size_t WwiseRecon::TrackedGameObjectCount() {
    std::lock_guard<std::mutex> lk(g_lifecycle_mutex);
    return g_tracked_game_objects.size();
}

bool WwiseRecon::IsGameObjectTracked(wwise::AkGameObjectID game_obj) {
    std::lock_guard<std::mutex> lk(g_lifecycle_mutex);
    return g_tracked_game_objects.find(game_obj) != g_tracked_game_objects.end();
}

void WwiseRecon::ResetTrackedGameObjects() {
    {
        std::lock_guard<std::mutex> lk(g_lifecycle_mutex);
        g_tracked_game_objects.clear();
    }
    WwiseRecon::Auditor().OnUnregisterAllGameObj();
}

void WwiseRecon::ArmBkhd135SchemaCapture(std::uint32_t max_samples) {
    const std::uint32_t clamped = std::clamp(max_samples, 1u, 2u);
    g_bkhd135_sound_budget.store(clamped, std::memory_order_release);
    g_bkhd135_atten_budget.store(clamped, std::memory_order_release);
    Bank3DSchemaInspection cached{};
    {
        std::lock_guard<std::mutex> lk(g_bkhd135_cache_mutex);
        cached = g_bkhd135_cached;
    }
    LogLine("BKHD135_DUMP capture armed (budget=" + std::to_string(clamped) + ")");
    if (cached.valid_bkhd_v135 && (cached.sound_3d.found || cached.attenuation.found)) {
        for (const auto& line : FormatBkhd135SchemaDump(cached)) {
            LogLine(line);
        }
    }
}

bool WwiseRecon::TryCaptureBkhd135FromBankView(const void* data, std::uint32_t size) {
    const std::uint32_t sb = g_bkhd135_sound_budget.load(std::memory_order_acquire);
    const std::uint32_t ab = g_bkhd135_atten_budget.load(std::memory_order_acquire);
    if (sb == 0u && ab == 0u) {
        return false;
    }
    const Bank3DSchemaInspection info = InspectBankMemoryFor3DSchema(data, size);
    if (!info.valid_bkhd_v135) {
        return false;
    }

    Bank3DSchemaInspection to_log{};
    to_log.valid_bkhd_v135 = true;
    to_log.bank_generator_version = info.bank_generator_version;
    to_log.bank_id = info.bank_id;
    to_log.hirc_object_count = info.hirc_object_count;

    bool logged_any = false;
    if (info.sound_3d.found && TryConsumeAtomicBudget(g_bkhd135_sound_budget)) {
        to_log.sound_3d = info.sound_3d;
        logged_any = true;
    }
    if (info.attenuation.found && TryConsumeAtomicBudget(g_bkhd135_atten_budget)) {
        to_log.attenuation = info.attenuation;
        logged_any = true;
    }
    if (!logged_any) {
        return false;
    }

    {
        std::lock_guard<std::mutex> lk(g_bkhd135_cache_mutex);
        g_bkhd135_cached.valid_bkhd_v135 = true;
        g_bkhd135_cached.bank_generator_version = info.bank_generator_version;
        g_bkhd135_cached.bank_id = info.bank_id;
        if (to_log.sound_3d.found) {
            g_bkhd135_cached.sound_3d = to_log.sound_3d;
        }
        if (to_log.attenuation.found) {
            g_bkhd135_cached.attenuation = to_log.attenuation;
        }
    }

    for (const auto& line : FormatBkhd135SchemaDump(to_log)) {
        LogLine(line);
    }
    return true;
}

bool WwiseRecon::HasCapturedBkhd135Schema() noexcept {
    std::lock_guard<std::mutex> lk(g_bkhd135_cache_mutex);
    return g_bkhd135_cached.valid_bkhd_v135 &&
           (g_bkhd135_cached.sound_3d.found || g_bkhd135_cached.attenuation.found);
}

void WwiseRecon::RecordCapturedEmitterTransform(wwise::AkGameObjectID game_obj,
                                                const wwise::AkTransform& tf,
                                                std::uint64_t now_ms) {
    RecordCapturedEmitterPosition(game_obj, tf.position, now_ms);
    g_ship_frame_probe.OnEmitterTransform(game_obj, tf, now_ms);
}

bool WwiseRecon::TryGetShipFrameCandidate(wwise::AkGameObjectID game_obj,
                                          ShipFrameCandidate& out) {
    return g_ship_frame_probe.TryGetCandidate(game_obj, out);
}

std::vector<ShipFrameCandidate> WwiseRecon::GetShipFrameCandidates(std::uint64_t now_ms,
                                                                   std::size_t max_results) {
    return g_ship_frame_probe.GetCandidates(now_ms, max_results);
}

EmitterOrientationSummary WwiseRecon::GetEmitterOrientationSummary(
    wwise::AkGameObjectID game_obj) {
    return g_ship_frame_probe.GetEmitterSummary(game_obj);
}

std::size_t WwiseRecon::DumpShipFrameCandidates(std::uint64_t now_ms) {
    const std::uint64_t ts = (now_ms != 0u) ? now_ms : NowMs();
    const auto candidates = g_ship_frame_probe.GetCandidates(ts, 10u);
    const float listener_span = g_ship_frame_probe.ListenerYawSpanDeg();

    std::ostringstream hdr;
    hdr << "ShipFrameCandidates count=" << candidates.size() << " listenerYawSpanDeg="
        << std::fixed << std::setprecision(1) << listener_span;
    LogLine(hdr.str());

    for (std::size_t i = 0u; i < candidates.size(); ++i) {
        const auto& c = candidates[i];
        std::ostringstream oss;
        oss << "  ShipFrameCandidate[" << i << "] gameObj=0x" << std::hex << c.game_obj << std::dec
            << std::fixed << std::setprecision(2) << " dist=" << c.dist_to_listener
            << "m lisYawSpan=" << std::setprecision(1) << c.listener_yaw_span_deg
            << "deg emitYawSpan=" << c.emitter_yaw_span_deg << "deg pos=(" << std::setprecision(2)
            << c.position.X << "," << c.position.Y << "," << c.position.Z << ") front=("
            << c.orientation_front.X << "," << c.orientation_front.Y << ","
            << c.orientation_front.Z << ")";
        LogLine(oss.str());
    }
    return candidates.size();
}

SourceAuditor& WwiseRecon::Auditor() noexcept {
    // Immortal singleton avoids static destruction order fiasco with global EdmpEngine g_engine.
    static auto* instance = new SourceAuditor();
    return *instance;
}

HijackManager& WwiseRecon::Hijack() noexcept {
    // Immortal singleton avoids static destruction order fiasco with global EdmpEngine g_engine.
    static auto* instance = new HijackManager();
    return *instance;
}

std::uint64_t WwiseRecon::NowMonotonicMs() noexcept { return NowMs(); }

}  // namespace edmp
