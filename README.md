# EDMP (Elite Dangerous Music Player)

EDMP injects custom music directly into **Elite Dangerous: Odyssey** through the game's native **Audiokinetic Wwise** audio engine (`AK::SoundEngine::RegisterPlugin`), so playback automatically inherits native in-game audio behavior and effects.

## Features

- **Native Wwise Audio Injection**: Lock-free SPSC stereo ring buffer and real-time-safe `IAkSourcePlugin` feeding Wwise directly.
- **8 Runtime Bus Modes**: `Direct`, `Music`, `GalNet` (`Voice_Ship`), `Cockpit` (`CockpitAmbience`), `Radio` (`Voice_ATC`), `Audio Logs` (`Voice_Logs`), `Station PA` (`Voice_Starport`), and `Suit` (`Voice_Suit`).
- **Dynamic In-Game DSP**:
  - `AutoEnvReverb`: mirrors live game environment AuxBus sends (station/concourse/hangar reverb) with dominant-bus voting and smooth gain slewing.
  - **Canopy-Breach Vacuum Filter**: low-pass filtering when cockpit atmosphere drops / vacuum state triggers.
  - **COVAS Voice Ducking**: automatically attenuates music during ship/suit voice announcements.
  - **Optional 3D Cockpit Emitter**: listener-relative `SetPosition` offsets inside the cockpit or on foot.
- **EDPE Integration**: integrates into EDPE's **F5 -> Plugins** tab (`EdpePlugin_Init`, `EdpePlugin_OnImGuiTabEx`) with live telemetry, controls, and automatic `edmp.ini` persistence.
- **Standalone Mode**: includes `standalone/version.dll` proxy fallback for playing without EDPE (with `F8` Prev / `F9` Play-Pause / `F10` Next hotkeys).

## Installation

### Option 1: With EDPE (Recommended)

1. Download `EDMP(vX.Y.Z).zip` from [GitHub Releases](https://github.com/filispeen/EDMP/releases).
2. Extract the archive into your Elite Dangerous game directory (the folder containing `EliteDangerous64.exe`), or copy `edpe_plugins/EDMP.dll` and `edpe_plugins/edmp.ini` into `<GameDir>/edpe_plugins/`.
3. Launch Elite Dangerous and press **F5** to open the EDPE overlay -> **Plugins** -> **EDMP**.

### Option 2: Standalone (Without EDPE)

1. Download `EDMP(vX.Y.Z).zip` from [GitHub Releases](https://github.com/filispeen/EDMP/releases).
2. Copy `standalone/version.dll` and `standalone/edmp.ini` directly into the folder containing `EliteDangerous64.exe`.
3. Use `F8` (Previous), `F9` (Play/Pause), and `F10` (Next) for playback control, or edit `edmp.ini`.

> [!NOTE]
> If both `edpe_plugins/EDMP.dll` and `version.dll` are accidentally present at the same time, EDMP guards against double initialization using a per-process named event.

## Building from Source

Requirements:
- Windows x64 with **Visual Studio 2022** (MSVC C++20 toolset)
- **CMake >= 3.24** and **Ninja**

From a `Launch-VsDevShell.ps1 -Arch amd64` shell:

```powershell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

Staged binaries are written to `build/stage/` (`EDMP.dll` and `standalone/version.dll`).

## Debug Symbols

`EDMP(vX.Y.Z)-DEBUG.zip` contains `.pdb` and `.map` symbol files (`EDMP.pdb`, `EDMP.map`, `standalone/version.pdb`, `standalone/version.map`). End users do not need this archive unless a developer asks for it while diagnosing a crash:

1. Extract `EDMP.pdb` next to `EDMP.dll` (or `version.pdb` next to `version.dll` in standalone mode).
2. Reproduce the issue and attach `edmp_recon.log` / `edpe.log`.
