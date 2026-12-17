#include "audio_source_plugin.h"
#include "edmp_engine.h"
#include "edpe_plugin_abi.h"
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

extern "C" {
bool EdpePlugin_GetInfo(EdpePluginInfo* outInfo);
bool EdpePlugin_Init(const EdpeHostApi* hostApi);
void EdpePlugin_OnImGuiTabEx(const EdpeUiApi* ui);
void EdpePlugin_Shutdown();
}

namespace {

struct MockUiLog {
    std::vector<std::string> lines;
    std::vector<std::string> disabled_lines;
    bool toggle_tone_on_render = false;
    bool click_restart_on_render = false;
    const char* toggle_checkbox_substr = nullptr;
    const char* click_button_substr = nullptr;
    std::vector<std::string> combo_items;
    int button_count = 0;
    int checkbox_count = 0;
    int slider_count = 0;
    int reverb_slider_count = 0;
    int begin_disabled_calls = 0;
    int end_disabled_calls = 0;
};

MockUiLog* g_mock_ui = nullptr;

void MockText(const char* text) {
    if (g_mock_ui && text) {
        g_mock_ui->lines.emplace_back(text);
    }
}

void MockTextDisabled(const char* text) {
    if (g_mock_ui && text) {
        g_mock_ui->lines.emplace_back(text);
        g_mock_ui->disabled_lines.emplace_back(text);
    }
}

void MockSep() {}
void MockSameLine() {}

bool MockButton(const char* label) {
    if (g_mock_ui) {
        ++g_mock_ui->button_count;
        if (g_mock_ui->click_restart_on_render && label &&
            std::strstr(label, "Restart Voice") != nullptr) {
            return true;
        }
        if (g_mock_ui->click_button_substr && label &&
            std::strstr(label, g_mock_ui->click_button_substr) != nullptr) {
            return true;
        }
    }
    return false;
}

bool MockCheckbox(const char* label, bool* value) {
    if (g_mock_ui) {
        ++g_mock_ui->checkbox_count;
        if (g_mock_ui->toggle_tone_on_render && label && value &&
            std::strstr(label, "440 Hz Debug Tone") != nullptr) {
            *value = !(*value);
            return true;
        }
        if (g_mock_ui->toggle_checkbox_substr && label && value &&
            std::strstr(label, g_mock_ui->toggle_checkbox_substr) != nullptr) {
            *value = !(*value);
            return true;
        }
    }
    return false;
}

bool MockSliderFloat(const char* label, float*, float, float, const char*) {
    if (g_mock_ui) {
        ++g_mock_ui->slider_count;
        if (label && std::strstr(label, "Reverberation##edmp_bus_rev_") != nullptr) {
            ++g_mock_ui->reverb_slider_count;
        }
    }
    return false;
}
bool MockCombo(const char* label, int*, const char* const* items, int count) {
    if (g_mock_ui && label && std::strstr(label, "Emitter##edmp_aud_list") != nullptr &&
        items && count > 0) {
        for (int i = 0; i < count; ++i) {
            if (items[i]) g_mock_ui->combo_items.emplace_back(items[i]);
        }
    }
    return false;
}
void MockBeginDisabled(bool disabled) {
    if (g_mock_ui && disabled) {
        ++g_mock_ui->begin_disabled_calls;
    }
}
void MockEndDisabled() {
    if (g_mock_ui) {
        ++g_mock_ui->end_disabled_calls;
    }
}

void TestPluginInfoAndAbiValidation() {
    EdpePluginInfo info{};
    EDMP_CHECK(EdpePlugin_GetInfo(&info));
    EDMP_CHECK(edmp::ValidatePluginInfo(info));
    EDMP_CHECK(info.abiVersion == EDPE_PLUGIN_ABI_VERSION);

    // Reject null outInfo
    EDMP_CHECK(!EdpePlugin_GetInfo(nullptr));

    // Reject mismatched ABI version
    EdpePluginInfo wrong_abi{999u, "EDMP", "0.1.0"};
    EDMP_CHECK(!edmp::ValidatePluginInfo(wrong_abi));

    EdpePluginInfo empty_name{EDPE_PLUGIN_ABI_VERSION, "", "0.1.0"};
    EDMP_CHECK(!edmp::ValidatePluginInfo(empty_name));

    // Reject incompatible hostApi on Init (fail-open)
    EdpeHostApi bad_host{EDPE_PLUGIN_ABI_VERSION + 1u, nullptr, nullptr};
    EDMP_CHECK(!EdpePlugin_Init(&bad_host));
    EDMP_CHECK(!EdpePlugin_Init(nullptr));
}

void TestDiagnosticUiRendering() {
    edmp::EdmpEngine engine;
    edmp::IpcControlServer control;

    // Null / invalid UI API must be safe no-op
    edmp::RenderEdmpUi(nullptr, engine, control);
    EdpePlugin_OnImGuiTabEx(nullptr);

    MockUiLog log{};
    g_mock_ui = &log;

    EdpeUiApi ui{
        EDPE_UI_API_VERSION, &MockText, &MockTextDisabled, &MockSep, &MockSameLine,
        &MockButton, &MockCheckbox, &MockSliderFloat, &MockCombo, nullptr, nullptr,
    };
    EDMP_CHECK(edmp::ValidateUiApi(&ui));

    edmp::GetGlobalAudioState().debug_test_tone.store(false, std::memory_order_release);
    log.toggle_tone_on_render = true;
    log.click_restart_on_render = true;

    edmp::RenderEdmpUi(&ui, engine, control);

    EDMP_CHECK(log.lines.size() >= 4u);
    EDMP_CHECK(log.button_count >= 4);
    EDMP_CHECK(log.checkbox_count >= 1);
    EDMP_CHECK(edmp::GetGlobalAudioState().debug_test_tone.load(std::memory_order_acquire));

    bool saw_rt_line = false;
    bool saw_dsp_line = false;
    for (const auto& l : log.lines) {
        if (l.find("Wwise RT:") != std::string::npos) {
            saw_rt_line = true;
        }
        if (l.find("DSP Live:") != std::string::npos) {
            saw_dsp_line = true;
        }
    }
    EDMP_CHECK(saw_rt_line);
    EDMP_CHECK(saw_dsp_line);
    // Multi-bus mixer exposes Direct + Auto Context + 7 bus Enable checkboxes + 7 per-bus Reverberation sliders
    EDMP_CHECK(log.checkbox_count >= 10);
    EDMP_CHECK(log.reverb_slider_count == 7);

    // When Direct is active, non-Direct bus rows render greyed out via textDisabled with preserved state
    edmp::WwiseApi mock_api{};
    mock_api.RegisterPlugin = [](edmp::wwise::AkPluginType, edmp::wwise::AkUInt32,
                                 edmp::wwise::AkUInt32, edmp::wwise::AkCreatePluginCallback,
                                 edmp::wwise::AkCreateParamCallback,
                                 edmp::wwise::AkGetDeviceListCallbackFunc) {
        return edmp::wwise::AK_Success;
    };
    mock_api.PlaySourcePlugin = [](edmp::wwise::AkUInt32, edmp::wwise::AkUInt32,
                                   edmp::wwise::AkGameObjectID) -> edmp::wwise::AkPlayingID {
        return 101u;
    };
    mock_api.StopSourcePlugin = [](edmp::wwise::AkUInt32, edmp::wwise::AkUInt32,
                                   edmp::wwise::AkPlayingID) { return edmp::wwise::AK_Success; };
    edmp::Config direct_cfg{};
    direct_cfg.ipc_enabled = false;
    direct_cfg.bus_enabled[0] = true;
    direct_cfg.bus_enabled[edmp::RoutingModeIndex(edmp::RoutingMode::Cockpit)] = true;
    direct_cfg.bus_reverb[edmp::RoutingModeIndex(edmp::RoutingMode::Cockpit)] = 0.35f;
    EDMP_CHECK(engine.Initialize(mock_api, direct_cfg));

    MockUiLog direct_log{};
    g_mock_ui = &direct_log;
    edmp::RenderEdmpUi(&ui, engine, control);
    EDMP_CHECK(direct_log.reverb_slider_count == 0);
    bool saw_preserved_cockpit = false;
    for (const auto& dl : direct_log.disabled_lines) {
        if (dl.find("[x] Enable") != std::string::npos &&
            dl.find("Reverberation: 0.35") != std::string::npos) {
            saw_preserved_cockpit = true;
        }
    }
    EDMP_CHECK(saw_preserved_cockpit);

    // With EdpeUiApi v2 (BeginDisabled/EndDisabled), real checkboxes & sliders render inside a disabled scope
    EdpeUiApi ui_v2{
        EDPE_UI_API_VERSION_V2, &MockText, &MockTextDisabled, &MockSep, &MockSameLine,
        &MockButton, &MockCheckbox, &MockSliderFloat, &MockCombo,
        &MockBeginDisabled, &MockEndDisabled,
    };
    EDMP_CHECK(edmp::ValidateUiApi(&ui_v2));
    MockUiLog v2_log{};
    g_mock_ui = &v2_log;
    edmp::RenderEdmpUi(&ui_v2, engine, control);
    EDMP_CHECK(v2_log.begin_disabled_calls == 1);
    EDMP_CHECK(v2_log.end_disabled_calls == 1);
    EDMP_CHECK(v2_log.reverb_slider_count == 7);
    EDMP_CHECK(v2_log.checkbox_count >= 10);
    engine.Shutdown();

    edmp::GetGlobalAudioState().debug_test_tone.store(false, std::memory_order_release);
    g_mock_ui = nullptr;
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
    EDMP_CHECK(fallback.routing_mode == edmp::RoutingMode::Direct);
    EDMP_CHECK(std::fabs(fallback.volume - 0.85f) < 1e-5f);

    // Atomic SaveConfig + LoadConfig roundtrip
    const auto save_path = tmp_dir / "edmp_atomic_save_test.ini";
    edmp::Config to_save{};
    to_save.routing_mode = edmp::RoutingMode::GalNet;
    to_save.volume = 0.42f;
    to_save.spatial_3d_enabled = true;
    to_save.emitter_offset_z = 1.25f;
    EDMP_CHECK(edmp::SaveConfig(save_path, to_save));
    const edmp::Config loaded = edmp::LoadConfig(save_path);
    EDMP_CHECK(loaded.routing_mode == edmp::RoutingMode::GalNet);
    EDMP_CHECK(std::fabs(loaded.volume - 0.42f) < 1e-3f);
    EDMP_CHECK(loaded.spatial_3d_enabled);
    EDMP_CHECK(std::fabs(loaded.emitter_offset_z - 1.25f) < 1e-3f);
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

    // Direct + Cockpit in [BusMixer] keeps Direct active while preserving Cockpit checkbox/volume/reverb
    const edmp::Config direct_preserves = edmp::ParseConfigString(
        "[BusMixer]\ndirect_enabled = true\ncockpit_enabled = true\ncockpit_volume = 0.5\ncockpit_reverb = 0.35\n");
    EDMP_CHECK(direct_preserves.routing_mode == edmp::RoutingMode::Direct);
    EDMP_CHECK(direct_preserves.bus_enabled[0]);
    EDMP_CHECK(direct_preserves.bus_enabled[edmp::RoutingModeIndex(edmp::RoutingMode::Cockpit)]);
    EDMP_CHECK(std::fabs(direct_preserves.bus_volume[edmp::RoutingModeIndex(edmp::RoutingMode::Cockpit)] - 0.5f) < 1e-3f);
    EDMP_CHECK(std::fabs(direct_preserves.bus_reverb[edmp::RoutingModeIndex(edmp::RoutingMode::Cockpit)] - 0.35f) < 1e-3f);
}

void TestUiApiPartialNullAndVersionGuards() {
    EdpeUiApi bad_ver{
        EDPE_UI_API_VERSION_V2 + 1u, &MockText, &MockText, &MockSep, &MockSameLine,
        &MockButton, &MockCheckbox, &MockSliderFloat, &MockCombo, nullptr, nullptr,
    };
    EDMP_CHECK(!edmp::ValidateUiApi(&bad_ver));

    EdpeUiApi bad_v2_null{
        EDPE_UI_API_VERSION_V2, &MockText, &MockText, &MockSep, &MockSameLine,
        &MockButton, &MockCheckbox, &MockSliderFloat, &MockCombo, nullptr, nullptr,
    };
    EDMP_CHECK(!edmp::ValidateUiApi(&bad_v2_null));

    EdpeUiApi null_combo{
        EDPE_UI_API_VERSION, &MockText, &MockText, &MockSep, &MockSameLine,
        &MockButton, &MockCheckbox, &MockSliderFloat, nullptr, nullptr, nullptr,
    };
    EDMP_CHECK(!edmp::ValidateUiApi(&null_combo));

    edmp::EdmpEngine engine;
    edmp::IpcControlServer control;
    edmp::RenderEdmpUi(&bad_ver, engine, control);
    edmp::RenderEdmpUi(&null_combo, engine, control);
}

void TestEdpePluginLifecycleIdempotency() {
    EdpeHostApi host{EDPE_PLUGIN_ABI_VERSION, nullptr, nullptr};
    EDMP_CHECK(EdpePlugin_Init(&host));
    // Second Init while active must be idempotent and return true
    EDMP_CHECK(EdpePlugin_Init(&host));
    EdpePlugin_Shutdown();
    // Second Shutdown must be a safe no-op
    EdpePlugin_Shutdown();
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


void TestLiveSourceAuditorUiRendering() {
    edmp::EdmpEngine engine;
    edmp::IpcControlServer control;

    auto& aud = edmp::WwiseRecon::Auditor();
    aud.OnUnregisterAllGameObj();
    edmp::AuditorWwiseOps ops{};
    ops.set_output_bus_volume = [](edmp::wwise::AkGameObjectID, edmp::wwise::AkGameObjectID,
                                   edmp::wwise::AkReal32) { return edmp::wwise::AK_Success; };
    aud.SetOps(ops);

    edmp::wwise::AkTransform ltf{};
    ltf.position = {0.0f, 0.0f, 0.0f};
    ltf.orientationFront = {0.0f, 0.0f, 1.0f};
    ltf.orientationTop = {0.0f, 1.0f, 0.0f};
    const edmp::wwise::AkGameObjectID lid = 0x1ULL;
    aud.Registry().OnSetDefaultListeners(&lid, 1u);
    aud.Registry().OnListenerTransform(lid, ltf, 1000u);

    const edmp::wwise::AkGameObjectID bar_go = 0x7ff0000104c0ULL;
    edmp::wwise::AkTransform btf{};
    btf.position = {2.5f, 0.0f, 0.0f};
    aud.Registry().OnRegisterGameObj(bar_go, "BarJukebox", 1000u);
    aud.Registry().OnSetPosition(bar_go, btf, 1000u);
    aud.Registry().OnPostEvent(bar_go, 0x11223344u, 1000u);

    EdpeUiApi ui_v2{
        EDPE_UI_API_VERSION_V2, &MockText, &MockTextDisabled, &MockSep, &MockSameLine,
        &MockButton, &MockCheckbox, &MockSliderFloat, &MockCombo,
        &MockBeginDisabled, &MockEndDisabled,
    };

    // Frame 1: enable Live Source Auditor checkbox and click Solo
    MockUiLog log1{};
    log1.toggle_checkbox_substr = "Enable Live Source Auditor";
    log1.click_button_substr = "Solo##edmp_aud_solo";
    g_mock_ui = &log1;
    edmp::RenderEdmpUi(&ui_v2, engine, control);

    EDMP_CHECK(log1.combo_items.size() == 1u);
    EDMP_CHECK(log1.combo_items[0].find("BarJukebox") != std::string::npos);
    EDMP_CHECK(aud.HasActiveOverrides());

    bool saw_pos_line = false;
    bool saw_ev_line = false;
    for (const auto& l : log1.lines) {
        if (l.find("Pos: (2.50, 0.00, 0.00)") != std::string::npos) saw_pos_line = true;
        if (l.find("0x11223344") != std::string::npos) saw_ev_line = true;
    }
    EDMP_CHECK(saw_pos_line);
    EDMP_CHECK(saw_ev_line);

    // Frame 2: click Reset All and turn off the checkbox
    MockUiLog log2{};
    log2.click_button_substr = "Reset All##edmp_aud_reset";
    g_mock_ui = &log2;
    edmp::RenderEdmpUi(&ui_v2, engine, control);
    EDMP_CHECK(!aud.HasActiveOverrides());

    MockUiLog log3{};
    log3.toggle_checkbox_substr = "Enable Live Source Auditor";
    g_mock_ui = &log3;
    edmp::RenderEdmpUi(&ui_v2, engine, control);

    aud.OnUnregisterAllGameObj();
    aud.SetOps(edmp::AuditorWwiseOps{});
    g_mock_ui = nullptr;
}

int main() {
    TestPluginInfoAndAbiValidation();
    TestDiagnosticUiRendering();
    TestLiveSourceAuditorUiRendering();
    TestEngineNonFiniteGuardsAndRingDrain();
    TestConfigParsingValidationAndAtomicSave();
    TestUiApiPartialNullAndVersionGuards();
    TestEdpePluginLifecycleIdempotency();
#ifdef _WIN32
    TestVersionProxyForwardingAndPeExports();
#endif
    std::cout << "[PASS] Stage 5 EDMP tests (EDPE Plugin ABI, EdpeUiApi diagnostic panel, engine NaN guards, ring drain, lifecycle)\n";
    return 0;
}
