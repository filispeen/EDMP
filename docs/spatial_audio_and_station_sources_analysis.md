# Spatial audio in the cockpit (L/R and 6-channel surround), universal station speaker placement, in-game player hijacking, and live audio debugging for EDMP

Date: 2026-12-17

Target platform: `EDMP` (`C++20`, MSVC 2022 x64, CMake + Ninja, MinHook, Dear ImGui via `EdpeUiApi`), Elite Dangerous: Odyssey `4.5.0.0` (build `337337`), Audiokinetic Wwise `2019.2` to `2021.1` (`BKHD` v135), Windows x64 / Wine / Proton.

Cold Review Gate status: GO (passed independent `egm-goldfish` Mode 2 + Mode 3 review; all 6 `[Blocker]`, 7 `[Major]`, and 2 `[Minor/Nit]` findings are resolved in this revision; see section 7).

Source availability at the start of the analysis:

* `EDMP` (`github.com/filispeen/EDMP`, updated through Phase A commit `355185c`), available locally (`VERIFIED`), plus the initial recon logs (`52,686` lines) and the patched Phase A live run (`edmp_recon.log.prev`, 46,742 lines, and `edmp_recon.log`, 4,900 lines, covering Concourse Bar `Solo`, Concourse walk, Hangar transition, and `In Ship` freelook). All four Phase A hypotheses (H1 `BKHD` v135 3D layout, H2 bar `EventID 0xa64a30a2`, H3 native Wwise ship-frame `GameObj`, H4 station-local concourse coordinates) are now `VERIFIED` and integrated below (see section 8).

* `EDPE` (`github.com/filispeen/EDPE`), available locally (`VERIFIED`), including `src/station_opt*`, `src/elite_camera.h`, `src/cobra_camera_inject.h`, `src/station_motion.h`, and `docs/camera-reconstruction.md`.

* `ED-UP / EDVR` (`github.com/characterecho-sean/ed-unofficial-patch`), available locally (`VERIFIED`), including `src/d3d11/concourse_cull_core.h`, `docs/concourse-cull-2026-11-05.md`, `docs/camera-struct.md`, `src/common/camera_pose_math.h`, `src/common/seat_context.h`, and `src/common/native_frame.h`.

## 1. Executive summary and architectural decisions

### Decisions across the four subsystems

1. Spatial context and interior triggers (`station_opt`, `ED-UP`, and `Wwise`).
   Pure Wwise plus `Status.json` (`Flags` and `Flags2`: `OnFoot`, `OnFootInHangar`, `OnFootSocialSpace` in `ED-UP/src/d3d11/concourse_cull_core.h:26-29`, and seat transitions in `SeatContext` at `ED-UP/src/common/seat_context.h:21-30`) remains the base source of truth for reverb and zone detection (cockpit, hangar, concourse, vacuum) because it survives game patches.
   For universal station speaker placement and decoupling cockpit speakers from head rotation (VR, TrackIR, freelook), the best path is an optional read-only `EdpeSpatialBridge` (via `EDPE_PLUGIN_ABI_VERSION_V2` or an optional `PFN_EdpePlugin_OnSpatialSnapshot` export that stays backward compatible with v1). It passes SEH-validated local bases of Cobra nodes (`shellXform` for the hangar, the verified concourse anchors `Standard_SocialArea`, `SA_PlanetPortHub_Compact`, `SA_OutpostHub_Compact`, and `SA_Carrier_01`, plus the `cb1` camera matrix) into EDMP, with an automatic fallback to pure Wwise when EDPE is absent or Cobra signatures drift after a patch.

2. Cockpit stereo L/R and virtual 6-speaker surround.
   A blocking gap exists in the current code: `EDMP/src/wwise_bank_builder.cpp:113` writes `PositioningParams: uBitsPositioning = 0` (2D / non-spatialized). Because of that, the `SetPosition` calls in `EDMP/src/edmp_engine.cpp:1571-1631` do not enable true 3D spatialization on `CAkSound`. Supporting L/R and 6-speaker surround requires adding a 3D `CAkSound` variant and `CAkAttenuation` (`0x0E`) to `wwise_bank_builder` after verifying the `BKHD` v135 byte layout once in Phase A.
   For race-free buffer sync, `EDMP/src/audio_source_plugin.h:30-67` already has `RtBroadcastCache` with `served_mask`, which pops from the SPSC ring once per Wwise audio tick. Dynamically allocating a unique `voice_slot_` (`0..63`) in `Init()` via `std::atomic<uint64_t> active_voice_slots`, switching 3D emitters to Mono (`AK_SPEAKER_SETUP_MONO`), adding a lazy `surround_computed_this_tick` flag, sizing the Haas delay buffers for sample rates up to `384 kHz`, and guarding against unexpected threads with `rt_thread_id` give sample-accurate sync, no comb filtering, and strict RT safety.

3. Universal station placement and in-game player hijacking.
   Replacing bar jukeboxes and PA speakers uses Shadow GameObject Mirroring with a permanently registered `shadowGo` pool (`0x45444D5000000200..021F`), per-`(emitter, listener)` volume and occlusion caching, and unhooked `g_orig_*` trampolines inside hooks. This protects the EDMP voice from `StopAll`, `UnregisterGameObj`, and `UnregisterAllGameObj`, allows a clean 150 ms fade-out, and restores the original source cleanly.
   Universal speaker placement across stations of the same archetype anchors speakers in the local orthonormal basis of the concourse root node (`origin + right * lx + up * ly + fwd * lz`) via `composeCobraWorldSphere` (`EDPE/src/station_opt_core.h:99-166`), with a pure Wwise fallback derived from the `AkTransform` of existing station emitters.

4. Live audio debugger (`Live Wwise Source Auditor / Solo Debugger`).
   All required Wwise exports (`RegisterGameObj`, `UnregisterGameObj`, `UnregisterAllGameObj`, `SetGameObjectOutputBusVolume`, `SetObjectObstructionAndOcclusion`, `ExecuteActionOnEvent`, `StopAll`) are `VERIFIED` in `EliteDangerous64.exe` (`EDMP/docs/wwise_exports_baseline.txt`).
   `Solo` operates across all `(emitter, listener)` pairs with lightweight registration tracking always enabled, full rollback of both `SetPosition` and `SetMultiplePositions` for `Bring-to-Listener`, and three-layer rollback (RAII, `Shutdown`, and a 60s watchdog on the `EdmpEngine` control thread). The UI fits the existing `EdpeUiApi` v2 surface (`EDMP/include/edpe_plugin_abi.h:17-31`).

## 2. Stage 1: EDPE `station_opt` and ED-UP (EDVR) interior triggers and coordinate systems

### 2.1. Interior trigger mechanism in EDPE `station_opt` (`VERIFIED`)

The `edpe::station_opt` module (`EDPE/src/station_opt_hooks.h`, `src/station_opt_core.h`, `src/station_opt_pad_core.h`, `src/station_opt.cpp`) detects hangar and station interiors from four independent signals:

1. Game state gate from `Status.json` (`EDPE/src/station_opt.cpp:668-669, 1100-1101`, `src/station_opt_hooks.h:217-234`, `ED-UP/src/common/seat_context.h:21-38`).
   `computeHookGatePlan()` keeps heavy scene hooks closed in space, supercruise, and menus (`storeGate = statusKnown && docked && aboard`; `rigVetoGate = producerBGate = storeGate && sealed`).
   On-foot concourse detection reads `Status.json` `Flags2` (`ED-UP/src/d3d11/concourse_cull_core.h:26-29, 82-88`):

   * `kFlags2OnFoot = 1u << 0` (`0x0001`)

   * `kFlags2OnFootInHangar = 1u << 13` (`0x2000`)

   * `kFlags2SocialSpace = 1u << 14` (`0x4000`), which combines with the station bit into `0x00014009` in the concourse and `0x00016009` on foot in the hangar.
     Seat transition boundaries (`embark`, `disembark`, `LoadGame`, `Undock` in `ED-UP/src/common/seat_context.h:14, 29`) trigger temporary audio anchor resets and switching between `Cockpit` and `Station` profiles.

