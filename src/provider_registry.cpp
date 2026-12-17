#include "provider_registry.h"

#include "wwise_recon.h"

#include <filesystem>

namespace edmp {

ProviderRegistry::~ProviderRegistry() { ShutdownAll(/*process_terminating=*/false); }

void ProviderRegistry::SetSwapRingCallback(SwapRingCallback cb) {
    std::lock_guard<std::mutex> lk(lifecycle_mutex_);
    swap_ring_cb_ = std::move(cb);
}

void ProviderRegistry::SetActiveChangedCallback(ActiveChangedCallback cb) {
    std::lock_guard<std::mutex> lk(lifecycle_mutex_);
    active_changed_cb_ = std::move(cb);
}

bool ProviderRegistry::RegisterProvider(std::unique_ptr<IMediaProvider> provider) {
    if (!provider) {
        return false;
    }
    std::lock_guard<std::mutex> lk(lifecycle_mutex_);
    const std::size_t count = slot_count_.load(std::memory_order_relaxed);
    if (count >= kMaxProviders) {
        return false;
    }
    for (std::size_t i = 0u; i < count; ++i) {
        if (owned_providers_[i] && owned_providers_[i]->ProviderId() == provider->ProviderId()) {
            return false;
        }
    }
    IMediaProvider* raw = provider.get();
    owned_providers_[count] = std::move(provider);
    slots_[count].store(raw, std::memory_order_release);
    slot_count_.store(count + 1u, std::memory_order_release);
    return true;
}

void ProviderRegistry::StartAsync(const ProviderInitConfig& base_cfg,
                                  std::string initial_provider_id) {
    std::lock_guard<std::mutex> lk(lifecycle_mutex_);
    if (lifecycle_worker_.joinable()) {
        return;
    }
    shutdown_requested_.store(false, std::memory_order_release);
    shutdown_done_.store(false, std::memory_order_release);
    lifecycle_worker_ = std::thread(&ProviderRegistry::LifecycleWorkerLoop, this, base_cfg,
                                    std::move(initial_provider_id));
}

bool ProviderRegistry::InitializeAllSync(const ProviderInitConfig& base_cfg,
                                         std::string_view initial_provider_id) {
    std::lock_guard<std::mutex> lk(lifecycle_mutex_);
    shutdown_requested_.store(false, std::memory_order_release);
    shutdown_done_.store(false, std::memory_order_release);
    return InitializeAllLocked(base_cfg, initial_provider_id);
}

void ProviderRegistry::RequestSwitchProvider(std::string_view new_provider_id) {
    if (shutdown_requested_.load(std::memory_order_acquire)) {
        return;
    }
    {
        std::lock_guard<std::mutex> lk(lifecycle_mutex_);
        pending_switch_id_.assign(new_provider_id.data(), new_provider_id.size());
        has_pending_switch_ = true;
    }
    lifecycle_cv_.notify_one();
}

bool ProviderRegistry::SwitchProviderSync(std::string_view new_provider_id) {
    std::lock_guard<std::mutex> lk(lifecycle_mutex_);
    return SwitchProviderLocked(new_provider_id);
}

void ProviderRegistry::ShutdownAll(bool process_terminating) noexcept {
    if (shutdown_done_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    shutdown_requested_.store(true, std::memory_order_release);

    if (process_terminating) {
        // Strictly lock-free DLL_PROCESS_DETACH fast-path under Windows loader lock:
        // zero std::mutex, zero join(), zero Wwise/MinHook calls.
        if (lifecycle_worker_.joinable()) {
            lifecycle_worker_.detach();
        }
        const std::size_t count = slot_count_.load(std::memory_order_acquire);
        for (std::size_t i = 0u; i < count && i < kMaxProviders; ++i) {
            IMediaProvider* p = slots_[i].load(std::memory_order_acquire);
            if (p) {
                p->Shutdown(/*process_terminating=*/true);
            }
        }
        return;
    }

    lifecycle_cv_.notify_all();
    if (lifecycle_worker_.joinable()) {
        lifecycle_worker_.join();
    }

    std::lock_guard<std::mutex> lk(lifecycle_mutex_);
    const std::size_t active_idx = active_slot_index_.load(std::memory_order_acquire);
    if (active_idx < kMaxProviders && ring_attached_) {
        IMediaProvider* active = slots_[active_idx].load(std::memory_order_acquire);
        if (active) {
            if (active_ring_ && active_ring_->IsOpen()) {
                if (auto* hdr = active_ring_->View().Header()) {
                    hdr->flags.fetch_or(ipc::kAudioFlagPaused, std::memory_order_release);
                }
            }
            const std::uint32_t detach_res = active->DetachAudioRing();
            ring_attached_ = false;
            if (detach_res == EDMP_PROVIDER_OK) {
                if (active_ring_ && active_ring_->IsOpen()) {
                    active_ring_->SignalStreamReset();
                }
            } else {
                // Timed out or failed detach: quarantine ring instead of risking UAF.
                QuarantineActiveRingLocked();
            }
        }
    }

    active_slot_index_.store(kMaxProviders, std::memory_order_release);
    if (swap_ring_cb_) {
        swap_ring_cb_(nullptr);
    }

    const std::size_t count = slot_count_.load(std::memory_order_acquire);
    for (std::size_t i = 0u; i < count && i < kMaxProviders; ++i) {
        IMediaProvider* p = slots_[i].load(std::memory_order_acquire);
        if (p) {
            p->Shutdown(/*process_terminating=*/false);
        }
    }
    // Note: quarantined_rings_ pointers are intentionally never freed (leaked until process exit).
}

IMediaProvider* ProviderRegistry::ActiveProvider() const noexcept {
    const std::size_t idx = active_slot_index_.load(std::memory_order_acquire);
    if (idx >= kMaxProviders) {
        return nullptr;
    }
    return slots_[idx].load(std::memory_order_acquire);
}

std::vector<ProviderSummary> ProviderRegistry::ListProviders() const {
    std::vector<ProviderSummary> out;
    const std::size_t count = slot_count_.load(std::memory_order_acquire);
    const std::size_t active_idx = active_slot_index_.load(std::memory_order_acquire);
    out.reserve(count);
    for (std::size_t i = 0u; i < count && i < kMaxProviders; ++i) {
        IMediaProvider* p = slots_[i].load(std::memory_order_acquire);
        if (!p) {
            continue;
        }
        ProviderSummary s{};
        s.id = std::string(p->ProviderId());
        s.display_name = std::string(p->DisplayName());
        s.capabilities = p->Capabilities();
        s.is_active = (i == active_idx);
        s.is_connected = p->IsConnected();
        out.push_back(std::move(s));
    }
    return out;
}

void ProviderRegistry::LifecycleWorkerLoop(ProviderInitConfig base_cfg,
                                           std::string initial_provider_id) {
    {
        std::lock_guard<std::mutex> lk(lifecycle_mutex_);
        if (!shutdown_requested_.load(std::memory_order_acquire)) {
            (void)InitializeAllLocked(base_cfg, initial_provider_id);
        }
    }

    while (!shutdown_requested_.load(std::memory_order_acquire)) {
        std::string next_id;
        {
            std::unique_lock<std::mutex> lk(lifecycle_mutex_);
            lifecycle_cv_.wait(lk, [this]() {
                return shutdown_requested_.load(std::memory_order_acquire) || has_pending_switch_;
            });
            if (shutdown_requested_.load(std::memory_order_acquire)) {
                break;
            }
            if (has_pending_switch_) {
                next_id = std::move(pending_switch_id_);
                pending_switch_id_.clear();
                has_pending_switch_ = false;
            }
        }
        if (!next_id.empty()) {
            std::lock_guard<std::mutex> lk(lifecycle_mutex_);
            if (!shutdown_requested_.load(std::memory_order_acquire)) {
                (void)SwitchProviderLocked(next_id);
            }
        }
    }
}

bool ProviderRegistry::EnsureActiveRingLocked() {
    if (active_ring_ && active_ring_->IsOpen()) {
        return true;
    }
    auto ring = std::make_unique<InProcessAudioSource>();
    if (!ring->Open(48000u, ipc::kDefaultCapacityFrames)) {
        return false;
    }
    active_ring_ = std::move(ring);
    if (swap_ring_cb_) {
        swap_ring_cb_(active_ring_.get());
    }
    return true;
}

EdmpSpscRingDesc ProviderRegistry::BuildRingDescLocked() const noexcept {
    EdmpSpscRingDesc desc{};
    desc.struct_size = static_cast<std::uint32_t>(sizeof(EdmpSpscRingDesc));
    desc.abi_version = EDMP_PROVIDER_ABI_VERSION;
    if (active_ring_ && active_ring_->IsOpen()) {
        auto view = active_ring_->View();
        desc.header = view.Header();
        desc.samples = view.Samples();
        desc.capacity_frames = view.CapacityFrames();
        desc.channels = ipc::kDefaultChannels;
        desc.initial_sample_rate = view.Header() ? view.Header()->sample_rate : 48000u;
    }
    return desc;
}

void ProviderRegistry::QuarantineActiveRingLocked() {
    if (active_ring_) {
        // Intentional leak: release ownership into quarantine list so hung producer never UAFs.
        quarantined_rings_.push_back(active_ring_.release());
    }
}

std::size_t ProviderRegistry::FindSlotByIdLocked(std::string_view id) const noexcept {
    const std::size_t count = slot_count_.load(std::memory_order_acquire);
    for (std::size_t i = 0u; i < count && i < kMaxProviders; ++i) {
        IMediaProvider* p = slots_[i].load(std::memory_order_acquire);
        if (p && p->ProviderId() == id) {
            return i;
        }
    }
    return kMaxProviders;
}

bool ProviderRegistry::InitializeAllLocked(const ProviderInitConfig& base_cfg,
                                           std::string_view initial_provider_id) {
    const std::size_t count = slot_count_.load(std::memory_order_acquire);
    if (count == 0u) {
        return false;
    }

    for (std::size_t i = 0u; i < count && i < kMaxProviders; ++i) {
        IMediaProvider* p = slots_[i].load(std::memory_order_acquire);
        if (!p) {
            continue;
        }
        ProviderInitConfig pcfg = base_cfg;
        if (!base_cfg.data_dir_utf8.empty()) {
            std::filesystem::path pdir =
                std::filesystem::path(base_cfg.data_dir_utf8) / std::string(p->ProviderId());
            std::error_code ec;
            std::filesystem::create_directories(pdir, ec);
            pcfg.data_dir_utf8 = pdir.string();
        }
        (void)p->Initialize(pcfg);
    }

    std::size_t target = FindSlotByIdLocked(initial_provider_id);
    if (target >= kMaxProviders) {
        target = 0u;
    }
    IMediaProvider* p = slots_[target].load(std::memory_order_acquire);
    if (!p) {
        return false;
    }
    return SwitchProviderLocked(p->ProviderId());
}

bool ProviderRegistry::SwitchProviderLocked(std::string_view new_provider_id) {
    const std::size_t new_idx = FindSlotByIdLocked(new_provider_id);
    if (new_idx >= kMaxProviders) {
        return false;
    }

    const std::size_t cur_idx = active_slot_index_.load(std::memory_order_acquire);
    if (cur_idx == new_idx && ring_attached_) {
        return true;
    }

    switching_.store(true, std::memory_order_release);

    // 1. Fade-out and detach previous provider
    if (cur_idx < kMaxProviders) {
        IMediaProvider* old_p = slots_[cur_idx].load(std::memory_order_acquire);
        if (old_p && ring_attached_) {
            if (!old_p->IsIpcVolumeControlled() && active_ring_ && active_ring_->IsOpen()) {
                if (auto* hdr = active_ring_->View().Header()) {
                    hdr->flags.fetch_or(ipc::kAudioFlagPaused, std::memory_order_release);
                }
            }
            const std::uint32_t detach_res = old_p->DetachAudioRing();
            ring_attached_ = false;
            if (!old_p->IsIpcVolumeControlled()) {
                if (detach_res == EDMP_PROVIDER_OK) {
                    if (active_ring_ && active_ring_->IsOpen()) {
                        active_ring_->SignalStreamReset();
                    }
                } else {
                    // Timeout or failure on detach: quarantine old ring and allocate a fresh one.
                    WwiseRecon::LogLine(
                        "ProviderRegistry: detach_ring timed out/failed; quarantining old ring");
                    QuarantineActiveRingLocked();
                    if (!EnsureActiveRingLocked()) {
                        switching_.store(false, std::memory_order_release);
                        return false;
                    }
                }
            }
        }
    }

    // 2. Attach new provider
    IMediaProvider* new_p = slots_[new_idx].load(std::memory_order_acquire);
    if (!new_p) {
        switching_.store(false, std::memory_order_release);
        return false;
    }

    if (!new_p->IsIpcVolumeControlled()) {
        if (!EnsureActiveRingLocked()) {
            switching_.store(false, std::memory_order_release);
            return false;
        }
        const EdmpSpscRingDesc desc = BuildRingDescLocked();
        const std::uint32_t attach_res = new_p->AttachAudioRing(desc);
        if (attach_res != EDMP_PROVIDER_OK) {
            switching_.store(false, std::memory_order_release);
            return false;
        }
    }

    ring_attached_ = true;
    active_slot_index_.store(new_idx, std::memory_order_release);
    switching_.store(false, std::memory_order_release);

    if (active_changed_cb_) {
        active_changed_cb_(new_p->ProviderId());
    }
    return true;
}

}  // namespace edmp
