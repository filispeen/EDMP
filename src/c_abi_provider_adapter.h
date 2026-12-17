#pragma once

#include "edmp/provider_abi.h"
#include "media_provider.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace edmp {

// C++ IMediaProvider adapter wrapping a C-ABI v1 EdmpProviderVTable.
// Uses an immortal (process-lifetime) CallbackGate for user_data to guarantee zero UAF
// even if a detached provider worker fires a callback after destroy() timeout.
class CAbiProviderAdapter final : public IMediaProvider {
public:
    using LogSink = std::function<void(std::uint32_t level, std::string_view message)>;

    // Validates vtable struct_size, abi_version, function pointers, and calls get_info().
    // Returns nullptr if validation fails.
    [[nodiscard]] static std::unique_ptr<CAbiProviderAdapter> Create(
        const EdmpProviderVTable* vtable, LogSink log_sink = nullptr);

    ~CAbiProviderAdapter() override;

    CAbiProviderAdapter(const CAbiProviderAdapter&) = delete;
    CAbiProviderAdapter& operator=(const CAbiProviderAdapter&) = delete;

    [[nodiscard]] std::string_view ProviderId() const noexcept override { return id_; }
    [[nodiscard]] std::string_view DisplayName() const noexcept override { return display_name_; }
    [[nodiscard]] std::string_view Version() const noexcept { return version_; }
    [[nodiscard]] std::uint64_t Capabilities() const noexcept override { return capabilities_; }
    [[nodiscard]] bool IsConnected() const noexcept override;

    bool Initialize(const ProviderInitConfig& cfg) override;
    std::uint32_t AttachAudioRing(const EdmpSpscRingDesc& ring) override;
    std::uint32_t DetachAudioRing() override;
    void Shutdown(bool process_terminating) noexcept override;

    bool SendCommand(const EdmpCommand& cmd) noexcept override;
    [[nodiscard]] std::uint32_t SendCommandRaw(const EdmpCommand& cmd) noexcept;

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

    [[nodiscard]] std::uint32_t LastResult() const noexcept {
        return last_result_.load(std::memory_order_acquire);
    }

    // Exposed for unit testing immortal CallbackGate behavior after Shutdown(false).
    [[nodiscard]] const EdmpHostCallbacks& HostCallbacksForTesting() const noexcept {
        return callbacks_;
    }

private:
    struct CallbackGate {
        std::atomic<bool> alive{false};
        std::atomic<std::uint32_t> active_callbacks{0u};
        CAbiProviderAdapter* adapter = nullptr;
    };

    CAbiProviderAdapter(const EdmpProviderVTable* vtable, const EdmpProviderInfo& info,
                        LogSink log_sink);

    static std::uint64_t CbNowEpochMs(void* user_data) noexcept;
    static void CbOnPlaybackState(void* user_data, const EdmpPlaybackState* state) noexcept;
    static void CbOnMetadata(void* user_data, const EdmpTrackMetadata* meta) noexcept;
    static void CbOnQueue(void* user_data, const EdmpQueueItem* items, std::uint32_t count,
                          std::uint32_t item_stride, std::uint64_t queue_generation) noexcept;
    static void CbOnSearchResults(void* user_data, const EdmpSearchItem* items, std::uint32_t count,
                                  std::uint32_t item_stride, const char* continuation_token_utf8,
                                  std::uint64_t request_generation) noexcept;
    static void CbOnBrowseResults(void* user_data, const EdmpSearchItem* items, std::uint32_t count,
                                  std::uint32_t item_stride, const char* continuation_token_utf8,
                                  std::uint64_t request_generation) noexcept;
    static void CbOnAuthState(void* user_data, const EdmpAuthState* auth) noexcept;
    static void CbOnLyrics(void* user_data, const EdmpLyricsPayload* lyrics) noexcept;
    static void CbOnArtwork(void* user_data, const EdmpArtworkPayload* artwork) noexcept;
    static void CbOnLog(void* user_data, std::uint32_t level, const char* message_utf8) noexcept;

    void HandlePlaybackState(const EdmpPlaybackState* state);
    void HandleMetadata(const EdmpTrackMetadata* meta);
    void HandleQueue(const EdmpQueueItem* items, std::uint32_t count, std::uint32_t item_stride,
                     std::uint64_t queue_generation);
    void HandleCatalogResults(bool is_search, const EdmpSearchItem* items, std::uint32_t count,
                              std::uint32_t item_stride, const char* continuation_token_utf8,
                              std::uint64_t request_generation);
    void HandleAuthState(const EdmpAuthState* auth);
    void HandleLyrics(const EdmpLyricsPayload* lyrics);
    void HandleArtwork(const EdmpArtworkPayload* artwork);
    void HandleLog(std::uint32_t level, const char* message_utf8);

    void RefreshSettingsCache() const;

    const EdmpProviderVTable* vtable_ = nullptr;
    std::string id_;
    std::string display_name_;
    std::string version_;
    std::uint64_t capabilities_ = 0u;
    LogSink log_sink_;

    // Intentionally leaked process-lifetime gate so detached threads never UAF on user_data.
    CallbackGate* gate_ = nullptr;
    EdmpHostCallbacks callbacks_{};

    std::atomic<EdmpProviderHandle*> handle_{nullptr};
    std::atomic<bool> shutting_down_{false};
    std::atomic<bool> panicked_{false};
    std::atomic<std::uint32_t> last_result_{EDMP_PROVIDER_OK};

    mutable std::mutex state_mutex_;
    PlaybackStateSnapshot playback_state_{};
    TrackMetadataSnapshot metadata_{};
    AuthStateSnapshot auth_state_{};
    QueueSnapshot queue_{};
    CatalogListSnapshot search_results_{};
    CatalogListSnapshot browse_results_{};
    LyricsSnapshot lyrics_{};
    ArtworkSnapshot artwork_{};
    mutable std::vector<ProviderSettingDesc> settings_cache_;
    mutable std::uint64_t settings_generation_ = 0u;
    mutable bool settings_dirty_ = true;
};

}  // namespace edmp