2. Landing pad state reader hooks `r0..r3` (`EDPE/src/station_opt_hooks.h:29-37`, `src/station_opt_pad_core.h:15-45`).
   Build `337337` RVAs are `r0 = 0x12F0520`, `r1 = 0x12F79F0`, `r2 = 0x12F7850`, and `r3 = 0x12F7D90`.
   Each returns a 1-byte enum in `AL` (`normalizePadReaderRet(rawRet) = rawRet & 0xFF`).
   When `r0 == 1 || r0 == 3` (`station_opt_core.h:1124-1126`), the hangar is sealed from sunlight (`sunStep` disables sunlight and the D16 shadow cascade).
   An `r1` transition from `0` to `1` (`station_opt_core.h:848-862`, `HangarWatch::step`) means the pad has descended into the hangar and re-arms the search for `shellAddr`.
   Pad objects are cached in the lock-free `PadTable<64, 16>` (`station_opt_pad_core.h:47-250`) to identify `ownPadAddr`.

3. Scene hook `AdmissionStore` (`kStoreHookRva = 0x439F860`, `EDPE/src/station_opt_hooks.h:17-62`).
   Argument `a5` points to `record`.
   `*(record + 0x18)` points to `node`, `*(node + 0x00)` is `const char* name`, and `*(node + 0x08) + 0x20` holds `float localSphere[4] (lx, ly, lz, r)`.
   `*(record + 0x190)` is `localMat[16]` (row-vector 4x4), and `*(localMat + 0x50)` is `parentMat[16]`.
   `*(record + 0x208)` is `uint64_t viewMask`, and `*(record + 0x234)` is `uint8_t admitted`.
   At startup, `verifyStoreInstall()` checks a 16-byte prologue and 4 witness offsets (`+0x029`, `+0x05D`, `+0x5C7`, `+0x5DD`); any mismatch fails closed. All reads go through `isValidUserPtr()` (`0x10000..0x00007FFFFFFFFFFF`) and `sehRead*` with `SehFaultSite` tracking.

4. Seal state machine `SealState` (`EDPE/src/station_opt_core.h:915-1106`) and concourse anchors (`ED-UP/src/d3d11/concourse_cull_core.h:31-44`).
   `SealState` enters `sealed = true` when `docked && aboard && padInHangar && validCell && cameraInBay` holds for `10` frames (`kCamEnterFrames`), and releases immediately on `ReleaseReason` (`kUndocked`, `kOnFoot`, `kOriginShift`, `kPadLeftHangar`, `kMechanismMoved`, `kCameraLeft`).
   ED-UP (`concourse_cull_core.h:31-44`) documents four verified concourse root anchors (`VERIFIED`):

   * Large stations (Coriolis, Orbis, Ocellus, AsteroidBase, Dodec): `Standard_SocialArea` (`kAnchorName`) and hub `SA_StationHub_Compact` (`kHubName`). The sub-node `SA_Station_01_Bar` is mentioned in `ED-UP/docs/concourse-cull-2026-11-05.md:72` as an example of an `SA_*` mesh, not as a guaranteed root anchor, so its status is `HYPOTHESIS [NEEDS RUNTIME VERIFICATION]`.

   * Planetary ports (`CraterOutpost`, etc.): `SA_PlanetPortHub_Compact` (`kPortAnchorName`, `r ≈ 42.1 m`).

   * Orbital outposts (`Outpost`): `SA_OutpostHub_Compact` (`kOutpostAnchorName`, `r ≈ 33.3 m`).

   * Fleet carriers (`Fleet Carrier`): `SA_Carrier_01` (`kCarrierAnchorName`, `r ≈ 32.5 m`, bar `~25 m`, bridge `SA_Carrier_01_Bridge` `~45 m`).
     `EDPE/src/station_motion.h:252-296` also confirms rigid station rotation (`D_station`) in world space, which makes static world coordinates unusable and requires recomputing speaker positions in the anchor node basis on each update.

### 2.2. Available transforms and coordinate systems (`VERIFIED` + handedness check)

| Data source | Available entities / coordinates | Precision | Game patch breakage risk | Fallback strategy | 
| ----- | ----- | ----- | ----- | ----- | 
| Wwise `Hook_SetPosition` (`EDMP/src/wwise_recon.cpp:847-861`) | Listener `AkTransform` (`position`, `orientationFront`, `orientationTop`) and world positions of all active game emitters | High (1 frame = 1 audio tick, native Wwise meters) | Minimal (`AK::SoundEngine::*` exports resolved by mangled name, no RVAs) | None needed (base EDMP layer) | 
| Wwise `SetState` / `SetSwitch` / `SetRTPC` / `AuxSend` (`EDMP/src/wwise_recon.cpp:517-735`) | `cockpit_atmosphere`, `inside_vacuum`, `helmet_on`, `player_location_id`, `CapturedEnvAuxState` (4 AuxBuses) | High for acoustic context; no room geometry | Minimal (depends only on Wwise ID hashes) | Manual bus / AuxBus preset in `edmp.ini` | 
| Elite `Status.json` and Journal (`EDPE/src/cobra_camera_inject.h:1349`, `ED-UP/src/d3d11/concourse_cull_core.h:26-29`, `seat_context.h:21-30`) | `Docked`, `OnFoot`, `OnFootInHangar`, `OnFootSocialSpace`, `InMainShip`, `InSRV`, `GuiFocus`, `Ship` | 100% discrete context state (\~1 to 2 Hz) | Very low (official public Frontier Journal API) | Wwise `helmet_on` / `player_location_id` | 
| EDPE `station_opt` (`AdmissionStore` + `composeCobraWorldSphere`, `EDPE/src/station_opt_core.h:99-166`) | World `center` + orthonormal `Basis3 {right, up, fwd}` for hangar `Shell`, `ownPadAddr`, and the 4 concourse anchors | Centimeter-level, stable in the station local frame regardless of rotation | High (hardcoded RVA `0x439F860` and offsets `record+0x18/+0x190`, `localMat+0x50`) | Pure Wwise anchor: basis from an existing bar/station emitter `AkTransform` or `Hijack` | 
| EDPE `cb1` / `CobraCameraInject` and ED-UP `camera-struct.md` (`EDPE/src/elite_camera.h:24-156`, `ED-UP/docs/camera-struct.md:20-36`, `native_frame.h:69-83`) | 3x4 camera matrix (`cb1[233..235]` / `camera+0x20..0x58`), `cb1[275]` (render origin), `cb1[35..38]` (skybox basis), HMD `physicalHead` in seated space | Sub-millimeter, every render frame | Medium to high (`cb1` 5360/5376B layout can shift on major patches, RVA `0x0594B10`) | Wwise `listener` `AkTransform` (head-relative mode) or binding to the ship `AkGameObjectID` | 

### 2.3. Aligning Cobra Engine and Wwise (`AkVector`) coordinate systems

* Cobra Engine (`VERIFIED`): row-major view-to-world (`EDPE/docs/camera-reconstruction.md:31, 86`), positive `+Z` forward in view space, `1 scene unit ≈ 1 m`, right-handed (`EDPE/src/elite_camera.h:490`).

* Audiokinetic Wwise (`VERIFIED`): left-handed (`+X` right, `+Y` up, `+Z` forward, `right = top × front`, `EDMP/src/edmp_engine.cpp:136-137`).

* Self-calibrating `M_c2w` transform (`HYPOTHESIS [NEEDS RUNTIME VERIFICATION]`):
  When a simultaneous pair `(C_cobra, R_cobra)` from `cb1` and `(P_wwise, R_wwise)` from `Hook_SetPosition(listener)` arrives, compute the orthogonal alignment matrix `Q = R_wwise * R_cobra^T` (expected to be diagonal with an `X` or `Z` axis flip, `det(Q) = -1`) and the floating-origin offset `Δ = P_wwise - Q * C_cobra`.
  If `‖Q * C_cobra + Δ - P_wwise‖ < 0.05 m` holds for 5 consecutive frames, the bridge enters `CALIBRATED`. On any violation (floating-origin shift or game patch drift), it re-calibrates or falls back to pure Wwise.

