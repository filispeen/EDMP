#include "config.h"
#include "edmp_engine.h"
#include "edpe_plugin_abi.h"
#include "imgui_overlay.h"
#include "ipc_control_server.h"
#include "wwise_api.h"
#include "wwise_recon.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <mutex>
#include <sstream>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#define EDMP_EXPORT __declspec(dllexport)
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
std::atomic<const EdpeHostApi*> g_host_api{nullptr};

std::uint64_t EpochMs() noexcept {
    using namespace std::chrono;
    return static_cast<std::uint64_t>(
        duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
}

void LogMessage(const std::string& msg) {
    WwiseRecon::LogLine(msg);
    const EdpeHostApi* host = g_host_api.load(std::memory_order_acquire);
    if (host && host->logFn) {
        host->logFn("EDMP", msg.c_str());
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
    if (!cfg.log_path.empty()) {
        std::filesystem::path lp(cfg.log_path);
        if (lp.is_relative()) {
            cfg.log_path = (GetModuleDirectory() / lp).string();
        }
    }

    const WwiseResolveResult resolved = g_wwise_api.Resolve();

    if (cfg.recon_enabled) {
        WwiseRecon::Install(g_wwise_api, cfg);
    }

    {
        std::ostringstream oss;
        oss << "RuntimeWorker started (managed="
            << (g_managed_by_edpe.load(std::memory_order_acquire) ? "true" : "false")
            << ", recon=" << (cfg.recon_enabled ? "true" : "false")
            << ", ipc=" << (cfg.ipc_enabled ? "true" : "false")
            << ", log=" << cfg.log_path << ")";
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
        const bool ipc_ok = g_control_server.Start();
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

    // Lightweight background loop: refreshes atomic wall clock for RT heartbeat check
    // and polls standalone hotkeys (F8 Prev / F9 Play-Pause / F10 Next) when not managed by EDPE.
    while (!g_stop_requested.load(std::memory_order_acquire)) {
        g_engine.UpdateClockTick(EpochMs());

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
    g_stop_requested.store(false, std::memory_order_release);
    g_worker_thread = std::thread(&RuntimeWorker, wait_for_edpe_handshake);
}

void StopRuntimeInternal(bool process_terminating) {
    std::lock_guard<std::mutex> lk(g_lifecycle_mutex);
    g_stop_requested.store(true, std::memory_order_release);
    if (!process_terminating && g_worker_thread.joinable()) {
        g_worker_thread.join();
    }
    g_control_server.Stop();
    g_engine.Shutdown();
    WwiseRecon::Uninstall();
    g_host_api.store(nullptr, std::memory_order_release);
    g_runtime_started.store(false, std::memory_order_release);
}

}  // namespace
}  // namespace edmp

extern "C" {

EDMP_EXPORT bool EdpePlugin_GetInfo(EdpePluginInfo* outInfo) {
    if (!outInfo) {
        return false;
    }
    outInfo->abiVersion = EDPE_PLUGIN_ABI_VERSION;
    outInfo->name = "EDMP";
    outInfo->version = "0.1.0";
    return true;
}

EDMP_EXPORT bool EdpePlugin_Init(const EdpeHostApi* hostApi) {
    if (!edmp::ValidateHostApi(hostApi)) {
        return false;
    }
    edmp::g_host_api.store(hostApi, std::memory_order_release);
    edmp::g_managed_by_edpe.store(true, std::memory_order_release);
    edmp::SetImGuiContext(hostApi->imguiContext);
    edmp::StartRuntimeInternal(/*wait_for_edpe_handshake=*/false);
    return true;
}

EDMP_EXPORT void EdpePlugin_OnImGuiTab() {
    edmp::RenderEdmpImGuiTab(edmp::g_engine, edmp::g_control_server);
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
            edmp::StartRuntimeInternal(/*wait_for_edpe_handshake=*/true);
            break;
        case DLL_PROCESS_DETACH:
            edmp::StopRuntimeInternal(lpvReserved != nullptr);
            break;
        default:
            break;
    }
    return TRUE;
}
#endif
