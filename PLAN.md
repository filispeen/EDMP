# PLAN.md — EDMP (Elite Dangerous Music Player) Roadmap

## Phase 0 — Repository & Recon Tooling (Completed)
- [x] Confirm `EliteDangerous64.exe` exports `AK::SoundEngine` C++ API in PE Export Table (Elite `4.5.0.0` / build `337337`).
- [x] Initialize `EDMP` repository structure (`docs/`, `scripts/`, `include/`, `src/`, `tests/`, `AGENTS.md`, `PLAN.md`, `CMakeLists.txt`).
- [x] Capture baseline of `AK::*` exports in `docs/wwise_exports_baseline.txt` (`scripts/dump_wwise_exports.ps1`).
- [x] Inspect `PlaySourcePlugin`, `StopSourcePlugin`, `RegisterPlugin`, `LoadBankMemoryCopy`, `CAkSound`, `CAkFxBase`, `CAkBus`, and `ProcessHircChunk` in `EliteDangerous64.exe`.

## Phase 1 — Wwise Runtime Recon & ABI Certification (Completed)
- [x] Implement `src/wwise_api.h/.cpp`: dynamic `GetProcAddress` loader for `AK::SoundEngine` exports with fail-open status reporting.
- [x] Implement `src/wwise_recon.h/.cpp`: MinHook logger on `PostEvent`, `SetRTPCValue`, `SetState`, `SetSwitch`, `SetGameObjectAuxSendValues`, listeners, and `LoadBank*` (sync + async).
- [x] Capture live telemetry in-game:
  - Listener ID (`0x1`) & game PostEvent gate (`Init.bnk` loaded)
  - Verified `Init.bnk` (`0x50c63a23`) Bus IDs (`Music`, `Voice_Ship`, `CockpitAmbience`, `Voice_ATC`, `Voice_Logs`, `Voice_Starport`, `Voice_Suit`) and active AuxBuses
  - Key DSP State/RTPC IDs (`cockpit_atmosphere`, `inside_vacuum`, `MainGameFlow`, `CockpitMediaPlayer`, `player_location`, `humanoid_helmet_on`)
  - Exact `BKHD` `dwBankGeneratorVersion = 135` (`0x87`)
- [x] Certify Wwise 2019.2 `IAkSourcePlugin` / `IAkPluginParam` vtables, `AkAudioBuffer`, `AkAudioFormat`, 12-byte `AkPluginInfo` (`0x0007E302`), and `PluginFirst(1, 247)` argument order.

## Phase 2 — `IAkSourcePlugin` PCM Injection & IPC Bridge (Completed)
- [x] Implement lock-free SPSC float32 stereo ring buffer & linear stereo resampler (`src/audio_ring_buffer.h`) + `test_stage2`.
- [x] Implement RT-safe `IAkSourcePlugin` (`src/audio_source_plugin.h/.cpp`) registered via `AK::SoundEngine::RegisterPlugin` with 440 Hz debug tone and click-free fade-out.
- [x] Implement low-latency SHM audio (`Local\EDMP_AudioRing_v1` via `src/ipc_audio_receiver.h/.cpp`) + full-duplex overlapped Named Pipe control/metadata (`\\.\pipe\EDMP_Control_v1` via `src/ipc_control_server.h/.cpp`) paired with `ytm-rs-for-EDMP` (temporary audio-testing harness; scheduled for removal in Phase 5.3).
- [x] Add bidirectional volume sync without double attenuation (`ytm-rs` scales pre-tap PCM while IPC is connected; EDMP syncs `volume` bidirectionally with echo suppression).

## Phase 3 — Native In-Game Effects & Bus Routing (Completed)
- [x] Build in-memory `.bnk` generator (`src/wwise_bank_builder.h/.cpp`) loaded via `LoadBankMemoryCopy` + `PostEvent`:
  - Emits `CAkFxCustom` (`0x11`) + `CAkSound` (`0x02`, `AuxParams::byBitVector = 0x06` for `bOverrideGameAuxSends | bUseGameAuxSends`) + Play/Stop Actions & Events.
- [x] Add multi-bus presets in `src/config.h/.cpp` & `src/edmp_engine.h/.cpp`: Music, GalNet (`Voice_Ship`), Cockpit (`CockpitAmbience`), Radio (`Voice_ATC`), Audio Logs (`Voice_Logs`), Station PA (`Voice_Starport`), Suit (`Voice_Suit`).
- [x] Mirror live environment AuxBus sends (`AutoEnvReverb`) onto `kEdmpGameObjectId` via dominant-bus voting (`1.5 s` window), `600 ms` bus-switch dwell, and smooth gain slewing (`Music` stays dry), plus manual AuxBus override.
- [x] Fine-tune live canopy-breach vacuum filter, COVAS ducking, and optional 3D cockpit emitter positioning (`SetPosition`) across ship, concourse, and on-foot transitions.