```mermaid
flowchart LR
    A["Cobra Scene Node (localMat * parentMat)"] --> B["EDPE station_opt: WorldTransform (pos, Basis3)"]
    C["Cobra Camera (cb1[275] / R_view)"] --> D["Runtime Parity Calibrator (Q, Delta)"]
    E["Wwise Hook_SetPosition(listener)"] --> D
    B --> F{"Calibrated & Valid?"}
    D --> F
    F -- "Yes" --> G["Wwise World AkTransform (Q * P_cobra + Delta)"]
    F -- "No / Patch Drift" --> H["Graceful Fallback: Pure Wwise Listener / Emitter Anchor"]

```

## 3. Stage 2: `Cockpit L/R` and `Virtual 6-Speaker Surround` specification

### 3.1. Prerequisite: 3D positioning in the in-memory `.bnk` (`BKHD` v135)

`EDMP/src/wwise_bank_builder.cpp:112-113` currently writes `uBitsPositioning = 0` (2D / non-spatialized) for `CAkSound`, so the `SetPosition` calls in `edmp_engine.cpp` do not enable 3D panning or distance attenuation on `CAkSound`.

For 3D voices, `BankBuildParams` (`EDMP/src/wwise_bank_builder.h`) adds a `spatial_3d` flag and attenuation settings:

* `NodeBaseParams::PositioningParams` (`VERIFIED` in Phase A from `Hook_LoadBankMemoryView(Async)` dumps `bank=0x4fe15622 obj=0x19b96e08` (`17 B` tail) and `bank=0x86954ea obj=0xc12189e` (`33 B` tail)):
  * `uBitsPos (u8) = 0x03` (`bit0=1` `bPositioningInfoOverrideParent`, `bit1=1` `bHasListenerRelativeRouting` = 3D).
  * `uBits3D (u8) = 0x08` (`e3DSpatializationMode=0`, `bEnableAttenuation=1`) or `0x0a` (`e3DSpatializationMode=2` Position+Orientation, `bEnableAttenuation=1`).
  * Immediately followed by `AuxParams` (`u8 byBitVector`; when `bit3=1` emits `4 × u32 aAux[4]`; followed **always** by `u32 reflectionsAuxBus`), `AdvSettingsParams` (`6 B`), `StateChunk` (`2 B` for 0 groups), and `InitialRTPC` (`u16 = 0`).
  * **Correction vs. initial hypothesis:** `ulAttenuationID` is **not** inside `PositioningParams` in `BKHD` v135 — it is stored as a property inside `CAkSound`'s `AkPropBundle`.

* `HIRC CAkAttenuation` (type `0x0E`, `VERIFIED` to the final byte in Phase A on `bank=0xb43eca9e obj=0x01059a5a` `159 B` and `bank=0x86954ea obj=0x05e14ccf` `108 B`):
  * Layout: `u32 obj_id` -> `u8 bIsConeEnabled` (`0`; if `1`, `+20 B` cone params) -> `i8 curveToUse[7]` (`[VolumeDry, AuxGameDef, AuxUserDef, LPF, HPF, Spread, Focus]`, `-1` = unused) -> `u8 numCurves` -> per curve `{ u8 eScaling (2=dB/log, 0=linear), u16 numPts, { f32 x, f32 y, u32 eInterp }[numPts] }` -> `u16 uNumRTPC (0)`.

* `AkTransform` ABI (`VERIFIED` & fixed in `355185c`): Wwise v135 uses `orientationFront` at offset `0`, `orientationTop` at offset `12`, and `position` at offset `24` (enforced via `static_assert(offsetof(...))` in `include/edmp/wwise_abi.h`).

* Fail-open contract: if `LoadBankMemoryCopy` returns an error (`!= AK_Success`) for the 3D bank, `EdmpEngine` logs the `AKRESULT` and falls back to the working 2D bank without crashing.

### 3.2. Owned `AkGameObjectID` registry and `IsEdmpOwnGameObject()`

To prevent new emitters from colliding with `Solo`, `SourceRegistry`, and `AutoEnvReverb`, all EDMP-owned `GameObj` IDs share a single 64-bit prefix `0x45444D50________`. Runtime logs (`edmp_recon.log` and `edmp_recon.log.prev`, 453 observed game objects) confirm that Elite Dangerous assigns 64-bit heap pointers from a fixed-stride `0x4c0`-byte (1,216 B) object pool (`0x2167aea0080..0x2397cf_____`, with listener `0x1` as the only low ID), so the `0x45444D50________` prefix has zero collision risk:

```c++
inline constexpr wwise::AkGameObjectID kEdmpGoPrefixMask = 0xFFFFFFFF00000000ULL;
inline constexpr wwise::AkGameObjectID kEdmpGoPrefixVal  = 0x45444D5000000000ULL;

inline bool IsEdmpOwnGameObject(wwise::AkGameObjectID id) noexcept {
    return (id & kEdmpGoPrefixMask) == kEdmpGoPrefixVal;
}

```

| `AkGameObjectID` range | Purpose | Registration lifetime | 
| ----- | ----- | ----- | 
| `0x45444D5000000001..0008` | 8 base buses (`Direct` .. `SuitHelmet`, existing) | Registered for the full lifetime of `EdmpEngine` | 
| `0x45444D5000000101..0102` | `Cockpit Stereo L/R` (`Left`, `Right`) | Registered for the full lifetime of `EdmpEngine` | 
| `0x45444D5000000110..0115` | `Virtual 6-Speaker Surround` (`FL, FR, C, RL, RR, LFE`) | Registered for the full lifetime of `EdmpEngine` | 
| `0x45444D5000000200..021F` | `Hijack` Shadow `GameObj` pool (up to 32 pairs) | Registered pool until `Shutdown()` (allows smooth fade-out) | 
| `0x45444D5000000300..031F` | `Station Universal Placement` speaker pool (up to 32) | Registered pool until `Shutdown()` | 

### 3.3. Race-free buffer sync and RT safety (`RtBroadcastCache` v2)

The current `EDMP/src/audio_source_plugin.h:30-67` and `src/audio_source_plugin.cpp:185-195, 502-511` have three limitations that `RtBroadcastCache` v2 fixes:

1. Dynamic `voice_slot_` allocation instead of baking slots into `.bnk`.
   `CAkFxCustom` (`BuildFxCustomPayload`, `wwise_bank_builder.cpp:61-66`) carries an 8-byte `EdmpVoiceParamBlock { uint32_t bus_slot; uint8_t channel_mode; uint8_t reserved[3]; }` whenever `bus_slot != 0 || channel_mode != 0`. `EdmpSourcePluginParam::Clone()` (`audio_source_plugin.cpp:100-111`) copies both fields.
   In `EdmpSourcePlugin::Init()`, every created voice instance, even when the same `.bnk` event plays on two or more `GameObj` instances at once, claims a unique `voice_slot_` (`0..63`) through a lock-free CAS loop on `std::atomic<uint64_t> active_voice_slots` in `AudioEngineSharedState`, and releases its bit in `Term()`. If all 64 slots are taken, `Init()` returns `AK_Fail`.
   Channel setup in `Init()`: `channel_mode == 0 (Stereo)` uses `AK_SPEAKER_SETUP_STEREO`; `channel_mode >= 1 (MonoL/R/Sum/Surround*)` uses `AK_SPEAKER_SETUP_MONO` (`uNumChannels = 1, uBlockAlign = 4`).

