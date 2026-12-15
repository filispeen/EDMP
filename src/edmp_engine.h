#pragma once

#include "audio_source_plugin.h"
#include "config.h"
#include "ipc_audio_receiver.h"
#include "wwise_api.h"

#include <cstdint>
#include <mutex>

namespace edmp {

// Coordinates EDMP plugin registration, in-memory SoundBank Bus routing,
// fail-open fallback to PlaySourcePlugin, and clean shutdown teardown.
class EdmpEngine {
public:
    static constexpr wwise::AkGameObjectID kEdmpGameObjectId = 0x45444D5000000001ULL;

    EdmpEngine() = default;
    ~EdmpEngine();

    EdmpEngine(const EdmpEngine&) = delete;
    EdmpEngine& operator=(const EdmpEngine&) = delete;

    // Initializes shared memory receiver, registers IAkSourcePlugin, and starts routing.
    bool Initialize(const WwiseApi& api, const Config& cfg);

    // Switches routing mode at runtime (Cockpit / GalNet / Music / Direct).
    // Automatically fails open to Direct (PlaySourcePlugin) if BKHD/Bus ID is unverified or bank load fails.
    bool SetRoutingMode(RoutingMode mode);

    // Stops active playback, unloads custom bank, unregisters GameObject, closes SHM.
    void Shutdown();

    void SetVolume(float volume);
    void SetMuted(bool muted);
    void SetDebugTestTone(bool enabled);
    void UpdateClockTick(std::uint64_t now_ms) noexcept;

    [[nodiscard]] bool IsInitialized() const noexcept { return initialized_; }
    [[nodiscard]] RoutingMode ActiveRoutingMode() const noexcept { return active_mode_; }
    [[nodiscard]] wwise::AkPlayingID ActivePlayingId() const noexcept { return playing_id_; }
    [[nodiscard]] wwise::AkBankID LoadedBankId() const noexcept { return loaded_bank_id_; }
    [[nodiscard]] const IpcAudioReceiver& AudioReceiver() const noexcept { return audio_receiver_; }

private:
    std::uint32_t ResolveBusIdForMode(RoutingMode mode) const noexcept;
    void StopCurrentPlaybackLocked();
    bool StartDirectPlaybackLocked();
    bool StartBankRoutedPlaybackLocked(RoutingMode mode, std::uint32_t bus_id);

    mutable std::mutex mutex_;
    WwiseApi api_{};
    Config cfg_{};
    IpcAudioReceiver audio_receiver_{};

    bool initialized_ = false;
    bool plugin_registered_ = false;
    bool game_obj_registered_ = false;
    bool using_direct_source_ = false;
    RoutingMode active_mode_ = RoutingMode::Direct;
    wwise::AkBankID loaded_bank_id_ = wwise::AK_INVALID_BANK_ID;
    wwise::AkPlayingID playing_id_ = wwise::AK_INVALID_PLAYING_ID;
};

}  // namespace edmp
