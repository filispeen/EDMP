# EDMP Deep Audit Report & Phase 5 Readiness

- **Baseline Commit:** `ef45bf7a5229e16585e2045b8f19b532c1b488d5` (`main`, `v0.2.0`)
- **Audit Scope:** Phases 0–4 (`include/`, `src/`, `tests/`, `scripts/`, `CMakeLists.txt`, `.github/workflows/CI.yml`)
- **Verification Environment:** Offline Linux x64 (`g++ 12.2.0`, C++20, `-Wall -Wextra -Wpedantic`, CMake + Ninja, `EDMP_FETCH_MINHOOK=OFF`, `ctest` 5/5 suites). All `#ifdef _WIN32` code paths (`MinHook`, Named Pipe overlapped I/O, Windows Shared Memory, `DllMain`, `version_proxy.cpp`) were audited statically and require live MSVC x64 + `EliteDangerous64.exe` verification.

---

## 1. Confirmed Findings & Implemented Fixes

### Stage 1 (P0) — Wwise ABI, RT-Safety & Audio Path (`3b1c683`)

| Severity | Location | Finding | Fix & Verification |
|---|---|---|---|
| **P0** | `src/audio_ring_buffer.h` (`LinearStereoResampler::PullPlanar`) | On ring underrun during resampling (`phase_ >= 1.0`), `phase_` was decremented *after* `pull_one_src` succeeded, leaving `phase_ >= 1.0` and silently dropping the next valid source frame upon recovery. Also `step` was unclamped. | Decrement `phase_ -= 1.0` before pulling and clamp `step` to `[0.0625, 16.0]`. Verified in `test_stage2` (`TestResamplerUnderrunPhasePreservation`). |
| **P0** | `src/audio_source_plugin.cpp` (`EdmpSourcePlugin::Execute`, `ApplyDspEffects`) | `NaN`/`Inf` samples from untrusted SHM or non-finite `volume` permanently poisoned the 1-pole LPF state (`lpf_l_`, `lpf_r_`) with `NaN`. Buffers with `>2` channels also left extra channels unzeroed, and `io_rFormat.uSampleRate` / `src_rate` were unclamped. | Added RT-safe `SanitizeSample` / `SanitizeBuffer` (`NaN`/`Inf`/denormals/clipping to `[-1.0f, 1.0f]`) before and after DSP, clamped rates to `[8000, 384000]`, zeroed extra channels (`ZeroExtraChannels`), and hardened `flush_denorm`. Verified in `test_stage2` (`TestNanInfSanitizationAndExtraChannels`). |
| **P0** | `src/wwise_bank_builder.cpp` (`ValidateSoundBankStructure`, `BuildRoutingSoundBank`) | `8u + bkhd_size + 8u` used 32-bit unsigned arithmetic and could wrap on crafted `bkhd_size` values near `UINT32_MAX`; zero IDs were accepted when building routing banks. | Widened chunk offset math to `std::size_t` with explicit overflow/bounds checks; rejected zero bank/bus/event/action/sound/fx IDs. Verified in `test_stage3`. |
| **P0** | `src/wwise_recon.cpp` (`Install`, `Uninstall`, hooks, `ParseBkhdHeader`) | Holding `g_log_mutex` across `MH_CreateHook`/`MH_EnableHook` risked deadlock because MinHook suspends other threads (which may hold `g_log_mutex`). Also lacked ICF duplicate-target protection, `MH_RemoveHook` cleanup on partial enable failure, `MH_ERROR_ALREADY_INITIALIZED` handling, dedup on `Hook_SetStateByAnsi`/`Hook_SetSwitchByAnsi`, and `hdr.chunk_size >= 8u` check. | Released `g_log_mutex` before MinHook calls, deduplicated target pointers against ICF folding, cleaned up failed hooks, tracked `g_mh_initialized`, added dedup to ANSI state/switch hooks, removed redundant `oss.str()` allocation, and enforced `chunk_size >= 8u`. Verified in `test_stage1`. |
| **P1** | `src/wwise_api.cpp` (`ResolveWith`) | Calling `ResolveWith(nullptr, ...)` left previously resolved function pointers populated instead of clearing the table. | Reset all function pointer slots at the start of `ResolveWith`. Verified in `test_stage1`. |

### Stage 2 (P0) — `EdmpEngine`, DSP Effects, IPC & DLL Lifecycle (`05f4259`)

