#pragma once

#include "edmp/wwise_abi.h"

#include <cstddef>
#include <string>
#include <vector>

namespace edmp {

struct WwiseExportDescriptor {
    const char* logical_name;
    const char* mangled_name;
    bool required;
};

struct WwiseResolveResult {
    bool ok = false;
    std::vector<std::string> missing_required;
    std::vector<std::string> missing_optional;
};

using SymbolResolverFn = void* (*)(const char* mangled_name, void* user_ctx);

// Dynamic export-first Wwise API table resolved strictly via GetProcAddress
// (zero hardcoded .text RVAs).
struct WwiseApi {
    // Lifecycle & diagnostics
    using FnIsInitialized = bool (*)();
    using FnGetAudioSettings = wwise::AKRESULT (*)(wwise::AkAudioSettings&);
    using FnGetIDFromStringAnsi = wwise::AkUniqueID (*)(const char*);

    // Plugin registration & direct source playback
    using FnRegisterPlugin = wwise::AKRESULT (*)(wwise::AkPluginType, wwise::AkUInt32,
                                                 wwise::AkUInt32, wwise::AkCreatePluginCallback,
                                                 wwise::AkCreateParamCallback,
                                                 wwise::AkGetDeviceListCallbackFunc);
    using FnPlaySourcePlugin = wwise::AkPlayingID (*)(wwise::AkUInt32, wwise::AkUInt32,
                                                      wwise::AkGameObjectID);
    using FnStopSourcePlugin = wwise::AKRESULT (*)(wwise::AkUInt32, wwise::AkUInt32,
                                                   wwise::AkPlayingID);

    // Banks & events
    using FnLoadBankMemoryCopy = wwise::AKRESULT (*)(const void*, wwise::AkUInt32,
                                                     wwise::AkBankID&);
    using FnLoadBankMemoryCopyAsync = wwise::AKRESULT (*)(const void*, wwise::AkUInt32,
                                                          wwise::AkBankCallbackFunc, void*,
                                                          wwise::AkBankID&);
    using FnLoadBankMemoryView = wwise::AKRESULT (*)(const void*, wwise::AkUInt32,
                                                     wwise::AkBankID&);
    using FnLoadBankMemoryViewAsync = wwise::AKRESULT (*)(const void*, wwise::AkUInt32,
                                                          wwise::AkBankCallbackFunc, void*,
                                                          wwise::AkBankID&);
    using FnLoadBankAnsi = wwise::AKRESULT (*)(const char*, wwise::AkBankID&);
    using FnLoadBankAnsiAsync = wwise::AKRESULT (*)(const char*, wwise::AkBankCallbackFunc, void*,
                                                    wwise::AkBankID&);
    using FnLoadBankWide = wwise::AKRESULT (*)(const wwise::AkOSChar*, wwise::AkBankID&);
    using FnLoadBankId = wwise::AKRESULT (*)(wwise::AkBankID);
    using FnUnloadBankById = wwise::AKRESULT (*)(wwise::AkBankID, const void*);
    using FnPostEventById = wwise::AkPlayingID (*)(wwise::AkUniqueID, wwise::AkGameObjectID,
                                                   wwise::AkUInt32, wwise::AkCallbackFunc, void*,
                                                   wwise::AkUInt32, wwise::AkExternalSourceInfo*,
                                                   wwise::AkPlayingID);
    using FnPostEventByAnsi = wwise::AkPlayingID (*)(const char*, wwise::AkGameObjectID,
                                                     wwise::AkUInt32, wwise::AkCallbackFunc, void*,
                                                     wwise::AkUInt32, wwise::AkExternalSourceInfo*,
                                                     wwise::AkPlayingID);
    using FnStopPlayingID = void (*)(wwise::AkPlayingID, wwise::AkTimeMs,
                                     wwise::AkCurveInterpolation);
    using FnExecuteActionOnEventById = wwise::AKRESULT (*)(wwise::AkUniqueID,
                                                           wwise::AkActionOnEventType,
                                                           wwise::AkGameObjectID, wwise::AkTimeMs,
                                                           wwise::AkCurveInterpolation,
                                                           wwise::AkPlayingID);
    using FnStopAll = void (*)(wwise::AkGameObjectID);

