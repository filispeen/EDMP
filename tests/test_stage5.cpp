#include "audio_source_plugin.h"
#include "config.h"
#include "edmp_engine.h"
#include "imgui_overlay.h"

#include "test_check.h"
#include <atomic>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <limits>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include "version_proxy.h"

extern "C" DWORD WINAPI EdmpProxy_GetFileVersionInfoSizeW(LPCWSTR lptstrFilename,
                                                          LPDWORD lpdwHandle);
#endif

namespace edmp {
void StartStandaloneRuntime();
void StopStandaloneRuntime(bool process_terminating);
}  // namespace edmp

namespace {

void TestOverlayConfigDefaultsHotkeyAndTheme() {
    // Default config values
    const edmp::Config def{};
    EDMP_CHECK(def.overlay_hotkey == edmp::kDefaultOverlayHotkey);
    EDMP_CHECK(def.overlay_hotkey == 0x75u);  // VK_F6
    EDMP_CHECK(def.ui_theme == edmp::UiTheme::YtmDark);
    EDMP_CHECK(edmp::OverlayHotkeyToString(def.overlay_hotkey) == "F6");
    EDMP_CHECK(std::string_view(edmp::UiThemeToString(def.ui_theme)) == "ytm_dark");

    // Valid hotkey names, hex, and decimal codes
    EDMP_CHECK(edmp::ParseOverlayHotkey("F6") == 0x75u);
    EDMP_CHECK(edmp::ParseOverlayHotkey("f7") == 0x76u);
    EDMP_CHECK(edmp::ParseOverlayHotkey("F12") == 0x7Bu);
    EDMP_CHECK(edmp::ParseOverlayHotkey("INSERT") == 0x2Du);
    EDMP_CHECK(edmp::ParseOverlayHotkey("HOME") == 0x24u);
    EDMP_CHECK(edmp::ParseOverlayHotkey("0x77") == 0x77u);  // VK_F8
    EDMP_CHECK(edmp::ParseOverlayHotkey("117") == 0x75u);   // VK_F6

    // Invalid / reserved VK codes must fall back to VK_F6 (0x75)
    EDMP_CHECK(edmp::ParseOverlayHotkey("") == edmp::kDefaultOverlayHotkey);
    EDMP_CHECK(edmp::ParseOverlayHotkey("0") == edmp::kDefaultOverlayHotkey);
    EDMP_CHECK(edmp::ParseOverlayHotkey("0x01") == edmp::kDefaultOverlayHotkey);   // VK_LBUTTON
    EDMP_CHECK(edmp::ParseOverlayHotkey("0x1B") == edmp::kDefaultOverlayHotkey);   // VK_ESCAPE
    EDMP_CHECK(edmp::ParseOverlayHotkey("0x20") == edmp::kDefaultOverlayHotkey);   // VK_SPACE
    EDMP_CHECK(edmp::ParseOverlayHotkey("0xFFFF") == edmp::kDefaultOverlayHotkey);
    EDMP_CHECK(edmp::ParseOverlayHotkey("F0") == edmp::kDefaultOverlayHotkey);
    EDMP_CHECK(edmp::ParseOverlayHotkey("F99") == edmp::kDefaultOverlayHotkey);
    EDMP_CHECK(edmp::ParseOverlayHotkey("not_a_key") == edmp::kDefaultOverlayHotkey);
    EDMP_CHECK(edmp::SanitizeOverlayHotkey(0x1Bu) == edmp::kDefaultOverlayHotkey);
    EDMP_CHECK(edmp::SanitizeOverlayHotkey(0x00u) == edmp::kDefaultOverlayHotkey);

    // Theme parsing + fallback
    EDMP_CHECK(edmp::ParseUiTheme("ytm_dark") == edmp::UiTheme::YtmDark);
    EDMP_CHECK(edmp::ParseUiTheme("elite_amber") == edmp::UiTheme::EliteAmber);
    EDMP_CHECK(edmp::ParseUiTheme("midnight") == edmp::UiTheme::Midnight);
    EDMP_CHECK(edmp::ParseUiTheme("unknown_theme") == edmp::UiTheme::YtmDark);

    // INI parse + serialize roundtrip for [Overlay]
    const edmp::Config parsed = edmp::ParseConfigString(
        "[Overlay]\n"
        "hotkey = F7\n"
        "theme = elite_amber\n");
    EDMP_CHECK(parsed.overlay_hotkey == 0x76u);
    EDMP_CHECK(parsed.ui_theme == edmp::UiTheme::EliteAmber);

    const std::string serialized = edmp::SerializeConfig(parsed);
    EDMP_CHECK(serialized.find("[Overlay]") != std::string::npos);
    EDMP_CHECK(serialized.find("hotkey = F7") != std::string::npos);
    EDMP_CHECK(serialized.find("theme = elite_amber") != std::string::npos);

    const edmp::Config reparsed = edmp::ParseConfigString(serialized);
    EDMP_CHECK(reparsed.overlay_hotkey == 0x76u);
    EDMP_CHECK(reparsed.ui_theme == edmp::UiTheme::EliteAmber);

    // Invalid hotkey in INI falls back cleanly to F6
    const edmp::Config bad_hotkey = edmp::ParseConfigString(
        "[Overlay]\n"
        "hotkey = 0x1B\n"
        "theme = midnight\n");
    EDMP_CHECK(bad_hotkey.overlay_hotkey == edmp::kDefaultOverlayHotkey);
    EDMP_CHECK(bad_hotkey.ui_theme == edmp::UiTheme::Midnight);

    // Engine runtime setters persist into ExportRuntimeConfig
    edmp::EdmpEngine engine;
    engine.SetOverlayHotkey(0x74u);  // F5
    EDMP_CHECK(engine.OverlayHotkey() == 0x74u);
    engine.SetOverlayHotkey(0x1Bu);  // ESC -> sanitized to F6
    EDMP_CHECK(engine.OverlayHotkey() == edmp::kDefaultOverlayHotkey);
    engine.SetUiTheme(edmp::UiTheme::Midnight);
    EDMP_CHECK(engine.ActiveUiTheme() == edmp::UiTheme::Midnight);
    const edmp::Config exported = engine.ExportRuntimeConfig();
    EDMP_CHECK(exported.overlay_hotkey == edmp::kDefaultOverlayHotkey);
    EDMP_CHECK(exported.ui_theme == edmp::UiTheme::Midnight);
}

void TestEngineNonFiniteGuardsAndRingDrain() {
    edmp::EdmpEngine engine;
    const float nan_val = std::numeric_limits<float>::quiet_NaN();
    const float inf_val = std::numeric_limits<float>::infinity();

    engine.SetVolume(0.75f);
    engine.SetVolume(nan_val);
    engine.SetVolume(inf_val);
    const float vol = edmp::GetGlobalAudioState().volume.load(std::memory_order_acquire);
    EDMP_CHECK(std::isfinite(vol));
    EDMP_CHECK(vol >= 0.0f && vol <= 1.0f);

    engine.SetVolumeLocal(nan_val, 1000u);
    EDMP_CHECK(std::isfinite(edmp::GetGlobalAudioState().volume.load(std::memory_order_acquire)));

    engine.SetAutoEnvReverb(true, nan_val);
    engine.SetDynamicEffects(true, true, nan_val);
    const auto snap = engine.GetTelemetrySnapshot(false);
    EDMP_CHECK(std::isfinite(snap.auto_env_reverb_scale));
    EDMP_CHECK(std::isfinite(snap.covas_ducking_gain));

    // SyncGameAudioContext with non-finite vacuum depth must never poison target LPF
    edmp::CapturedGameAudioContext bad_ctx{};
    bad_ctx.vacuum_rtpc = nan_val;
    bad_ctx.has_vacuum_rtpc = true;
    bad_ctx.helmet_on = false;
    bad_ctx.last_voice_activity_ms = 0u;
    engine.SyncGameAudioContext(bad_ctx, 5000u);
    EDMP_CHECK(std::isfinite(
        edmp::GetGlobalAudioState().target_lpf_cutoff_hz.load(std::memory_order_acquire)));

    // Verify ring reader drain safety when Execute() runs concurrently with Shutdown()
    std::vector<std::uint8_t> ring_mem(edmp::ipc::AudioRingTotalBytes(1024u, 2u), 0u);
    auto* hdr = reinterpret_cast<edmp::ipc::AudioRingHeader*>(ring_mem.data());
    edmp::SpscAudioRingView::InitializeHeader(hdr, 48000u, 1024u);
    auto& state = edmp::GetGlobalAudioState();
    state.ring_header.store(hdr, std::memory_order_release);

    edmp::EdmpSourcePlugin plugin;
    edmp::wwise::AkAudioFormat fmt{};
    fmt.uSampleRate = 48000u;
    fmt.channelConfig.uNumChannels = 2u;
    EDMP_CHECK(plugin.Init(nullptr, nullptr, nullptr, fmt) == edmp::wwise::AK_Success);

    std::atomic<bool> stop_exec{false};
    std::thread audio_thread([&]() {
        float planar[2 * 128]{};
        edmp::wwise::AkAudioBuffer buf{};
        buf.pData = planar;
        buf.channelConfig.uNumChannels = 2u;
        buf.uMaxFrames = 128u;
        while (!stop_exec.load(std::memory_order_acquire)) {
            buf.uValidFrames = 0u;
            plugin.Execute(&buf);
        }
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    engine.Shutdown();
    stop_exec.store(true, std::memory_order_release);
    audio_thread.join();

    EDMP_CHECK(state.active_ring_readers.load(std::memory_order_acquire) == 0u);
    state.ring_header.store(nullptr, std::memory_order_release);
}

void TestConfigParsingValidationAndAtomicSave() {
    // UTF-8 BOM + corrupt / NaN / Inf / out-of-range values
    const std::string ini_with_bom =
        "\xEF\xBB\xBF[General]\n"
        "volume = nan\n"
        "max_log_size_mb = 999\n"
        "recon_dedup_window_ms = 999999\n"
        "debug_test_tone = yes\n"
        "[Routing]\n"
        "mode = cockpit\n"
        "auto_env_reverb_scale = inf\n"
        "aux_send_gain = -5.0\n"
        "covas_ducking_gain = nan\n"
        "covas_ducking_hold_ms = 50\n"
        "emitter_offset_x = 120.0\n"
        "emitter_offset_y = -120.0\n"
        "emitter_offset_z = nan\n"
        "[IPC]\n"
        "disconnect_timeout_ms = 10\n";

    const edmp::Config parsed = edmp::ParseConfigString(ini_with_bom);
    EDMP_CHECK(std::isfinite(parsed.volume) && std::fabs(parsed.volume - 0.85f) < 1e-5f);
    EDMP_CHECK(parsed.max_log_size_mb == 100u);
    EDMP_CHECK(parsed.recon_dedup_window_ms == 60000u);
    EDMP_CHECK(parsed.debug_test_tone);
    EDMP_CHECK(parsed.routing_mode == edmp::RoutingMode::Cockpit);
    EDMP_CHECK(std::isfinite(parsed.auto_env_reverb_scale) &&
               std::fabs(parsed.auto_env_reverb_scale - 0.15f) < 1e-5f);
    EDMP_CHECK(std::fabs(parsed.aux_send_gain - 0.0f) < 1e-5f);
    EDMP_CHECK(std::isfinite(parsed.covas_ducking_gain) &&
               std::fabs(parsed.covas_ducking_gain - 0.45f) < 1e-5f);
    EDMP_CHECK(parsed.covas_ducking_hold_ms == 200u);
    EDMP_CHECK(std::fabs(parsed.emitter_offset_x - 50.0f) < 1e-5f);
    EDMP_CHECK(std::fabs(parsed.emitter_offset_y + 50.0f) < 1e-5f);
    EDMP_CHECK(std::isfinite(parsed.emitter_offset_z) &&
               std::fabs(parsed.emitter_offset_z - 0.80f) < 1e-5f);
    EDMP_CHECK(parsed.disconnect_timeout_ms == 50u);

    // SerializeConfig must never emit NaN/Inf or embedded newlines in log_path
    edmp::Config dirty{};
    dirty.volume = std::numeric_limits<float>::quiet_NaN();
    dirty.auto_env_reverb_scale = std::numeric_limits<float>::infinity();
    dirty.log_path = "my_log\n[Routing]\nmode=direct";
    const std::string serialized = edmp::SerializeConfig(dirty);
    EDMP_CHECK(serialized.find("nan") == std::string::npos);
    EDMP_CHECK(serialized.find("inf") == std::string::npos);
    const edmp::Config reparsed = edmp::ParseConfigString(serialized);
    EDMP_CHECK(reparsed.log_path.find('\n') == std::string::npos);
    EDMP_CHECK(std::fabs(reparsed.volume - 0.85f) < 1e-5f);

    // Missing file returns clean defaults
    const auto tmp_dir = std::filesystem::temp_directory_path();
    const auto missing_path = tmp_dir / "edmp_nonexistent_config_test_99123.ini";
    std::error_code ec;
    std::filesystem::remove(missing_path, ec);
    const edmp::Config fallback = edmp::LoadConfig(missing_path);
    EDMP_CHECK(fallback.routing_mode == edmp::RoutingMode::Music);
    EDMP_CHECK(std::fabs(fallback.volume - 0.85f) < 1e-5f);
    EDMP_CHECK(fallback.overlay_hotkey == edmp::kDefaultOverlayHotkey);
    EDMP_CHECK(fallback.ui_theme == edmp::UiTheme::YtmDark);

    // Atomic SaveConfig + LoadConfig roundtrip
    const auto save_path = tmp_dir / "edmp_atomic_save_test.ini";
    edmp::Config to_save{};
    to_save.routing_mode = edmp::RoutingMode::GalNet;
    to_save.volume = 0.42f;
    to_save.spatial_3d_enabled = true;
    to_save.emitter_offset_z = 1.25f;
    to_save.overlay_hotkey = 0x76u;  // F7
    to_save.ui_theme = edmp::UiTheme::EliteAmber;
    EDMP_CHECK(edmp::SaveConfig(save_path, to_save));
    const edmp::Config loaded = edmp::LoadConfig(save_path);
    EDMP_CHECK(loaded.routing_mode == edmp::RoutingMode::GalNet);
    EDMP_CHECK(std::fabs(loaded.volume - 0.42f) < 1e-3f);
    EDMP_CHECK(loaded.spatial_3d_enabled);
    EDMP_CHECK(std::fabs(loaded.emitter_offset_z - 1.25f) < 1e-3f);
    EDMP_CHECK(loaded.overlay_hotkey == 0x76u);
    EDMP_CHECK(loaded.ui_theme == edmp::UiTheme::EliteAmber);
    std::filesystem::remove(save_path, ec);

    // [BusMixer] roundtrip with per-bus volume & reverberation
    edmp::Config mixer_cfg{};
    mixer_cfg.auto_context_transitions = false;
    mixer_cfg.bus_enabled[0] = false;
    mixer_cfg.bus_enabled[edmp::RoutingModeIndex(edmp::RoutingMode::Cockpit)] = true;
    mixer_cfg.bus_enabled[edmp::RoutingModeIndex(edmp::RoutingMode::SuitHelmet)] = true;
    mixer_cfg.bus_volume[edmp::RoutingModeIndex(edmp::RoutingMode::Cockpit)] = 0.65f;
    mixer_cfg.bus_volume[edmp::RoutingModeIndex(edmp::RoutingMode::SuitHelmet)] = 0.80f;
    mixer_cfg.bus_reverb[edmp::RoutingModeIndex(edmp::RoutingMode::Cockpit)] = 0.42f;
    mixer_cfg.bus_reverb[edmp::RoutingModeIndex(edmp::RoutingMode::SuitHelmet)] = 0.12f;
    mixer_cfg.bus_reverb[edmp::RoutingModeIndex(edmp::RoutingMode::Music)] = 0.25f;
    const std::string mixer_ini = edmp::SerializeConfig(mixer_cfg);
    const edmp::Config mixer_parsed = edmp::ParseConfigString(mixer_ini);
    EDMP_CHECK(!mixer_parsed.auto_context_transitions);
    EDMP_CHECK(!mixer_parsed.bus_enabled[0]);
    EDMP_CHECK(mixer_parsed.bus_enabled[edmp::RoutingModeIndex(edmp::RoutingMode::Cockpit)]);
    EDMP_CHECK(mixer_parsed.bus_enabled[edmp::RoutingModeIndex(edmp::RoutingMode::SuitHelmet)]);
    EDMP_CHECK(std::fabs(mixer_parsed.bus_volume[edmp::RoutingModeIndex(edmp::RoutingMode::Cockpit)] - 0.65f) < 1e-3f);
    EDMP_CHECK(std::fabs(mixer_parsed.bus_volume[edmp::RoutingModeIndex(edmp::RoutingMode::SuitHelmet)] - 0.80f) < 1e-3f);
    EDMP_CHECK(std::fabs(mixer_parsed.bus_reverb[edmp::RoutingModeIndex(edmp::RoutingMode::Cockpit)] - 0.42f) < 1e-3f);
    EDMP_CHECK(std::fabs(mixer_parsed.bus_reverb[edmp::RoutingModeIndex(edmp::RoutingMode::SuitHelmet)] - 0.12f) < 1e-3f);
    EDMP_CHECK(std::fabs(mixer_parsed.bus_reverb[edmp::RoutingModeIndex(edmp::RoutingMode::Music)] - 0.25f) < 1e-3f);

    // Legacy Direct + Cockpit in [BusMixer] migrates Direct to Music while preserving Cockpit settings
    const edmp::Config direct_migrates = edmp::ParseConfigString(
        "[Routing]\nmode = direct\n[BusMixer]\ndirect_enabled = true\ncockpit_enabled = true\ncockpit_volume = 0.5\ncockpit_reverb = 0.35\n");
    EDMP_CHECK(direct_migrates.routing_mode == edmp::RoutingMode::Music);
    EDMP_CHECK(direct_migrates.bus_enabled[edmp::RoutingModeIndex(edmp::RoutingMode::Music)]);
    EDMP_CHECK(direct_migrates.bus_enabled[edmp::RoutingModeIndex(edmp::RoutingMode::Cockpit)]);
    EDMP_CHECK(std::fabs(direct_migrates.bus_volume[edmp::RoutingModeIndex(edmp::RoutingMode::Cockpit)] - 0.5f) < 1e-3f);
    EDMP_CHECK(std::fabs(direct_migrates.bus_reverb[edmp::RoutingModeIndex(edmp::RoutingMode::Cockpit)] - 0.35f) < 1e-3f);
    const std::string migrated_ser = edmp::SerializeConfig(direct_migrates);
    EDMP_CHECK(migrated_ser.find("direct_enabled") == std::string::npos);
    EDMP_CHECK(migrated_ser.find("mode = music") != std::string::npos);
}

void TestStandaloneRuntimeLifecycleIdempotency() {
    edmp::StartStandaloneRuntime();
    // Second Start while active must be idempotent
    edmp::StartStandaloneRuntime();
    edmp::StopStandaloneRuntime(/*process_terminating=*/false);
    // Second Stop must be a safe no-op
    edmp::StopStandaloneRuntime(/*process_terminating=*/false);
}

#ifdef _WIN32
void TestVersionProxyForwardingAndPeExports() {
    EDMP_CHECK(edmp::VersionProxyResolveAll());
    DWORD dummy_handle = 0u;
    const DWORD k32_ver_size = EdmpProxy_GetFileVersionInfoSizeW(L"kernel32.dll", &dummy_handle);
    EDMP_CHECK(k32_ver_size > 0u);
    edmp::VersionProxyUnload();

#ifdef EDMP_VERSION_PROXY_PATH
    const std::string utf8_path(EDMP_VERSION_PROXY_PATH);
    const int needed = ::MultiByteToWideChar(CP_UTF8, 0u, utf8_path.c_str(), -1, nullptr, 0);
    EDMP_CHECK(needed > 0);
    std::wstring wpath(static_cast<std::size_t>(needed), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0u, utf8_path.c_str(), -1, wpath.data(), needed);

    HMODULE proxy_mod = ::LoadLibraryExW(wpath.c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES);
    EDMP_CHECK(proxy_mod != nullptr);

    const auto* base = reinterpret_cast<const std::uint8_t*>(proxy_mod);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    EDMP_CHECK(dos->e_magic == IMAGE_DOS_SIGNATURE);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    EDMP_CHECK(nt->Signature == IMAGE_NT_SIGNATURE);

    const IMAGE_DATA_DIRECTORY& exp_dir_entry =
        nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    EDMP_CHECK(exp_dir_entry.VirtualAddress != 0u && exp_dir_entry.Size > 0u);

    const auto* exp_dir =
        reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + exp_dir_entry.VirtualAddress);
    EDMP_CHECK(exp_dir->NumberOfNames == 17u);

    const auto* name_rvas =
        reinterpret_cast<const std::uint32_t*>(base + exp_dir->AddressOfNames);
    std::unordered_set<std::string> exported_names;
    for (DWORD i = 0u; i < exp_dir->NumberOfNames; ++i) {
        exported_names.emplace(reinterpret_cast<const char*>(base + name_rvas[i]));
    }

    static const char* const kExpectedExports[17] = {
        "GetFileVersionInfoA",      "GetFileVersionInfoByHandle", "GetFileVersionInfoExA",
        "GetFileVersionInfoExW",    "GetFileVersionInfoSizeA",    "GetFileVersionInfoSizeExA",
        "GetFileVersionInfoSizeExW","GetFileVersionInfoSizeW",    "GetFileVersionInfoW",
        "VerFindFileA",             "VerFindFileW",               "VerInstallFileA",
        "VerInstallFileW",          "VerLanguageNameA",           "VerLanguageNameW",
        "VerQueryValueA",           "VerQueryValueW",
    };
    for (const char* expected : kExpectedExports) {
        EDMP_CHECK(exported_names.find(expected) != exported_names.end());
    }
    ::FreeLibrary(proxy_mod);
#endif
}
#endif

}  // namespace

int main() {
    TestOverlayConfigDefaultsHotkeyAndTheme();
    TestEngineNonFiniteGuardsAndRingDrain();
    TestConfigParsingValidationAndAtomicSave();
    TestStandaloneRuntimeLifecycleIdempotency();
#ifdef _WIN32
    TestVersionProxyForwardingAndPeExports();
#endif
    std::cout << "[PASS] Stage 5 EDMP tests (standalone overlay config, hotkey/theme validation, engine NaN guards, ring drain, lifecycle)\n";
    return 0;
}