2. Exact contract for `need_pump`, mismatched `max_frames`, and `Reset()`.
   Remove `cache.cached_frames != frames` from `need_pump`. A new tick is pumped only when `(cache.served_mask == 0ULL) || ((cache.served_mask & slot_bit) != 0ULL)`, where `served_mask` is `uint64_t`.
   If another voice in the same tick requests `frames < cache.cached_frames`, it reads the `[0..frames)` prefix. If it requests `frames > cache.cached_frames`, it reads `[0..cache.cached_frames)` and zero-pads `[cache.cached_frames..frames)` without popping from the SPSC ring again.
   Remove the global `if (bus_slot_ == 0u) rt_cache.Reset()`. `rt_cache.Reset()` runs only on `rt_reset_epoch` (after `EdmpEngine` has stopped all voices) or when `active_voice_slots == 0`. Calling `Reset()` on a single voice does not clear its bit in `served_mask`, so a mid-tick restart cannot cause a double pop.

3. Guard against multithreaded `Execute()` in Wwise (zero UB).
   `AudioEngineSharedState` stores `std::atomic<std::uint32_t> rt_thread_id{0u}` (cleared on `rt_reset_epoch`). The first `Execute()` call latches `GetCurrentThreadId()` via CAS.
   If a voice ever enters `Execute()` on a different thread (`tid != rt_thread_id`), it skips `rt_cache` and the SPSC ring, increments `unexpected_rt_thread_calls`, and outputs silence with `AK_DataReady`.

4. Full `RtBroadcastCache` v2 layout (RT-safe, zero heap allocations).

   * `float cached_l[4096]`, `float cached_r[4096]` (`32 KB`).

   * `float cached_surround[6][4096]` (`96 KB`, indices `0=FL, 1=FR, 2=C, 3=RL, 4=RR, 5=LFE`).

   * `bool surround_computed_this_tick`, reset to `false` in `PumpSharedTick()`. The first surround voice of the tick lazily calls `ComputeSurroundMatrixTick()` once per tick.

   * `static constexpr std::uint32_t kMaxHaasBuffer = 8192u` (power of two, mask `8191u`, enough for up to `21.3 ms` of delay even at `kMaxValidSampleRate = 384000 Hz`): `float haas_rl[8192]`, `float haas_rr[8192]` (`64 KB`), `std::uint32_t haas_write_idx = 0u`.

   * Filter state: `float c_hpf_prev_in, c_hpf_prev_out`, `float rl_lpf_z1, rr_lpf_z1`, `float lfe_z1, lfe_z2` (2-pole Butterworth biquad, Direct Form II Transposed).

   * `RtBroadcastCache::Reset()` zeroes all fields. Every IIR step applies `flush_denorm()` (`fabs(v) < 1e-20f ? 0.0f : v`), and every output sample passes through `SanitizeSample()` to catch NaN/Inf and clip above `1.0f`. Total `RtBroadcastCache` size is about `193 KB`, statically embedded inside `g_shared_audio_state` with zero runtime allocations.

### 3.4. Mode A: `Cockpit Stereo L/R` (two physical cockpit speakers)

* Wwise topology: `kEdmpCockpitLeftGo` (`0x45444D5000000101`, `channel_mode = MonoL`) and `kEdmpCockpitRightGo` (`0x45444D5000000102`, `channel_mode = MonoR`), both playing a 3D `CAkSound` on the `Cockpit` bus.

* Mutual exclusion with the base 2D voice: when `CockpitStereoLR` (or `VirtualSurround6`) is active, the base 2D stereo voice on `bus_slot = 3 (Cockpit)` is muted (`bus_target_gain[3] = 0.0f`) or stopped so volume does not double and comb filtering cannot occur.

* Locking speakers to the cockpit frame (decoupled from head rotation in VR, TrackIR, and freelook):

  1. Priority 1 (native Wwise ship frame, `VERIFIED` in Phase A): confirmed in `In Ship` across four freelook captures (`lisYawSpan = 98.5°`, `27.0°`, `25.1°`, `32.8°`) — multiple cockpit emitters stay locked to ship orientation (`emitYawSpan = 0.0°`), including `0x20f9d6ce940` (`dist=0.00m`, `ev=[0x7bc07f22]`), `0x20fa1a40080` (`dist=0.21m`, `ev=[0x270279df, 0x492f93f4, 0xe6a20b4f]`), and the symmetric pair `0x20fa1a40540` / `0x20fa1a4d640` (`dist=1.13m`). `Cockpit L/R` and `Virtual 6-Speaker Surround` can build directly from native Wwise ship-frame emitters without an EDPE matrix bridge.

  2. Priority 2 (EDPE / ED-UP VR seat frame): `T_seat = T_head_world * inv(T_physicalHead)` (`ED-UP/src/common/native_frame.h:69-83`).

  3. Priority 3 (graceful fallback): `ComputeListenerRelativeTransform()` (`EDMP/src/edmp_engine.cpp:131-158`).

* Scaling by ship class (from `Journal`, `LoadGame`, `Ship`):

| Ship class | Examples | `half_width` (`±X`, m) | Height `Y` (m) | Depth `Z` (m) | Inward toe-in `orientationFront`\* | 
| ----- | ----- | ----- | ----- | ----- | ----- | 
| Compact / Fighter | Sidewinder, Eagle, Vulture, SLF | `±0.65` | `+0.15` | `+0.85` | `25°` toward pilot | 
| Medium Cockpit | Cobra Mk III/V, Krait Mk II, Python, FDL | `±1.05` | `+0.25` | `+1.15` | `30°` toward pilot | 
| Wide Bridge | Anaconda, Cutter, Corvette, Type-9, Panther | `±1.75` | `+0.45` | `+1.60` | `35°` toward pilot | 

*\*Note: `orientationFront` affects timbre only when cone attenuation is configured in `CAkAttenuation`; without a cone, it keeps the orientation vector valid for future use.*

### 3.5. Mode B: `Virtual 6-Speaker Surround` (5.1)

Using `SetMultiplePositions` on a single stereo voice does not work here: `MultiPositionType_MultiSources` sums identical audio from six points (comb filtering, mono collapse, up to `+7.8 dB` gain jump), and `MultiPositionType_MultiDirections` cannot carry separate `L/R/C/RL/RR/LFE` signals.

The right topology is 5 discrete 3D Mono satellites (`FL, FR, C, RL, RR`) plus 1 non-spatialized 2D Mono `LFE` subwoofer:

* Matrix upmix in `ComputeSurroundMatrixTick()` (input `L = cached_l[i]`, `R = cached_r[i]`, `M = 0.5*(L+R)`, `S = 0.5*(L-R)`):

  * `FL` (`-30°`, 3D Mono): `SanitizeSample(0.78f * L - 0.18f * R)`

  * `FR` (`+30°`, 3D Mono): `SanitizeSample(0.78f * R - 0.18f * L)`

  * `C` (`0°`, 3D Mono): `SanitizeSample(HPF_120Hz(0.55f * M))`

  * `RL` (`-115°`, 3D Mono): `SanitizeSample(LPF_7kHz(HaasDelay(0.42f * S, delay_rl)))`, where `delay_rl = clamp(round(0.0110 * sr), 1, 8191)`

  * `RR` (`+115°`, 3D Mono): `SanitizeSample(LPF_7kHz(HaasDelay(-0.42f * S, delay_rr)))`, where `delay_rr = clamp(round(0.0155 * sr), 1, 8191)`

  * `LFE` (2D Mono, no 3D attenuation and no reverb): `SanitizeSample(ButterworthLPF_95Hz(0.65f * M))`

| Speaker | `AkGameObjectID` | Wwise type | Azimuth / Height (radius `1.1 / 1.6 / 2.4 m`) | Haas delay | Filter | AuxBus reverb weight | 
| ----- | ----- | ----- | ----- | ----- | ----- | ----- | 
| `FL` | `...0110` | 3D Mono | `-30°`, `Y = +0.20 m` | `0 ms` | Full-band | `1.0 / sqrt(5) ≈ 0.447` | 
| `FR` | `...0111` | 3D Mono | `+30°`, `Y = +0.20 m` | `0 ms` | Full-band | `1.0 / sqrt(5) ≈ 0.447` | 
| `C` | `...0112` | 3D Mono | `0°`, `Y = +0.25 m` | `0 ms` | HPF `120 Hz` | `0.6 / sqrt(5) ≈ 0.268` | 
| `RL` | `...0113` | 3D Mono | `-115°`, `Y = +0.35 m` | `11.0 ms` | LPF `7 kHz` | `1.2 / sqrt(5) ≈ 0.537` | 
| `RR` | `...0114` | 3D Mono | `+115°`, `Y = +0.35 m` | `15.5 ms` | LPF `7 kHz` | `1.2 / sqrt(5) ≈ 0.537` | 
| `LFE` | `...0115` | 2D Mono | Non-positioned (sub-bass) | `0 ms` | 2-pole LPF `95 Hz` | `0.0` (dry) | 

