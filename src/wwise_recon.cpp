#include "wwise_recon.h"
#include "wwise_bank_builder.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <string_view>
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
ReconDeduplicator g_dedup(1000);
std::atomic<bool> g_installed{false};
std::uint64_t g_start_ms = 0;
std::atomic<wwise::AkGameObjectID> g_captured_listener_id{wwise::AK_INVALID_GAME_OBJECT};
constexpr wwise::AkGameObjectID kEdmpOwnGameObjectId = 0x45444D5000000001ULL;
std::atomic<bool> g_observed_game_event{false};
std::atomic<std::uint32_t> g_captured_bank_version{0u};
std::mutex g_bus_set_mutex;
std::unordered_set<std::uint32_t> g_captured_bus_ids;
std::mutex g_env_aux_mutex;
constexpr std::size_t kMaxEnvAuxBuckets = 16u;
constexpr std::uint64_t kEnvAuxWindowMs = 1500u;
struct EnvAuxBucket {
    std::uint32_t aux_bus_id = 0u;
    std::uint32_t votes = 0u;
    double gain_sum = 0.0;
    std::uint64_t last_seen_ms = 0u;
};
EnvAuxBucket g_env_aux_buckets[kMaxEnvAuxBuckets]{};
std::uint64_t g_env_latest_ms = 0u;

std::mutex g_game_ctx_mutex;
edmp::CapturedGameAudioContext g_game_ctx{};
std::mutex g_listener_tf_mutex;
edmp::CapturedListenerTransformState g_listener_tf{};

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
           state_id == WwiseFnv1_32("helmet_off") || state_id == WwiseFnv1_32("depressurized");
}

bool IsVacuumBreachStateHash(std::uint32_t state_id) noexcept {
    return state_id == 1u || state_id == WwiseFnv1_32("yes") || state_id == WwiseFnv1_32("true") ||
           state_id == WwiseFnv1_32("on") || state_id == WwiseFnv1_32("vacuum") ||
           state_id == WwiseFnv1_32("breached");
}

bool IsAtmospherePressurizedHash(std::uint32_t state_id) noexcept {
    return state_id == WwiseFnv1_32("pressurized") || state_id == WwiseFnv1_32("normal") ||
           state_id == WwiseFnv1_32("intact") || state_id == WwiseFnv1_32("yes") ||
           state_id == WwiseFnv1_32("true") || state_id == WwiseFnv1_32("on");
}

bool IsAtmosphereBreachedHash(std::uint32_t state_id) noexcept {
    return state_id == WwiseFnv1_32("breached") || state_id == WwiseFnv1_32("vacuum") ||
           state_id == WwiseFnv1_32("depressurized") || state_id == WwiseFnv1_32("no") ||
           state_id == WwiseFnv1_32("false") || state_id == WwiseFnv1_32("off") ||
           state_id == WwiseFnv1_32("none");
}


