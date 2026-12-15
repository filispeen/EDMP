#include "edmp_engine.h"
#include "wwise_bank_builder.h"
#include "wwise_recon.h"

#include <algorithm>
#include <sstream>

namespace edmp {

EdmpEngine::~EdmpEngine() { Shutdown(); }

bool EdmpEngine::Initialize(const WwiseApi& api, const Config& cfg) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (initialized_) {
        return true;
    }

    if (!api.RegisterPlugin || !api.PlaySourcePlugin || !api.StopSourcePlugin) {
        WwiseRecon::LogLine("EdmpEngine: missing required Wwise plugin APIs (fail-open)");
        return false;
    }

    api_ = api;
    cfg_ = cfg;

    auto& shared = GetGlobalAudioState();
    shared.volume.store(std::clamp(cfg.volume, 0.0f, 1.0f), std::memory_order_release);
    shared.muted.store(false, std::memory_order_release);
    shared.debug_test_tone.store(cfg.debug_test_tone, std::memory_order_release);
    shared.disconnect_timeout_ms.store(cfg.disconnect_timeout_ms, std::memory_order_release);

    if (cfg.ipc_enabled) {
        if (audio_receiver_.Open(48000u, ipc::kDefaultCapacityFrames)) {
            auto view = audio_receiver_.View();
            shared.ring_header.store(view.Header(), std::memory_order_release);
            shared.ring_samples.store(
                reinterpret_cast<float*>(reinterpret_cast<std::uint8_t*>(view.Header()) +
                                         sizeof(ipc::AudioRingHeader)),
                std::memory_order_release);
            WwiseRecon::LogLine("EdmpEngine: opened Shared Memory Local\\EDMP_AudioRing_v1");
        } else {
            WwiseRecon::LogLine("EdmpEngine: Shared Memory unavailable; running without IPC ring");
        }
    }

    const wwise::AKRESULT reg_res = api_.RegisterPlugin(
        wwise::AkPluginTypeSource, wwise::EDMP_WWISE_COMPANY_ID, wwise::EDMP_WWISE_PLUGIN_ID,
        &CreateEdmpSourcePlugin, &CreateEdmpSourcePluginParam, nullptr);
    if (reg_res != wwise::AK_Success && reg_res != wwise::AK_DuplicateUniqueID) {
        std::ostringstream oss;
        oss << "EdmpEngine: RegisterPlugin failed AKRESULT=" << static_cast<int>(reg_res)
            << " (fail-open)";
        WwiseRecon::LogLine(oss.str());
        audio_receiver_.Close();
        shared.ring_header.store(nullptr, std::memory_order_release);
        shared.ring_samples.store(nullptr, std::memory_order_release);
        return false;
    }
    plugin_registered_ = true;

    if (api_.RegisterGameObjAnsi) {
        const wwise::AKRESULT go_res =
            api_.RegisterGameObjAnsi(kEdmpGameObjectId, "EDMP_MusicPlayer");
        game_obj_registered_ = (go_res == wwise::AK_Success);
    }

    initialized_ = true;
    const std::uint32_t bus_id = ResolveBusIdForMode(cfg_.routing_mode);
    if (cfg_.routing_mode != RoutingMode::Direct && bus_id != 0u &&
        cfg_.bank_generator_version != 0u) {
        if (!StartBankRoutedPlaybackLocked(cfg_.routing_mode, bus_id)) {
            StartDirectPlaybackLocked();
        }
    } else {
        StartDirectPlaybackLocked();
    }

    return true;
}

std::uint32_t EdmpEngine::ResolveBusIdForMode(RoutingMode mode) const noexcept {
    switch (mode) {
        case RoutingMode::Cockpit:
            return cfg_.cockpit_bus_id;
        case RoutingMode::GalNet:
            return cfg_.galnet_bus_id;
        case RoutingMode::Music:
            return cfg_.music_bus_id;
        case RoutingMode::Direct:
        default:
            return 0u;
    }
}

void EdmpEngine::StopCurrentPlaybackLocked() {
    if (playing_id_ != wwise::AK_INVALID_PLAYING_ID) {
        if (using_direct_source_ && api_.StopSourcePlugin) {
            api_.StopSourcePlugin(wwise::EDMP_WWISE_COMPANY_ID, wwise::EDMP_WWISE_PLUGIN_ID,
                                  playing_id_);
        } else if (api_.StopPlayingID) {
            api_.StopPlayingID(playing_id_, 20, wwise::AkCurveInterpolation_Linear);
        }
        playing_id_ = wwise::AK_INVALID_PLAYING_ID;
    }

    if (loaded_bank_id_ != wwise::AK_INVALID_BANK_ID && api_.UnloadBankById) {
        api_.UnloadBankById(loaded_bank_id_, nullptr);
        loaded_bank_id_ = wwise::AK_INVALID_BANK_ID;
    }
    using_direct_source_ = false;
}

