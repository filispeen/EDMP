#include "ipc_legacy_provider.h"

namespace edmp {

IpcLegacyProvider::IpcLegacyProvider(IpcControlServer& control_server,
                                     VolumeSyncCallback on_remote_volume)
    : control_server_(control_server), on_remote_volume_(std::move(on_remote_volume)) {
    auth_state_.status = AuthStatus::Authenticated;
    auth_state_.account_label = "Desktop IPC";
    auth_state_.generation = 1u;
}

bool IpcLegacyProvider::Initialize(const ProviderInitConfig& /*cfg*/) {
    if (started_.exchange(true, std::memory_order_acq_rel)) {
        return true;
    }
    return control_server_.Start([this](const TrackMetadata& meta) {
        OnMetadataUpdated(meta);
        if (meta.volume.has_value() && on_remote_volume_) {
            on_remote_volume_(*meta.volume);
        }
    });
}

std::uint32_t IpcLegacyProvider::AttachAudioRing(const EdmpSpscRingDesc& /*ring*/) {
    return EDMP_PROVIDER_OK;
}

std::uint32_t IpcLegacyProvider::DetachAudioRing() { return EDMP_PROVIDER_OK; }

void IpcLegacyProvider::Shutdown(bool process_terminating) noexcept {
    if (!started_.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    control_server_.Stop(process_terminating);
}

bool IpcLegacyProvider::SendCommand(const EdmpCommand& cmd) noexcept {
    try {
        switch (cmd.type) {
            case EDMP_CMD_PLAY:
            case EDMP_CMD_PAUSE:
            case EDMP_CMD_PLAY_PAUSE:
                control_server_.EnqueueCommand({ControlCommandType::PlayPause, 0u, 0.0f, {}});
                return true;
            case EDMP_CMD_NEXT:
                control_server_.EnqueueCommand({ControlCommandType::Next, 0u, 0.0f, {}});
                return true;
            case EDMP_CMD_PREV:
                control_server_.EnqueueCommand({ControlCommandType::Prev, 0u, 0.0f, {}});
                return true;
            case EDMP_CMD_SEEK_MS:
                control_server_.EnqueueCommand({ControlCommandType::SeekMs, cmd.arg_u64, 0.0f, {}});
                return true;
            case EDMP_CMD_SET_VOLUME:
                control_server_.EnqueueCommand(
                    {ControlCommandType::SetVolume, 0u, cmd.arg_f32, {}});
                return true;
            default:
                return false;
        }
    } catch (...) {
        return false;
    }
}

void IpcLegacyProvider::OnMetadataUpdated(const TrackMetadata& meta) {
    std::lock_guard<std::mutex> lk(state_mutex_);
    metadata_.title = meta.title;
    metadata_.artist = meta.artist;
    metadata_.album = meta.album;
    metadata_.duration_ms = meta.duration_ms;
    ++metadata_.generation;

    playback_state_.position_ms = meta.position_ms;
    playback_state_.duration_ms = meta.duration_ms;
    playback_state_.is_playing = (meta.state == PlaybackState::Playing);
    if (meta.volume.has_value()) {
        playback_state_.volume = *meta.volume;
    }
    ++playback_state_.generation;
}

bool IpcLegacyProvider::CopyPlaybackState(PlaybackStateSnapshot& out,
                                          std::uint64_t& in_out_gen) const {
    std::lock_guard<std::mutex> lk(state_mutex_);
    if (playback_state_.generation == in_out_gen) {
        return false;
    }
    out = playback_state_;
    in_out_gen = playback_state_.generation;
    return true;
}

bool IpcLegacyProvider::CopyMetadata(TrackMetadataSnapshot& out, std::uint64_t& in_out_gen) const {
    std::lock_guard<std::mutex> lk(state_mutex_);
    if (metadata_.generation == in_out_gen) {
        return false;
    }
    out = metadata_;
    in_out_gen = metadata_.generation;
    return true;
}

bool IpcLegacyProvider::CopyAuthState(AuthStateSnapshot& out, std::uint64_t& in_out_gen) const {
    std::lock_guard<std::mutex> lk(state_mutex_);
    if (auth_state_.generation == in_out_gen) {
        return false;
    }
    out = auth_state_;
    in_out_gen = auth_state_.generation;
    return true;
}

bool IpcLegacyProvider::CopyQueue(QueueSnapshot& /*out*/, std::uint64_t& /*in_out_gen*/) const {
    return false;
}

bool IpcLegacyProvider::CopySearchResults(CatalogListSnapshot& /*out*/,
                                          std::uint64_t& /*in_out_gen*/) const {
    return false;
}

bool IpcLegacyProvider::CopyBrowseResults(CatalogListSnapshot& /*out*/,
                                          std::uint64_t& /*in_out_gen*/) const {
    return false;
}

bool IpcLegacyProvider::CopyLyrics(LyricsSnapshot& /*out*/, std::uint64_t& /*in_out_gen*/) const {
    return false;
}

bool IpcLegacyProvider::CopyArtwork(ArtworkSnapshot& /*out*/, std::uint64_t& /*in_out_gen*/) const {
    return false;
}

bool IpcLegacyProvider::CopySettingsSchema(std::vector<ProviderSettingDesc>& /*out*/,
                                           std::uint64_t& /*in_out_gen*/) const {
    return false;
}

}  // namespace edmp