| Severity | Location | Finding | Fix & Verification |
|---|---|---|---|
| **P0** | `src/audio_source_plugin.{h,cpp}`, `src/edmp_engine.cpp` (`Shutdown`) | `EdmpEngine::Shutdown()` called `audio_receiver_.Close()` (`UnmapViewOfFile`) immediately after clearing `ring_header`/`ring_samples`, creating a use-after-unmap race if the Wwise RT thread was mid-`Execute()`. | Added lock-free `active_ring_readers` atomic + RAII `RingReaderGuard` in `Execute()`; `Shutdown()` drains `active_ring_readers` (bounded 50 ms yield) before unmapping SHM. Verified in `test_stage5` (`TestEngineNonFiniteGuardsAndRingDrain`). |
| **P0** | `src/dllmain.cpp` (`StopRuntimeInternal`), `src/ipc_control_server.{h,cpp}` (`Stop`) | Under `DLL_PROCESS_DETACH` with `lpvReserved != nullptr` (process termination under Windows loader lock), `StopRuntimeInternal` still acquired `g_lifecycle_mutex`, left `g_worker_thread` joinable (triggering `std::terminate()` on static destruction), and called `g_control_server.Stop()` which joined `worker_` under loader lock. | Added `Stop(bool process_terminating)` fast-path: sets stop flags, detaches worker threads instead of joining, and skips contended locks / MinHook / Wwise teardown during process exit. Verified in `test_stage4` & `test_stage5`. |
| **P0** | `src/ipc_control_server.cpp` (`Stop`, `EnqueueCommand`, `ServerLoop`, `SkipPrimitive`, `SerializeControlCommand`) | `EnqueueCommand` called `::SetEvent(wake_event_)` outside `state_mutex_`, racing with `::CloseHandle(wake_event_)` in `Stop()`; `SkipPrimitive` accepted invalid negative tokens (`-abc`, `--5`); `SerializeControlCommand` could emit `nan`/`inf` for non-finite `volume`; runaway lines without `\n` risked truncating subsequent valid messages; rapid client disconnects could spin tightly. | Protected `wake_event_` with `state_mutex_` and cleared `on_metadata_` on `Stop()`; validated negative primitives with `std::from_chars` + `std::isfinite`; guarded `NaN`/`Inf` in `SerializeControlCommand`; added `discard_until_newline` framing and 50 ms reconnect-storm backoff. Verified in `test_stage4`. |
| **P0** | `src/ipc_audio_receiver.cpp` (`Open`) | `Open()` did not validate power-of-two/upper-bound `capacity_frames` or `default_sample_rate`, and trusted pre-existing SHM headers without verifying `channels`, `capacity_frames`, or `sample_rate != 0`. | Added explicit bounds checks (`capacity_frames` power of 2, `<= 1<<20`) and re-initialized mismatched/corrupt pre-existing headers. Verified in `test_stage4` (`TestAudioReceiverValidationAndLifecycle`). |
| **P1** | `src/edmp_engine.{h,cpp}` (`LoadedBankId`, `SyncAutoEnvReverb`, `StartDirectPlaybackLocked`, setters) | `LoadedBankId()` read non-atomic `loaded_bank_id_`; `std::sort` on `active_slots[8]` triggered GCC 12 `-Warray-bounds`; entering Direct mode did not immediately clear live vacuum LPF / COVAS ducking targets; non-finite floats in setters/RTPCs could bypass `std::clamp`. | Made `loaded_bank_id_atomic_` atomic; replaced `std::sort` with bounded insertion sort (zero warnings); reset dynamic DSP targets on Direct entry; added `std::isfinite` guards across all float setters and `SyncGameAudioContext`. Verified in `test_stage5`. |
| **P1** | `src/dllmain.cpp` (`RuntimeWorker`), `src/version_proxy.cpp` | Telemetry interval timers used wall-clock `EpochMs()` (vulnerable to NTP/DST jumps). `version_proxy.cpp` used a single `g_resolved_ok` flag so a missing optional export under Wine/Proton disabled all 17 forwarded `version.dll` calls. | Switched telemetry timers to monotonic `WwiseRecon::NowMonotonicMs()`; split `g_loaded` from `g_all_resolved` in `version_proxy.cpp`. |

### Stage 3 (P1) — EDPE ABI, ImGui Overlay, Config & CI (`2c66a3d`)