std::uint64_t NowMs() noexcept {
    using namespace std::chrono;
    return static_cast<std::uint64_t>(
        duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

void WriteLogLocked(const std::string& line) {
    if (!g_log_stream.is_open()) {
        return;
    }
    const std::uint64_t elapsed = NowMs() - g_start_ms;
    g_log_stream << "[" << std::setw(8) << elapsed << "ms] " << line << '\n';
    g_log_stream.flush();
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
WwiseApi::FnLoadBankAnsi g_orig_load_bank_ansi = nullptr;
WwiseApi::FnLoadBankAnsiAsync g_orig_load_bank_ansi_async = nullptr;
WwiseApi::FnLoadBankWide g_orig_load_bank_wide = nullptr;
WwiseApi::FnLoadBankId g_orig_load_bank_id = nullptr;

std::vector<void*> g_hooked_targets;

wwise::AkPlayingID Hook_PostEventById(wwise::AkUniqueID eventId, wwise::AkGameObjectID gameObj,
                                      wwise::AkUInt32 flags, wwise::AkCallbackFunc cb, void* cookie,
                                      wwise::AkUInt32 extCount, wwise::AkExternalSourceInfo* ext,
                                      wwise::AkPlayingID playingId) {
    const auto res =
        g_orig_post_event_id(eventId, gameObj, flags, cb, cookie, extCount, ext, playingId);
    WwiseRecon::RecordObservedPostEvent(gameObj, res);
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
    std::lock_guard<std::mutex> lk(g_log_mutex);
    const auto d = g_dedup.Check({kSetRtpcId, rtpcId, 0, gameObj}, now_ms);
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
    std::lock_guard<std::mutex> lk(g_log_mutex);
    std::ostringstream oss;
    oss << "SetState(ANSI) group=\"" << (group ? group : "<null>") << "\" state=\""
        << (state ? state : "<null>") << "\"";
    WriteLogLocked(oss.str());
    return res;
}

wwise::AKRESULT Hook_SetSwitchById(wwise::AkSwitchGroupID group, wwise::AkSwitchStateID sw,
                                   wwise::AkGameObjectID gameObj) {
    const auto res = g_orig_set_switch_id(group, sw, gameObj);
    const std::uint64_t now_ms = NowMs();
    WwiseRecon::RecordObservedSwitch(group, sw, now_ms);
    std::lock_guard<std::mutex> lk(g_log_mutex);
    const auto d = g_dedup.Check({kSetSwitchId, group, sw, gameObj}, now_ms);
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
    std::lock_guard<std::mutex> lk(g_log_mutex);
    std::ostringstream oss;
    oss << "SetSwitch(ANSI) group=\"" << (group ? group : "<null>") << "\" switch=\""
        << (sw ? sw : "<null>") << "\" gameObj=0x" << std::hex << gameObj;
    WriteLogLocked(oss.str());
    return res;
}

wwise::AKRESULT Hook_SetGameObjectAuxSendValues(wwise::AkGameObjectID gameObj,
                                                wwise::AkAuxSendValue* sends,
                                                wwise::AkUInt32 count) {
    const auto res = g_orig_set_aux_sends(gameObj, sends, count);
    WwiseRecon::RecordCapturedEnvAuxSends(gameObj, sends, count, NowMs());
    std::lock_guard<std::mutex> lk(g_log_mutex);
    const std::uint32_t first_bus = (sends && count > 0) ? sends[0].auxBusID : 0u;
    const auto d = g_dedup.Check({kSetAuxSends, first_bus, count, gameObj}, NowMs());
    if (d.should_log) {
        std::ostringstream oss;
        oss << "SetGameObjectAuxSendValues gameObj=0x" << std::hex << gameObj
            << " count=" << std::dec << count;
        if (sends && count > 0) {
            for (wwise::AkUInt32 i = 0; i < count && i < 4u; ++i) {
                if (sends[i].auxBusID != 0u && sends[i].fControlValue > 0.001f) {
                    oss << " aux[" << i << "]=0x" << std::hex << sends[i].auxBusID << "@"
                        << std::dec << sends[i].fControlValue;
                }
            }
            if (oss.str().find(" aux[") == std::string::npos) {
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
            WwiseRecon::RecordCapturedBusId(entry.bus_id);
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
    return res;
}

wwise::AKRESULT Hook_LoadBankMemoryViewAsync(const void* data, wwise::AkUInt32 size,
                                             wwise::AkBankCallbackFunc cb, void* cookie,
                                             wwise::AkBankID& outBankId) {
    const auto res = g_orig_load_bank_view_async(data, size, cb, cookie, outBankId);
    LogBankLoad("LoadBankMemoryView(Async)", data, size, outBankId, res);
    return res;
}

wwise::AKRESULT Hook_SetDefaultListeners(const wwise::AkGameObjectID* listenerIds,
                                         wwise::AkUInt32 count) {
    const auto res = g_orig_set_default_listeners(listenerIds, count);
    if (res == wwise::AK_Success && listenerIds && count > 0u) {
        WwiseRecon::RecordCapturedListener(listenerIds[0]);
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
    if (res == wwise::AK_Success && listenerIds && count > 0u) {
        WwiseRecon::RecordCapturedListener(listenerIds[0]);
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
        WwiseRecon::RecordCapturedListener(listenerId);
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
    const auto res = g_orig_set_position(gameObj, position);
    if (res == wwise::AK_Success && gameObj != kEdmpOwnGameObjectId) {
        const wwise::AkGameObjectID listener =
            g_captured_listener_id.load(std::memory_order_acquire);
        if (listener != wwise::AK_INVALID_GAME_OBJECT && gameObj == listener) {
            WwiseRecon::RecordCapturedListenerTransform(gameObj, position, NowMs());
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

template <typename Fn>
void TryHook(Fn target, Fn detour, Fn* original, const char* label) {
    if (!target) {
        return;
    }
    void* pTarget = reinterpret_cast<void*>(target);
    if (MH_CreateHook(pTarget, reinterpret_cast<void*>(detour),
                      reinterpret_cast<void**>(original)) == MH_OK) {
        if (MH_EnableHook(pTarget) == MH_OK) {
            g_hooked_targets.push_back(pTarget);
            WriteLogLocked(std::string("Hooked ") + label);
        }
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
    ResetCapturedGameAudioContext();
    ResetCapturedListenerTransform();

    {
        std::lock_guard<std::mutex> lk(g_log_mutex);
        g_start_ms = NowMs();
        g_dedup = ReconDeduplicator(cfg.recon_dedup_window_ms);
        g_log_stream.open(cfg.log_path, std::ios::out | std::ios::trunc);
        WriteLogLocked("EDMP Recon initialized");
    }

#if defined(_WIN32) && defined(EDMP_HAS_MINHOOK)
    if (MH_Initialize() != MH_OK) {
        LogLine("MinHook MH_Initialize failed; recon hooks disabled (fail-open)");
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(g_log_mutex);
        TryHook(api.PostEventById, &Hook_PostEventById, &g_orig_post_event_id, "PostEvent(ID)");
        TryHook(api.PostEventByAnsi, &Hook_PostEventByAnsi, &g_orig_post_event_ansi,
                "PostEvent(ANSI)");
        TryHook(api.SetRTPCValueById, &Hook_SetRTPCValueById, &g_orig_set_rtpc_id,
                "SetRTPCValue(ID)");
        TryHook(api.SetRTPCValueByAnsi, &Hook_SetRTPCValueByAnsi, &g_orig_set_rtpc_ansi,
                "SetRTPCValue(ANSI)");
        TryHook(api.SetStateById, &Hook_SetStateById, &g_orig_set_state_id, "SetState(ID)");
        TryHook(api.SetStateByAnsi, &Hook_SetStateByAnsi, &g_orig_set_state_ansi, "SetState(ANSI)");
        TryHook(api.SetSwitchById, &Hook_SetSwitchById, &g_orig_set_switch_id, "SetSwitch(ID)");
        TryHook(api.SetSwitchByAnsi, &Hook_SetSwitchByAnsi, &g_orig_set_switch_ansi,
                "SetSwitch(ANSI)");
        TryHook(api.SetGameObjectAuxSendValues, &Hook_SetGameObjectAuxSendValues,
                &g_orig_set_aux_sends, "SetGameObjectAuxSendValues");
        TryHook(api.LoadBankMemoryCopy, &Hook_LoadBankMemoryCopy, &g_orig_load_bank_copy,
                "LoadBankMemoryCopy");
        TryHook(api.LoadBankMemoryCopyAsync, &Hook_LoadBankMemoryCopyAsync,
                &g_orig_load_bank_copy_async, "LoadBankMemoryCopy(Async)");
        TryHook(api.LoadBankMemoryView, &Hook_LoadBankMemoryView, &g_orig_load_bank_view,
                "LoadBankMemoryView");
        TryHook(api.LoadBankMemoryViewAsync, &Hook_LoadBankMemoryViewAsync,
                &g_orig_load_bank_view_async, "LoadBankMemoryView(Async)");
        TryHook(api.SetDefaultListeners, &Hook_SetDefaultListeners, &g_orig_set_default_listeners,
                "SetDefaultListeners");
        TryHook(api.AddDefaultListener, &Hook_AddDefaultListener, &g_orig_add_default_listener,
                "AddDefaultListener");
        TryHook(api.SetListeners, &Hook_SetListeners, &g_orig_set_listeners, "SetListeners");
        TryHook(api.AddListener, &Hook_AddListener, &g_orig_add_listener, "AddListener");
        TryHook(api.SetPosition, &Hook_SetPosition, &g_orig_set_position, "SetPosition");
        TryHook(api.LoadBankAnsi, &Hook_LoadBankAnsi, &g_orig_load_bank_ansi, "LoadBank(ANSI)");
        TryHook(api.LoadBankAnsiAsync, &Hook_LoadBankAnsiAsync, &g_orig_load_bank_ansi_async,
                "LoadBank(ANSI,Async)");
        TryHook(api.LoadBankWide, &Hook_LoadBankWide, &g_orig_load_bank_wide, "LoadBank(Wide)");
        TryHook(api.LoadBankId, &Hook_LoadBankId, &g_orig_load_bank_id, "LoadBank(ID)");
    }
#else
    (void)api;
    LogLine("MinHook not linked in this build; recon hooks skipped (log-only mode)");
#endif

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
    for (void* target : g_hooked_targets) {
        MH_DisableHook(target);
        MH_RemoveHook(target);
    }
    g_hooked_targets.clear();
    MH_Uninitialize();
#endif

    std::lock_guard<std::mutex> lk(g_log_mutex);
    WriteLogLocked("EDMP Recon shut down cleanly");
    if (g_log_stream.is_open()) {
        g_log_stream.close();
    }
    g_dedup.Clear();
    g_captured_listener_id.store(wwise::AK_INVALID_GAME_OBJECT, std::memory_order_release);
    g_observed_game_event.store(false, std::memory_order_release);
    g_captured_bank_version.store(0u, std::memory_order_release);
    ResetCapturedBusIds();
    ResetCapturedEnvAuxState();
    ResetCapturedGameAudioContext();
    ResetCapturedListenerTransform();
}

void WwiseRecon::LogLine(const std::string& line) {
    std::lock_guard<std::mutex> lk(g_log_mutex);
    WriteLogLocked(line);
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
    if (game_obj != kEdmpOwnGameObjectId && playing_id != wwise::AK_INVALID_PLAYING_ID) {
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

void WwiseRecon::RecordCapturedBusId(std::uint32_t bus_id) {
    if (bus_id != 0u) {
        std::lock_guard<std::mutex> lk(g_bus_set_mutex);
        g_captured_bus_ids.insert(bus_id);
    }
}

bool WwiseRecon::HasCapturedBusId(std::uint32_t bus_id) {
    if (bus_id == 0u) {
        return false;
    }
    std::lock_guard<std::mutex> lk(g_bus_set_mutex);
    return g_captured_bus_ids.find(bus_id) != g_captured_bus_ids.end();
}

void WwiseRecon::ResetCapturedBusIds() {
    std::lock_guard<std::mutex> lk(g_bus_set_mutex);
    g_captured_bus_ids.clear();
}

void WwiseRecon::RecordCapturedEnvAuxSends(wwise::AkGameObjectID game_obj,
                                          const wwise::AkAuxSendValue* sends,
                                          wwise::AkUInt32 count, std::uint64_t now_ms) {
    if (game_obj == kEdmpOwnGameObjectId || !sends || count == 0u) {
        return;
    }
    std::uint32_t best_bus = 0u;
    float best_gain = 0.0f;
    for (wwise::AkUInt32 i = 0u; i < count; ++i) {
        const std::uint32_t bus_id = sends[i].auxBusID;
        const float gain = sends[i].fControlValue;
        if (bus_id != 0u && gain > 0.001f && gain > best_gain) {
            best_bus = bus_id;
            best_gain = std::clamp(gain, 0.0f, 1.0f);
        }
    }
    if (best_bus == 0u) {
        return;
    }

    std::lock_guard<std::mutex> lk(g_env_aux_mutex);
    g_env_latest_ms = (now_ms > g_env_latest_ms) ? now_ms : g_env_latest_ms;

    EnvAuxBucket* match = nullptr;
    EnvAuxBucket* empty_slot = nullptr;
    EnvAuxBucket* oldest_slot = &g_env_aux_buckets[0];
    std::uint32_t total_votes = 0u;

    for (auto& b : g_env_aux_buckets) {
        if (b.votes > 0u && g_env_latest_ms > b.last_seen_ms &&
            (g_env_latest_ms - b.last_seen_ms) > kEnvAuxWindowMs) {
            b = EnvAuxBucket{};
        }
        if (b.votes == 0u) {
            if (!empty_slot) {
                empty_slot = &b;
            }
            continue;
        }
        total_votes += b.votes;
        if (b.aux_bus_id == best_bus) {
            match = &b;
        }
        if (b.last_seen_ms < oldest_slot->last_seen_ms || oldest_slot->votes == 0u) {
            oldest_slot = &b;
        }
    }

    if (total_votes >= 256u) {
        for (auto& b : g_env_aux_buckets) {
            b.votes /= 2u;
            b.gain_sum *= 0.5;
            if (b.votes == 0u) {
                b = EnvAuxBucket{};
            }
        }
        match = nullptr;
        empty_slot = nullptr;
        for (auto& b : g_env_aux_buckets) {
            if (b.votes == 0u && !empty_slot) {
                empty_slot = &b;
            } else if (b.votes > 0u && b.aux_bus_id == best_bus) {
                match = &b;
            }
        }
    }

    EnvAuxBucket* dst = match ? match : (empty_slot ? empty_slot : oldest_slot);
    if (dst->aux_bus_id != best_bus || dst->votes == 0u) {
        dst->aux_bus_id = best_bus;
        dst->votes = 1u;
        dst->gain_sum = static_cast<double>(best_gain);
        dst->last_seen_ms = now_ms;
    } else {
        ++dst->votes;
        dst->gain_sum += static_cast<double>(best_gain);
        if (now_ms > dst->last_seen_ms) {
            dst->last_seen_ms = now_ms;
        }
    }
}

CapturedEnvAuxState WwiseRecon::CapturedEnvAuxState() {
    std::lock_guard<std::mutex> lk(g_env_aux_mutex);
    edmp::CapturedEnvAuxState out{};
    const EnvAuxBucket* best = nullptr;
    for (const auto& b : g_env_aux_buckets) {
        if (b.votes == 0u) {
            continue;
        }
        if (g_env_latest_ms > b.last_seen_ms &&
            (g_env_latest_ms - b.last_seen_ms) > kEnvAuxWindowMs) {
            continue;
        }
        if (!best || b.votes > best->votes ||
            (b.votes == best->votes && b.last_seen_ms > best->last_seen_ms)) {
            best = &b;
        }
    }
    if (best) {
        out.count = 1u;
        const float avg_gain = static_cast<float>(best->gain_sum / static_cast<double>(best->votes));
        out.sends[0] = CapturedAuxSend{best->aux_bus_id, std::clamp(avg_gain, 0.0f, 1.0f)};
        out.updated_ms = best->last_seen_ms;
    }
    return out;
}

void WwiseRecon::ResetCapturedEnvAuxState() {
    std::lock_guard<std::mutex> lk(g_env_aux_mutex);
    for (auto& b : g_env_aux_buckets) {
        b = EnvAuxBucket{};
    }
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
    if (!event_name || game_obj == kEdmpOwnGameObjectId) {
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
    if (game_obj == kEdmpOwnGameObjectId || game_obj == wwise::AK_INVALID_GAME_OBJECT) {
        return;
    }
    std::lock_guard<std::mutex> lk(g_listener_tf_mutex);
    g_listener_tf.transform = tf;
    g_listener_tf.updated_ms = now_ms;
    g_listener_tf.valid = true;
}

edmp::CapturedListenerTransformState WwiseRecon::GetCapturedListenerTransform() {
    std::lock_guard<std::mutex> lk(g_listener_tf_mutex);
    return g_listener_tf;
}

void WwiseRecon::ResetCapturedListenerTransform() {
    std::lock_guard<std::mutex> lk(g_listener_tf_mutex);
    g_listener_tf = edmp::CapturedListenerTransformState{};
}

std::uint64_t WwiseRecon::NowMonotonicMs() noexcept { return NowMs(); }

}  // namespace edmp
