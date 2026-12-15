# Wwise PE Export Table Analysis (Elite Dangerous: Odyssey 4.5.0.0)

## Key Discovery
`EliteDangerous64.exe` statically links Audiokinetic Wwise **and exports the full `AK::SoundEngine`,
`AK::MusicEngine`, `AK::StreamMgr`, and `AK::MemoryMgr` C++ API** in its PE Export Table.

Because these symbols are exported by mangled name, **EDMP** resolves them via
`GetProcAddress(GetModuleHandleW(nullptr), "<mangled_name>")` with **zero hardcoded `.text` RVAs**.

## Estimated Wwise SDK Generation
Based on the exported API surface (`LoadBankMemoryCopy`, `LoadBankMemoryView`,
`GetGlobalPluginContext`, 6-argument `RegisterPlugin` with `AkGetDeviceListCallbackFunc`,
`GetDirectSoundInstance`, `GetWwiseXAudio2Interface`, and 3-argument `SetBusEffect`),
the engine corresponds to the **Wwise 2019.2.x – 2021.1.x** ABI family.

> **Action required in Phase 1**: Confirm exact `BKHD` `dwBankGeneratorVersion` from runtime
> `LoadBank*` logging before generating custom in-memory `.bnk` files.

## Verified High-Value Exports (Elite 4.5.0.0, Build 337337)

| Purpose | Mangled Export Name | RVA (4.5.0.0) |
| :--- | :--- | :--- |
| Register custom plugin | `?RegisterPlugin@SoundEngine@AK@@YA?AW4AKRESULT@@W4AkPluginType@@KKP6APEAVIAkPlugin@2@PEAVIAkPluginMemAlloc@2@@ZP6APEAVIAkPluginParam@2@1@ZP6A?AW43@AEAKPEAUAkDeviceDescription@@@Z@Z` | `0x04AD3C30` |
| Play source plugin directly | `?PlaySourcePlugin@SoundEngine@AK@@YAKKK_K@Z` | `0x04AD1030` |
| Stop source plugin | `?StopSourcePlugin@SoundEngine@AK@@YA?AW4AKRESULT@@KKK@Z` | `0x04AD7380` |
| Load bank from RAM (copy) | `?LoadBankMemoryCopy@SoundEngine@AK@@YA?AW4AKRESULT@@PEBXKAEAK@Z` | `0x04AD0640` |
| Load bank from RAM (view) | `?LoadBankMemoryView@SoundEngine@AK@@YA?AW4AKRESULT@@PEBXKAEAK@Z` | `0x04AD0840` |
| Unload bank by ID | `?UnloadBank@SoundEngine@AK@@YA?AW4AKRESULT@@KPEBX@Z` | `0x04AD7830` |
| Post event by ID | `?PostEvent@SoundEngine@AK@@YAKK_KKP6AXW4AkCallbackType@@PEAUAkCallbackInfo@@@ZPEAXKPEAUAkExternalSourceInfo@@K@Z` | `0x04AD10C0` |
| Post event by ANSI name | `?PostEvent@SoundEngine@AK@@YAKPEBD_KKP6AXW4AkCallbackType@@PEAUAkCallbackInfo@@@ZPEAXKPEAUAkExternalSourceInfo@@K@Z` | `0x04AD1300` |
| Hash string to Wwise ID | `?GetIDFromString@SoundEngine@AK@@YAKPEBD@Z` | `0x04ACF6A0` |
| Register GameObject | `?RegisterGameObj@SoundEngine@AK@@YA?AW4AKRESULT@@_KPEBD@Z` | `0x04AD3980` |
| Set 3D position | `?SetPosition@SoundEngine@AK@@YA?AW4AKRESULT@@_KAEBVAkTransform@@@Z` | `0x04AD6320` |
| Set Aux Sends (reverb) | `?SetGameObjectAuxSendValues@SoundEngine@AK@@YA?AW4AKRESULT@@_KPEAUAkAuxSendValue@@K@Z` | `0x04AD5560` |
| Set Bus Effect | `?SetBusEffect@SoundEngine@AK@@YA?AW4AKRESULT@@PEBDKK@Z` | `0x04AD5290` |
| Set RTPC by ID | `?SetRTPCValue@SoundEngine@AK@@YA?AW4AKRESULT@@KM_KJW4AkCurveInterpolation@@_N@Z` | `0x04AD64E0` |
| Set RTPC by ANSI name | `?SetRTPCValue@SoundEngine@AK@@YA?AW4AKRESULT@@PEBDM_KJW4AkCurveInterpolation@@_N@Z` | `0x04AD6510` |
| Set State by ID | `?SetState@SoundEngine@AK@@YA?AW4AKRESULT@@KK@Z` | `0x04AD69D0` |
| Set State by ANSI name | `?SetState@SoundEngine@AK@@YA?AW4AKRESULT@@PEBD0@Z` | `0x04AD6AB0` |
| Check initialization | `?IsInitialized@SoundEngine@AK@@YA_NXZ` | `0x04AD0100` |
| Audio settings | `?GetAudioSettings@SoundEngine@AK@@YA?AW4AKRESULT@@AEAUAkAudioSettings@@@Z` | `0x04ACEC70` |

## Notes on `PlaySourcePlugin` (`0x04AD1030`)
Decompilation confirms `PlaySourcePlugin(uint32_t param_1, uint32_t param_2, uint64_t gameObjId)`
enqueues a `0x28`-byte command onto `CAkAudioMgr`, atomically increments `AK::SoundEngine::g_PlayingID`,
and returns the new `AkPlayingID`.