Vacuum LPF and COVAS ducking run once in `PumpSharedTick()` before the upmix, so all 6 channels attenuate in lockstep. `AutoEnvReverb` scales by `1 / sqrt(N_spatial_emitters)` (`0.707` for L/R, `0.447` for the 5 satellites in 5.1) to keep the AuxBus from overloading.

## 4. Stage 3: Universal station speaker placement and in-game player hijacking

### 4.1. Approach A: Hijacking an existing in-game player (`In-Game Player Hijack`)

This uses Shadow GameObject Mirroring with a permanent `shadowGo` pool and unhooked `g_orig_*` trampolines:

1. Target identification. `hijack_rules.json` matches numeric `EventID` (`AkUniqueID`) values. Phase A `Solo` verification confirmed concourse bar music as **`EventID 0xa64a30a2`** (`VERIFIED`: single `SetPosition`, `MultiPos=0`, `Pos=(0.32, -10.63, -47.77)`, `Aux=0x78be7a6b@1.00`, `Listeners=1 (0x1)`, RTPC `0x68fc93e6`). Bar playback recycled pooled slots across visits (`0x20f9d6cccc0` -> `0x20fa2641d00`), confirming rules must key strictly on numeric `EventID`. PA announcement `EventID` was not triggered during this run (`PENDING`, optional).

2. Activation (triggered by `Hook_PostEvent*` or manually from the debugger):

   * For every tracked listener of `origGo` plus global `default_listeners`, call `g_orig_set_output_bus_volume(origGo, listenerId, 0.0f)` and store the previous volume per `(origGo, listenerId)`.

   * Claim a free `shadowGo` from `0x45444D5000000200..021F` (already registered when `EdmpEngine` starts), bind it to the same listeners with `g_orig_set_listeners`, and copy the latest `AkTransform` (or `SetMultiplePositions`), `(obstruction, occlusion)`, and `AuxSendValues`.

   * Start EDMP's 3D `CAkSound` (`StationPa` or `Hijack3D`) on `shadowGo`. When `auto_context_transitions` is enabled, personal suit music (`SuitHelmet`) crossfades down so it does not play over the station speaker.

3. Non-reentrant mirroring (hot path invariant: `g_orig_*` only).
   Inside `Hook_SetPosition`, `Hook_SetMultiplePositions`, `Hook_SetObjectObstructionAndOcclusion`, `Hook_SetGameObjectAuxSendValues`, and `Hook_SetGameObjectOutputBusVolume`, every forwarded call to `shadowGo` must go through the original MinHook trampolines `g_orig_*` and never through `api_.*`. That prevents reentrant deadlocks on `std::shared_mutex`.
   Inside `Hook_SetGameObjectOutputBusVolume(origGo, listenerId, vol)`, update the cached volume for `(origGo, listenerId)` but pass `0.0f` to `g_orig_set_output_bus_volume` so the game cannot unmute the original source.

4. Deactivation and edge cases:

   * `Hook_UnregisterGameObj(origGo)`: call `g_orig_stop_playing_id(shadowPlayingId, 150, AkCurveInterpolation_Linear)` and clear the hijack binding for `origGo`. Runtime logs confirm Elite recycles `0x4c0`-stride `AkGameObjectID` pool slots across `In Ship` and `On Foot` transitions (99 reused addresses in `edmp_recon.log.prev`), so clearing on `UnregisterGameObj` and keying on `(origGo, EventID)` prevents hijacks from leaking onto recycled emitters. Because `shadowGo` stays registered in the pool until `Shutdown()`, the voice fades out over `150 ms` without cutting off, and the slot returns to the pool once the fade completes.

   * `Hook_UnregisterAllGameObj()`: stop all active `shadowGo` voices and clear both `HijackManager` and `SourceRegistry`.

   * Disabling EDMP or clearing Hijack in the UI: fade out `shadowGo` over `150 ms` and restore `g_orig_set_output_bus_volume(origGo, listenerId, cachedVol)` for every saved `(origGo, listenerId)` pair.

### 4.2. Approach B: Universal placement of custom speakers across all stations

1. Resolving the archetype and anchor basis `(P_anchor, R_anchor)`:

   * Tier 1 (EDPE `station_opt` / `AdmissionStore`, with 4 verified root anchors in `ED-UP/src/d3d11/concourse_cull_core.h:31-44`):

     * `large_concourse`: `Standard_SocialArea` or `SA_StationHub_Compact` (optional sub-anchor `SA_Station_01_Bar` is `HYPOTHESIS [NEEDS RUNTIME VERIFICATION]`, `ED-UP/docs/concourse-cull-2026-11-05.md:72`).

     * `surface_port`: `SA_PlanetPortHub_Compact`.

     * `orbital_outpost`: `SA_OutpostHub_Compact`.

     * `fleet_carrier`: `SA_Carrier_01` (bridge: `SA_Carrier_01_Bridge`).

     * `hangar_small` / `hangar_medium` / `hangar_large`: `shellAddr` (`EDPE/src/station_opt_core.h:255`).

   * Tier 2 (pure Wwise fallback): build the basis from the `AkTransform` of a persistent station emitter (`F = front`, `U = top`, `R = U × F`), or from a pair of emitters `(A, B)` with `F = normalize(B - A)` projected onto the listener's horizontal plane.

2. Transforming local presets to Wwise world coordinates (every `50 ms`):
   

   $$
   \vec{P}_{\text{world}, k} = \vec{P}_{\text{anchor}} + l_x \vec{R}_{\text{anchor}} + l_y \vec{U}_{\text{anchor}} + l_z \vec{F}_{\text{anchor}}
   $$

   $$
   \vec{F}_{\text{world}, k} = d_x \vec{R}_{\text{anchor}} + d_y \vec{U}_{\text{anchor}} + d_z \vec{F}_{\text{anchor}}
   $$

   
   After applying the calibrated `M_c2w` transform, pass the result to `SetPosition(stationSpeakerGo[k], tf_k)`.

3. Example `station_presets.json` (`local_pos` and `wwise_fallback_emitter_prefix` are `HYPOTHESIS [NEEDS RUNTIME VERIFICATION]`):

   ```json
   {
     "schema_version": 1,
     "archetypes": {
       "large_concourse": {
         "anchor_nodes": ["Standard_SocialArea", "SA_StationHub_Compact"],
         "wwise_fallback_emitter_prefix": "Concourse_Bar_HYPOTHESIS",
         "attenuation_max_m": 32.0,
         "speakers": [
           { "id": "bar_left",  "channel": "MonoL",   "local_pos": [-4.2, 2.8,  1.5], "local_fwd": [ 0.3, -0.2, -0.9] },
           { "id": "bar_right", "channel": "MonoR",   "local_pos": [ 4.2, 2.8,  1.5], "local_fwd": [-0.3, -0.2, -0.9] },
           { "id": "hub_pa",    "channel": "MonoSum", "local_pos": [ 0.0, 5.5, -14.0], "local_fwd": [ 0.0, -0.4,  0.9] }
         ]
       }
     }
   }
   
   ```

## 5. Stage 4: `Live Wwise Source Auditor / Solo Debugger` specification

### 5.1. Required Wwise hooks and export table (`VERIFIED` in `EDMP/docs/wwise_exports_baseline.txt`)

