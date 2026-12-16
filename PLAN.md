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
- [x] Implement low-latency SHM audio (`Local\EDMP_AudioRing_v1` via `src/ipc_audio_receiver.h/.cpp`) + full-duplex overlapped Named Pipe control/metadata (`\\.\pipe\EDMP_Control_v1` via `src/ipc_control_server.h/.cpp`) paired with `ytm-rs-for-EDMP` (temporary audio-testing harness; scheduled for removal in Phase 5).
- [x] Add bidirectional volume sync without double attenuation (`ytm-rs` scales pre-tap PCM while IPC is connected; EDMP syncs `volume` bidirectionally with echo suppression).

## Phase 3 — Native In-Game Effects & Bus Routing (Completed)
- [x] Build in-memory `.bnk` generator (`src/wwise_bank_builder.h/.cpp`) loaded via `LoadBankMemoryCopy` + `PostEvent`:
  - Emits `CAkFxCustom` (`0x11`) + `CAkSound` (`0x02`, `AuxParams::byBitVector = 0x06` for `bOverrideGameAuxSends | bUseGameAuxSends`) + Play/Stop Actions & Events.
- [x] Add 8 runtime presets in `src/config.h/.cpp` & `src/edmp_engine.h/.cpp`: Direct, Music, GalNet (`Voice_Ship`), Cockpit (`CockpitAmbience`), Radio (`Voice_ATC`), Audio Logs (`Voice_Logs`), Station PA (`Voice_Starport`), Suit (`Voice_Suit`).
- [x] Mirror live environment AuxBus sends (`AutoEnvReverb`) onto `kEdmpGameObjectId` via dominant-bus voting (`1.5 s` window), `600 ms` bus-switch dwell, and smooth gain slewing (`Music` & `Direct` stay dry), plus manual AuxBus override.
- [x] Fine-tune live canopy-breach vacuum filter, COVAS ducking, and optional 3D cockpit emitter positioning (`SetPosition`) across ship, concourse, and on-foot transitions.

## Phase 4 — EDPE Plugin Host Integration & Overlay UI (Completed)
- [x] Define `docs/edpe_plugin_abi.md` / `include/edpe_plugin_abi.h` and load `edpe_plugins/EDMP.dll` under EDPE (`EdpePlugin_Init`, `EdpePlugin_OnImGuiTab`, `EdpePlugin_OnImGuiTabEx`, `EdpePlugin_Shutdown`).
- [x] Integrate EDMP controls into the shared ImGui overlay (`src/imgui_overlay.cpp`: live telemetry, Prev/Play-Pause/Next, synced volume, 8-mode bus selector, 440 Hz debug tone, Auto Game Reverb toggle/wet-scale slider, manual AuxBus override, standalone hotkeys `F8`/`F9`/`F10`).
- [x] Persist runtime UI changes (selected bus mode, volume, AutoEnvReverb wet scale) back to `edmp.ini` (full YTM overlay tabs moved to Phase 5).
- [x] Provide standalone proxy fallback (`version.dll` / `winmm.dll`) for users without EDPE.

## Phase 5 — Embedded YouTube Music Core (Port `ytm-rs` In-Process & Remove Desktop IPC) (Planned)
- [ ] Finish live in-game verification of Phase 3 & 4 audio features (8 bus modes, `AutoEnvReverb`, canopy-breach vacuum LPF, COVAS ducking, 3D listener positioning, `edmp.ini` persistence, `standalone/version.dll`) via the temporary `ytm-rs-for-EDMP` IPC harness.
- [ ] Port `ytm-rs`'s existing headless functionality directly into EDMP as an embedded in-process core (stripped headless Rust staticlib/C-ABI module feeding EDMP's lock-free SPSC ring buffer directly — zero external desktop app): auth & vault (`login`/`vault`/`proxy`), InnerTube API (`innertube`/`ytmapi`: Home, Search, Library, Playlists, Radio, Likes), streaming/decoding/caching (`stream`/`hls`/`m4a`/`opus`/`quality`/`audio_cache`/`downloads`), audio DSP extras (`eq`/`limiter`/`stereo`/`tempo`/`spectrum`/`trim`/`sponsorblock`), lyrics (`lyrics`/`lyrics_cache`/`translate`), cover art (`art`/`images`), and optional integrations (`lastfm`/`listenbrainz`/`discord`, playlist export/transfer).
- [ ] Remove the external desktop companion IPC bridge (`ipc_audio_receiver`, `ipc_control_server`, `ipc_protocol.h`, `Local\EDMP_AudioRing_v1`, `\\.\pipe\EDMP_Control_v1`) once the embedded YTM core reaches parity.
- [ ] Build the full in-game ImGui YouTube Music overlay inside EDMP (Now Playing with seek bar, repeat/shuffle, thumbs up/down, live lyrics, artwork/spectrum; Queue panel; Search & Browse for Home/Library/Playlists/Radio/Liked Songs; Auth, Quality, EQ, SponsorBlock, and Scrobble settings).
- [ ] Add offline unit tests for the embedded YTM C-ABI bridge, in-process SPSC PCM feeding, fail-open network/auth error handling, and ImGui state binding.

## Phase 6 — Additional Audio Sources, Polish & CI (Planned)
- [ ] Local folder / playlist playback (`miniaudio`: MP3, FLAC, OGG, WAV) for offline playback alongside embedded YouTube Music.
- [ ] Internet radio / HTTP stream support (e.g., Radio Sidewinder / Hutton Orbital Radio).
- [ ] Optional Windows process audio loopback capture (route arbitrary system apps into the Wwise cockpit bus).
- [x] GitHub Actions CI (MSVC Ninja build + `ctest` + export baseline check).