bool EdmpEngine::StartDirectPlaybackLocked() {
    StopCurrentPlaybackLocked();
    const wwise::AkGameObjectID target_go =
        (cfg_.cockpit_game_object_id != 0u) ? cfg_.cockpit_game_object_id : kEdmpGameObjectId;
    playing_id_ = api_.PlaySourcePlugin(wwise::EDMP_WWISE_COMPANY_ID, wwise::EDMP_WWISE_PLUGIN_ID,
                                        target_go);
    using_direct_source_ = true;
    active_mode_ = RoutingMode::Direct;

    std::ostringstream oss;
    oss << "EdmpEngine: Direct PlaySourcePlugin playingId=" << playing_id_ << " gameObj=0x"
        << std::hex << target_go;
    WwiseRecon::LogLine(oss.str());
    return playing_id_ != wwise::AK_INVALID_PLAYING_ID;
}

bool EdmpEngine::StartBankRoutedPlaybackLocked(RoutingMode mode, std::uint32_t bus_id) {
    StopCurrentPlaybackLocked();

    if (!api_.LoadBankMemoryCopy || !api_.PostEventById) {
        WwiseRecon::LogLine("EdmpEngine: LoadBankMemoryCopy/PostEvent missing -> fallback Direct");
        return false;
    }

    BankBuildParams params{};
    params.bank_generator_version = cfg_.bank_generator_version;
    params.override_bus_id = bus_id;

    const std::vector<std::uint8_t> bank = BuildRoutingSoundBank(params);
    if (bank.empty()) {
        WwiseRecon::LogLine("EdmpEngine: unverified BKHD/Bus config -> fallback Direct");
        return false;
    }

    wwise::AkBankID out_bank_id = wwise::AK_INVALID_BANK_ID;
    const wwise::AKRESULT load_res = api_.LoadBankMemoryCopy(
        bank.data(), static_cast<wwise::AkUInt32>(bank.size()), out_bank_id);
    if (load_res != wwise::AK_Success) {
        std::ostringstream oss;
        oss << "EdmpEngine: LoadBankMemoryCopy failed AKRESULT=" << static_cast<int>(load_res)
            << " -> fail-open fallback to Direct PlaySourcePlugin";
        WwiseRecon::LogLine(oss.str());
        return false;
    }

    loaded_bank_id_ = (out_bank_id != wwise::AK_INVALID_BANK_ID) ? out_bank_id : params.bank_id;

    const wwise::AkGameObjectID target_go =
        (cfg_.cockpit_game_object_id != 0u) ? cfg_.cockpit_game_object_id : kEdmpGameObjectId;

    if (mode == RoutingMode::Cockpit && api_.SetPosition && target_go == kEdmpGameObjectId) {
        wwise::AkTransform cockpit_speaker{};
        cockpit_speaker.position = {0.0f, 0.25f, 0.8f};
        api_.SetPosition(target_go, cockpit_speaker);
    }

    playing_id_ = api_.PostEventById(params.play_event_id, target_go, 0u, nullptr, nullptr, 0u,
                                     nullptr, wwise::AK_INVALID_PLAYING_ID);
    if (playing_id_ == wwise::AK_INVALID_PLAYING_ID) {
        WwiseRecon::LogLine("EdmpEngine: PostEvent failed -> unloading bank and fallback Direct");
        StopCurrentPlaybackLocked();
        return false;
    }

    using_direct_source_ = false;
    active_mode_ = mode;

    std::ostringstream oss;
    oss << "EdmpEngine: routed via in-memory .bnk mode=" << RoutingModeToString(mode)
        << " bus=0x" << std::hex << bus_id << " bankId=0x" << loaded_bank_id_
        << " playingId=" << std::dec << playing_id_;
    WwiseRecon::LogLine(oss.str());
    return true;
}

bool EdmpEngine::SetRoutingMode(RoutingMode mode) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!initialized_) {
        return false;
    }
    if (mode == RoutingMode::Direct) {
        return StartDirectPlaybackLocked();
    }
    const std::uint32_t bus_id = ResolveBusIdForMode(mode);
    if (bus_id != 0u && cfg_.bank_generator_version != 0u &&
        StartBankRoutedPlaybackLocked(mode, bus_id)) {
        return true;
    }
    return StartDirectPlaybackLocked();
}

void EdmpEngine::Shutdown() {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!initialized_) {
        return;
    }
    StopCurrentPlaybackLocked();

    if (game_obj_registered_ && api_.UnregisterGameObj) {
        api_.UnregisterGameObj(kEdmpGameObjectId);
        game_obj_registered_ = false;
    }

    auto& shared = GetGlobalAudioState();
    shared.ring_header.store(nullptr, std::memory_order_release);
    shared.ring_samples.store(nullptr, std::memory_order_release);
    audio_receiver_.Close();

    initialized_ = false;
    plugin_registered_ = false;
}

void EdmpEngine::SetVolume(float volume) {
    GetGlobalAudioState().volume.store(std::clamp(volume, 0.0f, 1.0f), std::memory_order_release);
}

void EdmpEngine::SetMuted(bool muted) {
    GetGlobalAudioState().muted.store(muted, std::memory_order_release);
}

void EdmpEngine::SetDebugTestTone(bool enabled) {
    GetGlobalAudioState().debug_test_tone.store(enabled, std::memory_order_release);
}

void EdmpEngine::UpdateClockTick(std::uint64_t now_ms) noexcept {
    GetGlobalAudioState().current_time_ms.store(now_ms, std::memory_order_relaxed);
}

}  // namespace edmp
