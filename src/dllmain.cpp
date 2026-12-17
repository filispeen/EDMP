#include "config.h"
#include "edmp_engine.h"
#include "edpe_plugin_abi.h"
#include "imgui_overlay.h"
#include "ipc_control_server.h"
#include "wwise_api.h"
#include "wwise_recon.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#ifdef EDMP_STANDALONE_PROXY
#include "version_proxy.h"
#define EDMP_EXPORT
#else
#define EDMP_EXPORT __declspec(dllexport)
#endif
#else
#define EDMP_EXPORT
#endif

namespace edmp {
namespace {

std::mutex g_lifecycle_mutex;
std::atomic<bool> g_stop_requested{false};
std::atomic<bool> g_managed_by_edpe{false};
std::atomic<bool> g_runtime_started{false};
std::thread g_worker_thread;

WwiseApi g_wwise_api{};
EdmpEngine g_engine{};
IpcControlServer g_control_server{};
using HostLogFn = void (*)(const char*, const char*);
std::atomic<HostLogFn> g_host_log_fn{nullptr};
#ifdef _WIN32
HANDLE g_instance_event = nullptr;
#endif

std::uint64_t EpochMs() noexcept {
    using namespace std::chrono;
    return static_cast<std::uint64_t>(
        duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
}

void LogMessage(const std::string& msg) {
    WwiseRecon::LogLine(msg);
    if (const HostLogFn log_fn = g_host_log_fn.load(std::memory_order_acquire)) {
        log_fn("EDMP", msg.c_str());
    }
}

std::filesystem::path GetModuleDirectory() {
#ifdef _WIN32
    wchar_t module_path[MAX_PATH]{};
    HMODULE self = nullptr;
    if (::GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&GetModuleDirectory), &self) &&
        ::GetModuleFileNameW(self, module_path, MAX_PATH) > 0) {
        return std::filesystem::path(module_path).parent_path();
    }
#endif
    return std::filesystem::current_path();
}

std::filesystem::path GetConfigPath() {
    return GetModuleDirectory() / "edmp.ini";
}

std::filesystem::path GetEliteStatusJsonPath() {
#ifdef _WIN32
    wchar_t* profile_buf = nullptr;
    std::size_t profile_len = 0u;
    if (_wdupenv_s(&profile_buf, &profile_len, L"USERPROFILE") == 0 && profile_buf != nullptr) {
        std::filesystem::path p(profile_buf);
        std::free(profile_buf);
        return p / L"Saved Games" / L"Frontier Developments" / L"Elite Dangerous" / L"Status.json";
    }
#endif
    return {};
}

void LogTelemetrySnapshot(const TelemetrySnapshot& snap) {
    char buf[512]{};
    std::snprintf(
        buf, sizeof(buf),
        "Telemetry: createP=%llu createParam=%llu pInit=%llu info=%llu term=%llu init=%llu "
        "exec=%llu frames=%llu underruns=%llu peak=%.3f state=%s "
        "ring{valid=%d avail=%u w=%llu r=%llu flags=0x%x} ipc=%d tone=%d vol=%.2f "
        "listener=%d(0x%llx) playingId=%u mode=%s buses=%u ctx=%s autoEnv=%d(n=%u 0x%x@%.2f) argOrder=%s",
        static_cast<unsigned long long>(snap.create_plugin_calls),
        static_cast<unsigned long long>(snap.create_param_calls),
        static_cast<unsigned long long>(snap.param_init_calls),
        static_cast<unsigned long long>(snap.get_plugin_info_calls),
        static_cast<unsigned long long>(snap.term_calls),
        static_cast<unsigned long long>(snap.init_calls),
        static_cast<unsigned long long>(snap.execute_calls),
        static_cast<unsigned long long>(snap.frames_read),
        static_cast<unsigned long long>(snap.underruns), static_cast<double>(snap.last_peak_abs),
        AudioRenderStateToString(snap.render_state), snap.ring_valid ? 1 : 0,
        snap.ring_available_frames, static_cast<unsigned long long>(snap.ring_write_idx),
        static_cast<unsigned long long>(snap.ring_read_idx), snap.ring_flags,
        snap.ipc_connected ? 1 : 0, snap.debug_tone_enabled ? 1 : 0,
        static_cast<double>(snap.volume), snap.listener_bound ? 1 : 0,
        static_cast<unsigned long long>(snap.bound_listener_id), snap.playing_id,
        RoutingModeToString(snap.routing_mode), snap.active_bus_count,
        PlayerContextToString(snap.player_context),
        snap.auto_env_reverb_enabled ? 1 : 0, snap.auto_env_active_count,
        snap.auto_env_active_bus_id, static_cast<double>(snap.auto_env_active_gain),
        SourcePluginArgOrderToString(snap.source_arg_order));
    WwiseRecon::LogLine(buf);
}

void RuntimeWorker(bool wait_for_edpe_handshake) {
    if (wait_for_edpe_handshake) {
        // Give EDPE's plugin host a short window to call EdpePlugin_Init before standalone startup.
        // Once EdpePlugin_Init sets g_managed_by_edpe, break immediately and continue startup in
        // managed mode on this worker thread (avoiding a race where neither thread initializes).
        for (int i = 0; i < 50 && !g_stop_requested.load(std::memory_order_acquire); ++i) {
            if (g_managed_by_edpe.load(std::memory_order_acquire)) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }

    if (g_stop_requested.load(std::memory_order_acquire)) {
        return;
    }

    Config cfg = LoadConfig(GetConfigPath());
    Config recon_cfg = cfg;
    if (!recon_cfg.log_path.empty()) {
        std::filesystem::path lp(recon_cfg.log_path);
        if (lp.is_relative()) {
            recon_cfg.log_path = (GetModuleDirectory() / lp).string();
        }
    }

    const WwiseResolveResult resolved = g_wwise_api.Resolve();

    if (recon_cfg.recon_enabled) {
        WwiseRecon::Install(g_wwise_api, recon_cfg);
        std::filesystem::path game_dir = GetModuleDirectory();
#ifdef _WIN32
        wchar_t exe_path[MAX_PATH]{};
        if (::GetModuleFileNameW(nullptr, exe_path, MAX_PATH) > 0) {
            game_dir = std::filesystem::path(exe_path).parent_path();
        }
#endif
        if (const auto disk_bkhd = ScanDirectoryForBkhdVersion(game_dir, 64u);
            disk_bkhd.has_value()) {
            std::ostringstream bss;
            bss << "Disk BKHD scan: dwBankGeneratorVersion="
                << disk_bkhd->header.bank_generator_version << " (0x" << std::hex
                << disk_bkhd->header.bank_generator_version << ") bankId=0x"
                << disk_bkhd->header.bank_id << " file="
                << disk_bkhd->file_path.filename().string();
            WwiseRecon::LogLine(bss.str());
        } else {
            WwiseRecon::LogLine("Disk BKHD scan: no standalone .bnk files found under game directory");
        }
    }

    {
        std::ostringstream oss;
        oss << "RuntimeWorker started (managed="
            << (g_managed_by_edpe.load(std::memory_order_acquire) ? "true" : "false")
            << ", recon=" << (recon_cfg.recon_enabled ? "true" : "false")
            << ", ipc=" << (cfg.ipc_enabled ? "true" : "false")
            << ", log=" << recon_cfg.log_path << ")";
        LogMessage(oss.str());
    }

    if (!resolved.ok) {
        std::ostringstream oss;
        oss << "FAIL-OPEN: missing required Wwise PE exports (" << resolved.missing_required.size()
            << "):";
        for (const auto& sym : resolved.missing_required) {
            oss << " " << sym;
        }
        LogMessage(oss.str());
        return;
    }

    if (cfg.recon_enabled) {
        WwiseRecon::LogExportBytes("PlaySourcePlugin",
                                   reinterpret_cast<const void*>(g_wwise_api.PlaySourcePlugin),
                                   96u);
        WwiseRecon::LogExportBytes("StopSourcePlugin",
                                   reinterpret_cast<const void*>(g_wwise_api.StopSourcePlugin),
                                   96u);
        WwiseRecon::LogExportBytes("RegisterPlugin",
                                   reinterpret_cast<const void*>(g_wwise_api.RegisterPlugin), 96u);
    }

    LogMessage("Wwise PE exports resolved; waiting for AK::SoundEngine::IsInitialized()");

    while (!g_stop_requested.load(std::memory_order_acquire)) {
        if (g_wwise_api.IsInitialized && g_wwise_api.IsInitialized()) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    if (g_stop_requested.load(std::memory_order_acquire)) {
        return;
    }

    wwise::AkAudioSettings settings{};
    const wwise::AKRESULT settings_res = g_wwise_api.GetAudioSettings(settings);
    {
        std::ostringstream oss;
        oss << "Wwise IsInitialized=true GetAudioSettings=" << static_cast<int>(settings_res)
            << " sampleRate=" << settings.uNumSamplesPerSecond
            << " samplesPerFrame=" << settings.uNumSamplesPerFrame;
        LogMessage(oss.str());
    }

    const bool engine_ok = g_engine.Initialize(g_wwise_api, cfg);
    {
        std::ostringstream oss;
        oss << "EdmpEngine::Initialize=" << (engine_ok ? "true" : "false")
            << " routingMode=" << RoutingModeToString(g_engine.ActiveRoutingMode());
        LogMessage(oss.str());
    }

    if (engine_ok && cfg.ipc_enabled) {
        const bool ipc_ok = g_control_server.Start([](const TrackMetadata& meta) {
            if (meta.volume.has_value()) {
                g_engine.SyncRemoteVolume(*meta.volume, EpochMs());
            }
        });
        LogMessage(std::string("IpcControlServer::Start=") + (ipc_ok ? "true" : "false") +
                   " pipe=\\\\.\\pipe\\EDMP_Control_v1");
        if (ipc_ok) {
            g_control_server.EnqueueCommand(
                {ControlCommandType::StatusUpdate, 0, 0.0f,
                 RoutingModeToString(g_engine.ActiveRoutingMode())});
        }
    }

#ifdef _WIN32
    bool prev_f8 = false;
    bool prev_f9 = false;
    bool prev_f10 = false;
#endif

    std::uint64_t last_telemetry_log_ms = 0u;
    std::uint64_t last_telemetry_heartbeat_ms = 0u;
    std::uint64_t last_status_poll_ms = 0u;
    const std::filesystem::path status_json_path = GetEliteStatusJsonPath();
    std::uint64_t last_journal_poll_ms = 0u;
    std::filesystem::path last_journal_path;
    std::filesystem::file_time_type last_journal_mtime{};
    bool has_journal_mtime = false;
    std::filesystem::file_time_type last_status_mtime{};
    bool has_status_mtime = false;
    bool has_logged_telemetry = false;
    bool prev_ipc_connected = false;
    TelemetrySnapshot prev_logged{};

    enum class PostInitProbeState : std::uint8_t {
        WaitingForGameEvent,
        WaitingAfterPluginFirst,
        WaitingAfterCompanyFirst,
        Done,
    };
    PostInitProbeState probe_state =
        (engine_ok && g_engine.ActiveRoutingMode() == RoutingMode::Direct)
            ? PostInitProbeState::WaitingForGameEvent
            : PostInitProbeState::Done;
    std::chrono::steady_clock::time_point probe_deadline{};

    // Lightweight background loop: refreshes atomic wall clock for RT heartbeat check,
    // polls Elite Status.json for Cockpit<->Suit auto-transitions (non-RT, mtime-gated),
    // flushes periodic diagnostic telemetry to edmp_recon.log (never from RT thread),
    // and polls standalone hotkeys (F8 Prev / F9 Play-Pause / F10 Next) when not managed by EDPE.
    while (!g_stop_requested.load(std::memory_order_acquire)) {
        const std::uint64_t now_ms = EpochMs();
        g_engine.UpdateClockTick(now_ms);
        const bool ipc_connected = g_control_server.IsClientConnected();
        g_engine.SetIpcVolumeControlled(ipc_connected);
        if (prev_ipc_connected && !ipc_connected) {
            g_engine.ResetRemoteVolumeSync();
        }
        prev_ipc_connected = ipc_connected;

        // Deferred listener binding: once the game registers its active listener, bind EDMP's gameObj.
        if (WwiseRecon::HasCapturedListener()) {
            const wwise::AkGameObjectID captured = WwiseRecon::CapturedListenerId();
            if (!g_engine.IsListenerBound() || g_engine.BoundListenerId() != captured) {
                g_engine.BindListener(captured, /*force=*/false);
            }
        }
        const std::uint64_t monotonic_ms = WwiseRecon::NowMonotonicMs();
        g_engine.SyncAutoEnvReverb(WwiseRecon::CapturedEnvAuxState(), monotonic_ms);
        g_engine.SyncGameAudioContext(WwiseRecon::GetCapturedGameAudioContext(), monotonic_ms);
        g_engine.SyncListenerPosition(WwiseRecon::GetCapturedListenerTransform());

        if (engine_ok && !status_json_path.empty() &&
            (last_status_poll_ms == 0u ||
             (monotonic_ms >= last_status_poll_ms && (monotonic_ms - last_status_poll_ms) >= 250u))) {
            last_status_poll_ms = monotonic_ms;
            std::error_code ec;
            const auto mtime = std::filesystem::last_write_time(status_json_path, ec);
            if (!ec && (!has_status_mtime || mtime != last_status_mtime)) {
                std::ifstream ifs(status_json_path, std::ios::binary);
                if (ifs.is_open()) {
                    char status_buf[4096]{};
                    ifs.read(status_buf, static_cast<std::streamsize>(sizeof(status_buf) - 1u));
                    const std::size_t n = static_cast<std::size_t>(ifs.gcount());
                    if (n > 0u) {
                        const PlayerContext ctx =
                            ParseEliteStatusJsonContext(std::string_view(status_buf, n));
                        g_engine.SyncPlayerContext(ctx);
                        last_status_mtime = mtime;
                        has_status_mtime = true;
                    }
                }
            }
        }

        if (engine_ok && !status_json_path.empty() &&
            (last_journal_poll_ms == 0u ||
             (monotonic_ms >= last_journal_poll_ms &&
              (monotonic_ms - last_journal_poll_ms) >= 2000u))) {
            last_journal_poll_ms = monotonic_ms;
            std::error_code ec;
            const auto journal_dir = status_json_path.parent_path();
            std::filesystem::path newest_path;
            std::filesystem::file_time_type newest_mtime{};
            bool found_journal = false;
            std::filesystem::directory_iterator it(
                journal_dir, std::filesystem::directory_options::skip_permission_denied, ec);
            const std::filesystem::directory_iterator end_it;
            while (!ec && it != end_it) {
                std::error_code entry_ec;
                if (it->is_regular_file(entry_ec) && !entry_ec) {
                    const auto fname = it->path().filename().wstring();
                    if (fname.size() > 12u && fname.rfind(L"Journal.", 0u) == 0u &&
                        fname.compare(fname.size() - 4u, 4u, L".log") == 0) {
                        std::error_code mt_ec;
                        const auto mt = it->last_write_time(mt_ec);
                        if (!mt_ec && (!found_journal || mt > newest_mtime)) {
                            newest_mtime = mt;
                            newest_path = it->path();
                            found_journal = true;
                        }
                    }
                }
                it.increment(ec);
            }
            if (found_journal &&
                (!has_journal_mtime || newest_path != last_journal_path ||
                 newest_mtime != last_journal_mtime)) {
                std::ifstream jfs(newest_path, std::ios::binary | std::ios::ate);
                if (jfs.is_open()) {
                    const std::streamoff fsize = jfs.tellg();
                    if (fsize > 0) {
                        constexpr std::streamoff kChunkBytes = 65536;
                        const std::streamoff tail_start =
                            (fsize > kChunkBytes) ? (fsize - kChunkBytes) : 0;
                        jfs.seekg(tail_start, std::ios::beg);
                        std::string tail(static_cast<std::size_t>(fsize - tail_start), '\0');
                        jfs.read(tail.data(), static_cast<std::streamsize>(tail.size()));
                        std::string ship = ParseEliteJournalShipName(tail);
                        if (ship.empty() && tail_start > 0) {
                            jfs.clear();
                            jfs.seekg(0, std::ios::beg);
                            const std::streamoff head_len =
                                std::min<std::streamoff>(fsize, kChunkBytes);
                            std::string head(static_cast<std::size_t>(head_len), '\0');
                            jfs.read(head.data(), static_cast<std::streamsize>(head.size()));
                            ship = ParseEliteJournalShipName(head);
                        }
                        if (!ship.empty()) {
                            g_engine.SyncShipName(ship);
                        }
                    }
                    last_journal_path = newest_path;
                    last_journal_mtime = newest_mtime;
                    has_journal_mtime = true;
                }
            }
        }

        if (engine_ok) {
            Config pending_cfg{};
            if (g_engine.ConsumePendingConfigSave(monotonic_ms, 750u, pending_cfg)) {
                SaveConfig(GetConfigPath(), pending_cfg);
            }
        }

        if (probe_state == PostInitProbeState::WaitingForGameEvent &&
            WwiseRecon::HasObservedGameEvent()) {
            if (g_engine.ActiveRoutingMode() != RoutingMode::Direct) {
                probe_state = PostInitProbeState::Done;
            } else {
                const TelemetrySnapshot snap =
                    g_engine.GetTelemetrySnapshot(g_control_server.IsClientConnected());
                if (snap.execute_calls > 0u) {
                    std::ostringstream oss;
                    oss << "Post-Init probe: plugin already active (createP="
                        << snap.create_plugin_calls << ", init=" << snap.init_calls
                        << ", exec=" << snap.execute_calls << ")";
                    LogMessage(oss.str());
                    probe_state = PostInitProbeState::Done;
                } else {
                    std::ostringstream oss;
                    oss << "Post-Init probe: observed first game PostEvent with exec=0 (createP="
                        << snap.create_plugin_calls << ", init=" << snap.init_calls
                        << "); retrying PlaySourcePlugin(1, 247) [PluginFirst]";
                    LogMessage(oss.str());
                    g_engine.StartDirectWithArgOrder(SourcePluginArgOrder::PluginFirst);
                    probe_deadline =
                        std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
                    probe_state = PostInitProbeState::WaitingAfterPluginFirst;
                }
            }
        } else if (probe_state == PostInitProbeState::WaitingAfterPluginFirst &&
                   std::chrono::steady_clock::now() >= probe_deadline) {
            const TelemetrySnapshot snap =
                g_engine.GetTelemetrySnapshot(g_control_server.IsClientConnected());
            if (snap.execute_calls > 0u) {
                std::ostringstream oss;
                oss << "Post-Init probe: PlaySourcePlugin(1, 247) succeeded! createP="
                    << snap.create_plugin_calls << " init=" << snap.init_calls
                    << " exec=" << snap.execute_calls << " playingId=" << snap.playing_id;
                LogMessage(oss.str());
                probe_state = PostInitProbeState::Done;
            } else if (snap.create_plugin_calls == 0u &&
                       g_engine.ActiveRoutingMode() == RoutingMode::Direct) {
                LogMessage(
                    "Post-Init probe: PlaySourcePlugin(1, 247) had createP=0 after 500ms; "
                    "retrying fallback PlaySourcePlugin(247, 1) [CompanyFirst]");
                g_engine.StartDirectWithArgOrder(SourcePluginArgOrder::CompanyFirst);
                probe_deadline =
                    std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
                probe_state = PostInitProbeState::WaitingAfterCompanyFirst;
            } else {
                std::ostringstream oss;
                oss << "Post-Init probe: PlaySourcePlugin(1, 247) lifecycle createP="
                    << snap.create_plugin_calls << " createParam=" << snap.create_param_calls
                    << " pInit=" << snap.param_init_calls
                    << " info=" << snap.get_plugin_info_calls << " init=" << snap.init_calls
                    << " term=" << snap.term_calls << " exec=" << snap.execute_calls
                    << " playingId=" << snap.playing_id;
                LogMessage(oss.str());
                probe_state = PostInitProbeState::Done;
            }
        } else if (probe_state == PostInitProbeState::WaitingAfterCompanyFirst &&
                   std::chrono::steady_clock::now() >= probe_deadline) {
            const TelemetrySnapshot snap =
                g_engine.GetTelemetrySnapshot(g_control_server.IsClientConnected());
            std::ostringstream oss;
            oss << "Post-Init probe: fallback PlaySourcePlugin(247, 1) result createP="
                << snap.create_plugin_calls << " init=" << snap.init_calls
                << " exec=" << snap.execute_calls << " playingId=" << snap.playing_id;
            LogMessage(oss.str());
            probe_state = PostInitProbeState::Done;
        }

        if (monotonic_ms >= last_telemetry_log_ms &&
            (monotonic_ms - last_telemetry_log_ms) >= 2500u) {
            last_telemetry_log_ms = monotonic_ms;
            const TelemetrySnapshot snap =
                g_engine.GetTelemetrySnapshot(g_control_server.IsClientConnected());
            const bool state_changed =
                !has_logged_telemetry ||
                snap.create_plugin_calls != prev_logged.create_plugin_calls ||
                snap.create_param_calls != prev_logged.create_param_calls ||
                snap.param_init_calls != prev_logged.param_init_calls ||
                snap.get_plugin_info_calls != prev_logged.get_plugin_info_calls ||
                snap.term_calls != prev_logged.term_calls ||
                snap.init_calls != prev_logged.init_calls ||
                snap.ipc_connected != prev_logged.ipc_connected ||
                snap.debug_tone_enabled != prev_logged.debug_tone_enabled ||
                snap.listener_bound != prev_logged.listener_bound ||
                snap.render_state != prev_logged.render_state ||
                snap.playing_id != prev_logged.playing_id ||
                snap.routing_mode != prev_logged.routing_mode ||
                snap.active_bus_count != prev_logged.active_bus_count ||
                snap.player_context != prev_logged.player_context ||
                snap.auto_env_active_count != prev_logged.auto_env_active_count ||
                snap.auto_env_active_bus_id != prev_logged.auto_env_active_bus_id ||
                snap.source_arg_order != prev_logged.source_arg_order ||
                std::fabs(snap.volume - prev_logged.volume) > 0.005f;
            const bool active_heartbeat =
                (monotonic_ms >= last_telemetry_heartbeat_ms &&
                 (monotonic_ms - last_telemetry_heartbeat_ms) >= 30000u) &&
                (snap.ipc_connected || snap.debug_tone_enabled ||
                 snap.execute_calls != prev_logged.execute_calls);
            if (state_changed || active_heartbeat) {
                LogTelemetrySnapshot(snap);
                prev_logged = snap;
                has_logged_telemetry = true;
                last_telemetry_heartbeat_ms = monotonic_ms;
            }
        }

#ifdef _WIN32
        if (!g_managed_by_edpe.load(std::memory_order_acquire)) {
            const bool f8 = (::GetAsyncKeyState(VK_F8) & 0x8000) != 0;
            const bool f9 = (::GetAsyncKeyState(VK_F9) & 0x8000) != 0;
            const bool f10 = (::GetAsyncKeyState(VK_F10) & 0x8000) != 0;
            if (f8 && !prev_f8) {
                g_control_server.EnqueueCommand({ControlCommandType::Prev, 0, 0.0f, {}});
            }
            if (f9 && !prev_f9) {
                g_control_server.EnqueueCommand({ControlCommandType::PlayPause, 0, 0.0f, {}});
            }
            if (f10 && !prev_f10) {
                g_control_server.EnqueueCommand({ControlCommandType::Next, 0, 0.0f, {}});
            }
            prev_f8 = f8;
            prev_f9 = f9;
            prev_f10 = f10;
        }
#endif

        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
}

void StartRuntimeInternal(bool wait_for_edpe_handshake) {
    std::lock_guard<std::mutex> lk(g_lifecycle_mutex);
    if (g_runtime_started.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
#ifdef _WIN32
    wchar_t event_name[64]{};
    std::swprintf(event_name, 64, L"Local\\EDMP_Runtime_%lu", ::GetCurrentProcessId());
    HANDLE ev = ::CreateEventW(nullptr, TRUE, FALSE, event_name);
    if (ev != nullptr && ::GetLastError() == ERROR_ALREADY_EXISTS) {
        ::CloseHandle(ev);
        g_runtime_started.store(false, std::memory_order_release);
        return;
    }
    g_instance_event = ev;
#endif
    g_stop_requested.store(false, std::memory_order_release);
    g_worker_thread = std::thread(&RuntimeWorker, wait_for_edpe_handshake);
}

void StopRuntimeInternal(bool process_terminating) {
    if (process_terminating) {
        // Under DLL_PROCESS_DETACH with lpvReserved != nullptr, Windows holds the loader lock
        // and other threads may already be terminated. Never join threads, acquire contended
        // locks, or call MinHook/Wwise APIs; detach std::thread handles to avoid std::terminate().
        g_stop_requested.store(true, std::memory_order_release);
        g_host_log_fn.store(nullptr, std::memory_order_release);
        if (g_worker_thread.joinable()) {
            g_worker_thread.detach();
        }
        g_control_server.Stop(/*process_terminating=*/true);
        g_runtime_started.store(false, std::memory_order_release);
        return;
    }

    std::lock_guard<std::mutex> lk(g_lifecycle_mutex);
    if (!g_runtime_started.load(std::memory_order_acquire)) {
        return;
    }
    g_stop_requested.store(true, std::memory_order_release);
    if (g_worker_thread.joinable()) {
        g_worker_thread.join();
    }
    {
        Config pending_cfg{};
        if (g_engine.ConsumePendingConfigSave(0u, 0u, pending_cfg)) {
            SaveConfig(GetConfigPath(), pending_cfg);
        }
    }
    g_control_server.Stop(/*process_terminating=*/false);
    g_engine.Shutdown();
    WwiseRecon::Uninstall();
    g_host_log_fn.store(nullptr, std::memory_order_release);
#ifdef _WIN32
    if (g_instance_event) {
        ::CloseHandle(g_instance_event);
        g_instance_event = nullptr;
    }
#endif
    g_runtime_started.store(false, std::memory_order_release);
}

}  // namespace
}  // namespace edmp

extern "C" {

#ifndef EDMP_VERSION
#define EDMP_VERSION "0.2.0"
#endif

EDMP_EXPORT bool EdpePlugin_GetInfo(EdpePluginInfo* outInfo) {
    if (!outInfo) {
        return false;
    }
    outInfo->abiVersion = EDPE_PLUGIN_ABI_VERSION;
    outInfo->name = "EDMP";
    outInfo->version = EDMP_VERSION;
    return true;
}

EDMP_EXPORT bool EdpePlugin_Init(const EdpeHostApi* hostApi) {
    if (!edmp::ValidateHostApi(hostApi)) {
        return false;
    }
    edmp::g_host_log_fn.store(hostApi->logFn, std::memory_order_release);
    edmp::g_managed_by_edpe.store(true, std::memory_order_release);
    edmp::SetImGuiContext(hostApi->imguiContext);
    edmp::StartRuntimeInternal(/*wait_for_edpe_handshake=*/false);
    return true;
}

EDMP_EXPORT void EdpePlugin_OnImGuiTab() {
    edmp::RenderEdmpImGuiTab(edmp::g_engine, edmp::g_control_server);
}

EDMP_EXPORT void EdpePlugin_OnImGuiTabEx(const EdpeUiApi* ui) {
    edmp::RenderEdmpUi(ui, edmp::g_engine, edmp::g_control_server);
}

EDMP_EXPORT void EdpePlugin_Shutdown() {
    edmp::StopRuntimeInternal(/*process_terminating=*/false);
    edmp::g_managed_by_edpe.store(false, std::memory_order_release);
}

}  // extern "C"

#ifdef _WIN32
BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved) {
    switch (fdwReason) {
        case DLL_PROCESS_ATTACH:
            ::DisableThreadLibraryCalls(hinstDLL);
#ifdef EDMP_STANDALONE_PROXY
            edmp::StartRuntimeInternal(/*wait_for_edpe_handshake=*/false);
#else
            edmp::StartRuntimeInternal(/*wait_for_edpe_handshake=*/true);
#endif
            break;
        case DLL_PROCESS_DETACH:
            edmp::StopRuntimeInternal(lpvReserved != nullptr);
#ifdef EDMP_STANDALONE_PROXY
            if (lpvReserved == nullptr) {
                edmp::VersionProxyUnload();
            }
#endif
            break;
        default:
            break;
    }
    return TRUE;
}
#endif