## Phase 4 — EDPE Plugin Host Integration & Overlay UI (Completed)
- [x] Define `docs/edpe_plugin_abi.md` / `include/edpe_plugin_abi.h` and load `edpe_plugins/EDMP.dll` under EDPE (`EdpePlugin_Init`, `EdpePlugin_OnImGuiTab`, `EdpePlugin_OnImGuiTabEx`, `EdpePlugin_Shutdown`).
- [x] Integrate EDMP controls into the shared ImGui overlay (`src/imgui_overlay.cpp`: live telemetry, Prev/Play-Pause/Next, synced volume, multi-bus mixer, 440 Hz debug tone, Auto Game Reverb toggle/wet-scale slider, manual AuxBus override, standalone hotkeys `F8`/`F9`/`F10`).
- [x] Persist runtime UI changes back to `edmp.ini` via atomic debounced writes (full music provider overlay tabs moved to Phase 5.3).
- [x] Provide standalone proxy fallback (`version.dll` via `src/version_proxy.cpp` / `edmp_version_proxy`) for users without EDPE.

## Spatial Audio Phases A–D — 3D Cockpit Surround & Concourse Hijacking (Completed; Phase E Skipped)
See `docs/deep_audit_report.md` (Section 4) and `docs/spatial_audio_and_station_sources_analysis.md` for live recon data and verified `BKHD` v135 schemas.
- [x] **Phase A (Recon & Hypothesis Closure):** Closed H1, H3–H4 and bar jukebox H2 (`EventID 0xa64a30a2`; PA announcements pending) live in Odyssey `4.5.0.0`, fixed `AkTransform` layout (`orientationFront` @ 0, `orientationTop` @ 12, `position` @ 24), confirmed native Wwise `ShipFrame` cockpit emitters, and station-local concourse frame.
- [x] **Phase B (3D Bank Builder & `RtBroadcastCache` v2):** Added 8-byte `EdmpVoiceParamBlock`, 64-slot lock-free `active_voice_slots`, `AK_SPEAKER_SETUP_MONO`, `RtBroadcastCache` v2 (`kMaxHaasBuffer = 8192`, RT thread guard), and 3D `CAkSound (0x02)` + `CAkAttenuation (0x0E)` with fail-open fallback to 2D.
- [x] **Phase C (Cockpit Stereo L/R & Virtual Surround 5.1 / 7.1 / 9.1):** Implemented `CockpitStereoLR` and `VirtualSurround6` / `71` / `91` (`src/cockpit_spatial.h/.cpp`) anchored to native `ShipFrame` with Journal ship-class detection, yaw-skew elimination, and loudness normalization.
- [x] **Phase D (`HijackManager` & Source Auditor):** Implemented `HijackManager` (`src/hijack_manager.h/.cpp`) and `SourceAuditor` (`src/source_auditor.h/.cpp`) with permanent `shadowGo` pool, `g_orig_*` mirroring, `150 ms` fade-out, `SuitHelmet` crossfade, default bar jukebox rule (`0xa64a30a2`), and live Source Auditor UI controls.
- [~] **Phase E (`EdpeSpatialBridge` / `station_opt` Universal Placement) — Intentionally Skipped:** Deprioritized due to high breakage risk across Elite Dangerous / Cobra Engine patches; Phases A–D already cover cockpit surround and concourse emitter hijacking purely on stable Wwise PE exports.

## Phase 5 — Multi-Provider Music Core & Embedded YouTube Music (`ytm-rs`) (Completed)
Architecture and C-ABI specifications are documented in `docs/music_provider_architecture.md` and `docs/music_provider_abi.md`.

### Phase 5.1 — Provider-Agnostic C++ Core & Versioned C-ABI v1
- [x] Add `include/edmp/provider_abi.h` (`EDMP_PROVIDER_ABI_VERSION = 1`) matching `docs/music_provider_abi.md` with compile-time `static_assert` layout checks.
- [x] Implement `src/audio_source.h/.cpp` (`IAudioSource`, `InProcessAudioSource` over non-copyable `OwnedSpscAudioRing` with `View() const noexcept`), `src/media_provider.h` (`IMediaProvider`, `ProviderCapabilities`, generation-gated snapshots), `src/provider_registry.h/.cpp` (`ProviderRegistry` with lock-free `slots_`, `lifecycle_worker_`, ring quarantine on timeout, and click-free `SwitchProvider()` without restarting Wwise voices), and `src/c_abi_provider_adapter.h/.cpp` (with immortal `CallbackGate`).
- [x] Sync `stream_generation` in `EdmpSourcePlugin::PumpSharedTick()` (`src/audio_source_plugin.cpp`) while inactive so new-provider opening frames are not discarded on `GenReset`, and wrap existing `IpcAudioReceiver` / `IpcControlServer` in `src/ipc_legacy_provider.h/.cpp` while integrating `ProviderRegistry::ShutdownAll(process_terminating)` with `StopRuntimeInternal()` (`src/dllmain.cpp`).
- [x] Add offline unit tests (`tests/test_provider_abi.cpp`) with a C++ `MockProviderVTable` covering ABI version/size/stride validation, `Panicked` / `Timeout` / `ShuttingDown` fail-open paths, `stream_generation` provider switching, and lock-free `DLL_PROCESS_DETACH` fast-path.

