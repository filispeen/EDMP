#pragma once

#include "ipc_control_server.h"
#include "media_provider.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string_view>

namespace edmp {

// Transitional IMediaProvider adapter wrapping legacy desktop IPC (IpcControlServer).
// Preserves ipc_volume_controlled = true while connected; removed in Phase 5.3.
class IpcLegacyProvider final : public IMediaProvider {
public:
    using VolumeSyncCallback = std::function<void(float remote_volume)>;

    explicit IpcLegacyProvider(IpcControlServer& control_server,
                               VolumeSyncCallback on_remote_volume = nullptr);
    ~IpcLegacyProvider() override = default;

    IpcLegacyProvider(const IpcLegacyProvider&) = delete;
    IpcLegacyProvider& operator=(const IpcLegacyProvider&) = delete;

    [[nodiscard]] std::string_view ProviderId() const noexcept override { return "ipc_legacy"; }
    [[nodiscard]] std::string_view DisplayName() const noexcept override { return "Legacy IPC"; }
    [[nodiscard]] std::uint64_t Capabilities() const noexcept override {
        return ProviderCapabilities::SupportsSeek;
    }
    [[nodiscard]] bool IsConnected() const noexcept override {
        return control_server_.IsClientConnected();
    }
    [[nodiscard]] bool IsIpcVolumeControlled() const noexcept override { return true; }

    bool Initialize(const ProviderInitConfig& cfg) override;
    std::uint32_t AttachAudioRing(const EdmpSpscRingDesc& ring) override;
    std::uint32_t DetachAudioRing() override;
    void Shutdown(bool process_terminating) noexcept override;

    bool SendCommand(const EdmpCommand& cmd) noexcept override;

    bool CopyPlaybackState(PlaybackStateSnapshot& out, std::uint64_t& in_out_gen) const override;
    bool CopyMetadata(TrackMetadataSnapshot& out, std::uint64_t& in_out_gen) const override;
    bool CopyAuthState(AuthStateSnapshot& out, std::uint64_t& in_out_gen) const override;
    bool CopyQueue(QueueSnapshot& out, std::uint64_t& in_out_gen) const override;
    bool CopySearchResults(CatalogListSnapshot& out, std::uint64_t& in_out_gen) const override;
    bool CopyBrowseResults(CatalogListSnapshot& out, std::uint64_t& in_out_gen) const override;
    bool CopyLyrics(LyricsSnapshot& out, std::uint64_t& in_out_gen) const override;
    bool CopyArtwork(ArtworkSnapshot& out, std::uint64_t& in_out_gen) const override;
    bool CopySettingsSchema(std::vector<ProviderSettingDesc>& out,
                            std::uint64_t& in_out_gen) const override;

    void OnMetadataUpdated(const TrackMetadata& meta);

private:
    IpcControlServer& control_server_;
    VolumeSyncCallback on_remote_volume_;
    std::atomic<bool> started_{false};

    mutable std::mutex state_mutex_;
    PlaybackStateSnapshot playback_state_{};
    TrackMetadataSnapshot metadata_{};
    AuthStateSnapshot auth_state_{};
};

}  // namespace edmp
