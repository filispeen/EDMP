#pragma once

#include <cstddef>
#include <cstdint>

inline constexpr std::uint32_t EDPE_PLUGIN_ABI_VERSION = 1u;
inline constexpr std::uint32_t EDPE_UI_API_VERSION = 1u;
inline constexpr std::uint32_t EDPE_UI_API_VERSION_V2 = 2u;
inline constexpr std::uint32_t EDPE_UI_API_VERSION_V3 = 3u;

struct EdpeHostApi {
    std::uint32_t abiVersion;
    void* imguiContext;  // ImGuiContext* (nullable if headless)
    void (*logFn)(const char* pluginName, const char* msg);
};

// Host-provided ImGui bridge so plugins can render inside the Plugins tab
// without linking a duplicate Dear ImGui copy across DLL boundaries.
struct EdpeUiApi {
    std::uint32_t uiAbiVersion;
    void (*text)(const char* utf8Text);
    void (*textDisabled)(const char* utf8Text);
    void (*separator)();
    void (*sameLine)();
    bool (*button)(const char* label);
    bool (*checkbox)(const char* label, bool* value);
    bool (*sliderFloat)(const char* label, float* value, float minVal, float maxVal,
                        const char* format);
    bool (*combo)(const char* label, int* currentItem, const char* const* items, int itemsCount);
    // Optional v2 extension (only read when uiAbiVersion >= EDPE_UI_API_VERSION_V2):
    void (*beginDisabled)(bool disabled);
    void (*endDisabled)();
    // Optional v3 extension (only read when uiAbiVersion >= EDPE_UI_API_VERSION_V3):
    bool (*inputText)(const char* label, char* buf, std::size_t bufSize);
    bool (*beginTabBar)(const char* id);
    void (*endTabBar)();
    bool (*beginTabItem)(const char* label);
    void (*endTabItem)();
    bool (*beginChild)(const char* id, float width, float height, bool border);
    void (*endChild)();
    std::uint64_t (*uploadRgbaTexture)(const std::uint8_t* rgba, std::uint32_t width,
                                       std::uint32_t height);
    void (*releaseTexture)(std::uint64_t texId);
    void (*image)(std::uint64_t texId, float width, float height);
};

struct EdpePluginInfo {
    std::uint32_t abiVersion;
    const char* name;
    const char* version;
};

extern "C" {
using PFN_EdpePlugin_GetInfo = bool (*)(EdpePluginInfo* outInfo);
using PFN_EdpePlugin_Init = bool (*)(const EdpeHostApi* hostApi);
using PFN_EdpePlugin_OnImGui = void (*)();
using PFN_EdpePlugin_OnImGuiEx = void (*)(const EdpeUiApi* ui);
using PFN_EdpePlugin_Shutdown = void (*)();
}

namespace edmp {

[[nodiscard]] inline bool ValidatePluginInfo(const EdpePluginInfo& info,
                                             std::uint32_t expected_abi = EDPE_PLUGIN_ABI_VERSION) noexcept {
    return info.abiVersion == expected_abi && info.name != nullptr && info.name[0] != '\0' &&
           info.version != nullptr && info.version[0] != '\0';
}

[[nodiscard]] inline bool ValidateHostApi(const EdpeHostApi* host_api,
                                          std::uint32_t expected_abi = EDPE_PLUGIN_ABI_VERSION) noexcept {
    return host_api != nullptr && host_api->abiVersion == expected_abi;
}

[[nodiscard]] inline bool ValidateUiApi(const EdpeUiApi* ui,
                                        std::uint32_t expected_ui_abi = EDPE_UI_API_VERSION) noexcept {
    if (ui == nullptr) {
        return false;
    }
    const bool version_ok =
        (ui->uiAbiVersion == expected_ui_abi) ||
        (expected_ui_abi == EDPE_UI_API_VERSION &&
         (ui->uiAbiVersion == EDPE_UI_API_VERSION_V2 ||
          ui->uiAbiVersion == EDPE_UI_API_VERSION_V3));
    if (!version_ok) {
        return false;
    }
    const bool base_ok = ui->text != nullptr && ui->textDisabled != nullptr &&
                         ui->separator != nullptr && ui->sameLine != nullptr &&
                         ui->button != nullptr && ui->checkbox != nullptr &&
                         ui->sliderFloat != nullptr && ui->combo != nullptr;
    if (!base_ok) {
        return false;
    }
    if (ui->uiAbiVersion >= EDPE_UI_API_VERSION_V2) {
        if (ui->beginDisabled == nullptr || ui->endDisabled == nullptr) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] inline bool HasUiDisabledScope(const EdpeUiApi* ui) noexcept {
    return ui != nullptr && ui->uiAbiVersion >= EDPE_UI_API_VERSION_V2 &&
           ui->beginDisabled != nullptr && ui->endDisabled != nullptr;
}

[[nodiscard]] inline bool HasUiV3Tabs(const EdpeUiApi* ui) noexcept {
    return ui != nullptr && ui->uiAbiVersion >= EDPE_UI_API_VERSION_V3 &&
           ui->beginTabBar != nullptr && ui->endTabBar != nullptr &&
           ui->beginTabItem != nullptr && ui->endTabItem != nullptr;
}

[[nodiscard]] inline bool HasUiV3InputText(const EdpeUiApi* ui) noexcept {
    return ui != nullptr && ui->uiAbiVersion >= EDPE_UI_API_VERSION_V3 &&
           ui->inputText != nullptr;
}

[[nodiscard]] inline bool HasUiV3Child(const EdpeUiApi* ui) noexcept {
    return ui != nullptr && ui->uiAbiVersion >= EDPE_UI_API_VERSION_V3 &&
           ui->beginChild != nullptr && ui->endChild != nullptr;
}

[[nodiscard]] inline bool HasUiV3Textures(const EdpeUiApi* ui) noexcept {
    return ui != nullptr && ui->uiAbiVersion >= EDPE_UI_API_VERSION_V3 &&
           ui->uploadRgbaTexture != nullptr && ui->releaseTexture != nullptr &&
           ui->image != nullptr;
}

}  // namespace edmp