    // Game objects, listeners, spatialization & bus routing
    using FnRegisterGameObj = wwise::AKRESULT (*)(wwise::AkGameObjectID);
    using FnRegisterGameObjAnsi = wwise::AKRESULT (*)(wwise::AkGameObjectID, const char*);
    using FnUnregisterGameObj = wwise::AKRESULT (*)(wwise::AkGameObjectID);
    using FnUnregisterAllGameObj = wwise::AKRESULT (*)();
    using FnSetDefaultListeners = wwise::AKRESULT (*)(const wwise::AkGameObjectID*,
                                                      wwise::AkUInt32);
    using FnAddDefaultListener = wwise::AKRESULT (*)(wwise::AkGameObjectID);
    using FnSetListeners = wwise::AKRESULT (*)(wwise::AkGameObjectID,
                                               const wwise::AkGameObjectID*, wwise::AkUInt32);
    using FnAddListener = wwise::AKRESULT (*)(wwise::AkGameObjectID, wwise::AkGameObjectID);
    using FnResetListenersToDefault = wwise::AKRESULT (*)(wwise::AkGameObjectID);
    using FnSetPosition = wwise::AKRESULT (*)(wwise::AkGameObjectID, const wwise::AkTransform&);
    using FnSetMultiplePositions = wwise::AKRESULT (*)(wwise::AkGameObjectID,
                                                       const wwise::AkTransform*, wwise::AkUInt16,
                                                       wwise::MultiPositionType);
    using FnSetGameObjectAuxSendValues = wwise::AKRESULT (*)(wwise::AkGameObjectID,
                                                             wwise::AkAuxSendValue*,
                                                             wwise::AkUInt32);
    using FnSetGameObjectOutputBusVolume = wwise::AKRESULT (*)(wwise::AkGameObjectID,
                                                               wwise::AkGameObjectID,
                                                               wwise::AkReal32);
    using FnSetObjectObstructionAndOcclusion = wwise::AKRESULT (*)(wwise::AkGameObjectID,
                                                                   wwise::AkGameObjectID,
                                                                   wwise::AkReal32,
                                                                   wwise::AkReal32);
    using FnSetBusEffectByAnsi = wwise::AKRESULT (*)(const char*, wwise::AkUInt32,
                                                     wwise::AkUniqueID);
    using FnMuteBackgroundMusic = void (*)(bool);
    using FnGetBackgroundMusicMute = bool (*)();

    // RTPC / State / Switch / Global callback
    using FnSetRTPCValueById = wwise::AKRESULT (*)(wwise::AkRtpcID, wwise::AkRtpcValue,
                                                   wwise::AkGameObjectID, wwise::AkTimeMs,
                                                   wwise::AkCurveInterpolation, bool);
    using FnSetRTPCValueByAnsi = wwise::AKRESULT (*)(const char*, wwise::AkRtpcValue,
                                                     wwise::AkGameObjectID, wwise::AkTimeMs,
                                                     wwise::AkCurveInterpolation, bool);
    using FnSetStateById = wwise::AKRESULT (*)(wwise::AkStateGroupID, wwise::AkStateID);
    using FnSetStateByAnsi = wwise::AKRESULT (*)(const char*, const char*);
    using FnSetSwitchById = wwise::AKRESULT (*)(wwise::AkSwitchGroupID, wwise::AkSwitchStateID,
                                                wwise::AkGameObjectID);
    using FnSetSwitchByAnsi = wwise::AKRESULT (*)(const char*, const char*, wwise::AkGameObjectID);
    using FnRegisterGlobalCallback = wwise::AKRESULT (*)(wwise::AkGlobalCallbackFunc,
                                                         wwise::AkUInt32, void*,
                                                         wwise::AkPluginType, wwise::AkUInt32,
                                                         wwise::AkUInt32);

    // Monitor diagnostics (optional)
    using FnMonitorSetLocalOutput = wwise::AKRESULT (*)(wwise::AkUInt32, wwise::AkLocalOutputFunc);
    using FnMonitorPostCode = wwise::AKRESULT (*)(wwise::AkMonitorErrorCode,
                                                  wwise::AkMonitorErrorLevel, wwise::AkPlayingID,
                                                  wwise::AkGameObjectID, wwise::AkUniqueID, bool);
    using FnMonitorPostStringAnsi = wwise::AKRESULT (*)(const char*, wwise::AkMonitorErrorLevel,
                                                        wwise::AkPlayingID, wwise::AkGameObjectID,
                                                        wwise::AkUniqueID, bool);
    using FnMonitorPostStringWide = wwise::AKRESULT (*)(const wwise::AkOSChar*,
                                                        wwise::AkMonitorErrorLevel,
                                                        wwise::AkPlayingID, wwise::AkGameObjectID,
                                                        wwise::AkUniqueID, bool);