| Logical function | Exact mangled export (`docs/wwise_exports_baseline.txt`) | Present in `WwiseApi`? | Role in Auditor / Hijack | 
| ----- | ----- | ----- | ----- | 
| `RegisterGameObj(ANSI)` | `?RegisterGameObj@SoundEngine@AK@@YA?AW4AKRESULT@@_KPEBD@Z` (line 157) | Yes (not hooked) | Capture `GameObjName` for the registry | 
| `RegisterGameObj(ID)` | `?RegisterGameObj@SoundEngine@AK@@YA?AW4AKRESULT@@_K@Z` (line 156) | No (add) | Track unnamed `GameObj` registrations | 
| `UnregisterGameObj` | `?UnregisterGameObj@SoundEngine@AK@@YA?AW4AKRESULT@@_K@Z` (line 268; in `wwise_api.cpp:73`) | Yes (not hooked) | Registry cleanup, smooth Hijack fade-out, Solo rollback | 
| `UnregisterAllGameObj` | `?UnregisterAllGameObj@SoundEngine@AK@@YA?AW4AKRESULT@@XZ` (line 266) | No (add) | Full registry reset on scene change or exit | 
| `SetGameObjectOutputBusVolume` | `?SetGameObjectOutputBusVolume@SoundEngine@AK@@YA?AW4AKRESULT@@_K0M@Z` (line 205) | No (add) | `Solo`, `Mute`, Hijack muting, per-`(emitter, listener)` cache | 
| `SetObjectObstructionAndOcclusion` | `?SetObjectObstructionAndOcclusion@SoundEngine@AK@@YA?AW4AKRESULT@@_K0MM@Z` (line 218) | No (add) | Hijack mirroring and clearing occlusion in `Bring-to-Listener` | 
| `ExecuteActionOnEvent(ID)` | `?ExecuteActionOnEvent@SoundEngine@AK@@YA?AW4AKRESULT@@KW4AkActionOnEventType@12@_KJW4AkCurveInterpolation@@K@Z` (line 39) | No (add) | Pause or stop target events during audit | 
| `StopAll` | `?StopAll@SoundEngine@AK@@YAX_K@Z` (line 244) | No (add) | Track stopped voices in the registry | 

`EDMP/include/edmp/wwise_abi.h` also needs two missing Wwise 2019.2 enums: `AkActionOnEventType` (`Stop=0, Pause=1, Resume=2, Break=3, ReleaseEnvelope=4`) and `MultiPositionType` (`SingleSource=0, MultiSources=1, MultiDirections=2`).

### 5.2. Live source registry and always-on base tracking

`RegisterGameObj`, `UnregisterGameObj`, `UnregisterAllGameObj`, `SetListeners` / `SetDefaultListeners`, and `SetGameObjectOutputBusVolume` always update `SourceRegistry` (O(1) hash table write, under `1 us`, triggered only on object lifecycle or volume events). Because base tracking stays active, bar and station objects registered before the user opens `Live Source Auditor` are already present and ready for `Solo`. High-frequency UI string formatting and distance/azimuth math run only while the `Enable Live Source Auditor` checkbox is enabled.

`TrackedGameObject` (guarded by `std::shared_mutex`, never read from the audio RT thread) stores:

* Identity and activity: `AkGameObjectID id`, `char name[64]`, `AkUniqueID last_event_id`, `AkPlayingID last_playing_id`, `uint32_t post_count`, `uint64_t first_seen_ms`, `uint64_t last_event_ms`.

* Position state: `AkTransform saved_tf`, `bool uses_multi_pos`, `AkTransform saved_multi_pos[16]`, `uint16_t multi_pos_count`, `int32_t multi_pos_type`, `float distance_m`, `float azimuth_deg`.

* Per-`(emitter, listener)` state: fixed array `ListenerLink links[4]` (`AkGameObjectID listener_id`, `float cached_bus_volume`, `float cached_obstruction`, `float cached_occlusion`) plus `CapturedAuxSend aux_sends[4]`.

Noise filters: `Station / Long-Lived` (active for more than `3 s` or `multi_pos_count >= 1` within `< 60 m`, excluding SFX spam above `10/s` and 2D objects at `dist < 0.01 m`), `Nearby (< 25m)`, `Recent (5s)`, and `All Named`.

### 5.3. Listening mode state machine and guaranteed rollback

```mermaid
stateDiagram-v2
    [*] --> Normal
    Normal --> SoloActive : "Solo(targetGo)"
    Normal --> MutedSet : "Mute(go)"
    SoloActive --> SoloActive : "Switch targetGo (rollback prev first) / New GameObj auto-muted"
    SoloActive --> Normal : "Unsolo / F5 closed >500ms / 60s Watchdog / targetGo Unregistered / UnregisterAll / Shutdown"
    MutedSet --> Normal : "Reset All / UnregisterAll / Shutdown"

```

1. `Solo(targetGo)` (multi-listener safe).
   When switching from `goA` to `goB`, roll back `Bring-to-Listener` on `goA` first. Mute every non-EDMP `GameObj != targetGo` across all of its `links[i].listener_id` entries and `default_listeners` via `g_orig_set_output_bus_volume(go, listenerId, 0.0f)`. Any new object entering `Hook_RegisterGameObj` or `Hook_PostEvent` while `SoloActive` is muted automatically across all listeners.

2. `Bring-to-Listener` (static, dynamic, and multi-position emitters).
   On enable, immediately call `g_orig_set_position(targetGo, near_tf)` (so static objects move too) and `g_orig_set_obstruction_occlusion(targetGo, listenerId, 0.0f, 0.0f)` for all listeners.
   Inside `Hook_SetPosition` and `Hook_SetMultiplePositions`, keep saving incoming `saved_tf` or `saved_multi_pos[]`, while holding `targetGo` at `near_tf` (`1.5 m` in front of the listener).
   On disable or target switch, immediately restore `saved_multi_pos` (if `uses_multi_pos`) or `saved_tf`, along with `cached_obstruction` and `cached_occlusion` for each listener.

3. `Replay / Ping` (bounded lifetime).
   Stop any previous `active_ping_playing_id` (`g_orig_stop_playing_id(..., 50, Linear)`), call `g_orig_post_event_id(entry.last_event_id, entry.id, ...)`, and save the new `active_ping_playing_id` with an automatic stop after `5 s`, on `Reset All`, or on `Shutdown`. This avoids stacking looped bar tracks.

4. Guaranteed rollback invariant (P0).
   The watchdog ticks on the `EdmpEngine` control thread, not inside `OnImGuiEx`. If `now_ms - last_ui_frame_ms > 500 ms` (the `F5` menu closed while `Keep Solo` is off), or `60 s` pass with no user input, or on `Shutdown()`, `UnregisterAllGameObj`, or RAII destruction, `RestoreAllVolumesAndPositions()` runs unconditionally.

### 5.4. UI layout for `EdpeUiApi` v2 (`VERIFIED` in `EDMP/include/edpe_plugin_abi.h:17-31`)

Everything fits the existing v2 widget set (`text`, `textDisabled`, `separator`, `sameLine`, `button`, `checkbox`, `sliderFloat`, `combo`, `beginDisabled`, `endDisabled`):

* `checkbox("Enable Live Source Auditor", &auditor_on)` + `sameLine()` + `checkbox("Keep Solo when F5 closed", &keep_solo)`.

* `combo("Filter", &filter_idx, {"Station / Long-Lived", "Nearby (<25m)", "Recent (5s)", "All Named"}, 4)` + `sameLine()` + `button("Refresh")`.

* `combo("Active Source", &selected_idx, formatted_rows, row_count)`: `[4.2m | +15°] 0x1A2B3C "Name" Ev=0x9F8E7D (Aux:1)`.

* Info block (`text` / `textDisabled`): `Pos | Dist | MultiPos | Obs/Occ | AuxBus | Listeners`.

* Action row (`button` + `sameLine`): `[Solo]` `[Mute]` `[Bring Here]` `[Ping 5s]` `[Hijack with EDMP]` `[Reset All]`.

### 5.5. Five-minute in-game test run protocol (collecting `edmp_recon.log`)

1. Minutes 0 to 1 (cockpit in hangar): load into the ship, turn the head `±60°` (freelook, TrackIR, or VR), and record any `GameObj` that moves with the ship without rotating with the head. This tests whether a native Wwise cockpit frame exists.

