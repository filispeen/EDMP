#pragma once

#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace edmp::wwise {

// ============================================================================
// Audiokinetic Wwise ABI Shims (2019.2.x - 2021.1.x family, Windows x64)
// Matches the PE Export Table of EliteDangerous64.exe (4.5.0.0 / 337337) and
// Wwise SDK AkCommonDefs.h / IAkPlugin.h / IAkRTPCSubscriber.h.
// ============================================================================

using AkUInt8 = std::uint8_t;
using AkUInt16 = std::uint16_t;
using AkUInt32 = std::uint32_t;
using AkUInt64 = std::uint64_t;
using AkInt16 = std::int16_t;
using AkInt32 = std::int32_t;
using AkInt64 = std::int64_t;
using AkReal32 = float;
using AkReal64 = double;

using AkUniqueID = AkUInt32;
using AkPlayingID = AkUInt32;
using AkBankID = AkUInt32;
using AkRtpcID = AkUInt32;
using AkStateGroupID = AkUInt32;
using AkStateID = AkUInt32;
using AkSwitchGroupID = AkUInt32;
using AkSwitchStateID = AkUInt32;
using AkAuxBusID = AkUInt32;
using AkPluginID = AkUInt32;
using AkPluginParamID = AkUInt16;
using AkChannelMask = AkUInt32;
using AkTimeMs = AkInt32;
using AkRtpcValue = AkReal32;
using AkGameObjectID = AkUInt64;
using AkOSChar = wchar_t;

inline constexpr AkGameObjectID AK_INVALID_GAME_OBJECT = static_cast<AkGameObjectID>(-1);
inline constexpr AkUniqueID AK_INVALID_UNIQUE_ID = 0;
inline constexpr AkPlayingID AK_INVALID_PLAYING_ID = 0;
inline constexpr AkBankID AK_INVALID_BANK_ID = 0;
inline constexpr AkPluginID AK_INVALID_PLUGINID = static_cast<AkPluginID>(-1);

enum AKRESULT : AkInt32 {
    AK_NotImplemented = 0,
    AK_Success = 1,
    AK_Fail = 2,
    AK_PartialSuccess = 3,
    AK_NotCompatible = 4,
    AK_AlreadyConnected = 5,
    AK_InvalidFile = 7,
    AK_AudioFileHeaderTooLarge = 8,
    AK_MaxReached = 9,
    AK_InvalidID = 14,
    AK_IDNotFound = 15,
    AK_InvalidInstanceID = 16,
    AK_NoMoreData = 17,
    AK_InvalidStateGroup = 20,
    AK_InvalidParameter = 31,
    AK_DataNeeded = 43,
    AK_NoDataNeeded = 44,
    AK_DataReady = 45,
    AK_NoDataReady = 46,
    AK_InsufficientMemory = 52,
    AK_Cancelled = 53,
    AK_UnknownBankID = 54,
    AK_BankReadError = 56,
    AK_WrongBankVersion = 64,
    AK_FileNotFound = 66,
    AK_DeviceNotReady = 67,
    AK_BankAlreadyLoaded = 69,
    AK_Busy = 77,
    AK_UnsupportedChannelConfig = 78,
    AK_PluginNotRegistered = 88,
    AK_DuplicateUniqueID = 91,
    AK_InitBankNotLoaded = 92,
    AK_PlayingIDNotFound = 94,
    AK_AlreadyInitialized = 101,
    AK_NotInitialized = 102,
};

enum AkPluginType : AkUInt32 {
    AkPluginTypeNone = 0,
    AkPluginTypeCodec = 1,
    AkPluginTypeSource = 2,
    AkPluginTypeEffect = 3,
    AkPluginTypeMixer = 6,
    AkPluginTypeSink = 7,
    AkPluginTypeGlobalExtension = 8,
    AkPluginTypeMetadata = 9,
};