    FnIsInitialized IsInitialized = nullptr;
    FnGetAudioSettings GetAudioSettings = nullptr;
    FnGetIDFromStringAnsi GetIDFromStringAnsi = nullptr;
    FnRegisterPlugin RegisterPlugin = nullptr;
    FnPlaySourcePlugin PlaySourcePlugin = nullptr;
    FnStopSourcePlugin StopSourcePlugin = nullptr;
    FnLoadBankMemoryCopy LoadBankMemoryCopy = nullptr;
    FnLoadBankMemoryCopyAsync LoadBankMemoryCopyAsync = nullptr;
    FnLoadBankMemoryView LoadBankMemoryView = nullptr;
    FnLoadBankMemoryViewAsync LoadBankMemoryViewAsync = nullptr;
    FnLoadBankAnsi LoadBankAnsi = nullptr;
    FnLoadBankAnsiAsync LoadBankAnsiAsync = nullptr;
    FnLoadBankWide LoadBankWide = nullptr;
    FnLoadBankId LoadBankId = nullptr;
    FnUnloadBankById UnloadBankById = nullptr;
    FnPostEventById PostEventById = nullptr;
    FnPostEventByAnsi PostEventByAnsi = nullptr;
    FnStopPlayingID StopPlayingID = nullptr;
    FnExecuteActionOnEventById ExecuteActionOnEventById = nullptr;
    FnStopAll StopAll = nullptr;
    FnRegisterGameObj RegisterGameObj = nullptr;
    FnRegisterGameObjAnsi RegisterGameObjAnsi = nullptr;
    FnUnregisterGameObj UnregisterGameObj = nullptr;
    FnUnregisterAllGameObj UnregisterAllGameObj = nullptr;
    FnSetDefaultListeners SetDefaultListeners = nullptr;
    FnAddDefaultListener AddDefaultListener = nullptr;
    FnSetListeners SetListeners = nullptr;
    FnAddListener AddListener = nullptr;
    FnResetListenersToDefault ResetListenersToDefault = nullptr;
    FnSetPosition SetPosition = nullptr;
    FnSetMultiplePositions SetMultiplePositions = nullptr;
    FnSetGameObjectAuxSendValues SetGameObjectAuxSendValues = nullptr;
    FnSetGameObjectOutputBusVolume SetGameObjectOutputBusVolume = nullptr;
    FnSetObjectObstructionAndOcclusion SetObjectObstructionAndOcclusion = nullptr;
    FnSetBusEffectByAnsi SetBusEffectByAnsi = nullptr;
    FnMuteBackgroundMusic MuteBackgroundMusic = nullptr;
    FnGetBackgroundMusicMute GetBackgroundMusicMute = nullptr;
    FnSetRTPCValueById SetRTPCValueById = nullptr;
    FnSetRTPCValueByAnsi SetRTPCValueByAnsi = nullptr;
    FnSetStateById SetStateById = nullptr;
    FnSetStateByAnsi SetStateByAnsi = nullptr;
    FnSetSwitchById SetSwitchById = nullptr;
    FnSetSwitchByAnsi SetSwitchByAnsi = nullptr;
    FnRegisterGlobalCallback RegisterGlobalCallback = nullptr;
    FnMonitorSetLocalOutput MonitorSetLocalOutput = nullptr;
    FnMonitorPostCode MonitorPostCode = nullptr;
    FnMonitorPostStringAnsi MonitorPostStringAnsi = nullptr;
    FnMonitorPostStringWide MonitorPostStringWide = nullptr;

    // Resolves all exports using a custom resolver (for offline unit tests).
    [[nodiscard]] WwiseResolveResult ResolveWith(SymbolResolverFn resolver, void* user_ctx);

    // Resolves all exports from the host process PE Export Table (Windows).
    [[nodiscard]] WwiseResolveResult Resolve();

    // Returns the full static table of tracked Wwise PE exports.
    static const std::vector<WwiseExportDescriptor>& Descriptors();
};

}  // namespace edmp
