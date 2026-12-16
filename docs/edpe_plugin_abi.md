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
   - Build output provides `standalone/version.dll` alongside `EDMP.dll` so users without EDPE can drop `version.dll` directly next to `EliteDangerous64.exe` (keeping `dxgi.dll` free).
   - `version.dll` lazily loads `%SystemRoot%\System32\version.dll` on first call via `InitOnceExecuteOnce` (never inside `DllMain`) and forwards all 17 Windows `version.dll` exports.
   - `StartRuntimeInternal` guards each process with a named event (`Local\EDMP_Runtime_<pid>`) so accidentally installing both `edpe_plugins/EDMP.dll` and `version.dll` fails open without double-hooking Wwise.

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