enum AkCurveInterpolation : AkUInt32 {
    AkCurveInterpolation_Log3 = 0,
    AkCurveInterpolation_Sine = 1,
    AkCurveInterpolation_Log1 = 2,
    AkCurveInterpolation_InvSCurve = 3,
    AkCurveInterpolation_Linear = 4,
    AkCurveInterpolation_SCurve = 5,
    AkCurveInterpolation_Exp1 = 6,
    AkCurveInterpolation_SineRecip = 7,
    AkCurveInterpolation_Exp3 = 8,
    AkCurveInterpolation_Constant = 9,
};

enum AkActionOnEventType : AkInt32 {
    AkActionOnEventType_Stop = 0,
    AkActionOnEventType_Pause = 1,
    AkActionOnEventType_Resume = 2,
    AkActionOnEventType_Break = 3,
    AkActionOnEventType_ReleaseEnvelope = 4,
};

enum MultiPositionType : AkInt32 {
    MultiPositionType_SingleSource = 0,
    MultiPositionType_MultiSources = 1,
    MultiPositionType_MultiDirections = 2,
};

enum AkCallbackType : AkUInt32 {
    AK_EndOfEvent = 0x0001,
    AK_Duration = 0x0008,
    AK_CallbackBits = 0xFFFFF,
};

enum AkGlobalCallbackLocation : AkUInt32 {
    AkGlobalCallbackLocation_Register = (1u << 0),
    AkGlobalCallbackLocation_Begin = (1u << 1),
    AkGlobalCallbackLocation_PreProcessMessageQueueForRender = (1u << 2),
    AkGlobalCallbackLocation_PostMessagesProcessed = (1u << 3),
    AkGlobalCallbackLocation_BeginRender = (1u << 4),
    AkGlobalCallbackLocation_EndRender = (1u << 5),
    AkGlobalCallbackLocation_End = (1u << 6),
    AkGlobalCallbackLocation_Term = (1u << 7),
};

enum AkChannelConfigType : AkUInt32 {
    AK_ChannelConfigType_Anonymous = 0x0,
    AK_ChannelConfigType_Standard = 0x1,
    AK_ChannelConfigType_Ambisonic = 0x2,
};

inline constexpr AkChannelMask AK_SPEAKER_FRONT_LEFT = 0x1;
inline constexpr AkChannelMask AK_SPEAKER_FRONT_RIGHT = 0x2;
inline constexpr AkChannelMask AK_SPEAKER_SETUP_MONO = AK_SPEAKER_FRONT_LEFT;
inline constexpr AkChannelMask AK_SPEAKER_SETUP_STEREO =
    AK_SPEAKER_FRONT_LEFT | AK_SPEAKER_FRONT_RIGHT;

struct AkAudioSettings {
    AkUInt32 uNumSamplesPerFrame = 0;
    AkUInt32 uNumSamplesPerSecond = 0;
};
static_assert(sizeof(AkAudioSettings) == 8, "AkAudioSettings must be 8 bytes");

struct AkChannelConfig {
    AkUInt32 uNumChannels : 8;
    AkUInt32 eConfigType : 4;
    AkUInt32 uChannelMask : 20;

    AkChannelConfig() : uNumChannels(0), eConfigType(0), uChannelMask(0) {}

    void SetStandard(AkChannelMask mask) {
        uChannelMask = mask & 0xFFFFFu;
        eConfigType = AK_ChannelConfigType_Standard;
        AkUInt32 count = 0;
        AkUInt32 bits = uChannelMask;
        while (bits != 0) {
            count += (bits & 1u);
            bits >>= 1u;
        }
        uNumChannels = count & 0xFFu;
    }

    [[nodiscard]] bool IsValid() const { return uNumChannels != 0; }
};
static_assert(sizeof(AkChannelConfig) == 4, "AkChannelConfig must be 4 bytes");

// Matches Wwise SDK AkCommonDefs.h
inline constexpr AkUInt32 AK_INT = 0;
inline constexpr AkUInt32 AK_FLOAT = 1;
inline constexpr AkUInt32 AK_INTERLEAVED = 0;
inline constexpr AkUInt32 AK_NONINTERLEAVED = 1;