2. Minutes 1 to 2 (elevator to concourse): disembark on foot, ride the elevator, and log `UnregisterGameObj`, `UnregisterAllGameObj`, and new `RegisterGameObj` calls.

3. Minutes 2 to 4 (bar and concourse lobby): walk within `< 2 m` of the bar, open `Live Source Auditor` (`Nearby <25m`), test `Solo` on the three nearest sources, and record exact `GameObjName`, `EventID`, `AuxBusID`, `SetPosition` vs `SetMultiplePositions`, and listener count.

4. Minutes 4 to 5 (return to cockpit + `.bnk` dump): save `edmp_recon.log` and one byte dump of `PositioningParams` and `CAkAttenuation` (`0x0E`) captured from `Hook_LoadBankMemoryView(Async)` to verify the `BKHD` v135 schema.

## 6. Stage 5: Implementation roadmap (`MVP` to `Full`) and risk matrix

| Phase | Scope of work | Files to modify in EDMP / EDPE | Acceptance criteria | 
| ----- | ----- | ----- | ----- | 
| Phase A (MVP, P0 — `COMPLETED`, `355185c`): Recon Hooks + Live Source Auditor | Add `AkActionOnEventType` and `MultiPositionType` to `wwise_abi.h`; expand `IsEdmpOwnGameObject()` to prefix `0x45444D50________`; add 8 hooks (including `UnregisterAllGameObj`) with the `g_orig_*` invariant; implement `SourceRegistry` (per-`(emitter, listener)`), `Solo/Mute/Bring-to-Listener/Ping 5s`, control-thread watchdog, and `EdpeUiApi` v2 UI. | `EDMP`: `include/edmp/wwise_abi.h`, `src/wwise_api.h/.cpp`, `src/wwise_recon.h/.cpp`, `src/source_auditor.h/.cpp` (new), `src/edmp_engine.cpp`, `src/imgui_overlay.cpp`, `tests/test_source_auditor.cpp` (new) | `Solo` isolates the chosen player across all listeners; closing `F5`, the 60s watchdog, or `Reset All` restores all volumes and positions (`SetPosition` + `SetMultiplePositions`); bar `EventID` and `BKHD` v135 dump are captured. | 
| Phase B (P0): 3D `BKHD` v135 Bank Builder + Multi-Voice `RtBroadcastCache` v2 | Update `EdmpVoiceParamBlock` (`BuildFxCustomPayload`, `Clone()`), dynamic `active_voice_slots` (`uint64_t`), `Mono` output, `RtBroadcastCache` v2 (`cached_surround[6][4096]`, `haas[8192]`, `flush_denorm`, `SanitizeSample`, `rt_thread_id` guard, fixed `Reset()` and mismatched `max_frames`), and 3D `PositioningParams` + `CAkAttenuation` with fail-open to 2D. | `EDMP`: `src/audio_source_plugin.h/.cpp`, `src/wwise_bank_builder.h/.cpp`, `tests/test_bank_builder.cpp` (new), `tests/test_audio_plugin.cpp` (new) | Unit tests confirm 1 SPSC pop per tick with 6 voices and mismatched `max_frames`, no Haas buffer overrun at `384 kHz`, `peak <= 1.0`, safe silence on an unexpected `tid`, and zero allocations in `Execute()`. | 
| Phase C (P0): `Cockpit L/R` and `Virtual 6-Speaker Surround` | Add `CockpitStereoLR` and `VirtualSurround6` modes in `EdmpEngine` with mutual exclusion against the 2D `bus_slot = 3` voice, ship-class scaling (`Journal`), `AutoEnvReverb / sqrt(N)`, and cockpit frame anchoring. | `EDMP`: `src/edmp_engine.h/.cpp`, `src/config.h/.cpp`, `src/imgui_overlay.cpp` | `Cockpit L/R` holds L/R position in the cockpit when the head turns; in `Surround 6`, `LFE` stays 2D dry with no comb filtering or volume jump. | 
| Phase D (P0/P1): `In-Game Player Hijack` (Shadow Mirroring) | Implement `HijackManager` with the permanent `shadowGo` pool (`0x...0200..021F`), `g_orig_*` mirroring, per-`(emitter, listener)` muting, `150 ms` fade-out on `UnregisterGameObj`, and `SuitHelmet` crossfade. | `EDMP`: `src/hijack_manager.h/.cpp` (new), `src/wwise_recon.cpp`, `src/edmp_engine.cpp`, `src/imgui_overlay.cpp` | The bar jukebox plays EDMP with native distance attenuation and occlusion; entering the elevator or disabling EDMP fades out cleanly and restores the original audio. | 
| Phase E (P1): `Station Universal Placement` + `EdpeSpatialBridge` | Add `EDPE_PLUGIN_ABI_VERSION_V2` (keeping `ValidateHostApi` compatible with v1 and v2) to pass the SEH-validated `station_opt` snapshot (`WorldTransform` of one of the 4 anchors plus `cb1`), `M_c2w` calibrator, pure Wwise fallback, and `station_presets.json`. | `EDPE`: `src/edpe_plugin_abi.h`, `src/plugin_host.cpp`, `src/station_opt.cpp`; `EDMP`: `include/edpe_plugin_abi.h`, `src/station_placer.h/.cpp` (new) | A preset authored on one Coriolis station reproduces accurately on other Coriolis stations; when EDPE is absent or the game patches, pure Wwise fallback takes over without crashing. | 

## 7. Cold Review Gate (`egm-goldfish`) results

An independent zero-context audit (`egm-goldfish`, Mode 2 + Mode 3 Go/No-Go Gate) checked the first draft against the actual source trees in `repos/{EDMP,EDPE,ED-UP}` and logged 6 `[Blocker]`, 7 `[Major]`, 1 `[Minor]`, and 1 `[Nit]` findings. All 15 findings are resolved in this revision:

| \# | Severity | Finding raised by Goldfish | Resolution in this revision | 
| ----- | ----- | ----- | ----- | 
| 1 | `[Blocker]` | Baking `voice_slot` into `.bnk` caused double SPSC pops when 2+ instances of the same event played | Removed `voice_slot_` from `.bnk` and allocated it dynamically in `Init()` via `std::atomic<uint64_t> active_voice_slots` (sec. 3.3) | 
| 2 | `[Blocker]` | `cached_frames != frames` and `bus_slot == 0` `Reset()` in `RtBroadcastCache` | Removed `cached_frames != frames` from `need_pump` (prefix/zero-pad); single-voice `Reset()` no longer clears the global cache (sec. 3.3) | 
| 3 | `[Blocker]` | `haas_rl/rr[1024]` overflowed at `sample_rate > 48 kHz` | Expanded buffers to `8192` floats (`384 kHz`-safe) with clamped delay index (sec. 3.3) | 
| 4 | `[Blocker]` | Unprotected data race if `Execute()` runs on multiple threads | Added `rt_thread_id` CAS guard returning silence on any unexpected thread (sec. 3.3) | 
| 5 | `[Blocker]` | `IsEdmpOwnGameObject()` only covered `0..8`, plus reentrant deadlock risk inside hooks | Expanded to prefix `0x45444D50________`, added full ID map, and enforced `g_orig_*`-only calls inside hooks (sec. 3.2, 4.1) | 
| 6 | `[Blocker]` | Scalar volume/occlusion cache broke rollback with more than one `listener` | Switched to per-`(emitter, listener)` `links[4]` array plus `default_listeners` (sec. 4.1, 5.2, 5.3) | 
| 7 | `[Major]` | Wrong source attribution for `SA_Station_01_Bar` and untagged `CAkAttenuation (0x0E)` | Fixed attribution to `docs/concourse-cull-2026-11-05.md:72` (`HYPOTHESIS`) and tagged `CAkAttenuation` v135 as `HYPOTHESIS` (sec. 2.1, 3.1, 4.2) | 
| 8 | `[Major]` | Incomplete DSP spec for `ComputeSurroundMatrixTick()` (`96 KB`, `flush_denorm`, `SanitizeSample`) | Documented all buffers (\~`193 KB`), `flush_denorm`, `SanitizeSample`, and `surround_computed_this_tick` (sec. 3.3, 3.5) | 
| 9 | `[Major]` | `Bring-to-Listener` did not handle `SetMultiplePositions`, static emitters, or target switching | Added immediate `g_orig_set_position`, `saved_multi_pos[16]` save/restore, and rollback on target switch (sec. 5.3) | 
| 10 | `[Major]` | `UnregisterGameObj` cut off fade-out, and `UnregisterAllGameObj` was missing | Kept `shadowGo` pool registered until `Shutdown()` (`150 ms` fade-out) and added `UnregisterAllGameObj` hook (sec. 4.1, 5.1) | 
| 11 | `[Major]` | Disabled Auditor missed previously registered `GameObj`s, and the watchdog did not tick outside `OnImGuiEx` | Made base registration tracking always-on; moved the 60s watchdog and `F5`-close detector to the control thread (sec. 5.2, 5.3) | 
| 12 | `[Major]` | Missing enums in `wwise_abi.h`, strict `abiVersion == 1u`, and `Clone()` update | Added `wwise_abi.h` enums, `EDPE_PLUGIN_ABI_VERSION_V2` with v1/v2 compatibility, `Clone()`, and `BuildFxCustomPayload` (sec. 3.3, 5.1, 6) | 
| 13 | `[Major]` | Unspecified mutual exclusion for `Cockpit` voices and leaked `Ping` on looped events | Added mutual exclusion for `bus_slot = 3`, `SuitHelmet` crossfade, and `Ping` auto-stop (`5 s` / `Reset All`) (sec. 3.4, 4.1, 5.3) | 
| 14 to 15 | `[Minor]`/`[Nit]` | Wrong line number for `UnregisterGameObj`, `(new)` markers, `LFE` 2D vs 3D, `orientationFront` | Corrected to `docs/wwise_exports_baseline.txt:268`, marked new test files, locked `LFE` to 2D Mono, clarified `orientationFront` | 

