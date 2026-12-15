# PLAN.md — EDMP (Elite Dangerous Music Player) Roadmap

## Phase 0 — Repository & Recon Tooling (Current)
- [x] Confirm `EliteDangerous64.exe` exports `AK::SoundEngine` C++ API in PE Export Table (Elite 4.5.0.0).
- [x] Initialize `EDMP` repository structure (`docs/`, `scripts/`, `AGENTS.md`, `PLAN.md`, `CMakeLists.txt`).
- [ ] Capture full baseline of `AK::*` exports using `scripts/dump_wwise_exports.ps1 -UpdateBaseline`.
- [ ] Run updated `scripts/FindWwiseAudio.java` in Ghidra to verify `PlaySourcePlugin`, `StopSourcePlugin`, `RegisterPlugin`, and `LoadBankMemoryCopy` internals.

## Phase 1 — Wwise Runtime Recon & ABI Certification
- [ ] Implement `src/wwise_api.h/.cpp`: dynamic `GetProcAddress` loader for verified `AK::SoundEngine` exports with fail-open status reporting.
- [ ] Implement `src/wwise_recon.cpp`: optional MinHook logger on `PostEvent`, `SetRTPCValue`, `SetState`, `SetSwitch`, `SetGameObjectAuxSendValues`, and `LoadBank*`.
- [ ] Capture live telemetry in-game:
  - Cockpit / player `AkGameObjectID`
  - Bus IDs & names (Music, GalNet Audio, Cockpit/Diegetic, Voice/COVAS)
  - Canopy breach / vacuum RTPC & State transitions
  - Exact `BKHD` `dwBankGeneratorVersion` from loaded banks
- [ ] Certify `IAkSourcePlugin` vtable & `AkAudioBuffer` struct layout in live process.

## Phase 2 — `IAkSourcePlugin` PCM Injection PoC
- [ ] Implement lock-free SPSC float32 stereo ring buffer (`src/audio_ring_buffer.h`) + unit tests.
- [ ] Implement minimal `IAkSourcePlugin` (`src/audio_source_plugin.cpp`) registered via `AK::SoundEngine::RegisterPlugin`.
- [ ] Verify end-to-end audio playback inside Wwise via `PlaySourcePlugin` (440 Hz test tone -> local `.wav`/`.mp3`/`.flac` decoded with `miniaudio`).
- [ ] Verify clean start/stop/pause/seek and zero crashes on game exit.

## Phase 3 — Native In-Game Effects & Bus Routing
- [ ] Build minimal in-memory `.bnk` generator (`src/wwise_bank_builder.cpp`) loaded via `LoadBankMemoryCopy` + `PostEvent`:
  - Route our `IAkSourcePlugin` directly into the target game Bus (`OverrideBusID` = GalNet / Cockpit / Music) so canopy breach, reverb, COVAS ducking, and in-game volume sliders apply natively.
- [ ] Add optional 3D cockpit speaker positioning (`RegisterGameObj` + `SetPosition` + `SetGameObjectAuxSendValues`).
- [ ] Add preset switching (Cockpit Speakers / Helmet / GalNet Channel / Clean Music Bus).

## Phase 4 — EDPE Plugin Host Integration & Overlay UI
- [ ] Finalize `docs/edpe_plugin_abi.md` and add lightweight plugin loader (`edpe_plugins/*.dll`) to EDPE's `dxgi.dll`.
- [ ] Integrate EDMP controls into shared ImGui overlay (track list, play/pause, seek, volume, bus/effect mode, hotkey bindings).
- [ ] Provide standalone proxy fallback (`version.dll` / `winmm.dll`) for users without EDPE.

## Phase 5 — Audio Sources, Polish & CI
- [ ] Local folder / playlist playback (`miniaudio`: MP3, FLAC, OGG, WAV).
- [ ] Internet radio / HTTP stream support (e.g., Radio Sidewinder / Hutton Orbital Radio).
- [ ] Optional Windows process audio loopback capture (route Spotify / YouTube Music / pear-rs into the Wwise cockpit bus).
- [ ] GitHub Actions CI (MSVC Ninja build + unit tests + export baseline check).