struct AkAudioFormat {
    AkUInt32 uSampleRate = 48000;
    AkChannelConfig channelConfig{};
    AkUInt32 uBitsPerSample : 6;
    AkUInt32 uBlockAlign : 10;
    AkUInt32 uTypeID : 2;
    AkUInt32 uInterleaveID : 1;

    AkAudioFormat()
        : uSampleRate(48000),
          channelConfig(),
          uBitsPerSample(32),
          uBlockAlign(4),
          uTypeID(AK_FLOAT),
          uInterleaveID(AK_NONINTERLEAVED) {}

    void SetAll(AkUInt32 sampleRate, AkChannelConfig cfg, AkUInt32 bitsPerSample,
                AkUInt32 blockAlign, AkUInt32 typeID, AkUInt32 interleaveID) {
        uSampleRate = sampleRate;
        channelConfig = cfg;
        uBitsPerSample = bitsPerSample & 0x3Fu;
        uBlockAlign = blockAlign & 0x3FFu;
        uTypeID = typeID & 0x3u;
        uInterleaveID = interleaveID & 0x1u;
    }
};
static_assert(offsetof(AkAudioFormat, uSampleRate) == 0, "AkAudioFormat::uSampleRate offset");
static_assert(offsetof(AkAudioFormat, channelConfig) == 4, "AkAudioFormat::channelConfig offset");
static_assert(sizeof(AkAudioFormat) == 12, "AkAudioFormat must be 12 bytes");

// Wwise 2019.2 - 2021.1 x64 AkAudioBuffer layout (AkCommonDefs.h)
struct AkAudioBuffer {
    void* pData = nullptr;
    AkChannelConfig channelConfig{};
    AKRESULT eState = AK_NoDataReady;
    AkUInt16 uMaxFrames = 0;
    AkUInt16 uValidFrames = 0;

    [[nodiscard]] AkUInt32 NumChannels() const { return channelConfig.uNumChannels; }
    [[nodiscard]] AkUInt16 MaxFrames() const { return uMaxFrames; }

    [[nodiscard]] AkReal32* GetChannel(AkUInt32 channelIndex) const {
        if (!pData || channelIndex >= channelConfig.uNumChannels) {
            return nullptr;
        }
        return static_cast<AkReal32*>(pData) +
               static_cast<std::size_t>(channelIndex) * static_cast<std::size_t>(uMaxFrames);
    }

    [[nodiscard]] bool LooksSane() const {
        return pData != nullptr && uMaxFrames > 0 && uMaxFrames <= 8192 &&
               channelConfig.uNumChannels >= 1 && channelConfig.uNumChannels <= 8;
    }
};
static_assert(offsetof(AkAudioBuffer, pData) == 0, "AkAudioBuffer::pData offset");
static_assert(offsetof(AkAudioBuffer, channelConfig) == 8, "AkAudioBuffer::channelConfig offset");
static_assert(offsetof(AkAudioBuffer, eState) == 12, "AkAudioBuffer::eState offset");
static_assert(offsetof(AkAudioBuffer, uMaxFrames) == 16, "AkAudioBuffer::uMaxFrames offset");
static_assert(offsetof(AkAudioBuffer, uValidFrames) == 18, "AkAudioBuffer::uValidFrames offset");
static_assert(sizeof(AkAudioBuffer) == 24, "AkAudioBuffer must be 24 bytes on x64");

struct AkVector {
    AkReal32 X = 0.0f;
    AkReal32 Y = 0.0f;
    AkReal32 Z = 0.0f;
};
static_assert(sizeof(AkVector) == 12, "AkVector must be 12 bytes");

// Audiokinetic Wwise SDK AkTypes.h (2019.2-2021.1):
// AkTransform stores orientationFront (0), orientationTop (12), position (24).
// Verified against live Elite Dangerous 4.5.0.0 SetPosition snapshots.
struct AkTransform {
    AkVector orientationFront{0.0f, 0.0f, 1.0f};
    AkVector orientationTop{0.0f, 1.0f, 0.0f};
    AkVector position{};
};
static_assert(offsetof(AkTransform, orientationFront) == 0, "AkTransform::orientationFront offset");
static_assert(offsetof(AkTransform, orientationTop) == 12, "AkTransform::orientationTop offset");
static_assert(offsetof(AkTransform, position) == 24, "AkTransform::position offset");
static_assert(sizeof(AkTransform) == 36, "AkTransform must be 36 bytes");

