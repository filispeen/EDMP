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
- [x] Implement low-latency SHM audio (`Local\EDMP_AudioRing_v1` via `src/ipc_audio_receiver.h/.cpp`) + full-duplex overlapped Named Pipe control/metadata (`\\.\pipe\EDMP_Control_v1` via `src/ipc_control_server.h/.cpp`) paired with `ytm-rs-for-EDMP`.
- [x] Add bidirectional volume sync without double attenuation (`ytm-rs` scales pre-tap PCM while IPC is connected; EDMP syncs `volume` bidirectionally with echo suppression).

## Phase 3 — Native In-Game Effects & Bus Routing (Current — Core Working)
- [x] Build in-memory `.bnk` generator (`src/wwise_bank_builder.h/.cpp`) loaded via `LoadBankMemoryCopy` + `PostEvent`:
  - Emits `CAkFxCustom` (`0x11`) + `CAkSound` (`0x02`, `AuxParams::byBitVector = 0x06` for `bOverrideGameAuxSends | bUseGameAuxSends`) + Play/Stop Actions & Events.
- [x] Add 8 runtime presets in `src/config.h/.cpp` & `src/edmp_engine.h/.cpp`: Direct, Music, GalNet (`Voice_Ship`), Cockpit (`CockpitAmbience`), Radio (`Voice_ATC`), Audio Logs (`Voice_Logs`), Station PA (`Voice_Starport`), Suit (`Voice_Suit`).
- [x] Mirror live environment AuxBus sends (`AutoEnvReverb`) onto `kEdmpGameObjectId` via dominant-bus voting (`1.5 s` window), `600 ms` bus-switch dwell, and smooth gain slewing (`Music` & `Direct` stay dry), plus manual AuxBus override.
- [ ] Fine-tune live canopy-breach vacuum filter, COVAS ducking, and optional 3D cockpit emitter positioning (`SetPosition`) across ship, concourse, and on-foot transitions.

## Phase 4 — EDPE Plugin Host Integration & Overlay UI (In Progress)
- [x] Define `docs/edpe_plugin_abi.md` / `include/edpe_plugin_abi.h` and load `edpe_plugins/EDMP.dll` under EDPE (`EdpePlugin_Init`, `EdpePlugin_OnImGuiTab`, `EdpePlugin_OnImGuiTabEx`, `EdpePlugin_Shutdown`).
- [x] Integrate EDMP controls into the shared ImGui overlay (`src/imgui_overlay.cpp`: live telemetry, Prev/Play-Pause/Next, synced volume, 8-mode bus selector, 440 Hz debug tone, Auto Game Reverb toggle/wet-scale slider, manual AuxBus override, standalone hotkeys `F8`/`F9`/`F10`).
- [ ] Persist runtime UI changes (selected bus mode, volume, AutoEnvReverb wet scale) back to `edmp.ini` (full YTM overlay tabs moved to Phase 5).
- [ ] Provide standalone proxy fallback (`version.dll` / `winmm.dll`) for users without EDPE.

## Phase 5 — Full YouTube Music Integration (`ytm-rs` Foundation) (Planned)
- [x] Core companion streaming & basic transport/volume sync via `ytm-rs-for-EDMP` (`Local\EDMP_AudioRing_v1` SHM + `\\.\pipe\EDMP_Control_v1`).
- [ ] Keep `ytm-rs` as the credential/InnerTube/decoding backend while `EDMP.dll` remains credential-free, receiving public metadata/IDs and PCM via local IPC.
- [ ] Upgrade IPC Control Protocol (v2) with rich playback state (`duration_ms`, `position_ms`, `repeat`, `shuffle`, `like_status`, `video_id`, `playlist_id`), interactive `seek`, queue operations (`play_index`, `enqueue`, `remove`, `move`, `clear`), and request/response browsing (`search`, `library`, `playlists`, `home`, `radio`).
- [ ] Build full in-game ImGui YouTube Music overlay inside EDMP (Now Playing with seek bar, repeat/shuffle, thumbs up/down, live lyrics; Queue panel; Search & Browse tabs for Home/Library/Playlists/Radio/Liked Songs).
- [ ] Add `ytm-rs` companion lifecycle & auth status UX in EDMP (connection/auth indicators, optional auto-launch/reconnect via `edmp.ini`, audio quality/EQ/crossfade/gapless controls forwarded to `ytm-rs`, plus C++ IPC protocol & parser unit tests).

## Phase 6 — Additional Audio Sources, Polish & CI (Planned)
- [ ] Local folder / playlist playback (`miniaudio`: MP3, FLAC, OGG, WAV) for standalone mode without `ytm-rs`.
- [ ] Internet radio / HTTP stream support (e.g., Radio Sidewinder / Hutton Orbital Radio).
- [ ] Optional Windows process audio loopback capture (route arbitrary system apps into the Wwise cockpit bus).
- [ ] GitHub Actions CI (MSVC Ninja build + `ctest` + export baseline check).
