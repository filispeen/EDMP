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
