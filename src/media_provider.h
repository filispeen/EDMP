#pragma once

#include "edmp/provider_abi.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace edmp {

// Bitwise capability flags matching EDMP_CAP_* in include/edmp/provider_abi.h.
namespace ProviderCapabilities {
inline constexpr std::uint64_t None = 0ULL;
inline constexpr std::uint64_t SupportsSeek = EDMP_CAP_SUPPORTS_SEEK;
inline constexpr std::uint64_t SupportsQueueEdit = EDMP_CAP_SUPPORTS_QUEUE_EDIT;
inline constexpr std::uint64_t SupportsSearch = EDMP_CAP_SUPPORTS_SEARCH;
inline constexpr std::uint64_t SupportsLibrary = EDMP_CAP_SUPPORTS_LIBRARY;
inline constexpr std::uint64_t SupportsLyrics = EDMP_CAP_SUPPORTS_LYRICS;
inline constexpr std::uint64_t SupportsArtwork = EDMP_CAP_SUPPORTS_ARTWORK;
inline constexpr std::uint64_t SupportsLikes = EDMP_CAP_SUPPORTS_LIKES;
inline constexpr std::uint64_t SupportsSponsorBlock = EDMP_CAP_SUPPORTS_SPONSORBLOCK;
inline constexpr std::uint64_t SupportsEq = EDMP_CAP_SUPPORTS_EQ;
inline constexpr std::uint64_t SupportsOfflineCache = EDMP_CAP_SUPPORTS_OFFLINE_CACHE;
inline constexpr std::uint64_t SupportsConnectDevice = EDMP_CAP_SUPPORTS_CONNECT_DEVICE;
}  // namespace ProviderCapabilities

enum class RepeatMode : std::uint8_t { Off = 0, All = 1, One = 2 };
enum class LikeStatus : std::uint8_t { None = 0, Liked = 1, Disliked = 2 };
enum class AuthStatus : std::uint8_t {
    Unauthenticated = 0,
    PendingDeviceCode = 1,
    PendingLoopback = 2,
    PendingTokenInput = 3,
    Authenticated = 4,
    Expired = 5,
    Error = 6
};
enum class AuthMethod : std::uint32_t { Auto = 0, DeviceCode = 1, Loopback = 2, ManualToken = 3 };
enum class SearchFilter : std::uint32_t { All = 0, Tracks = 1, Albums = 2, Artists = 3, Playlists = 4 };
enum class BrowseSection : std::uint32_t { Home = 0, Library = 1, Playlists = 2, Liked = 3, Custom = 4 };
enum class CatalogItemKind : std::uint32_t { Track = 0, Album = 1, Artist = 2, Playlist = 3, Section = 4 };
enum class ArtworkFormat : std::uint32_t { None = 0, Png = 1, Jpeg = 2, Rgba8 = 3 };
enum class SettingType : std::uint32_t { Bool = 0, Int = 1, Float = 2, Enum = 3, String = 4 };

struct ProviderInitConfig {
    std::string data_dir_utf8;
    std::string locale_utf8;
    bool is_wine_or_proton = false;
};

struct PlaybackStateSnapshot {
    std::uint64_t position_ms = 0;
    std::uint64_t duration_ms = 0;
    bool is_playing = false;
    RepeatMode repeat_mode = RepeatMode::Off;
    bool shuffle = false;
    LikeStatus like_status = LikeStatus::None;
    float volume = 1.0f;
    std::uint64_t generation = 0;
};

struct TrackMetadataSnapshot {
    std::string track_id;
    std::string title;
    std::string artist;
    std::string album;
    std::string artwork_id;
    std::uint64_t duration_ms = 0;
    std::uint64_t generation = 0;
};

struct AuthStateSnapshot {
    AuthStatus status = AuthStatus::Unauthenticated;
    std::uint32_t expires_in_sec = 0;
    std::string verification_uri;
    std::string user_code;
    std::string account_label;
    std::string error_message;
    std::uint64_t generation = 0;
};

struct QueueItemEntry {
    std::uint32_t index = 0;
    bool is_current = false;
    std::string item_id;
    std::string title;
    std::string artist;
    std::string album;
    std::uint64_t duration_ms = 0;
};