### Phase 5.2 — Port `ytm-rs` as First Embedded `staticlib` Provider
- [x] Create `providers/` Rust workspace (`edmp-provider-abi`, `edmp-dsp`, `edmp-provider-ytm` with `crate-type = ["staticlib"]` and `panic = "unwind"`).
- [x] Port `ytm-rs` headless functionality into `edmp-provider-ytm` (`edmp_provider_ytm_get_vtable()`): OAuth Device Code / external auth + encrypted vault (`%APPDATA%\EDMP\providers\ytm\`, DPAPI on Windows + `XChaCha20-Poly1305` Wine/Proton fallback), InnerTube API (Home, Search, Library, Playlists, Radio, Likes), streaming/decoding/caching -> `float32 interleaved stereo` into SPSC ring, pre-ring DSP (`edmp-dsp`: EQ, limiter, ReplayGain + SponsorBlock), lyrics, and cover art.
- [x] Wire `CMakeLists.txt` feature flags (`EDMP_ENABLE_PROVIDER_YTM`, `EDMP_ENABLE_PROVIDER_SPOTIFY`, `EDMP_ENABLE_PROVIDER_APPLE`, all default `OFF`) so offline C++ builds and `ctest` continue working with zero Rust toolchain when providers are disabled.

### Phase 5.3 — Capability-Driven ImGui Overlay & Desktop IPC Removal
- [x] Upgrade `src/imgui_overlay.cpp` (and `EdpeUiApi` v3 validation in `include/edpe_plugin_abi.h`) to a capability-driven multi-provider UI (provider selector, headless Auth panel, Now Playing, Queue, Search/Browse, Lyrics, Provider Settings) supporting `EdpeUiApi` v2 fail-open and optional `EdpeUiApi` v3 extensions, and route standalone hotkeys `F8`/`F9`/`F10` and `EdpePlugin_OnImGuiTab()` through `ProviderRegistry`.
- [x] Migrate `AudioRingHeader` to `include/edmp/audio_ring_abi.h` and remove the temporary desktop IPC bridge (`IpcAudioReceiver`, `IpcControlServer`, `src/ipc_legacy_provider.*`, `include/edmp/ipc_protocol.h`, `Local\EDMP_AudioRing_v1`, `\\.\pipe\EDMP_Control_v1`) once `edmp-provider-ytm` reaches parity.

## Phase 6 — Spotify & Apple Music Providers, Additional Sources, Polish & CI (Planned)
- [ ] **Spotify Provider (`edmp-provider-spotify`, `EDMP_ENABLE_PROVIDER_SPOTIFY`):** Integrate open-source Rust core (e.g., `librespot` family, external OAuth PKCE / Connect auth, and `SupportsConnectDevice` volume sync `[NEEDS REPO VERIFICATION]`) behind the unchanged `EDMP_PROVIDER_ABI_VERSION = 1` (`edmp_provider_spotify_get_vtable()`).
- [ ] **Apple Music Provider (`edmp-provider-apple`, `EDMP_ENABLE_PROVIDER_APPLE`):** Integrate open-source Rust Apple Music client `[NEEDS REPO VERIFICATION]` behind `EDMP_PROVIDER_ABI_VERSION = 1` (`edmp_provider_apple_get_vtable()`), documenting and handling FairPlay DRM / token constraints `[NEEDS REPO VERIFICATION]`.
- [ ] Local folder / playlist playback (`miniaudio`: MP3, FLAC, OGG, WAV) and internet radio / HTTP stream support (e.g., Radio Sidewinder / Hutton Orbital Radio) as additional `IMediaProvider` implementations.
- [ ] Optional Windows process audio loopback capture (route arbitrary system apps into the Wwise cockpit bus).
- [x] GitHub Actions CI baseline (MSVC Ninja build + `ctest` + export baseline check).
- [x] Extend GitHub Actions CI with Rust `staticlib` build & ABI test jobs once `providers/` lands in Phase 5.2.