| Severity | Location | Finding | Fix & Verification |
|---|---|---|---|
| **P1** | `src/dllmain.cpp` (`EdpePlugin_Init`, `LogMessage`) | `EdpePlugin_Init` stored the raw `const EdpeHostApi*` pointer in `g_host_api`; if a host passed a stack-allocated `EdpeHostApi` struct, subsequent `LogMessage` calls from `RuntimeWorker` would dereference a dangling pointer. | Copied `hostApi->logFn` by value into `std::atomic<HostLogFn> g_host_log_fn`. |
| **P1** | `src/imgui_overlay.cpp` (`RenderEdmpUi`), `src/ipc_control_server.{h,cpp}` | `RenderEdmpUi` called `control.LatestMetadata()` by value every frame (60–144 FPS), allocating 3 `std::string`s per frame; `ui->combo` result for `Bus Mode` was cast to `RoutingMode` without `[0, 8)` bounds checking. | Added `IpcControlServer::CopyLatestMetadata(TrackMetadata&)` with a `thread_local TrackMetadata` buffer in `RenderEdmpUi` (zero steady-state per-frame heap allocs) and bounds-checked `current_mode`. |
| **P1** | `src/config.cpp` (`ParseFloat`, `ParseConfigString`, `SerializeConfig`) | `ParseFloat` accepted `"nan"`/`"inf"` (which bypassed `std::clamp`); UTF-8 BOM (`0xEF 0xBB 0xBF`) broke section headers on line 1; `recon_dedup_window_ms` was unclamped; `SerializeConfig` could emit `nan`/`inf` or embedded newlines in `log_path`. | Rejected `!std::isfinite` in `ParseFloat` and `SerializeConfig`, stripped UTF-8 BOM, clamped `recon_dedup_window_ms` to `[0, 60000]`, and sanitized `log_path`. Verified in `test_stage5` (`TestConfigParsingValidationAndAtomicSave`). |
| **P1** | `.github/workflows/CI.yml`, `scripts/wwise_fnv1.py` | Top-level `permissions: contents: write` gave write scope to the non-release `CI` job; `wwise_fnv1.py` lacked descriptive non-ASCII error handling and BKHD `chunk_size` truncation validation. | Scoped top-level CI permissions to `contents: read` (`release` job keeps `contents: write`); hardened `wwise_fnv1.py`. |

---

## 2. Open Runtime Hypotheses (`[HYPOTHESIS — needs runtime verification]`)

The following items cannot be proven offline on Linux and must be verified on Windows x64 inside `EliteDangerous64.exe` (Odyssey `4.5.0.0`) and/or Wine/Proton:

1. **`[HYPOTHESIS — needs runtime verification]` MinHook + Wwise RT thread contention during `Install()` / `Uninstall()`:** Moving `MH_CreateHook`/`MH_EnableHook` outside `g_log_mutex` removes the cross-lock deadlock, but MinHook still suspends all threads briefly during `MH_EnableHook`. Verify no audio glitch or Wwise watchdog timeout occurs if hooks are installed mid-playback.
2. **`[HYPOTHESIS — needs runtime verification]` 50 ms ring-reader drain window in `EdmpEngine::Shutdown()`:** Under normal Wwise buffer sizes (256–1024 frames @ 48 kHz = 5.3–21.3 ms), 50 ms is sufficient to drain `active_ring_readers`. Verify during heavy loading screens / alt-tab stalls (when the Wwise thread may be preempted longer than 50 ms) that `UnmapViewOfFile` never faults.
3. **`[HYPOTHESIS — needs runtime verification]` `AutoEnvReverb` & Vacuum/COVAS transitions across game states:** Confirm smooth crossfades and zero stuck states across `Ship -> SRV -> Concourse -> On-Foot -> Main Menu` and canopy breach/repair cycles, especially when switching directly into `Direct` mode mid-breach.
4. **`[HYPOTHESIS — needs runtime verification]` Standalone `version.dll` partial export resolution on Wine/Proton:** Verify `g_loaded` vs. `g_all_resolved` forwards all 17 `version.dll` exports cleanly on Windows 10/11 and Proton 9/Experimental without breaking Elite's launcher or crash reporter.
5. **`[HYPOTHESIS — needs runtime verification]` `DLL_PROCESS_DETACH` (`lpvReserved != nullptr`) clean exit:** Verify Elite Dangerous exits cleanly with zero hang or `0xC0000409` fast-fail when `EDMP.dll` is loaded both via EDPE (`edpe_plugins/EDMP.dll`) and standalone (`version.dll`).

---

## 3. Phase 5 Preparation: Minimal Abstraction Boundary (`IAudioSource` / `IMediaController`)