struct QueueSnapshot {
    std::vector<QueueItemEntry> items;
    std::uint64_t generation = 0;
};

struct CatalogItemEntry {
    CatalogItemKind kind = CatalogItemKind::Track;
    std::string item_id;
    std::string title;
    std::string subtitle;
    std::uint64_t duration_ms = 0;
};

struct CatalogListSnapshot {
    std::vector<CatalogItemEntry> items;
    std::string continuation_token;
    std::uint64_t request_generation = 0;
    std::uint64_t generation = 0;
};

struct LyricLineEntry {
    std::uint64_t time_ms = 0;
    std::string text_utf8;
};

struct LyricsSnapshot {
    bool is_synced = false;
    std::vector<LyricLineEntry> lines;
    std::string source_attribution;
    std::uint64_t generation = 0;
};

struct ArtworkSnapshot {
    ArtworkFormat format = ArtworkFormat::None;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<std::uint8_t> bytes;
    std::uint64_t generation = 0;
};

struct ProviderSettingDesc {
    SettingType type = SettingType::Bool;
    bool requires_restart = false;
    std::string key;
    std::string label;
    std::string current_value_utf8;
    float min_value = 0.0f;
    float max_value = 1.0f;
    std::vector<std::string> enum_labels;
};

// Helper to construct a zero-initialized EdmpCommand with valid struct_size and abi_version.
[[nodiscard]] inline EdmpCommand MakeEdmpCommand(std::uint32_t type) noexcept {
    EdmpCommand cmd{};
    cmd.struct_size = static_cast<std::uint32_t>(sizeof(EdmpCommand));
    cmd.abi_version = EDMP_PROVIDER_ABI_VERSION;
    cmd.type = type;
    return cmd;
}

class IMediaProvider {
public:
    virtual ~IMediaProvider() = default;

    [[nodiscard]] virtual std::string_view ProviderId() const noexcept = 0;
    [[nodiscard]] virtual std::string_view DisplayName() const noexcept = 0;
    [[nodiscard]] virtual std::uint64_t Capabilities() const noexcept = 0;
    [[nodiscard]] virtual bool IsConnected() const noexcept = 0;

    // True only for legacy IPC providers that scale PCM pre-tap. Embedded providers always return false.
    [[nodiscard]] virtual bool IsIpcVolumeControlled() const noexcept { return false; }

    // Lifecycle (called only from ProviderRegistry::lifecycle_worker_ or ShutdownAll).
    virtual bool Initialize(const ProviderInitConfig& cfg) = 0;
    virtual std::uint32_t AttachAudioRing(const EdmpSpscRingDesc& ring) = 0;
    virtual std::uint32_t DetachAudioRing() = 0;
    virtual void Shutdown(bool process_terminating) noexcept = 0;

    // Non-blocking commands (UI / RuntimeWorker, < 1 ms).
    virtual bool SendCommand(const EdmpCommand& cmd) noexcept = 0;

    // Generation-gated snapshots (return false without copying if generation did not change).
    virtual bool CopyPlaybackState(PlaybackStateSnapshot& out, std::uint64_t& in_out_gen) const = 0;
    virtual bool CopyMetadata(TrackMetadataSnapshot& out, std::uint64_t& in_out_gen) const = 0;
    virtual bool CopyAuthState(AuthStateSnapshot& out, std::uint64_t& in_out_gen) const = 0;
    virtual bool CopyQueue(QueueSnapshot& out, std::uint64_t& in_out_gen) const = 0;
    virtual bool CopySearchResults(CatalogListSnapshot& out, std::uint64_t& in_out_gen) const = 0;
    virtual bool CopyBrowseResults(CatalogListSnapshot& out, std::uint64_t& in_out_gen) const = 0;
    virtual bool CopyLyrics(LyricsSnapshot& out, std::uint64_t& in_out_gen) const = 0;
    virtual bool CopyArtwork(ArtworkSnapshot& out, std::uint64_t& in_out_gen) const = 0;
    virtual bool CopySettingsSchema(std::vector<ProviderSettingDesc>& out,
                                    std::uint64_t& in_out_gen) const = 0;
};

}  // namespace edmp
