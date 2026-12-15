# AGENTS.md — EDMP (Elite Dangerous Music Player)

Project-level engineering rules and invariants for human contributors and coding agents.
Modeled on EDPE's C++20 / MSVC / fail-open engineering discipline.

## 1. Mission & Core Principle
Play custom user music inside **Elite Dangerous: Odyssey** directly through the game's
native **Audiokinetic Wwise** audio engine so playback inherits authentic in-game effects
(canopy breach vacuum filter, cockpit/concourse reverb, COVAS/ATC ducking, pause/menu
attenuation, and in-game volume controls).

## 2. Architecture Invariants (Non-Negotiable)
1. **Export-First, Zero Hardcoded RVAs**:
   - `EliteDangerous64.exe` exports the `AK::SoundEngine` C++ API in its PE Export Table.
   - Resolve Wwise API entry points via `GetProcAddress(GetModuleHandleW(nullptr), <mangled_name>)`.
   - Never hardcode `.text` RVAs for any function that exists in the PE Export Table.
   - If a required export is missing or its mangled signature changed after a game patch,
     log the exact missing symbol and **fail open** (disable audio injection cleanly; never crash the game).
2. **Audio Thread Real-Time Safety**:
   - `IAkSourcePlugin::Execute(AkAudioBuffer*)` runs on Wwise's real-time audio thread.
   - **Forbidden inside `Execute()`**: heap allocations (`new`/`malloc`/`std::vector::resize`),
     blocking mutexes (`std::mutex::lock`), file/network I/O, logging, or Win32 syscalls.
   - Communicate between decoder/UI threads and `Execute()` exclusively via lock-free SPSC
     ring buffers and `std::atomic` parameters.
3. **Fail-Open & SEH Isolation**:
   - Guard initial Wwise ABI probes and plugin registration with structured error checks
     (`AKRESULT == AK_Success`) and explicit shutdown teardown (`StopSourcePlugin` / `UnloadBank`).
   - Never leave dangling `IAkSourcePlugin` instances or callbacks on DLL unload.
4. **EDPE Coexistence**:
   - `dxgi.dll` belongs to EDPE. EDMP compiles as a plugin DLL (`EDMP.dll`) loaded by EDPE's
     plugin host (`EdpePlugin_Init`) or via an alternate proxy forwarder (`version.dll` / `winmm.dll`)
     when EDPE is not installed.
5. **No Unverified ABI Assumptions**:
   - Before relying on any Wwise struct layout (`AkAudioBuffer`, `IAkSourcePlugin`, `AkAuxSendValue`)
     or `.bnk` `BKHD` version, verify against live runtime telemetry or Ghidra output from the
     current game build.

## 3. Build & Tooling Conventions
- **Compiler**: MSVC 2022 (`-std:c++20`, x64) via `Launch-VsDevShell.ps1 -Arch amd64`.
- **Build System**: CMake + Ninja (`cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release`).
- **Tests**: Run offline unit tests (`ctest --test-dir build --output-on-failure`) and Python
  script checks before every commit.
- **Game Update Verification**: After any Elite Dangerous patch, run `scripts/dump_wwise_exports.ps1`
  and follow `docs/game_update_checklist.md`.

## 4. Repository Layout
- `docs/` — Wwise export analysis, EDPE plugin ABI spec, and post-patch verification checklist.
- `scripts/` — Ghidra Java recon script, PE export diff tool, and Wwise FNV-1-32 / `.bnk` helpers.
- `include/` — Public headers (Wwise ABI shims, EDPE plugin host interface).
- `src/` — EDMP implementation (Wwise resolver, recon logger, `IAkSourcePlugin`, decoder, UI).
- `tests/` — Offline unit tests (ring buffer, FNV-1-32 hashing, `.bnk` builder).