struct AkAuxSendValue {
    AkGameObjectID listenerID = AK_INVALID_GAME_OBJECT;
    AkAuxBusID auxBusID = AK_INVALID_UNIQUE_ID;
    AkReal32 fControlValue = 1.0f;
};
static_assert(offsetof(AkAuxSendValue, listenerID) == 0, "AkAuxSendValue::listenerID offset");
static_assert(offsetof(AkAuxSendValue, auxBusID) == 8, "AkAuxSendValue::auxBusID offset");
static_assert(offsetof(AkAuxSendValue, fControlValue) == 12, "AkAuxSendValue::fControlValue offset");
static_assert(sizeof(AkAuxSendValue) == 16, "AkAuxSendValue must be 16 bytes on x64");

// Wwise 2019.2 AkPluginInfo layout (IAkPlugin.h, verified against EliteDangerous64.exe GetPluginInfo)
inline constexpr AkUInt32 AK_WWISESDK_VERSION_COMBINED = (2019u << 8u) | 2u;

struct AkPluginInfo {
    AkPluginType eType = AkPluginTypeNone;
    AkUInt32 uBuildVersion = 0;
    bool bIsInPlace = true;
    bool bCanChangeRate = false;
    bool bReserved = false;
};
static_assert(offsetof(AkPluginInfo, eType) == 0, "AkPluginInfo::eType offset");
static_assert(offsetof(AkPluginInfo, uBuildVersion) == 4, "AkPluginInfo::uBuildVersion offset");
static_assert(offsetof(AkPluginInfo, bIsInPlace) == 8, "AkPluginInfo::bIsInPlace offset");
static_assert(offsetof(AkPluginInfo, bCanChangeRate) == 9, "AkPluginInfo::bCanChangeRate offset");
static_assert(offsetof(AkPluginInfo, bReserved) == 10, "AkPluginInfo::bReserved offset");
static_assert(sizeof(AkPluginInfo) == 12, "AkPluginInfo must be 12 bytes");

// Forward declarations for opaque Wwise callback/context types
struct AkCallbackInfo;
struct AkExternalSourceInfo;
struct AkDeviceDescription;
class IAkGlobalPluginContext;
class IAkPluginContextBase;
class IAkSourcePluginContext;

class IAkPluginMemAlloc {
public:
    virtual ~IAkPluginMemAlloc() = default;
    virtual void* Malloc(std::size_t in_uSize, const char* in_pszFile, AkUInt32 in_uLine) = 0;
    virtual void Free(void* in_pMemAddress) = 0;
    virtual void* Malign(std::size_t in_uSize, std::size_t in_uAlignment, const char* in_pszFile,
                         AkUInt32 in_uLine) = 0;
    virtual void* Realloc(void* in_pMemAddress, std::size_t in_uSize, const char* in_pszFile,
                          AkUInt32 in_uLine) = 0;
    virtual void* ReallocAligned(void* in_pMemAddress, std::size_t in_uSize,
                                 std::size_t in_uAlignment, const char* in_pszFile,
                                 AkUInt32 in_uLine) = 0;
};

// Wwise IAkRTPCSubscriber (IAkRTPCSubscriber.h): puts SetParam at vtable slot 1 before IAkPluginParam methods.
class IAkRTPCSubscriber {
public:
    virtual ~IAkRTPCSubscriber() = default;
    virtual AKRESULT SetParam(AkPluginParamID in_paramID, const void* in_pParam,
                              AkUInt32 in_uParamSize) = 0;
};