> **Multi-Provider Architecture Update:** The minimal single-provider draft below has been superseded and expanded for multi-provider support (YouTube Music via `ytm-rs`, plus future Spotify and Apple Music providers) in [`docs/music_provider_architecture.md`](music_provider_architecture.md) and [`docs/music_provider_abi.md`](music_provider_abi.md) (`EDMP_PROVIDER_ABI_VERSION = 1`).

To replace the temporary `ytm-rs` IPC bridge (`IpcAudioReceiver` + `IpcControlServer`) with an embedded in-process Rust YouTube Music core (Phase 5) without modifying `EdmpSourcePlugin` (RT audio thread) or `EdmpEngine`'s Wwise bus/DSP routing, introduce two narrow C++ interfaces in Phase 5:

### 3.1 `IAudioSource` (PCM Producer -> Wwise RT Consumer)

`EdmpSourcePlugin::Execute()` already depends **only** on `SpscAudioRingView` (lock-free `AudioRingHeader*` + interleaved `float*` samples) and `AudioEngineSharedState` atomics — it has zero knowledge of Windows Shared Memory. Therefore, Phase 5 only needs a non-RT lifecycle wrapper:

```cpp
namespace edmp {

class IAudioSource {
public:
    virtual ~IAudioSource() = default;

    // Allocates/opens the backing SPSC ring buffer (SHM in Phase 4, heap-aligned buffer in Phase 5).
    virtual bool Open(std::uint32_t default_sample_rate, std::uint32_t capacity_frames) = 0;
    virtual void Close() noexcept = 0;

    [[nodiscard]] virtual bool IsOpen() const noexcept = 0;
    [[nodiscard]] virtual SpscAudioRingView View() const noexcept = 0;

    // RT-safe liveness check (atomic loads only).
    [[nodiscard]] virtual bool IsProducerAlive(std::uint64_t now_ms,
                                               std::uint32_t timeout_ms) const noexcept = 0;
};

}  // namespace edmp
```

- **Phase 4 implementation:** `IpcAudioReceiver` (backed by `Local\EDMP_AudioRing_v1`).
- **Phase 5 implementation:** `EmbeddedYtmAudioSource` (backed by an in-process cache-line-aligned `AudioRingHeader` + `std::vector<float>` passed as raw pointers across the Rust C-ABI `edmp_ytm_init_ring(...)`).
- **Invariant preserved:** `EdmpSourcePlugin::Execute()` stays 100% untouched, lock-free, and zero-allocation.

### 3.2 `IMediaController` (Metadata + Playback Commands)

`imgui_overlay.cpp` and `dllmain.cpp` currently depend on `IpcControlServer` for four operations: connection state, metadata snapshot, outgoing playback commands, and metadata callbacks. Extracting `IMediaController` decouples the UI and engine from Named Pipes:

```cpp
namespace edmp {

class IMediaController {
public:
    using MetadataCallback = std::function<void(const TrackMetadata&)>;
    virtual ~IMediaController() = default;

    virtual bool Start(MetadataCallback on_metadata = nullptr) = 0;
    virtual void Stop(bool process_terminating = false) = 0;

    virtual void EnqueueCommand(const ControlCommand& cmd) = 0;
    [[nodiscard]] virtual bool IsConnected() const noexcept = 0;
    virtual void CopyLatestMetadata(TrackMetadata& out) const = 0;
};

}  // namespace edmp
```

