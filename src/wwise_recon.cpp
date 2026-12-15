#include "wwise_recon.h"

#include <atomic>
#include <chrono>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <sstream>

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
WwiseApi::FnMonitorSetLocalOutput g_monitor_set_local_output = nullptr;
std::atomic<bool> g_monitor_local_output_installed{false};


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

std::string WideToAsciiBounded(const wwise::AkOSChar* src, std::size_t max_chars = 256u) {
    if (!src) {
        return "<null>";
    }
    std::string out;
    for (const wwise::AkOSChar* p = src; *p != 0 && out.size() < max_chars; ++p) {
        out.push_back((*p >= 32 && *p < 127) ? static_cast<char>(*p) : '?');
    }
    return out;
}

void MonitorLocalOutputCallback(wwise::AkMonitorErrorCode error_code,
                                const wwise::AkOSChar* error_text,
                                wwise::AkMonitorErrorLevel error_level,
                                wwise::AkPlayingID playing_id,
                                wwise::AkGameObjectID game_obj_id) {
    std::lock_guard<std::mutex> lk(g_log_mutex);
    const auto d = g_dedup.Check(
        {20u, static_cast<std::uint32_t>(error_code), playing_id, game_obj_id}, NowMs());
    if (!d.should_log) {
        return;
    }
    std::ostringstream oss;
    oss << "WwiseMonitor::LocalOutput code=" << error_code << " level=0x" << std::hex
        << error_level << " playingId=" << std::dec << playing_id << " gameObj=0x" << std::hex
        << game_obj_id << " msg=\"" << WideToAsciiBounded(error_text) << "\"";
    if (d.suppressed_before_this > 0u) {
        oss << " (suppressed=" << std::dec << d.suppressed_before_this << ")";
    }
    WriteLogLocked(oss.str());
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
    kMonitorPostCode = 19,
    kMonitorPostStringAnsi = 21,
    kMonitorPostStringWide = 22,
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
WwiseApi::FnLoadBankMemoryView g_orig_load_bank_view = nullptr;
WwiseApi::FnSetDefaultListeners g_orig_set_default_listeners = nullptr;
WwiseApi::FnAddDefaultListener g_orig_add_default_listener = nullptr;
WwiseApi::FnSetListeners g_orig_set_listeners = nullptr;
WwiseApi::FnAddListener g_orig_add_listener = nullptr;
WwiseApi::FnLoadBankAnsi g_orig_load_bank_ansi = nullptr;
WwiseApi::FnLoadBankWide g_orig_load_bank_wide = nullptr;
WwiseApi::FnLoadBankId g_orig_load_bank_id = nullptr;
WwiseApi::FnMonitorPostCode g_orig_monitor_post_code = nullptr;
WwiseApi::FnMonitorPostStringAnsi g_orig_monitor_post_string_ansi = nullptr;
WwiseApi::FnMonitorPostStringWide g_orig_monitor_post_string_wide = nullptr;

std::vector<void*> g_hooked_targets;

wwise::AkPlayingID Hook_PostEventById(wwise::AkUniqueID eventId, wwise::AkGameObjectID gameObj,
                                      wwise::AkUInt32 flags, wwise::AkCallbackFunc cb, void* cookie,
                                      wwise::AkUInt32 extCount, wwise::AkExternalSourceInfo* ext,
                                      wwise::AkPlayingID playingId) {
    const auto res =
        g_orig_post_event_id(eventId, gameObj, flags, cb, cookie, extCount, ext, playingId);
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
    std::lock_guard<std::mutex> lk(g_log_mutex);
    const std::uint32_t name_hash =
        name ? static_cast<std::uint32_t>(std::hash<std::string_view>{}(name)) : 0u;
    const auto d = g_dedup.Check({kPostEventAnsi, name_hash, 0, gameObj}, NowMs());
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
    std::lock_guard<std::mutex> lk(g_log_mutex);
    const auto d = g_dedup.Check({kSetRtpcId, rtpcId, 0, gameObj}, NowMs());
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
    std::lock_guard<std::mutex> lk(g_log_mutex);
    const std::uint32_t name_hash =
        name ? static_cast<std::uint32_t>(std::hash<std::string_view>{}(name)) : 0u;
    const auto d = g_dedup.Check({kSetRtpcAnsi, name_hash, 0, gameObj}, NowMs());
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
    std::lock_guard<std::mutex> lk(g_log_mutex);
    const auto d = g_dedup.Check({kSetStateId, group, state, 0}, NowMs());
    if (d.should_log) {
        std::ostringstream oss;
        oss << "SetState(ID) group=0x" << std::hex << group << " state=0x" << state;
        WriteLogLocked(oss.str());
    }
    return res;
}

wwise::AKRESULT Hook_SetStateByAnsi(const char* group, const char* state) {
    const auto res = g_orig_set_state_ansi(group, state);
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
    std::lock_guard<std::mutex> lk(g_log_mutex);
    const auto d = g_dedup.Check({kSetSwitchId, group, sw, gameObj}, NowMs());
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
    std::lock_guard<std::mutex> lk(g_log_mutex);
    const std::uint32_t first_bus = (sends && count > 0) ? sends[0].auxBusID : 0u;
    const auto d = g_dedup.Check({kSetAuxSends, first_bus, count, gameObj}, NowMs());
    if (d.should_log) {
        std::ostringstream oss;
        oss << "SetGameObjectAuxSendValues gameObj=0x" << std::hex << gameObj
            << " count=" << std::dec << count;
        if (sends && count > 0) {
            oss << " firstAuxBus=0x" << std::hex << sends[0].auxBusID
                << " gain=" << std::dec << sends[0].fControlValue;
        }
        WriteLogLocked(oss.str());
    }
    return res;
}

void LogBankLoad(const char* tag, const void* data, wwise::AkUInt32 size, wwise::AkBankID bankId,
                 wwise::AKRESULT res) {
    std::lock_guard<std::mutex> lk(g_log_mutex);
    std::ostringstream oss;
    oss << tag << " size=" << size << " outBankId=0x" << std::hex << bankId
        << " res=" << std::dec << static_cast<int>(res);
    if (const auto bkhd = ParseBkhdHeader(data, size); bkhd.has_value()) {
        oss << " BKHD{chunkSize=" << bkhd->chunk_size
            << ", dwBankGeneratorVersion=" << bkhd->bank_generator_version << " (0x" << std::hex
            << bkhd->bank_generator_version << "), bankId=0x" << bkhd->bank_id << "}";
    }
    WriteLogLocked(oss.str());
}

wwise::AKRESULT Hook_LoadBankMemoryCopy(const void* data, wwise::AkUInt32 size,
                                        wwise::AkBankID& outBankId) {
    const auto res = g_orig_load_bank_copy(data, size, outBankId);
    LogBankLoad("LoadBankMemoryCopy", data, size, outBankId, res);
    return res;
}

wwise::AKRESULT Hook_LoadBankMemoryView(const void* data, wwise::AkUInt32 size,
                                        wwise::AkBankID& outBankId) {
    const auto res = g_orig_load_bank_view(data, size, outBankId);
    LogBankLoad("LoadBankMemoryView", data, size, outBankId, res);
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

wwise::AKRESULT Hook_LoadBankAnsi(const char* name, wwise::AkBankID& outBankId) {
    const auto res = g_orig_load_bank_ansi(name, outBankId);
    std::lock_guard<std::mutex> lk(g_log_mutex);
    std::ostringstream oss;
    oss << "LoadBank(ANSI) name=\"" << (name ? name : "<null>") << "\" outBankId=0x" << std::hex
        << outBankId << " res=" << std::dec << static_cast<int>(res);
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

wwise::AKRESULT Hook_MonitorPostCode(wwise::AkMonitorErrorCode error_code,
                                     wwise::AkMonitorErrorLevel error_level,
                                     wwise::AkPlayingID playing_id,
                                     wwise::AkGameObjectID game_obj_id,
                                     wwise::AkUniqueID audio_node_id, bool is_bus) {
    const auto res = g_orig_monitor_post_code(error_code, error_level, playing_id, game_obj_id,
                                              audio_node_id, is_bus);
    std::lock_guard<std::mutex> lk(g_log_mutex);
    const auto d = g_dedup.Check(
        {kMonitorPostCode, static_cast<std::uint32_t>(error_code), playing_id, game_obj_id},
        NowMs());
    if (d.should_log) {
        std::ostringstream oss;
        oss << "WwiseMonitor::PostCode code=" << error_code << " level=0x" << std::hex
            << error_level << " playingId=" << std::dec << playing_id << " gameObj=0x" << std::hex
            << game_obj_id << " node=0x" << audio_node_id << " isBus=" << (is_bus ? 1 : 0);
        if (d.suppressed_before_this > 0u) {
            oss << " (suppressed=" << std::dec << d.suppressed_before_this << ")";
        }
        WriteLogLocked(oss.str());
    }
    return res;
}

wwise::AKRESULT Hook_MonitorPostStringAnsi(const char* text, wwise::AkMonitorErrorLevel error_level,
                                           wwise::AkPlayingID playing_id,
                                           wwise::AkGameObjectID game_obj_id,
                                           wwise::AkUniqueID audio_node_id, bool is_bus) {
    const auto res = g_orig_monitor_post_string_ansi(text, error_level, playing_id, game_obj_id,
                                                     audio_node_id, is_bus);
    std::lock_guard<std::mutex> lk(g_log_mutex);
    const std::uint32_t h =
        text ? static_cast<std::uint32_t>(std::hash<std::string_view>{}(text)) : 0u;
    const auto d = g_dedup.Check({kMonitorPostStringAnsi, h, playing_id, game_obj_id}, NowMs());
    if (d.should_log) {
        std::ostringstream oss;
        oss << "WwiseMonitor::PostString(ANSI) level=0x" << std::hex << error_level
            << " playingId=" << std::dec << playing_id << " gameObj=0x" << std::hex << game_obj_id
            << " node=0x" << audio_node_id << " isBus=" << (is_bus ? 1 : 0) << " msg=\""
            << (text ? text : "<null>") << "\"";
        WriteLogLocked(oss.str());
    }
    return res;
}

wwise::AKRESULT Hook_MonitorPostStringWide(const wwise::AkOSChar* text,
                                           wwise::AkMonitorErrorLevel error_level,
                                           wwise::AkPlayingID playing_id,
                                           wwise::AkGameObjectID game_obj_id,
                                           wwise::AkUniqueID audio_node_id, bool is_bus) {
    const auto res = g_orig_monitor_post_string_wide(text, error_level, playing_id, game_obj_id,
                                                     audio_node_id, is_bus);
    const std::string ascii = WideToAsciiBounded(text);
    std::lock_guard<std::mutex> lk(g_log_mutex);
    const std::uint32_t h = static_cast<std::uint32_t>(std::hash<std::string>{}(ascii));
    const auto d = g_dedup.Check({kMonitorPostStringWide, h, playing_id, game_obj_id}, NowMs());
    if (d.should_log) {
        std::ostringstream oss;
        oss << "WwiseMonitor::PostString(Wide) level=0x" << std::hex << error_level
            << " playingId=" << std::dec << playing_id << " gameObj=0x" << std::hex << game_obj_id
            << " node=0x" << audio_node_id << " isBus=" << (is_bus ? 1 : 0) << " msg=\"" << ascii
            << "\"";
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
        TryHook(api.LoadBankMemoryView, &Hook_LoadBankMemoryView, &g_orig_load_bank_view,
                "LoadBankMemoryView");
        TryHook(api.SetDefaultListeners, &Hook_SetDefaultListeners, &g_orig_set_default_listeners,
                "SetDefaultListeners");
        TryHook(api.AddDefaultListener, &Hook_AddDefaultListener, &g_orig_add_default_listener,
                "AddDefaultListener");
        TryHook(api.SetListeners, &Hook_SetListeners, &g_orig_set_listeners, "SetListeners");
        TryHook(api.AddListener, &Hook_AddListener, &g_orig_add_listener, "AddListener");
        TryHook(api.LoadBankAnsi, &Hook_LoadBankAnsi, &g_orig_load_bank_ansi, "LoadBank(ANSI)");
        TryHook(api.LoadBankWide, &Hook_LoadBankWide, &g_orig_load_bank_wide, "LoadBank(Wide)");
        TryHook(api.LoadBankId, &Hook_LoadBankId, &g_orig_load_bank_id, "LoadBank(ID)");
        TryHook(api.MonitorPostCode, &Hook_MonitorPostCode, &g_orig_monitor_post_code,
                "Monitor::PostCode");
        TryHook(api.MonitorPostStringAnsi, &Hook_MonitorPostStringAnsi,
                &g_orig_monitor_post_string_ansi, "Monitor::PostString(ANSI)");
        TryHook(api.MonitorPostStringWide, &Hook_MonitorPostStringWide,
                &g_orig_monitor_post_string_wide, "Monitor::PostString(Wide)");
    }
#else
    (void)api;
    LogLine("MinHook not linked in this build; recon hooks skipped (log-only mode)");
#endif

    g_installed.store(true, std::memory_order_release);
    return true;
}

bool WwiseRecon::InstallMonitorLocalOutput(const WwiseApi& api) {
    if (!api.MonitorSetLocalOutput) {
        LogLine("WwiseMonitor::SetLocalOutput unavailable (fail-open)");
        return false;
    }
    const wwise::AKRESULT res =
        api.MonitorSetLocalOutput(wwise::AK_MonitorErrorLevel_All, &MonitorLocalOutputCallback);
    std::ostringstream oss;
    oss << "WwiseMonitor::SetLocalOutput(level=0x" << std::hex << wwise::AK_MonitorErrorLevel_All
        << ") -> AKRESULT=" << std::dec << static_cast<int>(res);
    LogLine(oss.str());
    if (res == wwise::AK_Success) {
        g_monitor_set_local_output = api.MonitorSetLocalOutput;
        g_monitor_local_output_installed.store(true, std::memory_order_release);
        return true;
    }
    return false;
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
    if (g_monitor_local_output_installed.exchange(false, std::memory_order_acq_rel)) {
        if (g_monitor_set_local_output) {
            g_monitor_set_local_output(0u, nullptr);
            g_monitor_set_local_output = nullptr;
        }
    }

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

}  // namespace edmp
