#include "config.h"
#include "wwise_api.h"
#include "wwise_recon.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <sstream>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#endif

namespace edmp {
namespace {

std::atomic<bool> g_stop_requested{false};
std::thread g_init_thread;
WwiseApi g_wwise_api{};

std::filesystem::path GetConfigPath() {
#ifdef _WIN32
    wchar_t module_path[MAX_PATH]{};
    HMODULE self = nullptr;
    if (::GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&GetConfigPath), &self) &&
        ::GetModuleFileNameW(self, module_path, MAX_PATH) > 0) {
        return std::filesystem::path(module_path).parent_path() / L"edmp.ini";
    }
#endif
    return std::filesystem::path("edmp.ini");
}

void InitWorker() {
    const Config cfg = LoadConfig(GetConfigPath());
    const WwiseResolveResult resolved = g_wwise_api.Resolve();

    if (cfg.recon_enabled) {
        WwiseRecon::Install(g_wwise_api, cfg);
    }

    if (!resolved.ok) {
        std::ostringstream oss;
        oss << "FAIL-OPEN: missing required Wwise PE exports (" << resolved.missing_required.size()
            << "):";
        for (const auto& sym : resolved.missing_required) {
            oss << " " << sym;
        }
        WwiseRecon::LogLine(oss.str());
        return;
    }

    // Wait for Elite Dangerous to initialize AK::SoundEngine with cancellation support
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
    std::ostringstream oss;
    oss << "Wwise IsInitialized=true GetAudioSettings=" << static_cast<int>(settings_res)
        << " sampleRate=" << settings.uNumSamplesPerSecond
        << " samplesPerFrame=" << settings.uNumSamplesPerFrame;
    WwiseRecon::LogLine(oss.str());
}

}  // namespace

void StartRuntime() {
    g_stop_requested.store(false, std::memory_order_release);
    if (!g_init_thread.joinable()) {
        g_init_thread = std::thread(&InitWorker);
    }
}

void StopRuntime(bool process_terminating) {
    g_stop_requested.store(true, std::memory_order_release);
    if (!process_terminating && g_init_thread.joinable()) {
        g_init_thread.join();
    }
    WwiseRecon::Uninstall();
}

}  // namespace edmp

#ifdef _WIN32
BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved) {
    switch (fdwReason) {
        case DLL_PROCESS_ATTACH:
            ::DisableThreadLibraryCalls(hinstDLL);
            edmp::StartRuntime();
            break;
        case DLL_PROCESS_DETACH:
            edmp::StopRuntime(lpvReserved != nullptr);
            break;
        default:
            break;
    }
    return TRUE;
}
#endif