Final Cold Review Gate status: GO (0 open `P0`, `[Blocker]`, or `[Major]` gaps).

## 8. Runtime recon log verification (`edmp_recon.log` and `edmp_recon.log.prev`)

Auditing two uploaded Odyssey gameplay logs (`edmp_recon.log`, 8,001 lines, and `edmp_recon.log.prev`, 44,685 lines, spanning both `In Ship` and `On Foot` transitions) closed five architectural hypotheses, corrected one Phase A hook target, and confirmed what still requires Phase A instrumentation.

| Topic | Status after log audit | Evidence from logs and source | Impact on design | 
| ----- | ----- | ----- | ----- | 
| Game `.bnk` loading hook | `CORRECTED` (`VERIFIED`) | `LoadBankMemoryView(Async)` called 502 times (195 + 307, including 98 on-demand banks right at the `On Foot` transition at `399224ms+`), all `BKHD` v135 (`chunkSize` 20/24/28/32); `LoadBankMemoryCopy` called only 11 times (all EDMP's own 197B banks); 0 disk `.bnk` files. | Phase A `HIRC` dumping must hook `LoadBankMemoryView(Async)`, not `LoadBankMemoryCopy`. | 
| Event / RTPC / State / Switch overloads | `VERIFIED` | 0 `(ANSI)` or `(Wide)` calls from Elite across 52,686 lines; all 3,339 `PostEvent` calls and 40,356 `SetRTPCValue` calls use numeric `(ID)` overloads. | `hijack_rules.json` must key on numeric `AkUniqueID`, never string event names. | 
| Listener topology | `VERIFIED` | 2 `SetDefaultListeners` and 235 `SetListeners` calls across both sessions all use `count=1 first=0x1` (`In Ship` and `On Foot`). | Single listener `0x1` is the verified runtime path; per-`(emitter, listener)` tracking remains as a defensive safeguard. | 
| `AkGameObjectID` allocation and reuse | `VERIFIED` | All 453 observed game objects are 64-bit heap pointers allocated at an exact `0x4c0`-byte (1,216 B) stride (`275` adjacent `0x4c0` pairs in `.prev`); 56 objects (`log`) and 99 objects (`.prev`) were reused across `In Ship` and `On Foot`. | Confirms zero collision risk for EDMP's `0x45444D50________` prefix and proves `HijackManager` must clear bindings on `UnregisterGameObj` and match `(origGo, EventID)`. | 
| Audio settings and On-Foot AuxBuses | `VERIFIED` | `sampleRate=48000`, `samplesPerFrame=1024`. All 7 observed AuxBuses share parent `0x60e45dee`: shared/ship `0x64f359cc` (`[loc]`), `0x78be7a6b` (`[loc]`), `0x31e1f146`; On-Foot-exclusive `0xd5a83770` (257x), `0x870d3647` (248x), `0x73f25bb6` (225x), `0x53e0172f` (206x). Up to 4 simultaneous sends per emitter whose weights sum to `1.000` (`[527233ms]`). | Confirms `AutoEnvReverb`'s 4-slot AuxBus mirroring matches Odyssey's concourse room-blending behavior. | 
| Silent `SetPosition` / `SetMultiplePositions` hooks | `VERIFIED` | Both hooks install cleanly (`[789ms]`), and `EDMP/src/wwise_recon.cpp:847-859` intentionally updates internal state without logging to avoid spam. | Phase A `SourceRegistry` can tap `Hook_SetPosition` and `Hook_SetMultiplePositions` directly without extra discovery. | 
| 3D `PositioningParams` + `CAkAttenuation` (`0x0E`) bytes | `VERIFIED` (Phase A) | Decoded 2 `CAkSound3D (0x02)` tails (`17 B` / `33 B`: `uBitsPos=0x03`, `uBits3D=0x08/0x0a`, `AuxParams` + always-present `reflectionsAuxBus`; `ulAttenuationID` in `AkPropBundle`) and 2 `CAkAttenuation (0x0E)` dumps (`159 B` / `108 B`, 0 trailing bytes). | Phase B `wwise_bank_builder` 3D generator is fully unblocked. | 
| Bar jukebox / concourse PA `EventID` and `GameObjName` | `VERIFIED` (Bar) / `PENDING` (PA) | `Solo` confirmed bar music as **`EventID 0xa64a30a2`** (`Pos=(0.32, -10.63, -47.77)`, `MultiPos=0`, `Aux=0x78be7a6b@1.00`, `Listeners=1`, recycled pool slots `0x20f9d6cccc0` -> `0x20fa2641d00`). PA announcements did not fire in this run. | Phase D `HijackManager` is unblocked for bar music (key strictly on `EventID 0xa64a30a2`). | 
| Native Wwise ship-frame `GameObj` (head-independent) | `VERIFIED` (Phase A) | `In Ship` freelook (`lisYawSpan = 98.5° / 32.8°`) confirmed cockpit emitters stay fixed (`emitYawSpan = 0.0°`): `0x20f9d6ce940` (`0.00m`, `ev=0x7bc07f22`), `0x20fa1a40080` (`0.21m`), symmetric pair `0x20fa1a40540` / `0x20fa1a4d640` (`1.13m`). | Phase C (`Cockpit L/R` & `Surround 6`) uses Priority 1 native Wwise ship-frame anchors; no EDPE matrix bridge needed. | 
| Concourse coordinate frame & `M_c2w` / `SA_Station_01_Bar` | `VERIFIED` (Frame) / `OPEN` (Phase E `Q`) | 4 `On Foot` snapshots (`520179ms..690588ms`) proved Wwise concourse runs in a **station-local (co-rotating)** frame (`dPos=12.53m`, `dTop=5.58°` over `139.2s`); hangar transition jumps `~735m` and switches AuxBus (`0x78be7a6b` -> `0x53e0172f + 0x870d3647`). | No spin compensation needed in Wwise concourse; simultaneous EDPE `station_opt` `Q` calibration deferred to Phase E. | 