// Wwise IAkPluginParam (IAkPlugin.h) vtable order:
//   [0] ~IAkPluginParam, [1] SetParam (from IAkRTPCSubscriber),
//   [2] Clone, [3] Init, [4] Term, [5] SetParamsBlock
class IAkPluginParam : public IAkRTPCSubscriber {
public:
    ~IAkPluginParam() override = default;
    virtual IAkPluginParam* Clone(IAkPluginMemAlloc* in_pAllocator) = 0;
    virtual AKRESULT Init(IAkPluginMemAlloc* in_pAllocator, const void* in_pParamsBlock,
                          AkUInt32 in_uBlockSize) = 0;
    virtual AKRESULT Term(IAkPluginMemAlloc* in_pAllocator) = 0;
    virtual AKRESULT SetParamsBlock(const void* in_pParamsBlock, AkUInt32 in_uBlockSize) = 0;
};

// Wwise 2019.2 - 2021.1 IAkPlugin (IAkPlugin.h) vtable order:
//   [0] ~IAkPlugin, [1] Term, [2] Reset, [3] GetPluginInfo,
//   [4] SupportMediaRelocation, [5] RelocateMedia
class IAkPlugin {
public:
    virtual ~IAkPlugin() = default;
    virtual AKRESULT Term(IAkPluginMemAlloc* in_pAllocator) = 0;
    virtual AKRESULT Reset() = 0;
    virtual AKRESULT GetPluginInfo(AkPluginInfo& out_rPluginInfo) = 0;
    virtual bool SupportMediaRelocation() const { return false; }
    virtual AKRESULT RelocateMedia(AkUInt8* /*in_pNewMedia*/, AkUInt8* /*in_pOldMedia*/) {
        return AK_NotImplemented;
    }
};

// Wwise 2019.2 - 2021.1 IAkSourcePlugin (IAkPlugin.h) vtable order:
//   [0..5] IAkPlugin,
//   [6] Init, [7] GetDuration, [8] GetEnvelope, [9] StopLooping,
//   [10] Seek, [11] TimeSkip(AkUInt32&), [12] Execute(AkAudioBuffer*)
class IAkSourcePlugin : public IAkPlugin {
public:
    ~IAkSourcePlugin() override = default;
    virtual AKRESULT Init(IAkPluginMemAlloc* in_pAllocator,
                          IAkSourcePluginContext* in_pSourceFXContext, IAkPluginParam* in_pParams,
                          AkAudioFormat& io_rFormat) = 0;
    virtual AkReal32 GetDuration() const = 0;
    virtual AkReal32 GetEnvelope() const { return 1.0f; }
    virtual AKRESULT StopLooping() { return AK_Success; }
    virtual AKRESULT Seek(AkUInt32 /*in_uPosition*/) { return AK_Success; }
    virtual AKRESULT TimeSkip(AkUInt32& /*io_uFrames*/) { return AK_NotImplemented; }
    virtual void Execute(AkAudioBuffer* io_pBuffer) = 0;
};

// Plugin factory callback signatures for AK::SoundEngine::RegisterPlugin
using AkCreatePluginCallback = IAkPlugin* (*)(IAkPluginMemAlloc* in_pAllocator);
using AkCreateParamCallback = IAkPluginParam* (*)(IAkPluginMemAlloc* in_pAllocator);
using AkGetDeviceListCallbackFunc = AKRESULT (*)(AkUInt32& io_maxNumDevices,
                                                 AkDeviceDescription* out_deviceDescriptions);
using AkCallbackFunc = void (*)(AkCallbackType in_eType, AkCallbackInfo* in_pCallbackInfo);
using AkBankCallbackFunc = void (*)(AkUInt32 in_bankID, const void* in_pInMemoryBankPtr,
                                    AKRESULT in_eLoadResult, void* in_pCookie);
using AkGlobalCallbackFunc = void (*)(IAkGlobalPluginContext* in_pContext,
                                      AkGlobalCallbackLocation in_eLocation, void* in_pCookie);

