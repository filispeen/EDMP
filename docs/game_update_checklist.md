# EDMP Game Update Checklist

Run this checklist after any Elite Dangerous patch (e.g., 4.5.x -> 4.6.x) to verify
whether Wwise exports or ABI changed.

## Step 1 — Export Table Diff (Takes ~5 seconds)
Open **VS 2022 x64 Native Tools Command Prompt** or PowerShell and run:

```powershell
.\scripts\dump_wwise_exports.ps1 -GameDir "F:\Program Files (x86)\Steam\steamapps\common\Elite Dangerous\Products\elite-dangerous-odyssey-64"
```

- **Exit code 0 (No signature changes)**:
  All required `AK::SoundEngine` mangled names are intact. No rebuild needed for export resolution.
- **Exit code 1 (Added / Removed / Modified exports)**:
  Inspect the diff printed by the script. If a mangled signature changed (e.g., Frontier upgraded
  Wwise SDK major version), update `src/wwise_api.h` and proceed to Step 2.

## Step 2 — Ghidra Deep Check (Only if exports or audio behavior changed)
1. Import the updated `EliteDangerous64.exe` into Ghidra and run auto-analysis.
2. Run `scripts/FindWwiseAudio.java` via Script Manager or `analyzeHeadless`.
3. Verify:
   - `PlaySourcePlugin` / `StopSourcePlugin` argument order and queue size.
   - `RegisterPlugin` signature and `IAkPlugin` / `IAkSourcePlugin` RTTI.
   - Any changes to `AkAudioBuffer` or `BKHD` soundbank version.

## Step 3 — Live Smoke Test
1. Launch game with `EDMP_RECON=1` enabled in config.
2. Confirm `edmp_recon.log` shows:
   - `AK::SoundEngine::IsInitialized() == true`
   - Expected `BKHD` version and target Bus IDs.
3. Trigger test playback (`F9`), toggle pause menu, test GalNet / COVAS ducking, and exit cleanly.