- **Phase 4 implementation:** `IpcControlServer` (`\\.\pipe\EDMP_Control_v1`).
- **Phase 5 implementation:** `EmbeddedYtmController` (dispatches commands directly into the headless Rust core's async command channel and receives metadata/queue/lyrics/auth state updates via C-ABI callbacks without JSON-line serialization).
- **Clean Phase 5 cutover:** Once `EmbeddedYtmAudioSource` + `EmbeddedYtmController` reach parity, `ipc_audio_receiver.*`, `ipc_control_server.*`, and `ipc_protocol.h` can be deleted cleanly without touching `EdmpEngine`, `EdmpSourcePlugin`, `WwiseBankBuilder`, or `WwiseRecon`.

---

## 4. Spatial Audio Phase A — Live Runtime Verification & Closed Hypotheses (`355185c`)

- **Live Run Scope:** Elite Dangerous: Odyssey `4.5.0.0` (build `337337`), Audiokinetic Wwise `2019.2–2021.1` (`BKHD` v135, `48000 Hz`, `1024 samples/frame`), Windows x64 (`edmp_recon.log.prev` — 46,742 lines + `edmp_recon.log` — 4,900 lines).
- **Wwise ABI Fix Verified Live (`355185c`):** `AkTransform` (`36 bytes`) field order in Wwise v135 is `orientationFront` (offset `0`), `orientationTop` (offset `12`), `position` (offset `24`) — enforced via `static_assert(offsetof(...))` in `include/edmp/wwise_abi.h`.

### 4.1 Hypothesis Closure Summary

| Hypothesis | Status | Verified Runtime Result | Unblocked Phase |
| :--- | :--- | :--- | :--- |
| **H1:** `BKHD` v135 3D Schema | **Closed (100%)** | Exact byte layouts decoded for `CAkSound3D (0x02)` (`17 B` / `33 B` tails) and `CAkAttenuation (0x0E)` (`159 B` / `108 B`, 0 trailing bytes). | **Phase B:** 3D `CAkSound` + `CAkAttenuation` in `wwise_bank_builder`. |
| **H2:** Bar Jukebox & PA IDs | **Bar Closed / PA Pending** | Bar music confirmed via `Solo`: **`EventID 0xa64a30a2`**, single `SetPosition` (`MultiPos=0`), Aux `0x78be7a6b@1.00`, `Listeners=1 (0x1)`. PA announcements did not fire in this run. | **Phase D:** `HijackManager` keyed strictly by `EventID 0xa64a30a2`. |
| **H3:** Native Wwise Ship-Frame `GameObj` | **Confirmed** | Multiple cockpit emitters stay locked to ship orientation (`emitYawSpan = 0.0°`) during `98.5°` / `32.8°` head turns (`0x20f9d6ce940` @ `0.00m`, `0x20fa1a40080` @ `0.21m`, symmetric pair @ `1.13m`). | **Phase C:** `Cockpit L/R` & `Virtual 6-Speaker Surround` without external EDPE matrix bridge. |
| **H4:** Concourse Coordinate Frame (`M_c2w`) | **Closed** | Wwise concourse runs in a **station-local (co-rotating)** frame (`dPos = 12.53m`, `dTop = 5.58°` over `139.2s`). Hangar transition jumps `~735m` with AuxBus reverb switch (`0x78be7a6b` → `0x53e0172f + 0x870d3647`). | **Phase E:** Direct coordinate alignment with `station_opt` (`EDPE`) without spin compensation. |

### 4.2 H1 — Verified `BKHD` v135 `CAkSound3D (0x02)` & `CAkAttenuation (0x0E)` Layouts

Captured from `Hook_LoadBankMemoryView(Async)` (`BKHD135_DUMP`):

- **`CAkSound3D (0x02)` tail from `PositioningParams` (`posOff`):**
  - Sample without user aux (`17 B`, `bank=0x4fe15622`, `obj=0x19b96e08`, `overrideBus=0xe2b7bc37`, `posOff=32`):
    `03 08 00 00 00 00 00 00 01 00 00 00 00 00 00 00 00`
  - Sample with user aux (`33 B`, `bank=0x86954ea`, `obj=0xc12189e`, `overrideBus=0x0`, `posOff=51`):
    `03 0a 0a fa 1c 41 5f 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 01 00 00 00 00 00 00 00 00`
  - **Decoded fields:**
    - `uBitsPos (u8)` = `0x03` (`bit0=1` `bPositioningInfoOverrideParent`, `bit1=1` `bHasListenerRelativeRouting` = 3D).
    - `uBits3D (u8)` = `0x08` (`e3DSpatializationMode=0`, `bEnableAttenuation=1`) or `0x0a` (`e3DSpatializationMode=2` Position+Orientation, `bEnableAttenuation=1`).
    - `AuxParams::byBitVector (u8)` = `0x00` or `0x0a` (`bit3=1` emits `4 × u32 aAux[4]`, e.g. `0x5f411cfa, 0, 0, 0`), followed **always** by `u32 reflectionsAuxBus` (`0x00000000`).
    - `AdvSettingsParams (6 B)` (`00 01 00 00 00 00`) → `StateChunk (2 B)` (`00 00`) → `InitialRTPC (u16 = 0)`.
    - `ulAttenuationID` is stored in `CAkSound`'s `AkPropBundle`, not inside `PositioningParams`.

- **`CAkAttenuation (0x0E)` (`bank=0xb43eca9e obj=0x01059a5a` `159 B`, `bank=0x86954ea obj=0x05e14ccf` `108 B`):**
  ```text
  u32 obj_id
  u8  bIsConeEnabled          // 0 (if 1, followed by 5x f32 cone params)
  i8  curveToUse[7]           // [VolumeDry, AuxGameDef, AuxUserDef, LPF, HPF, Spread, Focus]; -1 = unused
  u8  numCurves               // 4 in 0x01059a5a; 3 in 0x05e14ccf
  repeat numCurves:
    u8  eScaling              // 2 = dB/log (Volume), 0 = linear (LPF/Spread)
    u16 numPts
    repeat numPts:
      f32 x                   // distance (m)
      f32 y                   // value (0.0..-1.0 Volume, 0..100 LPF/Spread)
      u32 eInterp             // 0=Log3, 1=Sine, 2=Log1, 4=Linear, 9=Constant
  u16 uNumRTPC                // 0
  ```

### 4.3 H2 — Bar Jukebox (`EventID 0xa64a30a2`)

- **Audibly verified in `Solo` (`Nearby <25m`):** `EventID = 0xa64a30a2`, `Pos = (0.32, -10.63, -47.77)`, `MultiPos: No(0)` (`SetMultiplePositions` = 0 calls across full run), `Obs/Occ = 0.00/0.00`, `Listeners = 1 (0x1)`, `Aux = 0x78be7a6b@1.00`, dynamic RTPC `0x68fc93e6` (`~0.652`).
- **Pool slot recycling confirmed:** Played on `0x20f9d6cccc0` (`playingId=124`, stopped via `ExecuteActionOnEvent(0xa64a30a2, action=0)` at `678280ms`, unregistered at `678565ms`), then re-posted on a different slot `0x20fa2641d00` (`playingId=10650` at `708363ms`, stopped at `724811ms`). `HijackManager` must match strictly on `EventID 0xa64a30a2`.

### 4.4 H3 — Native Wwise Ship-Frame Anchors (`In Ship`)

During cockpit freelook head turns (`lisYawSpan = 98.5°`, `27.0°`, `25.1°`, `32.8°`), cockpit emitters remain locked to ship orientation (`emitYawSpan = 0.0°`):

- **`0x20f9d6ce940`:** `dist=0.00m`, `pos=(-1.09, -0.63, -9.15)`, `front=(0.00, 0.00, +1.00)`, `emitYawSpan=0.0°`, `ev=[0x7bc07f22]`, `aux=[0x78be7a6b@1.00]`.
- **`0x20fa1a40080`:** `dist=0.21m`, `pos=(-1.27, -0.73, -9.09)`, `front=(0.00, 0.00, -1.00)`, `emitYawSpan=0.0°`, `ev=[0x270279df, 0x492f93f4, 0xe6a20b4f]`.
- **Symmetric cockpit pair (`1.13m`):** `0x20fa1a40540` `(-0.80, +0.46, -9.09)` (`ev=[0xb8176753]`) and `0x20fa1a4d640` `(0.00, -0.92, -9.09)` (`ev=[0xf20d5c26]`), both `front=(0.00, 0.00, -1.00)`, `emitYawSpan=0.0°`.

### 4.5 H4 — Concourse Coordinate Frame & Zone Transitions (`On Foot`)

| Snapshot (`ms`) | `registered` | Listener `0x1` Position | `top` | Active Aux |
| :--- | :--- | :--- | :--- | :--- |
| Concourse 0 (`520179`) | `506` | `(3.610, -5.897, -27.964)` | `(0.860, -0.506, +0.060)` | `0x78be7a6b@0.93`, `0x73f25bb6@0.04` |
| Concourse 1 (`567395`) | `487` | `(9.059, +3.541, -26.475)` | `(0.990, +0.093, +0.106)` | `0x78be7a6b@0.93` |
| Concourse 2 (`659419`) | `479` | `(6.657, -0.654, -16.998)` | `(0.862, -0.506, -0.035)` | `0x78be7a6b@0.96` |
| Hangar 3 (`690588`) | `318` | `(604.625, +95.197, +391.343)` | `(-0.827, -0.205, +0.524)` | `0x53e0172f@0.48`, `0x870d3647@0.47` |

- Over `139.2s` in the concourse (`520179ms` → `659419ms`), displacement is `12.53m` and `dTop = 5.58°`, confirming a **station-local (co-rotating)** Wwise frame.
- Transitioning to the hangar shifts coordinates by `~735m` and swaps dominant AuxBus reverb from `0x78be7a6b` to `0x53e0172f + 0x870d3647`.
