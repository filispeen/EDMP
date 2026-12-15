#include "edpe_plugin_abi.h"
#include "imgui_overlay.h"

#include "test_check.h"
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

extern "C" {
bool EdpePlugin_GetInfo(EdpePluginInfo* outInfo);
bool EdpePlugin_Init(const EdpeHostApi* hostApi);
void EdpePlugin_OnImGuiTabEx(const EdpeUiApi* ui);
void EdpePlugin_Shutdown();
}

namespace {

struct MockUiLog {
    std::vector<std::string> lines;
    bool toggle_tone_on_render = false;
    bool click_restart_on_render = false;
    int button_count = 0;
    int checkbox_count = 0;
};

MockUiLog* g_mock_ui = nullptr;

void MockText(const char* text) {
    if (g_mock_ui && text) {
        g_mock_ui->lines.emplace_back(text);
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
    }
    return false;
}

bool MockSliderFloat(const char*, float*, float, float, const char*) { return false; }
bool MockCombo(const char*, int*, const char* const*, int) { return false; }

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
        EDPE_UI_API_VERSION, &MockText, &MockText, &MockSep, &MockSameLine,
        &MockButton, &MockCheckbox, &MockSliderFloat, &MockCombo,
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
    for (const auto& l : log.lines) {
        if (l.find("Wwise RT:") != std::string::npos) {
            saw_rt_line = true;
            break;
        }
    }
    EDMP_CHECK(saw_rt_line);

    edmp::GetGlobalAudioState().debug_test_tone.store(false, std::memory_order_release);
    g_mock_ui = nullptr;
}

}  // namespace

int main() {
    TestPluginInfoAndAbiValidation();
    TestDiagnosticUiRendering();
    std::cout << "[PASS] Stage 5 EDMP tests (EDPE Plugin ABI, EdpeUiApi diagnostic panel & fail-open)\n";
    return 0;
}