using AkMonitorErrorCode = AkInt32;
using AkMonitorErrorLevel = AkUInt32;
inline constexpr AkMonitorErrorLevel AK_MonitorErrorLevel_Message = (1u << 0);
inline constexpr AkMonitorErrorLevel AK_MonitorErrorLevel_Error = (1u << 1);
inline constexpr AkMonitorErrorLevel AK_MonitorErrorLevel_All =
    AK_MonitorErrorLevel_Message | AK_MonitorErrorLevel_Error;
using AkLocalOutputFunc = void (*)(AkMonitorErrorCode in_eErrorCode, const AkOSChar* in_pszError,
                                   AkMonitorErrorLevel in_eErrorLevel, AkPlayingID in_playingID,
                                   AkGameObjectID in_gameObjID);

// EDMP custom Wwise plugin identifiers (Company ID 64..255 reserved for custom plugins)
inline constexpr AkUInt32 EDMP_WWISE_COMPANY_ID = 247;
inline constexpr AkUInt32 EDMP_WWISE_PLUGIN_ID = 1;

// Encodes (type, companyID, pluginID) into the 32-bit Wwise plugin ID used in HIRC CAkSound
[[nodiscard]] constexpr AkUInt32 MakeWwisePluginId(AkPluginType type, AkUInt32 companyId,
                                                   AkUInt32 pluginId) noexcept {
    return (static_cast<AkUInt32>(type) & 0xFu) | ((companyId & 0x3FFu) << 4u) |
           ((pluginId & 0xFFFFu) << 16u);
}

// Unified EDMP own GameObjectID prefix ("EDMP" in upper 32 bits: 0x45444D50________).
inline constexpr AkGameObjectID kEdmpGameObjectPrefix = 0x45444D5000000000ULL;
inline constexpr AkGameObjectID kEdmpGameObjectPrefixMask = 0xFFFFFFFF00000000ULL;

[[nodiscard]] constexpr bool IsEdmpOwnGameObject(AkGameObjectID game_obj) noexcept {
    return (game_obj & kEdmpGameObjectPrefixMask) == kEdmpGameObjectPrefix;
}

}  // namespace edmp::wwise

namespace edmp {

enum class VoiceChannelMode : std::uint8_t {
    Stereo = 0,
    MonoL = 1,
    MonoR = 2,
    MonoSum = 3,
    SurroundFL = 4,
    SurroundFR = 5,
    SurroundC = 6,
    SurroundRL = 7,
    SurroundRR = 8,
    SurroundLFE = 9,
    SurroundSL = 10,
    SurroundSR = 11,
    SurroundFWL = 12,
    SurroundFWR = 13,
};

[[nodiscard]] constexpr bool IsValidVoiceChannelMode(std::uint8_t raw) noexcept {
    return raw <= static_cast<std::uint8_t>(VoiceChannelMode::SurroundFWR);
}

[[nodiscard]] constexpr VoiceChannelMode SanitizeVoiceChannelMode(std::uint8_t raw) noexcept {
    return IsValidVoiceChannelMode(raw) ? static_cast<VoiceChannelMode>(raw)
                                        : VoiceChannelMode::Stereo;
}

// 8-byte serialized voice parameter payload carried in HIRC CAkFxCustom (type 0x11)
// and parsed by EdmpSourcePluginParam::Init / SetParamsBlock.
struct EdmpVoiceParamBlock {
    std::uint32_t bus_slot = 0u;
    std::uint8_t channel_mode = static_cast<std::uint8_t>(VoiceChannelMode::Stereo);
    std::uint8_t reserved[3] = {0u, 0u, 0u};
};
static_assert(sizeof(EdmpVoiceParamBlock) == 8, "EdmpVoiceParamBlock must be 8 bytes");
static_assert(offsetof(EdmpVoiceParamBlock, bus_slot) == 0,
              "EdmpVoiceParamBlock::bus_slot offset");
static_assert(offsetof(EdmpVoiceParamBlock, channel_mode) == 4,
              "EdmpVoiceParamBlock::channel_mode offset");
static_assert(std::is_trivially_copyable_v<EdmpVoiceParamBlock>,
              "EdmpVoiceParamBlock must be trivially copyable");

}  // namespace edmp
