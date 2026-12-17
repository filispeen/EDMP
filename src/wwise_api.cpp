#include "wwise_api.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#endif

namespace edmp {
namespace {

struct ExportBinding {
    WwiseExportDescriptor desc;
    void* (*assign_slot)(WwiseApi&, void*);
};

template <typename FnPtr, FnPtr WwiseApi::*Member>
void* AssignMember(WwiseApi& api, void* addr) {
    api.*Member = reinterpret_cast<FnPtr>(addr);
    return addr;
}

const std::vector<ExportBinding>& GetBindings() {
    static const std::vector<ExportBinding> kBindings = {
        {{"IsInitialized", "?IsInitialized@SoundEngine@AK@@YA_NXZ", true},
         &AssignMember<WwiseApi::FnIsInitialized, &WwiseApi::IsInitialized>},
        {{"GetAudioSettings", "?GetAudioSettings@SoundEngine@AK@@YA?AW4AKRESULT@@AEAUAkAudioSettings@@@Z", true},
         &AssignMember<WwiseApi::FnGetAudioSettings, &WwiseApi::GetAudioSettings>},
        {{"GetIDFromString(ANSI)", "?GetIDFromString@SoundEngine@AK@@YAKPEBD@Z", true},
         &AssignMember<WwiseApi::FnGetIDFromStringAnsi, &WwiseApi::GetIDFromStringAnsi>},
        {{"RegisterPlugin",
          "?RegisterPlugin@SoundEngine@AK@@YA?AW4AKRESULT@@W4AkPluginType@@KKP6APEAVIAkPlugin@2@PEAVIAkPluginMemAlloc@2@@ZP6APEAVIAkPluginParam@2@1@ZP6A?AW43@AEAKPEAUAkDeviceDescription@@@Z@Z",
          true},
         &AssignMember<WwiseApi::FnRegisterPlugin, &WwiseApi::RegisterPlugin>},
        {{"PlaySourcePlugin", "?PlaySourcePlugin@SoundEngine@AK@@YAKKK_K@Z", true},
         &AssignMember<WwiseApi::FnPlaySourcePlugin, &WwiseApi::PlaySourcePlugin>},
        {{"StopSourcePlugin", "?StopSourcePlugin@SoundEngine@AK@@YA?AW4AKRESULT@@KKK@Z", true},
         &AssignMember<WwiseApi::FnStopSourcePlugin, &WwiseApi::StopSourcePlugin>},
        {{"LoadBankMemoryCopy", "?LoadBankMemoryCopy@SoundEngine@AK@@YA?AW4AKRESULT@@PEBXKAEAK@Z", true},
         &AssignMember<WwiseApi::FnLoadBankMemoryCopy, &WwiseApi::LoadBankMemoryCopy>},
        {{"LoadBankMemoryCopy(Async)",
          "?LoadBankMemoryCopy@SoundEngine@AK@@YA?AW4AKRESULT@@PEBXKP6AXK0W43@PEAX@Z2AEAK@Z", false},
         &AssignMember<WwiseApi::FnLoadBankMemoryCopyAsync, &WwiseApi::LoadBankMemoryCopyAsync>},
        {{"LoadBankMemoryView", "?LoadBankMemoryView@SoundEngine@AK@@YA?AW4AKRESULT@@PEBXKAEAK@Z", false},
         &AssignMember<WwiseApi::FnLoadBankMemoryView, &WwiseApi::LoadBankMemoryView>},
        {{"LoadBankMemoryView(Async)",
          "?LoadBankMemoryView@SoundEngine@AK@@YA?AW4AKRESULT@@PEBXKP6AXK0W43@PEAX@Z2AEAK@Z", false},
         &AssignMember<WwiseApi::FnLoadBankMemoryViewAsync, &WwiseApi::LoadBankMemoryViewAsync>},
        {{"LoadBank(ANSI)", "?LoadBank@SoundEngine@AK@@YA?AW4AKRESULT@@PEBDAEAK@Z", false},
         &AssignMember<WwiseApi::FnLoadBankAnsi, &WwiseApi::LoadBankAnsi>},
        {{"LoadBank(ANSI,Async)",
          "?LoadBank@SoundEngine@AK@@YA?AW4AKRESULT@@PEBDP6AXKPEBXW43@PEAX@Z3AEAK@Z", false},
         &AssignMember<WwiseApi::FnLoadBankAnsiAsync, &WwiseApi::LoadBankAnsiAsync>},
        {{"LoadBank(Wide)", "?LoadBank@SoundEngine@AK@@YA?AW4AKRESULT@@PEB_WAEAK@Z", false},
         &AssignMember<WwiseApi::FnLoadBankWide, &WwiseApi::LoadBankWide>},
        {{"LoadBank(ID)", "?LoadBank@SoundEngine@AK@@YA?AW4AKRESULT@@K@Z", false},
         &AssignMember<WwiseApi::FnLoadBankId, &WwiseApi::LoadBankId>},
        {{"UnloadBank(ID)", "?UnloadBank@SoundEngine@AK@@YA?AW4AKRESULT@@KPEBX@Z", true},
         &AssignMember<WwiseApi::FnUnloadBankById, &WwiseApi::UnloadBankById>},
        {{"PostEvent(ID)",
          "?PostEvent@SoundEngine@AK@@YAKK_KKP6AXW4AkCallbackType@@PEAUAkCallbackInfo@@@ZPEAXKPEAUAkExternalSourceInfo@@K@Z",
          true},
         &AssignMember<WwiseApi::FnPostEventById, &WwiseApi::PostEventById>},
        {{"PostEvent(ANSI)",
          "?PostEvent@SoundEngine@AK@@YAKPEBD_KKP6AXW4AkCallbackType@@PEAUAkCallbackInfo@@@ZPEAXKPEAUAkExternalSourceInfo@@K@Z",
          false},
         &AssignMember<WwiseApi::FnPostEventByAnsi, &WwiseApi::PostEventByAnsi>},
        {{"StopPlayingID", "?StopPlayingID@SoundEngine@AK@@YAXKJW4AkCurveInterpolation@@@Z", true},
         &AssignMember<WwiseApi::FnStopPlayingID, &WwiseApi::StopPlayingID>},
        {{"ExecuteActionOnEvent(ID)",
          "?ExecuteActionOnEvent@SoundEngine@AK@@YA?AW4AKRESULT@@KW4AkActionOnEventType@12@_KJW4AkCurveInterpolation@@K@Z",
          false},
         &AssignMember<WwiseApi::FnExecuteActionOnEventById, &WwiseApi::ExecuteActionOnEventById>},
        {{"StopAll", "?StopAll@SoundEngine@AK@@YAX_K@Z", false},
         &AssignMember<WwiseApi::FnStopAll, &WwiseApi::StopAll>},
        {{"RegisterGameObj", "?RegisterGameObj@SoundEngine@AK@@YA?AW4AKRESULT@@_K@Z", false},
         &AssignMember<WwiseApi::FnRegisterGameObj, &WwiseApi::RegisterGameObj>},
        {{"RegisterGameObj(ANSI)", "?RegisterGameObj@SoundEngine@AK@@YA?AW4AKRESULT@@_KPEBD@Z", true},
         &AssignMember<WwiseApi::FnRegisterGameObjAnsi, &WwiseApi::RegisterGameObjAnsi>},
        {{"UnregisterGameObj", "?UnregisterGameObj@SoundEngine@AK@@YA?AW4AKRESULT@@_K@Z", true},
         &AssignMember<WwiseApi::FnUnregisterGameObj, &WwiseApi::UnregisterGameObj>},
        {{"UnregisterAllGameObj", "?UnregisterAllGameObj@SoundEngine@AK@@YA?AW4AKRESULT@@XZ", false},
         &AssignMember<WwiseApi::FnUnregisterAllGameObj, &WwiseApi::UnregisterAllGameObj>},
        {{"SetDefaultListeners", "?SetDefaultListeners@SoundEngine@AK@@YA?AW4AKRESULT@@PEB_KK@Z", false},
         &AssignMember<WwiseApi::FnSetDefaultListeners, &WwiseApi::SetDefaultListeners>},
        {{"AddDefaultListener", "?AddDefaultListener@SoundEngine@AK@@YA?AW4AKRESULT@@_K@Z", false},
         &AssignMember<WwiseApi::FnAddDefaultListener, &WwiseApi::AddDefaultListener>},
        {{"SetListeners", "?SetListeners@SoundEngine@AK@@YA?AW4AKRESULT@@_KPEB_KK@Z", false},
         &AssignMember<WwiseApi::FnSetListeners, &WwiseApi::SetListeners>},
        {{"AddListener", "?AddListener@SoundEngine@AK@@YA?AW4AKRESULT@@_K0@Z", false},
         &AssignMember<WwiseApi::FnAddListener, &WwiseApi::AddListener>},
        {{"ResetListenersToDefault", "?ResetListenersToDefault@SoundEngine@AK@@YA?AW4AKRESULT@@_K@Z", false},
         &AssignMember<WwiseApi::FnResetListenersToDefault, &WwiseApi::ResetListenersToDefault>},
        {{"SetPosition", "?SetPosition@SoundEngine@AK@@YA?AW4AKRESULT@@_KAEBVAkTransform@@@Z", false},
         &AssignMember<WwiseApi::FnSetPosition, &WwiseApi::SetPosition>},
        {{"SetMultiplePositions",
          "?SetMultiplePositions@SoundEngine@AK@@YA?AW4AKRESULT@@_KPEBVAkTransform@@GW4MultiPositionType@12@@Z",
          false},
         &AssignMember<WwiseApi::FnSetMultiplePositions, &WwiseApi::SetMultiplePositions>},
        {{"SetGameObjectAuxSendValues",
          "?SetGameObjectAuxSendValues@SoundEngine@AK@@YA?AW4AKRESULT@@_KPEAUAkAuxSendValue@@K@Z", false},
         &AssignMember<WwiseApi::FnSetGameObjectAuxSendValues, &WwiseApi::SetGameObjectAuxSendValues>},
        {{"SetGameObjectOutputBusVolume",
          "?SetGameObjectOutputBusVolume@SoundEngine@AK@@YA?AW4AKRESULT@@_K0M@Z", false},
         &AssignMember<WwiseApi::FnSetGameObjectOutputBusVolume, &WwiseApi::SetGameObjectOutputBusVolume>},
        {{"SetObjectObstructionAndOcclusion",
          "?SetObjectObstructionAndOcclusion@SoundEngine@AK@@YA?AW4AKRESULT@@_K0MM@Z", false},
         &AssignMember<WwiseApi::FnSetObjectObstructionAndOcclusion, &WwiseApi::SetObjectObstructionAndOcclusion>},
        {{"SetBusEffect(ANSI)", "?SetBusEffect@SoundEngine@AK@@YA?AW4AKRESULT@@PEBDKK@Z", false},
         &AssignMember<WwiseApi::FnSetBusEffectByAnsi, &WwiseApi::SetBusEffectByAnsi>},
        {{"MuteBackgroundMusic", "?MuteBackgroundMusic@SoundEngine@AK@@YAX_N@Z", false},
         &AssignMember<WwiseApi::FnMuteBackgroundMusic, &WwiseApi::MuteBackgroundMusic>},
        {{"GetBackgroundMusicMute", "?GetBackgroundMusicMute@SoundEngine@AK@@YA_NXZ", false},
         &AssignMember<WwiseApi::FnGetBackgroundMusicMute, &WwiseApi::GetBackgroundMusicMute>},
        {{"SetRTPCValue(ID)",
          "?SetRTPCValue@SoundEngine@AK@@YA?AW4AKRESULT@@KM_KJW4AkCurveInterpolation@@_N@Z", false},
         &AssignMember<WwiseApi::FnSetRTPCValueById, &WwiseApi::SetRTPCValueById>},
        {{"SetRTPCValue(ANSI)",
          "?SetRTPCValue@SoundEngine@AK@@YA?AW4AKRESULT@@PEBDM_KJW4AkCurveInterpolation@@_N@Z", false},
         &AssignMember<WwiseApi::FnSetRTPCValueByAnsi, &WwiseApi::SetRTPCValueByAnsi>},
        {{"SetState(ID)", "?SetState@SoundEngine@AK@@YA?AW4AKRESULT@@KK@Z", false},
         &AssignMember<WwiseApi::FnSetStateById, &WwiseApi::SetStateById>},
        {{"SetState(ANSI)", "?SetState@SoundEngine@AK@@YA?AW4AKRESULT@@PEBD0@Z", false},
         &AssignMember<WwiseApi::FnSetStateByAnsi, &WwiseApi::SetStateByAnsi>},
        {{"SetSwitch(ID)", "?SetSwitch@SoundEngine@AK@@YA?AW4AKRESULT@@KK_K@Z", false},
         &AssignMember<WwiseApi::FnSetSwitchById, &WwiseApi::SetSwitchById>},
        {{"SetSwitch(ANSI)", "?SetSwitch@SoundEngine@AK@@YA?AW4AKRESULT@@PEBD0_K@Z", false},
         &AssignMember<WwiseApi::FnSetSwitchByAnsi, &WwiseApi::SetSwitchByAnsi>},
        {{"RegisterGlobalCallback",
          "?RegisterGlobalCallback@SoundEngine@AK@@YA?AW4AKRESULT@@P6AXPEAVIAkGlobalPluginContext@2@W4AkGlobalCallbackLocation@@PEAX@ZK2W4AkPluginType@@KK@Z",
          false},
         &AssignMember<WwiseApi::FnRegisterGlobalCallback, &WwiseApi::RegisterGlobalCallback>},
        {{"Monitor::SetLocalOutput",
          "?SetLocalOutput@Monitor@AK@@YA?AW4AKRESULT@@KP6AXW4ErrorCode@12@PEB_WW4ErrorLevel@12@K_K@Z@Z",
          false},
         &AssignMember<WwiseApi::FnMonitorSetLocalOutput, &WwiseApi::MonitorSetLocalOutput>},
        {{"Monitor::PostCode",
          "?PostCode@Monitor@AK@@YA?AW4AKRESULT@@W4ErrorCode@12@W4ErrorLevel@12@K_KK_N@Z",
          false},
         &AssignMember<WwiseApi::FnMonitorPostCode, &WwiseApi::MonitorPostCode>},
        {{"Monitor::PostString(ANSI)",
          "?PostString@Monitor@AK@@YA?AW4AKRESULT@@PEBDW4ErrorLevel@12@K_KK_N@Z",
          false},
         &AssignMember<WwiseApi::FnMonitorPostStringAnsi, &WwiseApi::MonitorPostStringAnsi>},
        {{"Monitor::PostString(Wide)",
          "?PostString@Monitor@AK@@YA?AW4AKRESULT@@PEB_WW4ErrorLevel@12@K_KK_N@Z",
          false},
         &AssignMember<WwiseApi::FnMonitorPostStringWide, &WwiseApi::MonitorPostStringWide>},
    };
    return kBindings;
}

#ifdef _WIN32
void* Win32ExportResolver(const char* mangled_name, void* user_ctx) {
    auto module = static_cast<HMODULE>(user_ctx);
    if (!module || !mangled_name) {
        return nullptr;
    }
    return reinterpret_cast<void*>(::GetProcAddress(module, mangled_name));
}
#endif

}  // namespace

const std::vector<WwiseExportDescriptor>& WwiseApi::Descriptors() {
    static const std::vector<WwiseExportDescriptor> kDescriptors = [] {
        std::vector<WwiseExportDescriptor> out;
        const auto& bindings = GetBindings();
        out.reserve(bindings.size());
        for (const auto& b : bindings) {
            out.push_back(b.desc);
        }
        return out;
    }();
    return kDescriptors;
}

WwiseResolveResult WwiseApi::ResolveWith(SymbolResolverFn resolver, void* user_ctx) {
    WwiseResolveResult result{};
    if (!resolver) {
        for (const auto& b : GetBindings()) {
            b.assign_slot(*this, nullptr);
            if (b.desc.required) {
                result.missing_required.emplace_back(b.desc.mangled_name);
            } else {
                result.missing_optional.emplace_back(b.desc.mangled_name);
            }
        }
        result.ok = false;
        return result;
    }

    for (const auto& b : GetBindings()) {
        void* addr = resolver(b.desc.mangled_name, user_ctx);
        b.assign_slot(*this, addr);
        if (!addr) {
            if (b.desc.required) {
                result.missing_required.emplace_back(b.desc.mangled_name);
            } else {
                result.missing_optional.emplace_back(b.desc.mangled_name);
            }
        }
    }

    result.ok = result.missing_required.empty();
    return result;
}

WwiseResolveResult WwiseApi::Resolve() {
#ifdef _WIN32
    HMODULE exe_module = ::GetModuleHandleW(nullptr);
    return ResolveWith(&Win32ExportResolver, exe_module);
#else
    return ResolveWith(nullptr, nullptr);
#endif
}

}  // namespace edmp
