# EDPE Plugin Host Compatibility Spec (Draft)

## Goal
Allow **EDPE** (`dxgi.dll`) to coexist cleanly with **EDMP** (`EDMP.dll`) and future community mods
without `dxgi.dll` filename collisions or duplicate `IDXGISwapChain::Present` hooks.

## Loading Model
1. **Managed Mode (Recommended, with EDPE installed)**:
   - User places `EDMP.dll` inside `<GameDir>/edpe_plugins/` (or lists it in `edpe.ini` under `[Plugins]`).
   - After EDPE initializes `dxgi.dll` and its ImGui context, EDPE enumerates `edpe_plugins/*.dll`,
     calls `LoadLibraryW`, and looks up optional C exports:
     - `EdpePlugin_GetInfo(EdpePluginInfo* outInfo)`
     - `EdpePlugin_Init(const EdpeHostApi* hostApi)`
     - `EdpePlugin_OnImGuiTab()` *(optional — renders an EDMP tab inside EDPE's F5 overlay)*
     - `EdpePlugin_Shutdown()`
2. **Standalone Mode (Without EDPE)**:
   - `EDMP.dll` can be renamed to a secondary system proxy (`version.dll` or `winmm.dll`)
     with a minimal export forwarder so it loads independently when EDPE is absent.
   - If `EdpePlugin_Init` is never called within a short window after `DLL_PROCESS_ATTACH`,
     EDMP initializes its own standalone hotkey/background loop.

## Minimal C ABI Header Sketch
```cpp
#pragma once
#include <cstdint>

constexpr uint32_t EDPE_PLUGIN_ABI_VERSION = 1;

struct EdpeHostApi {
    uint32_t abiVersion;
    void* imguiContext;        // ImGuiContext* (nullable if headless)
    void (*logFn)(const char* pluginName, const char* msg);
};

struct EdpePluginInfo {
    uint32_t abiVersion;
    const char* name;
    const char* version;
};

extern "C" {
    using PFN_EdpePlugin_GetInfo  = bool(*)(EdpePluginInfo* outInfo);
    using PFN_EdpePlugin_Init     = bool(*)(const EdpeHostApi* hostApi);
    using PFN_EdpePlugin_OnImGui  = void(*)();
    using PFN_EdpePlugin_Shutdown = void(*)();
}
```
