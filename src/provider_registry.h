#pragma once

#include "audio_source.h"
#include "media_provider.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace edmp {

struct ProviderSummary {
    std::string id;
    std::string display_name;
    std::uint64_t capabilities = 0u;
    bool is_active = false;
    bool is_connected = false;
};

// Manages up to kMaxProviders in a fixed lock-free slot table so ShutdownAll(true)
// under Windows DLL_PROCESS_DETACH loader lock never takes std::mutex or calls join().
// All blocking lifecycle work (Initialize, SwitchProvider, detach/attach) runs on lifecycle_worker_.
class ProviderRegistry {
public:
    static constexpr std::size_t kMaxProviders = 8u;

    using SwapRingCallback = std::function<void(IAudioSource* new_source)>;
    using ActiveChangedCallback = std::function<void(std::string_view new_provider_id)>;

    ProviderRegistry() = default;
    ~ProviderRegistry();

    ProviderRegistry(const ProviderRegistry&) = delete;
    ProviderRegistry& operator=(const ProviderRegistry&) = delete;

    // Must be called before StartAsync() / InitializeAll().
    void SetSwapRingCallback(SwapRingCallback cb);
    void SetActiveChangedCallback(ActiveChangedCallback cb);

    // Registers a provider into the fixed lock-free slot table. Must be called before StartAsync().
    bool RegisterProvider(std::unique_ptr<IMediaProvider> provider);

    // Starts lifecycle_worker_ to initialize all providers and activate initial_provider_id.
    void StartAsync(const ProviderInitConfig& base_cfg, std::string initial_provider_id);

    // Synchronous initialization + activation (for deterministic offline unit tests).
    bool InitializeAllSync(const ProviderInitConfig& base_cfg, std::string_view initial_provider_id);

    // Non-blocking provider switch request (safe on ImGui render thread).
    void RequestSwitchProvider(std::string_view new_provider_id);

    // Synchronous provider switch (for deterministic unit tests when lifecycle_worker_ is not running).
    bool SwitchProviderSync(std::string_view new_provider_id);

    // Two-path shutdown:
    // - process_terminating == false: joins lifecycle_worker_, detaches active ring (quarantining on timeout),
    //   and calls Shutdown(false) on every registered provider.
    // - process_terminating == true: strictly lock-free DLL_PROCESS_DETACH fast-path (no mutex, no join).
    void ShutdownAll(bool process_terminating) noexcept;

    // Lock-free accessors (safe from UI / RuntimeWorker).
    [[nodiscard]] IMediaProvider* ActiveProvider() const noexcept;
    [[nodiscard]] std::size_t ProviderCount() const noexcept {
        return slot_count_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool IsSwitching() const noexcept {
        return switching_.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::vector<ProviderSummary> ListProviders() const;

    // Accessors for testing and diagnostics.
    [[nodiscard]] InProcessAudioSource* ActiveAudioSource() const noexcept {
        return active_ring_.get();
    }
    [[nodiscard]] std::size_t QuarantinedRingCount() const noexcept {
        return quarantined_rings_.size();
    }

private:
    void LifecycleWorkerLoop(ProviderInitConfig base_cfg, std::string initial_provider_id);
    bool EnsureActiveRingLocked();
    bool InitializeAllLocked(const ProviderInitConfig& base_cfg,
                             std::string_view initial_provider_id);
    bool SwitchProviderLocked(std::string_view new_provider_id);
    [[nodiscard]] std::size_t FindSlotByIdLocked(std::string_view id) const noexcept;
    [[nodiscard]] EdmpSpscRingDesc BuildRingDescLocked() const noexcept;
    void QuarantineActiveRingLocked();

    // Fixed-size lock-free table populated before StartAsync() and never reallocated.
    std::array<std::unique_ptr<IMediaProvider>, kMaxProviders> owned_providers_{};
    std::array<std::atomic<IMediaProvider*>, kMaxProviders> slots_{};
    std::atomic<std::size_t> slot_count_{0u};
    std::atomic<std::size_t> active_slot_index_{kMaxProviders};
    std::atomic<bool> switching_{false};
    std::atomic<bool> shutdown_requested_{false};
    std::atomic<bool> shutdown_done_{false};

    std::unique_ptr<InProcessAudioSource> active_ring_;
    // Quarantined rings are NEVER reused or freed to eliminate UAF if a hung producer writes later.
    std::vector<InProcessAudioSource*> quarantined_rings_;
    bool ring_attached_ = false;

    SwapRingCallback swap_ring_cb_;
    ActiveChangedCallback active_changed_cb_;

    mutable std::mutex lifecycle_mutex_;
    std::condition_variable lifecycle_cv_;
    std::string pending_switch_id_;
    bool has_pending_switch_ = false;
    std::thread lifecycle_worker_;
};

}  // namespace edmp
